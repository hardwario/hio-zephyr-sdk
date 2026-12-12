/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#include "hio_spool_backend.h"
#include "hio_spool_config.h"

/* HIO includes */
#include <hio/hio_buf.h>
#include <hio/hio_rtc.h>
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

/* Standard includes */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

LOG_MODULE_REGISTER(hio_spool, CONFIG_HIO_SPOOL_LOG_LEVEL);

/*
 * Front-end of the spool: argument checks, the size limit, the mutex over the
 * storage backend (hio_spool_backend.h) and the state of the storage kept in
 * RAM.
 */

/* 2020-01-01T00:00:00Z - an earlier time means the RTC is not set */
#define RTC_VALID_TS 1577836800

/* Most messages one save drops when the storage is full */
#define SAVE_MAX_NOSPC_DROPS 8

static K_MUTEX_DEFINE(m_lock);

/* State of the storage, so that peek, count and save need no scan (one scan
 * of 10 messages on 64 KiB LittleFS blocks reads the flash up to 65 000
 * times). Under m_lock. Any result of the backend that the cache does not
 * explain invalidates it, so a change behind the spool shows after an error;
 * the next call scans again. */
static struct {
	/* `count` and `newest` are valid */
	bool valid;
	/* `oldest` is valid; after a delete of the oldest message `oldest` is
	 * the deleted one (below every stored identifier) until a walk to the
	 * first message finds the next one (no scan) */
	bool oldest_known;
	int count;
	hio_spool_id oldest;
	/* Not below any stored or listed identifier, also after a delete of
	 * the newest message or of all of them, and kept when the cache is
	 * invalidated - an identifier must not come back */
	hio_spool_id newest;
} m_cache;

/* The last messages deleted out of order (not the known oldest one, see
 * cache_remove()) whose delete the cache counted, so that -ENOENT of one of
 * them (e.g. a message listed by hio_spool_list_after() and deleted before its
 * load) is what the cache says and needs no scan. An identifier does not come
 * back, and the ring is gone after a reboot like the cache. Under m_lock. */
static struct {
	hio_spool_id ids[4];
	/* Deletes recorded so far; the oldest entry is overwritten first */
	unsigned int added;
} m_deleted;

static void deleted_add(hio_spool_id id)
{
	m_deleted.ids[m_deleted.added++ % ARRAY_SIZE(m_deleted.ids)] = id;
}

static bool deleted_has(hio_spool_id id)
{
	size_t len = MIN(m_deleted.added, ARRAY_SIZE(m_deleted.ids));

	for (size_t i = 0; i < len; i++) {
		if (m_deleted.ids[i] == id) {
			return true;
		}
	}

	return false;
}

static void cache_invalidate(void)
{
	m_cache.valid = false;
}

/* Take the state read from the storage. The bound of the newest identifier
 * survives an invalidation (0 after a reboot), so an identifier does not come
 * back after a storage error either. */
static void cache_set(int count, hio_spool_id oldest, hio_spool_id newest)
{
	if (m_cache.newest > newest) {
		newest = m_cache.newest;
	}

	m_cache.valid = true;
	m_cache.oldest_known = true;
	m_cache.count = count;
	m_cache.oldest = oldest;
	m_cache.newest = newest;
}

/* Take `id`, the first message in the storage, as the oldest one (the cache
 * is valid and the oldest message not known); false when it is outside the
 * known range - the storage changed behind the spool */
static bool cache_take_oldest(hio_spool_id id)
{
	if (id <= m_cache.oldest || id > m_cache.newest) {
		return false;
	}

	m_cache.oldest = id;
	m_cache.oldest_known = true;

	return true;
}

/* A walk from below every stored message (the cache is valid and counts some)
 * gave `ret` and listed `first` first: true when the cache explains it - the
 * oldest message known, or `first` taken as the oldest one; false on no
 * message (-ENOENT) or a first one outside the known range - the storage
 * changed behind the spool. Any other error is for the caller. */
static bool cache_take_walk(int ret, const hio_spool_id *first)
{
	return !ret && (m_cache.oldest_known || cache_take_oldest(*first));
}

/* Make the cache valid, with the oldest message known when `need_oldest`;
 * scan the storage only when it is not valid */
