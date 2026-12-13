/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* Spool state of the cloud and the export line, built only with
 * CONFIG_HIO_CLOUD_SPOOL */

#include "hio_cloud_spool.h"
#include "hio_cloud_msg.h"
#include "hio_cloud_util.h"

/* HIO includes */
#include <hio/hio_cloud.h>
#include <hio/hio_info.h>
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

/* Standard includes */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

LOG_MODULE_REGISTER(hio_cloud_spool, CONFIG_HIO_CLOUD_LOG_LEVEL);

/* Export line, version 0x01: version, serial number (u32 BE), stored_at (u64
 * BE), decoder hash, CBOR, tag */
#define LINE_VERSION    0x01
#define LINE_PREFIX_LEN (1 + 4 + 8)
#define LINE_TAG_LEN    8
#define LINE_KEY        "hio-spool"
#define LINE_KEY_LEN    (sizeof(LINE_KEY) - 1)
#define LINE_TOKEN_LEN  16
/* Stored frame: UL_UPLOAD_DATA, decoder hash (8 B), CBOR of 1 to 16375 B */
#define FRAME_HDR_LEN   9
#define FRAME_MIN_LEN   (FRAME_HDR_LEN + 1)
#define FRAME_MAX_LEN   (FRAME_HDR_LEN + 16375)
/* 2000-01-01T00:00:00Z: an older stored_at means the RTC was not set */
#define STORED_AT_MIN   946684800LL
/* Hex characters per call of the line callback */
#define LINE_PIECE_LEN  64
/* CBOR length of the test messages of hio_cloud_spool_fake() */
#define FAKE_CBOR_LEN   16

static K_MUTEX_DEFINE(m_spool_lock);

/* The message whose transfer runs now */
static bool m_inflight_set;
static hio_spool_id m_inflight;

/* The message sent but not deleted */
static bool m_sent_set;
static hio_spool_id m_sent;

#define ASSERT_LOCKED() __ASSERT(m_spool_lock.owner == k_current_get(), "spool lock not held")

int hio_cloud_spool_lock(k_timeout_t timeout)
{
	if (k_mutex_lock(&m_spool_lock, timeout)) {
		return -EAGAIN;
	}

	return 0;
}

void hio_cloud_spool_unlock(void)
{
	k_mutex_unlock(&m_spool_lock);
}

void hio_cloud_spool_set_inflight(const hio_spool_id *id)
{
	ASSERT_LOCKED();

	m_inflight_set = id != NULL;
	m_inflight = id ? *id : 0;
}

bool hio_cloud_spool_get_inflight(hio_spool_id *id)
{
	ASSERT_LOCKED();

	if (m_inflight_set && id) {
		*id = m_inflight;
	}

	return m_inflight_set;
}

void hio_cloud_spool_set_sent(const hio_spool_id *id)
{
	ASSERT_LOCKED();

	m_sent_set = id != NULL;
	m_sent = id ? *id : 0;
}

bool hio_cloud_spool_get_sent(hio_spool_id *id)
{
	ASSERT_LOCKED();

	if (m_sent_set && id) {
		*id = m_sent;
	}

	return m_sent_set;
}

/* First read of a frame: the checks and the tag */
struct render_hash {
	struct hio_cloud_hash hash;
	size_t len;
	/* A failed hio_cloud_hash_update() released the hash itself */
	bool released;
	int err;
};

static int render_hash_chunk(const void *data, size_t len, void *user_data)
{
	struct render_hash *ctx = user_data;
	const uint8_t *p = data;
	int ret;

	/* Also when the source goes on after an error */
	if (ctx->err) {
		return ctx->err;
	}

	if (!len) {
		return 0;
	}

	if (!ctx->len && p[0] != UL_UPLOAD_DATA) {
		LOG_WRN("Not a data message");
		ctx->err = -EBADMSG;
		return ctx->err;
	}

	/* Stops the read of a long message early */
	if (len > FRAME_MAX_LEN - ctx->len) {
		LOG_WRN("Message over %d B", FRAME_MAX_LEN);
		ctx->err = -EFBIG;
		return ctx->err;
	}

	/* The message type is not part of the line */
	if (!ctx->len) {
		p++;
		len--;
		ctx->len = 1;
	}

	if (len) {
		ret = hio_cloud_hash_update(&ctx->hash, p, len);
		if (ret) {
			ctx->released = true;
			ctx->err = ret;
			return ctx->err;
		}

		ctx->len += len;
	}

	return 0;
}

/* Second read of a frame: the output */
struct render_hex {
	hio_cloud_spool_line_cb cb;
	void *user_data;
	/* Frame length at the first read, and so far */
	size_t frame_len;
	size_t len;
	int err;
	size_t n;
	char hex[LINE_PIECE_LEN + 1];
};

static int render_hex_flush(struct render_hex *ctx)
{
	int ret;

	if (!ctx->n) {
		return 0;
	}

	ctx->hex[ctx->n] = '\0';
	ctx->n = 0;

	ret = ctx->cb(ctx->hex, ctx->user_data);
	if (ret) {
		ctx->err = ret < 0 ? ret : -EINVAL;
	}

	return ctx->err;
}

static int render_hex_put(struct render_hex *ctx, const uint8_t *p, size_t len)
{
	static const char digits[] = "0123456789abcdef";
	int ret;

	for (size_t i = 0; i < len; i++) {
		ctx->hex[ctx->n++] = digits[p[i] >> 4];
		ctx->hex[ctx->n++] = digits[p[i] & 0x0f];

		if (ctx->n == LINE_PIECE_LEN) {
			ret = render_hex_flush(ctx);
			if (ret) {
				return ret;
			}
		}
	}

	return 0;
}

