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

/* Source of hio_cloud_spool_render(): the stored message */
static int export_src(void *ctx, hio_spool_chunk_cb cb, void *cb_data)
{
	struct export_ctx *x = ctx;
	struct export_chunk chunk = {.cb = cb, .cb_data = cb_data};
	int ret = hio_spool_load_cb(x->id, export_chunk_cb, &chunk);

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

/* Writes out the export line of the stored message x->id; the spool lock must
 * be held. The claim token stays on the stack of this call. */
static int export_line(struct export_ctx *x)
{
	uint8_t token[LINE_TOKEN_LEN];
	const char *token_str;
	int64_t stored_at;
	uint32_t sn;
	int ret;

	ret = hio_spool_get_stored_at(x->id, &stored_at);
	if (ret) {
		LOG_ERR("Call `hio_spool_get_stored_at` of message %llu failed: %d",
			(unsigned long long)x->id, ret);
		return ret;
	}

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

		x.empty = false;
		ret = export_line(&x);

		/* An empty message can be neither sent nor exported, see the drain */
		if (x.empty) {
			LOG_WRN("Deleting empty message %llu", (unsigned long long)x.id);

			ret = hio_spool_delete(x.id);
			if (ret && ret != -ENOENT) {
				LOG_ERR("Call `hio_spool_delete` of message %llu failed: %d",
					(unsigned long long)x.id, ret);

				if (pop) {
					*id = x.id;
					return ret;
				}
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