static int cache_fill(bool need_oldest)
{
	int ret;

	if (m_cache.valid) {
		if (m_cache.oldest_known || !need_oldest) {
			return 0;
		}

		/* The count is known (not 0): the oldest message is the first
		 * one in the storage, no scan */
		hio_spool_id oldest;
		size_t n;
		ret = hio_spool_backend_list(NULL, &oldest, 1, &n);
		if (ret && ret != -ENOENT) {
			LOG_ERR("Call `hio_spool_backend_list` failed: %d", ret);
			cache_invalidate();
			return ret;
		}

		if (cache_take_walk(ret, &oldest)) {
			return 0;
		}

		/* The storage changed behind the spool - scan it */
	}

	struct hio_spool_backend_scan scan;
	ret = hio_spool_backend_scan(&scan);
	if (ret) {
		LOG_ERR("Call `hio_spool_backend_scan` failed: %d", ret);
		cache_invalidate();
		return ret;
	}

	cache_set(scan.count, scan.oldest, scan.newest);

	return 0;
}

/* The message `id` was stored (the cache is valid) */
static void cache_add(hio_spool_id id)
{
	if (!m_cache.count) {
		m_cache.oldest = id;
		m_cache.oldest_known = true;
	}

	m_cache.count++;
	m_cache.newest = id;
}

/* `id` is older than every stored message (e.g. dropped by a save while the
 * caller held it), any `id` when there is none */
static bool cache_below_oldest(hio_spool_id id)
{
	if (!m_cache.valid) {
		return false;
	}

	if (!m_cache.count) {
		return true;
	}

	return m_cache.oldest_known ? id < m_cache.oldest : id <= m_cache.oldest;
}

/* The message `id` was deleted */
static void cache_remove(hio_spool_id id)
{
	if (!m_cache.valid) {
		return;
	}

	/* A message the cache does not know - the storage changed behind the
	 * spool */
	if (id > m_cache.newest || cache_below_oldest(id)) {
		cache_invalidate();
		return;
	}

	/* After this delete the known oldest message is below the oldest one
	 * (cache_below_oldest(), also with the spool empty), so cache_error()
	 * explains its -ENOENT without a record */
	if (!m_cache.oldest_known || id != m_cache.oldest) {
		deleted_add(id);
	}

	m_cache.count--;

	if (!m_cache.count) {
		m_cache.oldest_known = true;
	} else if (id == m_cache.oldest) {
		m_cache.oldest_known = false;
	}
}

/* The backend failed on the message `id` */
static void cache_error(hio_spool_id id, int err)
{
	/* What the cache says - no reason to scan */
	if (err == -ENOENT && (cache_below_oldest(id) || deleted_has(id))) {
		return;
	}

	cache_invalidate();
}

/* Delete the oldest message; -ENOSPC when there is none */
static int drop_oldest(hio_spool_id *id)
{
	int ret;

	ret = cache_fill(true);
	if (ret) {
		return ret;
	}

	if (!m_cache.count) {
		return -ENOSPC;
	}

	*id = m_cache.oldest;

	ret = hio_spool_backend_delete(*id);
	if (ret) {
		LOG_ERR("Call `hio_spool_backend_delete` failed: %d", ret);
		cache_invalidate();
		return ret;
	}

	cache_remove(*id);

	return 0;
}

/* Storage full - drop the oldest message to make room; -ENOSPC when there is
 * none. `freed` tells whether the drop freed storage (not when the message
 * was too small to take any, or other files fill the storage). */
static int drop_for_room(bool *freed)
{
	int ret;

	if (!m_cache.count) {
		return -ENOSPC;
	}

	uint64_t free_before;
	ret = hio_spool_backend_get_free(&free_before);
	if (ret) {
		LOG_ERR("Call `hio_spool_backend_get_free` failed: %d", ret);
		cache_invalidate();
		return ret;
	}

	hio_spool_id dropped;
	ret = drop_oldest(&dropped);
	if (ret) {
		return ret;
	}

	LOG_WRN("Storage full - dropped the oldest message: %llu", (unsigned long long)dropped);

	uint64_t free_after;
	ret = hio_spool_backend_get_free(&free_after);
	if (ret) {
		LOG_ERR("Call `hio_spool_backend_get_free` failed: %d", ret);
		cache_invalidate();
		return ret;
	}

	*freed = free_after > free_before;

	return 0;
}