static int render_hex_chunk(const void *data, size_t len, void *user_data)
{
	struct render_hex *ctx = user_data;
	const uint8_t *p = data;
	size_t skip;

	if (ctx->err) {
		return ctx->err;
	}

	if (len > ctx->frame_len - ctx->len) {
		LOG_ERR("Message longer at the second read");
		ctx->err = -EIO;
		return ctx->err;
	}

	/* The message type, checked at the first read */
	skip = !ctx->len && len ? 1 : 0;
	ctx->len += len;

	return render_hex_put(ctx, p + skip, len - skip);
}

int hio_cloud_spool_render(uint32_t sn, const uint8_t token[16], int64_t stored_at,
			   hio_cloud_spool_src src, void *src_ctx, hio_cloud_spool_line_cb cb,
			   void *user_data)
{
	uint8_t head[LINE_KEY_LEN + LINE_TOKEN_LEN + LINE_PREFIX_LEN];
	uint8_t *prefix = &head[LINE_KEY_LEN + LINE_TOKEN_LEN];
	uint8_t tag[LINE_TAG_LEN];
	struct render_hash hctx = {0};
	struct render_hex xctx = {0};
	int ret;

	if (!token || !src || !cb) {
		return -EINVAL;
	}

	if (!sn) {
		LOG_WRN("Serial number not set");
		return -ENODEV;
	}

	if (stored_at < STORED_AT_MIN) {
		LOG_WRN("Stored with the RTC not set");
		return -ERANGE;
	}

	/* "hio-spool" || token || version, serial number, stored_at */
	memcpy(head, LINE_KEY, LINE_KEY_LEN);
	memcpy(&head[LINE_KEY_LEN], token, LINE_TOKEN_LEN);
	prefix[0] = LINE_VERSION;
	sys_put_be32(sn, &prefix[1]);
	sys_put_be64((uint64_t)stored_at, &prefix[5]);

	/* First read: the checks and the tag, no output */
	ret = hio_cloud_hash_begin(&hctx.hash);
	if (ret) {
		return ret;
	}

	ret = hio_cloud_hash_update(&hctx.hash, head, sizeof(head));
	if (ret) {
		/* The failed update released the hash */
		return ret;
	}

	ret = src(src_ctx, render_hash_chunk, &hctx);
	if (hctx.err) {
		ret = hctx.err;
	}

	if (!ret && hctx.len < FRAME_MIN_LEN) {
		LOG_WRN("Message too short: %zu B", hctx.len);
		ret = -EBADMSG;
	}

	if (ret) {
		if (!hctx.released) {
			hio_cloud_hash_abort(&hctx.hash);
		}

		return ret;
	}

	ret = hio_cloud_hash_finish(&hctx.hash, tag);
	if (ret) {
		return ret;
	}

	/* Second read: the output */
	xctx.cb = cb;
	xctx.user_data = user_data;
	xctx.frame_len = hctx.len;

	ret = render_hex_put(&xctx, prefix, LINE_PREFIX_LEN);
	if (ret) {
		return ret;
	}

	ret = src(src_ctx, render_hex_chunk, &xctx);
	if (xctx.err) {
		return xctx.err;
	}

	if (ret) {
		return ret;
	}

	if (xctx.len != xctx.frame_len) {
		LOG_ERR("Message shorter at the second read");
		return -EIO;
	}

	ret = render_hex_put(&xctx, tag, sizeof(tag));
	if (ret) {
		return ret;
	}

	return render_hex_flush(&xctx);
}

/* One message of the export */
struct export_ctx {
	hio_spool_id id;
	/* The line callback of the caller and the identifier it gets */
	hio_cloud_spool_line_cb cb;
	void *user_data;
	hio_spool_id *id_out;
	/* The message open in export_msg() */
	struct hio_spool_msg *msg;
	/* The library opened the message (export_msg() ran) */
	bool opened;
	/* The library found the message empty (it delivered no data) */
	bool empty;
};

/* A chunk callback of hio_cloud_spool_render(), noting that data came */
struct export_chunk {
	hio_spool_chunk_cb cb;
	void *cb_data;
	bool data;
};

static int export_chunk_cb(const void *data, size_t len, void *user_data)
{
	struct export_chunk *chunk = user_data;

	chunk->data = true;

	return chunk->cb(data, len, chunk->cb_data);
}

/* Source of hio_cloud_spool_render(): the stored message, open */
static int export_src(void *ctx, hio_spool_chunk_cb cb, void *cb_data)
{
	struct export_ctx *x = ctx;
	struct export_chunk chunk = {.cb = cb, .cb_data = cb_data};
	int ret = hio_spool_msg_read(x->msg, export_chunk_cb, &chunk);

	/* After data, -ENODATA is an error of a callback */
	if (ret == -ENODATA && !chunk.data) {
		x->empty = true;
	}

	return ret;
}

static int export_line_cb(const char *hex, void *user_data)
{
	struct export_ctx *x = user_data;

	/* Before the first piece, so that the caller can print it with the line */
	*x->id_out = x->id;

	return x->cb(hex, x->user_data);
}

/* Callback of hio_spool_open_msg() in export_line(): writes out the line of
 * the open message, under the library mutex. The claim token stays on the
 * stack of this call. */
static int export_msg(struct hio_spool_msg *msg, int64_t stored_at, void *user_data)
{
	struct export_ctx *x = user_data;
	uint8_t token[LINE_TOKEN_LEN];
	const char *token_str;
	uint32_t sn;
	int ret;

	x->opened = true;
	x->msg = msg;

	/* An error also for the serial number 0, or with the PIB not loaded */
	ret = hio_info_get_serial_number_uint32(&sn);
	if (ret || !sn) {
		LOG_WRN("Serial number not available: %d", ret);
		return -ENODEV;
	}

	/* "(unset)" by default */
	ret = hio_info_get_claim_token(&token_str);
	if (ret || strlen(token_str) != 2 * sizeof(token) ||
	    hex2bin(token_str, 2 * sizeof(token), token, sizeof(token)) != sizeof(token)) {
		LOG_WRN("Claim token not available: %d", ret);
		return -EACCES;
	}

	return hio_cloud_spool_render(sn, token, stored_at, export_src, x, export_line_cb, x);
}