static int save(const void *buf, size_t len, hio_spool_id *id)
{
	int ret;
	int size = g_hio_spool_config.size;
	enum hio_spool_on_full on_full = g_hio_spool_config.on_full;

	if (!size) {
		LOG_DBG("Spool is disabled (size is 0)");
		return -ENOSPC;
	}

	/* Every message must carry a valid time - refuse it before anything is
	 * dropped */
	int64_t ts;
	ret = hio_rtc_get_ts(&ts);
	if (ret) {
		LOG_ERR("Call `hio_rtc_get_ts` failed: %d", ret);
		return ret;
	}

	if (ts < RTC_VALID_TS) {
		LOG_WRN("RTC not set - message refused");
		return -EAGAIN;
	}

	/* The count and the identifier the new message must follow */
	ret = cache_fill(false);
	if (ret) {
		return ret;
	}

	/* Size -1 (any negative): no count limit, only the storage limits the
	 * spool (below) */
	bool limited = size > 0;

	if (limited && m_cache.count >= size && on_full == HIO_SPOOL_ON_FULL_DROP_NEW) {
		LOG_WRN("Spool full - message refused");
		return -ENOSPC;
	}

	/* Spool full - drop the oldest message(s) to make room for the newest
	 * (more than one only after the size was lowered) */
	while (limited && m_cache.count >= size) {
		hio_spool_id dropped;
		ret = drop_oldest(&dropped);
		if (ret) {
			return ret;
		}

		LOG_WRN("Spool full - dropped the oldest message: %llu",
			(unsigned long long)dropped);
	}

	/* A drop that frees no storage still makes room in the directory - one
	 * more try, then give up */
	bool freed = true;

	for (int drops = 0;; drops++) {
		hio_spool_id new_id;
		ret = hio_spool_backend_save(buf, len, ts, &m_cache.newest, &new_id);
		if (!ret) {
			cache_add(new_id);

			if (id) {
				*id = new_id;
			}

			return 0;
		}

		/* -ENOSPC leaves nothing behind; any other error may (a failed
		 * cleanup), -EEXIST means the storage changed behind the spool */
		if (ret != -ENOSPC) {
			cache_invalidate();
			return ret;
		}

		if (on_full != HIO_SPOOL_ON_FULL_DROP_OLDEST) {
			return ret;
		}

		if (!freed) {
			LOG_WRN("The drop freed no storage - message refused");
			return -ENOSPC;
		}

		if (drops >= SAVE_MAX_NOSPC_DROPS) {
			LOG_ERR("Storage full - message refused after %d drops", drops);
			return -ENOSPC;
		}

		ret = drop_for_room(&freed);
		if (ret) {
			return ret;
		}
	}
}