/* Logs the error of the open of message @p id in export_line(); out of line,
 * so that its frame is not under the line */
static __noinline void log_open_error(hio_spool_id id, int err)
{
	if (err == -ENOENT) {
		/* Deleted meanwhile, e.g. by the drain alongside a page */
		LOG_DBG("Message %llu gone", (unsigned long long)id);
	} else {
		LOG_ERR("Call `hio_spool_open_msg` of message %llu failed: %d",
			(unsigned long long)id, err);
	}
}

/* Writes out the export line of the stored message x->id, which is looked up
 * once for both reads of the line; the spool lock must be held */
static int export_line(struct export_ctx *x)
{
	int ret;

	x->opened = false;
	x->empty = false;

	ret = hio_spool_open_msg(x->id, export_msg, x);
	if (ret && !x->opened) {
		log_open_error(x->id, ret);
	}

	return ret;
}

/* Deletes the empty message @p id, which can be neither sent nor exported
 * (see the drain); the spool lock must be held. Returns the error of the
 * delete, 0 also when it is gone already. */
static int delete_empty_locked(hio_spool_id id)
{
	int ret;

	LOG_WRN("Deleting empty message %llu", (unsigned long long)id);

	ret = hio_spool_delete(id);
	if (ret && ret != -ENOENT) {
		LOG_ERR("Call `hio_spool_delete` of message %llu failed: %d",
			(unsigned long long)id, ret);
		return ret;
	}

	return 0;
}

/* Writes out the line of the oldest message newer than @p after (NULL: the
 * oldest one) and, with @p pop, deletes it; the spool lock must be held. The
 * walk goes on only to newer messages, so each one is visited at most once.
 * @p id is set only when a message is the result or the cause of an error
 * (an error of the device too, see hio_cloud_spool_msg_err()). */
static int export_locked(const hio_spool_id *after, bool pop, hio_spool_id *id,
			 hio_cloud_spool_line_cb cb, void *user_data)
{
	struct export_ctx x = {.cb = cb, .user_data = user_data, .id_out = id};
	hio_spool_id other;
	int ret;

	ret = after ? hio_spool_read_after(*after, &x.id) : hio_spool_peek(&x.id);

	for (; !ret; ret = hio_spool_read_after(x.id, &x.id)) {
		if (hio_cloud_spool_get_inflight(&other) && other == x.id) {
			if (pop) {
				LOG_WRN("Message %llu in flight", (unsigned long long)x.id);
				*id = x.id;
				return -EBUSY;
			}

			continue;
		}

		if (hio_cloud_spool_get_sent(&other) && other == x.id) {
			if (!pop) {
				continue;
			}

			/* It reached the cloud: the delete its send could not do */
			ret = hio_spool_delete(x.id);
			if (ret && ret != -ENOENT) {
				LOG_ERR("Call `hio_spool_delete` of sent message %llu failed: %d",
					(unsigned long long)x.id, ret);
				*id = x.id;
				return -EBUSY;
			}

			hio_cloud_spool_set_sent(NULL);
			continue;
		}

		ret = export_line(&x);

		if (x.empty) {
			ret = delete_empty_locked(x.id);
			if (ret && pop) {
				*id = x.id;
				return ret;
			}

			continue;
		}

		/* Also for every error: the caller can skip the message, or
		 * delete it after an error of its content; an error of the
		 * device does not concern it, see hio_cloud_spool_msg_err() */
		*id = x.id;

		if (ret || !pop) {
			return ret;
		}

		/* After the whole line; -ENOENT: deleted already */
		ret = hio_spool_delete(x.id);
		if (ret && ret != -ENOENT) {
			LOG_ERR("Call `hio_spool_delete` of message %llu failed: %d",
				(unsigned long long)x.id, ret);
			return ret;
		}

		return 0;
	}

	if (ret != -ENOENT) {
		LOG_ERR("Walk of the spool failed: %d", ret);
	}

	return ret;
}

int hio_cloud_spool_read(const hio_spool_id *after, hio_spool_id *id, hio_cloud_spool_line_cb cb,
			 void *user_data, k_timeout_t timeout)
{
	int ret;

	if (!id || !cb) {
		return -EINVAL;
	}

	ret = hio_cloud_spool_lock(timeout);
	if (ret) {
		return ret;
	}

	ret = export_locked(after, false, id, cb, user_data);

	hio_cloud_spool_unlock();

	return ret;
}

int hio_cloud_spool_pop(hio_spool_id *id, hio_cloud_spool_line_cb cb, void *user_data,
			k_timeout_t timeout)
{
	int ret;

	if (!id || !cb) {
		return -EINVAL;
	}

	ret = hio_cloud_spool_lock(timeout);
	if (ret) {
		return ret;
	}

	ret = export_locked(NULL, true, id, cb, user_data);

	hio_cloud_spool_unlock();

	return ret;
}

/* The identifiers of the last listing of a page, under m_page_lock: every
 * message stored at the listing above m_page_bound (0 for a listing from the
 * oldest one, no bound is below it) up to m_page_ids[m_page_n - 1]. A message
 * saved since has a higher identifier (see hio_spool_list_after()), so a page
 * after a bound in that range goes on with them instead of walking the
 * spool. */
static K_MUTEX_DEFINE(m_page_lock);
static hio_spool_id m_page_ids[HIO_CLOUD_SPOOL_PAGE_BATCH];
static size_t m_page_n;
static hio_spool_id m_page_bound;