int hio_spool_save(const void *buf, size_t len, hio_spool_id *id)
{
	int ret;

	if (!buf || !len) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	ret = save(buf, len, id);
	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_peek(hio_spool_id *id)
{
	int ret;

	if (!id) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	ret = cache_fill(true);
	if (!ret) {
		if (m_cache.count) {
			*id = m_cache.oldest;
		} else {
			ret = -ENOENT;
		}
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_list_after(const hio_spool_id *after, hio_spool_id *ids, size_t max, size_t *n)
{
	int ret;

	if (n) {
		*n = 0;
	}

	if (!ids || !n || !max) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	/* Nothing newer than the newest message, or nothing at all: no walk */
	if (m_cache.valid && (!m_cache.count || (after && *after >= m_cache.newest))) {
		ret = -ENOENT;
	} else {
		/* A walk from below every stored message (the cache counts
		 * some - an empty one answered above), e.g. of the drain after
		 * it deleted the oldest one. Decided before the walk: `after`
		 * may point into `ids`. */
		bool from_oldest = after ? cache_below_oldest(*after) : m_cache.valid;

		ret = hio_spool_backend_list(after, ids, max, n);
		if ((ret && ret != -ENOENT) || (from_oldest && !cache_take_walk(ret, ids))) {
			cache_invalidate();
		}

		/* Above the newest identifier: listed before the first scan
		 * (newest unknown, 0) or, with the cache valid, a file added
		 * behind the spool */
		if (!ret && ids[*n - 1] > m_cache.newest) {
			cache_invalidate();
			m_cache.newest = ids[*n - 1];
		}
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_read_after(hio_spool_id after, hio_spool_id *id)
{
	size_t n;

	return hio_spool_list_after(&after, id, 1, &n);
}

int hio_spool_load(hio_spool_id id, struct hio_buf *buf)
{
	int ret;

	if (!buf) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	/* -ENOENT also when the cache gave an identifier deleted behind the
	 * spool */
	ret = hio_spool_backend_load(id, buf);
	if (ret && ret != -ENODATA && ret != -EFBIG) {
		cache_error(id, ret);
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

struct chunk_ctx {
	hio_spool_chunk_cb cb;
	void *user_data;
	bool failed;
};

/* Tell an error of the callback from an error of the storage */
static int chunk_cb(const void *data, size_t len, void *user_data)
{
	struct chunk_ctx *ctx = user_data;

	int ret = ctx->cb(data, len, ctx->user_data);
	if (ret < 0) {
		ctx->failed = true;
	}

	return ret;
}

/* @p ret of a read through chunk_cb() is a storage error: neither an empty
 * message nor an error of the callback */
static inline bool read_failed(int ret, const struct chunk_ctx *ctx)
{
	return ret && ret != -ENODATA && !ctx->failed;
}

int hio_spool_load_cb(hio_spool_id id, hio_spool_chunk_cb cb, void *user_data)
{
	int ret;
	struct chunk_ctx ctx = {.cb = cb, .user_data = user_data};

	if (!cb) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	ret = hio_spool_backend_load_cb(id, chunk_cb, &ctx);
	if (read_failed(ret, &ctx)) {
		cache_error(id, ret);
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

struct hio_spool_msg {
	/* A storage error of a read, for cache_error() after the callback */
	int err;
};

/* The message of the callback of hio_spool_open_msg() that runs, under
 * m_lock (NULL when none does): the backend holds one message open at a
 * time */
static struct hio_spool_msg *m_msg;

static int open_msg(hio_spool_id id, hio_spool_open_msg_cb cb, void *user_data)
{
	struct hio_spool_msg msg = {0};
	int64_t stored_at;
	int ret;

	/* Called from the callback of another one (the mutex is recursive) */
	if (m_msg) {
		__ASSERT(false, "hio_spool_open_msg() from its callback");
		return -EBUSY;
	}

	ret = hio_spool_backend_open(id, &stored_at);
	if (ret) {
		cache_error(id, ret);
		return ret;
	}

	m_msg = &msg;
	ret = cb(&msg, stored_at, user_data);
	m_msg = NULL;

	hio_spool_backend_close();

	if (msg.err) {
		cache_error(id, msg.err);
	}

	return ret;
}

int hio_spool_open_msg(hio_spool_id id, hio_spool_open_msg_cb cb, void *user_data)
{
	int ret;

	if (!cb) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	ret = open_msg(id, cb, user_data);
	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_msg_read(struct hio_spool_msg *msg, hio_spool_chunk_cb cb, void *user_data)
{
	struct chunk_ctx ctx = {.cb = cb, .user_data = user_data};
	int ret;

	if (!msg || !cb) {
		return -EINVAL;
	}

	/* Recursive in the callback of hio_spool_open_msg(); another thread
	 * waits for its end */
	k_mutex_lock(&m_lock, K_FOREVER);

	/* Not the message open in the callback that runs, e.g. one kept from
	 * a callback that returned */
	if (msg != m_msg) {
		__ASSERT(false, "hio_spool_msg_read() outside the callback of its open");
		ret = -EINVAL;
	} else {
		ret = hio_spool_backend_read_cb(chunk_cb, &ctx);
		if (read_failed(ret, &ctx)) {
			msg->err = ret;
		}
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

static int pop(struct hio_buf *buf, hio_spool_id *id)
{
	int ret;

	size_t used = hio_buf_get_used(buf);

	*id = 0;

	/* -ENOENT of a cached oldest message deleted behind the spool must not
	 * read as an empty spool - scan and try once more */
	for (int attempt = 0;; attempt++) {
		ret = cache_fill(true);
		if (ret) {
			return ret;
		}

		if (!m_cache.count) {
			return -ENOENT;
		}

		*id = m_cache.oldest;

		/* On error the message stays (the buffer is untouched) */
		ret = hio_spool_backend_load(*id, buf);
		if (ret != -ENOENT || attempt) {
			break;
		}

		cache_invalidate();
	}

	if (ret) {
		if (ret != -ENODATA && ret != -EFBIG) {
			cache_invalidate();
		}

		return ret;
	}

	ret = hio_spool_backend_delete(*id);
	if (ret) {
		LOG_ERR("Call `hio_spool_backend_delete` failed: %d", ret);
		cache_invalidate();

		/* The message stays - take it out of the buffer, or a retry
		 * would append it twice */
		(void)hio_buf_seek(buf, used);
		return ret;
	}

	cache_remove(*id);

	return 0;
}

int hio_spool_pop(struct hio_buf *buf, hio_spool_id *id)
{
	int ret;

	if (!buf || !id) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	ret = pop(buf, id);
	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_delete(hio_spool_id id)
{
	int ret;

	k_mutex_lock(&m_lock, K_FOREVER);

	/* -ENOENT also when the cache counts a message deleted behind the
	 * spool */
	ret = hio_spool_backend_delete(id);
	if (ret) {
		cache_error(id, ret);
	} else {
		cache_remove(id);
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_count(int *count)
{
	int ret;

	if (!count) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	ret = cache_fill(false);
	if (!ret) {
		*count = m_cache.count;
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_clear(void)
{
	return hio_spool_clear_keep(NULL);
}

int hio_spool_clear_keep(const hio_spool_id *keep)
{
	int ret;
	bool kept;

	k_mutex_lock(&m_lock, K_FOREVER);

	ret = hio_spool_backend_clear(keep, &kept);
	if (ret) {
		cache_invalidate();
	} else if (kept) {
		cache_set(1, *keep, *keep);
	} else {
		cache_set(0, 0, 0);
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_get_stored_at(hio_spool_id id, int64_t *stored_at)
{
	int ret;

	if (!stored_at) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	ret = hio_spool_backend_stored_at(id, stored_at);
	if (ret) {
		cache_error(id, ret);
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_preload(void)
{
	int ret;

	k_mutex_lock(&m_lock, K_FOREVER);
	ret = cache_fill(true);
	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_get_size(void)
{
	return g_hio_spool_config.size;
}

/* A range hio_spool_mark_set() takes; (0, 0) is the empty record */
static bool mark_valid(hio_spool_id from, hio_spool_id to)
{
	return to && from <= to;
}

/* The record is apart from the messages and the cache; the mutex serializes
 * the access to it */
static int mark_write(const struct hio_spool_backend_mark *mark)
{
	int ret;

	k_mutex_lock(&m_lock, K_FOREVER);
	ret = hio_spool_backend_mark_write(mark);
	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_mark_set(hio_spool_id from, hio_spool_id to, uint32_t count)
{
	if (!mark_valid(from, to)) {
		return -EINVAL;
	}

	return mark_write(&(const struct hio_spool_backend_mark){
		.from = from,
		.to = to,
		.count = count,
	});
}

int hio_spool_mark_get(hio_spool_id *from, hio_spool_id *to, uint32_t *count)
{
	int ret;
	struct hio_spool_backend_mark mark;

	if (!from || !to || !count) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	ret = hio_spool_backend_mark_read(&mark);
	k_mutex_unlock(&m_lock);

	if (ret) {
		return ret;
	}

	/* Empty (hio_spool_mark_clear()), or a range no set writes */
	if (!mark_valid(mark.from, mark.to)) {
		return -ENOENT;
	}

	*from = mark.from;
	*to = mark.to;
	*count = mark.count;

	return 0;
}

int hio_spool_mark_clear(void)
{
	return mark_write(&(const struct hio_spool_backend_mark){0});
}

#if defined(CONFIG_ZTEST)
/* A reboot for the tests: the state in RAM is gone, the storage stays */
void hio_spool_test_reboot(void)
{
	k_mutex_lock(&m_lock, K_FOREVER);
	memset(&m_cache, 0, sizeof(m_cache));
	memset(&m_deleted, 0, sizeof(m_deleted));
	k_mutex_unlock(&m_lock);
}
#endif