#if defined(CONFIG_ZTEST)
/* A reboot for the tests: the identifiers of the last listing are gone */
void hio_cloud_spool_test_reset(void)
{
	k_mutex_lock(&m_page_lock, K_FOREVER);
	m_page_n = 0;
	k_mutex_unlock(&m_page_lock);
}
#endif

/* Writes out the line of the message x->id of a page; the spool lock must be
 * held and *x->id_out be HIO_CLOUD_SPOOL_ID_NONE (it tells whether part of
 * the line went out). Returns 1 for a message skipped silently (sent, empty,
 * gone since the listing), 0 for its whole line, or the error. */
static int page_msg_locked(struct export_ctx *x)
{
	hio_spool_id other;
	int ret;

	/* It reached the cloud */
	if (hio_cloud_spool_get_sent(&other) && other == x->id) {
		return 1;
	}

	/* Also the message in flight */
	ret = export_line(x);

	/* LittleFS reports corrupt metadata also when one read of the flash went
	 * wrong, see the drain */
	if (ret == -EFAULT && *x->id_out == HIO_CLOUD_SPOOL_ID_NONE) {
		LOG_WRN("Export of message %llu failed: %d, retrying", (unsigned long long)x->id,
			ret);
		ret = export_line(x);
	}

	if (x->empty) {
		/* Never the message in flight, which its send deletes */
		if (!hio_cloud_spool_get_inflight(&other) || other != x->id) {
			delete_empty_locked(x->id);
		}

		return 1;
	}

	/* Gone since the listing (e.g. sent and deleted) */
	if (ret == -ENOENT && *x->id_out == HIO_CLOUD_SPOOL_ID_NONE) {
		return 1;
	}

	return ret;
}

/* Lists the identifiers of up to @p max messages after @p bound (NULL: from
 * the oldest one) into m_page_ids, which @p bound may point into; none on
 * an error or when there is no such message (0). m_page_lock must be
 * held. */
static int page_list(const hio_spool_id *bound, size_t max)
{
	int ret;

	/* Before the listing overwrites it */
	m_page_bound = bound ? *bound : 0;

	/* Without the spool lock: the sends wait only for the mutex of the
	 * library */
	ret = hio_spool_list_after(bound, m_page_ids, max, &m_page_n);
	if (ret == -ENOENT) {
		return 0;
	} else if (ret) {
		LOG_ERR("Call `hio_spool_list_after` failed: %d", ret);
	}

	return ret;
}

/* Index of the first identifier of the last listing above *after, or -1 when
 * that listing does not hold all the messages after it; m_page_lock must be
 * held */
static int page_resume(const hio_spool_id *after)
{
	int i = 0;

	if (!after || !m_page_n || *after >= m_page_ids[m_page_n - 1] ||
	    *after < m_page_bound) {
		return -1;
	}

	while (m_page_ids[i] <= *after) {
		i++;
	}

	return i;
}

/* The page of hio_cloud_spool_read_page(); m_page_lock must be held */
static int read_page(const hio_spool_id *after, int count, k_timeout_t lock_timeout,
		     k_timeout_t page_time, struct export_ctx *x, hio_cloud_spool_end_cb end_cb)
{
	size_t max = MIN((size_t)count, ARRAY_SIZE(m_page_ids));
	int i = page_resume(after);
	/* Only a listing of this page tells the end of the spool */
	bool listed = i < 0;
	k_timepoint_t end;
	int done = 0;
	int ret;

	if (listed) {
		ret = page_list(after, max);
		if (ret) {
			return ret;
		}

		i = 0;
	}

	/* From the end of its first listing, which can take long deep in the
	 * spool, or its start when it goes on with the last one */
	end = sys_timepoint_calc(page_time);

	for (;;) {
		for (; i < (int)m_page_n; i++) {
			if (done == count || (done && sys_timepoint_expired(end))) {
				return 0;
			}

			/* Until the first message counts, each wait gets the
			 * whole timeout */
			ret = hio_cloud_spool_lock(done ? sys_timepoint_timeout(end) : lock_timeout);
			if (ret) {
				return done ? 0 : ret;
			}

			*x->id_out = HIO_CLOUD_SPOOL_ID_NONE;
			x->id = m_page_ids[i];
			ret = page_msg_locked(x);

			hio_cloud_spool_unlock();

			if (ret == 1) {
				continue;
			}

			/* An error of the device, or one after part of the line
			 * went out, ends the page */
			if (ret && (*x->id_out != HIO_CLOUD_SPOOL_ID_NONE ||
				    !hio_cloud_spool_msg_err(ret))) {
				return ret;
			}

			done++;

			ret = end_cb(x->id, ret, x->user_data);
			if (ret < 0) {
				return ret;
			}
		}

		/* One batch (or the rest of it) a page; a short one this page
		 * listed reached the end of the spool */
		if (done || (listed && m_page_n < max)) {
			return 0;
		}

		/* Every message skipped silently: list on after the last one */
		ret = page_list(&m_page_ids[m_page_n - 1], max);
		if (ret) {
			return ret;
		}

		/* The first listing of a page that went on with the last one */
		if (!listed) {
			end = sys_timepoint_calc(page_time);
		}

		listed = true;
		i = 0;
	}
}

int hio_cloud_spool_read_page(const hio_spool_id *after, int count, k_timeout_t lock_timeout,
			      k_timeout_t page_time, hio_spool_id *id, hio_cloud_spool_line_cb cb,
			      hio_cloud_spool_end_cb end_cb, void *user_data)
{
	struct export_ctx x = {.cb = cb, .user_data = user_data, .id_out = id};
	int ret;

	if (count < 1 || !id || !cb || !end_cb) {
		return -EINVAL;
	}

	if (k_mutex_lock(&m_page_lock, lock_timeout)) {
		return -EAGAIN;
	}

	ret = read_page(after, count, lock_timeout, page_time, &x, end_cb);

	k_mutex_unlock(&m_page_lock);

	return ret;
}

/* Export transaction, see hio_cloud_spool.h */

#define TX_TIMEOUT_MS (CONFIG_HIO_CLOUD_SPOOL_EXPORT_HOLD_TIMEOUT * MSEC_PER_SEC)

static atomic_t m_tx_state = ATOMIC_INIT(HIO_CLOUD_SPOOL_TX_IDLE);
static atomic_t m_tx_result;
/* The owner of the open transaction; NULL while a begin opens one. The owner
 * and the state are separate atomics read one after the other, so the
 * transactions assume one instance at a time: with two, a call that checked
 * its owner before its transaction ended can act on one the other instance
 * began meanwhile, and a begin that loses the move from IDLE can clear the
 * owner of the one that won (which then only the timeout ends, nothing
 * deleted). */
static atomic_ptr_t m_tx_owner;
/* End of the inactivity timeout, k_uptime_get_32() [ms] */
static atomic_t m_tx_deadline;

/* The window of the transaction: the messages from m_exp_from to m_exp_to
 * (m_exp_count lines) went out whole; empty while m_exp_count is 0. Touched
 * only from the thread of the owner. */
static hio_spool_id m_exp_from;
static hio_spool_id m_exp_to;
static uint32_t m_exp_count;
/* A marker ended the window */
static bool m_exp_frozen;

/* The window a commit deletes, from its move to DELETING: what the delete and
 * a commit again after an ERROR read, whatever a late call of the owner does
 * to the window */
static hio_spool_id m_del_from;
static hio_spool_id m_del_to;
static uint32_t m_del_count;
/* The messages the current or last delete run deleted: 0 at its start,
 * counted by tx_delete(); read by hio_cloud_spool_tx_info_get() */
static atomic_t m_del_done;

/* Moves the state from @p from to @p to, logging the change; false when the
 * state is not @p from */
static bool tx_move(enum hio_cloud_spool_tx from, enum hio_cloud_spool_tx to, const char *why)
{
	if (!atomic_cas(&m_tx_state, from, to)) {
		return false;
	}

	LOG_INF("Spool export %s -> %s (%s)", hio_cloud_spool_tx_name(from),
		hio_cloud_spool_tx_name(to), why);

	return true;
}

/* The inactivity timeout on the system work queue: ends an open transaction
 * once the deadline passed. k_work_reschedule() does not stop a run already
 * queued, so the handler checks the deadline and reschedules itself before
 * it. */
static void tx_timeout_handler(struct k_work *work)
{
	int32_t left = (int32_t)((uint32_t)atomic_get(&m_tx_deadline) - k_uptime_get_32());

	if (left > 0) {
		k_work_reschedule(k_work_delayable_from_work(work), K_MSEC(left));
		return;
	}

	tx_move(HIO_CLOUD_SPOOL_TX_OPEN, HIO_CLOUD_SPOOL_TX_IDLE, "timeout");
}

static K_WORK_DELAYABLE_DEFINE(m_tx_timeout, tx_timeout_handler);

static void tx_restart_timeout(void)
{
	atomic_set(&m_tx_deadline, (atomic_val_t)(k_uptime_get_32() + TX_TIMEOUT_MS));
	k_work_reschedule(&m_tx_timeout, K_MSEC(TX_TIMEOUT_MS));
}

/* Ends an open transaction (rollback, disconnect, clear): OPEN to IDLE, with
 * the timeout cancelled (no wake-up for nothing); false when not OPEN */
static bool tx_close(const char *why)
{
	if (!tx_move(HIO_CLOUD_SPOOL_TX_OPEN, HIO_CLOUD_SPOOL_TX_IDLE, why)) {
		return false;
	}

	k_work_cancel_delayable(&m_tx_timeout);

	return true;
}

/* An open transaction of @p owner */
static bool tx_open_by(const void *owner)
{
	return atomic_get(&m_tx_state) == HIO_CLOUD_SPOOL_TX_OPEN &&
	       atomic_ptr_get(&m_tx_owner) == owner;
}

enum hio_cloud_spool_tx hio_cloud_spool_tx_get(int *result)
{
	/* The state first: the result is set before the state moves */
	enum hio_cloud_spool_tx state = (enum hio_cloud_spool_tx)atomic_get(&m_tx_state);

	if (result) {
		*result = (int)atomic_get(&m_tx_result);
	}

	return state;
}

void hio_cloud_spool_tx_info_get(struct hio_cloud_spool_tx_info *info)
{
	/* The state first, as hio_cloud_spool_tx_get() */
	enum hio_cloud_spool_tx state = (enum hio_cloud_spool_tx)atomic_get(&m_tx_state);
	int result = (int)atomic_get(&m_tx_result);

	*info = (struct hio_cloud_spool_tx_info){.state = state};

	switch (state) {
	case HIO_CLOUD_SPOOL_TX_OPEN:
		info->count = m_exp_count;
		info->first = m_exp_from;
		info->last = m_exp_to;
		info->frozen = m_exp_frozen;
		break;
	case HIO_CLOUD_SPOOL_TX_DELETING:
	case HIO_CLOUD_SPOOL_TX_ERROR:
	case HIO_CLOUD_SPOOL_TX_IDLE:
		/* Written before the move to DELETING */
		info->count = m_del_count;
		info->first = m_del_from;
		info->last = m_del_to;
		info->deleted = (uint32_t)atomic_get(&m_del_done);
		break;
	case HIO_CLOUD_SPOOL_TX_BOOT:
		break;
	}

	if ((state == HIO_CLOUD_SPOOL_TX_IDLE || state == HIO_CLOUD_SPOOL_TX_ERROR) && result < 0) {
		info->err = result;
	}
}

bool hio_cloud_spool_tx_held(void)
{
	return atomic_get(&m_tx_state) != HIO_CLOUD_SPOOL_TX_IDLE;
}

void hio_cloud_spool_tx_boot(void)
{
	if (!tx_move(HIO_CLOUD_SPOOL_TX_IDLE, HIO_CLOUD_SPOOL_TX_BOOT, "init") &&
	    !tx_move(HIO_CLOUD_SPOOL_TX_OPEN, HIO_CLOUD_SPOOL_TX_BOOT, "init")) {
		/* Committed before the init: its delete ends the hold */
		LOG_WRN("Spool export %s at the init",
			hio_cloud_spool_tx_name(hio_cloud_spool_tx_get(NULL)));
	}
}

__weak void hio_cloud_spool_tx_notify(bool end, uint32_t deleted, uint32_t total, int err)
{
	ARG_UNUSED(end);
	ARG_UNUSED(deleted);
	ARG_UNUSED(total);
	ARG_UNUSED(err);
}

/* Deletes the stored messages from @p from to @p to (@p total lines of the
 * window), see hio_cloud_spool_tx_run(); counts them in @p deleted. Releases
 * the page lock for each notify, then goes on with the listing in m_page_ids
 * when it still holds the messages after the last one handled
 * (page_resume(): another page may have listed meanwhile), or lists again
 * after it. */
static int tx_delete(hio_spool_id from, hio_spool_id to, uint32_t total, uint32_t *deleted)
{
	k_timepoint_t notify = sys_timepoint_calc(HIO_CLOUD_SPOOL_TX_NOTIFY_PERIOD);
	/* No message has the identifier 0 */
	hio_spool_id bound = from ? from - 1 : 0;
	bool end = false;
	int ret = 0;

	hio_cloud_spool_tx_notify(false, 0, total, 0);

	while (!end && !ret) {
		if (k_mutex_lock(&m_page_lock, HIO_CLOUD_SPOOL_CMD_LOCK_TIMEOUT)) {
			return -EAGAIN;
		}

		int i = page_resume(&bound);

		if (i < 0) {
			ret = page_list(&bound, ARRAY_SIZE(m_page_ids));
			i = 0;

			/* A short listing reached the end of the spool */
			end = m_page_n < ARRAY_SIZE(m_page_ids);
		}

		for (; !ret && i < (int)m_page_n; i++) {
			if (m_page_ids[i] > to) {
				end = true;
				break;
			}

			bound = m_page_ids[i];

			/* -EBUSY: in flight; -ENOENT: gone, or sent (deleted now) */
			ret = hio_cloud_spool_delete(bound, HIO_CLOUD_SPOOL_CMD_LOCK_TIMEOUT);
			if (!ret) {
				(*deleted)++;
				atomic_inc(&m_del_done);
			} else if (ret == -EBUSY || ret == -ENOENT) {
				ret = 0;
			}

			/* The last message of the window */
			if (bound >= to) {
				end = true;
				break;
			}

			if (!ret && sys_timepoint_expired(notify)) {
				end = false;
				break;
			}
		}

		k_mutex_unlock(&m_page_lock);

		if (!ret && sys_timepoint_expired(notify)) {
			hio_cloud_spool_tx_notify(false, *deleted, total, 0);
			notify = sys_timepoint_calc(HIO_CLOUD_SPOOL_TX_NOTIFY_PERIOD);
		}
	}

	return ret;
}

/* The end of a delete: @p ret 0 cleared the record of the window. The result,
 * the state (IDLE, or @p failed at an error) and the notify. */
static void tx_end(int ret, uint32_t deleted, enum hio_cloud_spool_tx failed)
{
	if (ret) {
		LOG_ERR("Delete of the export failed: %d", ret);
	}

	atomic_set(&m_tx_result, ret ? ret : (atomic_val_t)deleted);
	tx_move(HIO_CLOUD_SPOOL_TX_DELETING, ret ? failed : HIO_CLOUD_SPOOL_TX_IDLE,
		ret ? "delete failed" : "deleted");
	hio_cloud_spool_tx_notify(true, deleted, 0, ret);
}

/* The delete of the window from @p from to @p to (@p count lines) of a
 * commit in DELETING, then its record cleared and IDLE; @p failed at an error
 * (the record stays) */
static void tx_delete_window(hio_spool_id from, hio_spool_id to, uint32_t count,
			     enum hio_cloud_spool_tx failed)
{
	uint32_t deleted = 0;

	atomic_clear(&m_del_done);

	int ret = tx_delete(from, to, count, &deleted);

	if (!ret) {
		ret = hio_spool_mark_clear();
	}

	tx_end(ret, deleted, failed);
}

void hio_cloud_spool_tx_boot_done(void)
{
	hio_spool_id from;
	hio_spool_id to;
	uint32_t count;
	int ret = hio_spool_mark_get(&from, &to, &count);

	if (ret) {
		/* Not -ENOENT: nothing known about the record, left alone */
		if (ret != -ENOENT) {
			LOG_ERR("Call `hio_spool_mark_get` failed: %d", ret);
		}

		tx_move(HIO_CLOUD_SPOOL_TX_BOOT, HIO_CLOUD_SPOOL_TX_IDLE, "boot");
		return;
	}

	/* The window of the record before the move, as a commit stores it */
	if (atomic_get(&m_tx_state) != HIO_CLOUD_SPOOL_TX_BOOT) {
		return;
	}

	m_del_from = from;
	m_del_to = to;
	m_del_count = count;

	if (!tx_move(HIO_CLOUD_SPOOL_TX_BOOT, HIO_CLOUD_SPOOL_TX_DELETING, "boot, commit record")) {
		return;
	}

	LOG_INF("Deleting the export of a commit: %llu to %llu", (unsigned long long)from,
		(unsigned long long)to);

	/* The record stays for the next boot */
	tx_delete_window(from, to, count, HIO_CLOUD_SPOOL_TX_IDLE);
}

int hio_cloud_spool_tx_begin(const void *owner)
{
	if (tx_open_by(owner)) {
		tx_restart_timeout();
		return 0;
	}

	if (atomic_get(&m_tx_state) != HIO_CLOUD_SPOOL_TX_IDLE) {
		return -EBUSY;
	}

	/* Before the move: the previous owner does not act on the new
	 * transaction before its owner is set, and a run of the timeout still
	 * queued finds the new deadline, not the old one, which would end the
	 * transaction at once */
	atomic_ptr_set(&m_tx_owner, NULL);
	atomic_set(&m_tx_deadline, (atomic_val_t)(k_uptime_get_32() + TX_TIMEOUT_MS));

	if (!tx_move(HIO_CLOUD_SPOOL_TX_IDLE, HIO_CLOUD_SPOOL_TX_OPEN, "begin")) {
		return -EBUSY;
	}

	/* Only once the move is won: a begin that lost leaves the window */
	m_exp_from = 0;
	m_exp_to = 0;
	m_exp_count = 0;
	m_exp_frozen = false;
	atomic_ptr_set(&m_tx_owner, (atomic_ptr_val_t)owner);

	k_work_reschedule(&m_tx_timeout, K_MSEC(TX_TIMEOUT_MS));

	return 0;
}

int hio_cloud_spool_tx_rollback(const void *owner)
{
	switch (hio_cloud_spool_tx_get(NULL)) {
	case HIO_CLOUD_SPOOL_TX_OPEN:
		if (atomic_ptr_get(&m_tx_owner) != owner) {
			return -EBUSY;
		}

		/* Lost only to the timeout or the disconnect, which end it too */
		tx_close("rollback");

		return 0;

	case HIO_CLOUD_SPOOL_TX_DELETING:
	case HIO_CLOUD_SPOOL_TX_ERROR:
		return -EPERM;

	default:
		return 0;
	}
}

/* Stores the record of the window of a commit in DELETING. A failed
 * hio_spool_mark_set() may have stored it all the same (an error after the
 * commit of the file): the record read again decides.
 *
 * @retval 0  Stored: DELETING.
 * @retval <0 The error of the set. The record is not the window: OPEN again,
 *            with the timeout restarted. Nothing known about the record:
 *            ERROR with the error as the result (a commit again deletes the
 *            window, the next boot too when the record was stored). */
static int tx_mark_set(void)
{
	hio_spool_id from;
	hio_spool_id to;
	uint32_t count;
	int ret = hio_spool_mark_set(m_del_from, m_del_to, m_del_count);
	int err;

	if (!ret) {
		return 0;
	}

	LOG_ERR("Call `hio_spool_mark_set` failed: %d", ret);

	err = hio_spool_mark_get(&from, &to, &count);
	if (!err && from == m_del_from && to == m_del_to && count == m_del_count) {
		LOG_WRN("Record of the commit stored all the same");
		return 0;
	}

	if (!err || err == -ENOENT) {
		tx_move(HIO_CLOUD_SPOOL_TX_DELETING, HIO_CLOUD_SPOOL_TX_OPEN, "no record");
		tx_restart_timeout();
		return ret;
	}

	LOG_ERR("Call `hio_spool_mark_get` failed: %d", err);

	atomic_set(&m_tx_result, ret);
	tx_move(HIO_CLOUD_SPOOL_TX_DELETING, HIO_CLOUD_SPOOL_TX_ERROR, "record unknown");
	k_work_cancel_delayable(&m_tx_timeout);

	return ret;
}

int hio_cloud_spool_tx_commit(const void *owner)
{
	int ret;

	switch (hio_cloud_spool_tx_get(NULL)) {
	case HIO_CLOUD_SPOOL_TX_OPEN:
		if (atomic_ptr_get(&m_tx_owner) != owner) {
			return -EBUSY;
		}

		/* Lost only to the timeout or the disconnect */
		if (!tx_move(HIO_CLOUD_SPOOL_TX_OPEN, HIO_CLOUD_SPOOL_TX_DELETING, "commit")) {
			return -ENOENT;
		}

		/* The window of the previous commit, for the path back to OPEN: no
		 * delete ran, so AT$SPOOL? in IDLE must not show this attempt */
		hio_spool_id prev_from = m_del_from;
		hio_spool_id prev_to = m_del_to;
		uint32_t prev_count = m_del_count;

		m_del_from = m_exp_from;
		m_del_to = m_exp_to;
		m_del_count = m_exp_count;

		ret = m_del_count ? tx_mark_set() : 0;
		if (ret) {
			/* Only ERROR (record not read) keeps the new window: a
			 * commit again deletes it. The other path went back to
			 * OPEN, which a disconnect may have ended already */
			if (atomic_get(&m_tx_state) != HIO_CLOUD_SPOOL_TX_ERROR) {
				m_del_from = prev_from;
				m_del_to = prev_to;
				m_del_count = prev_count;
			}

			return ret;
		}

		k_work_cancel_delayable(&m_tx_timeout);

		return 0;

	case HIO_CLOUD_SPOOL_TX_ERROR:
		return tx_move(HIO_CLOUD_SPOOL_TX_ERROR, HIO_CLOUD_SPOOL_TX_DELETING,
			       "commit again")
			       ? 0
			       : -ENOENT;

	default:
		return -ENOENT;
	}
}

void hio_cloud_spool_tx_run(void)
{
	if (atomic_get(&m_tx_state) != HIO_CLOUD_SPOOL_TX_DELETING) {
		return;
	}

	/* An empty window has no record */
	if (m_del_count) {
		tx_delete_window(m_del_from, m_del_to, m_del_count, HIO_CLOUD_SPOOL_TX_ERROR);
	} else {
		atomic_clear(&m_del_done);
		tx_end(0, 0, HIO_CLOUD_SPOOL_TX_ERROR);
	}
}

void hio_cloud_spool_tx_failed(int err)
{
	if (tx_move(HIO_CLOUD_SPOOL_TX_DELETING, HIO_CLOUD_SPOOL_TX_ERROR, "no delete")) {
		atomic_set(&m_tx_result, err);
	}
}

void hio_cloud_spool_tx_touch(const void *owner)
{
	if (tx_open_by(owner)) {
		tx_restart_timeout();
	}
}

void hio_cloud_spool_tx_exported(const void *owner, const hio_spool_id *after, hio_spool_id id,
				 int err)
{
	if (!tx_open_by(owner) || m_exp_frozen) {
		return;
	}

	if (err) {
		m_exp_frozen = true;
	} else if (!m_exp_count) {
		m_exp_from = id;
		m_exp_to = id;
		m_exp_count = 1;
	} else if (id > m_exp_to && (!after || *after <= m_exp_to)) {
		/* Also a page that repeats the window goes on after it */
		m_exp_to = id;
		m_exp_count++;
	}
}

void hio_cloud_spool_tx_disconnected(const void *owner)
{
	if (atomic_ptr_get(&m_tx_owner) == owner) {
		tx_close("disconnect");
	}
}

/* After a clear: nothing is left to export or to delete, so an open
 * transaction ends, and one whose delete failed ends once the record of its
 * commit is cleared (in DELETING meanwhile, so that no commit again runs
 * along); a record not cleared leaves it in ERROR.
 *
 * @retval 0  Ended, or nothing to end.
 * @retval <0 The error of hio_spool_mark_clear(): ERROR. */
static int tx_cleared(void)
{
	if (tx_close("clear") ||
	    !tx_move(HIO_CLOUD_SPOOL_TX_ERROR, HIO_CLOUD_SPOOL_TX_DELETING, "clear")) {
		return 0;
	}

	int ret = hio_spool_mark_clear();

	if (ret) {
		LOG_ERR("Call `hio_spool_mark_clear` failed: %d", ret);
		tx_move(HIO_CLOUD_SPOOL_TX_DELETING, HIO_CLOUD_SPOOL_TX_ERROR,
			"record not cleared");
		return ret;
	}

	tx_move(HIO_CLOUD_SPOOL_TX_DELETING, HIO_CLOUD_SPOOL_TX_IDLE, "clear");

	return 0;
}

#if defined(CONFIG_ZTEST)
void hio_cloud_spool_tx_test_set(enum hio_cloud_spool_tx state)
{
	/* The timeout stays scheduled: it acts on OPEN only */
	atomic_set(&m_tx_state, state);
	atomic_set(&m_tx_result, 0);
}

void hio_cloud_spool_tx_test_forget(void)
{
	m_del_from = 0;
	m_del_to = 0;
	m_del_count = 0;
	atomic_clear(&m_del_done);
}

void hio_cloud_spool_tx_test_window(hio_spool_id *from, hio_spool_id *to, uint32_t *count)
{
	*from = m_exp_from;
	*to = m_exp_to;
	*count = m_exp_count;
}
#endif

int hio_cloud_spool_delete(hio_spool_id id, k_timeout_t timeout)
{
	hio_spool_id other;
	int ret;

	ret = hio_cloud_spool_lock(timeout);
	if (ret) {
		return ret;
	}

	if (hio_cloud_spool_get_inflight(&other) && other == id) {
		LOG_WRN("Message %llu in flight", (unsigned long long)id);
		ret = -EBUSY;
	} else {
		bool sent = hio_cloud_spool_get_sent(&other) && other == id;

		ret = hio_spool_delete(id);

		if (ret && ret != -ENOENT) {
			LOG_ERR("Call `hio_spool_delete` of message %llu failed: %d",
				(unsigned long long)id, ret);
		} else if (sent) {
			/* It reached the cloud: deleted, but reported gone, so that
			 * its line is not uploaded */
			hio_cloud_spool_set_sent(NULL);
			ret = -ENOENT;
		}
	}

	hio_cloud_spool_unlock();

	return ret;
}

int hio_cloud_spool_clear(k_timeout_t timeout)
{
	hio_spool_id inflight;
	int ret;

	ret = hio_cloud_spool_lock(timeout);
	if (ret) {
		return ret;
	}

	/* Without the message in flight, its failed send would report it stored */
	ret = hio_spool_clear_keep(hio_cloud_spool_get_inflight(&inflight) ? &inflight : NULL);
	if (ret) {
		LOG_ERR("Call `hio_spool_clear_keep` failed: %d", ret);
	} else {
		hio_cloud_spool_set_sent(NULL);
	}

	hio_cloud_spool_unlock();

	if (!ret) {
		ret = tx_cleared();
	}

	return ret;
}

int hio_cloud_spool_fake(int count, k_timeout_t timeout)
{
	uint8_t frame[FRAME_HDR_LEN + FAKE_CBOR_LEN] = {UL_UPLOAD_DATA};
	hio_spool_id id;
	int ret;

	if (count < 1 || count > HIO_CLOUD_SPOOL_FAKE_MAX) {
		return -EINVAL;
	}

	for (int i = 0; i < count; i++) {
		memset(&frame[FRAME_HDR_LEN], i, FAKE_CBOR_LEN);

		/* For each message, so that the sends and the export get it between */
		ret = hio_cloud_spool_lock(timeout);
		if (ret) {
			return ret;
		}

		ret = hio_spool_save(frame, sizeof(frame), &id);

		hio_cloud_spool_unlock();

		if (ret) {
			LOG_ERR("Call `hio_spool_save` failed: %d", ret);
			return ret;
		}

		LOG_DBG("Stored test message %llu", (unsigned long long)id);
	}

	return 0;
}
