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

/* Standard includes */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

LOG_MODULE_REGISTER(hio_spool, CONFIG_HIO_SPOOL_LOG_LEVEL);

/*
 * Front-end of the spool: argument checks, the size limit and the mutex over
 * the storage backend (hio_spool_backend.h).
 */

/* 2020-01-01T00:00:00Z - an earlier time means the RTC is not set */
#define RTC_VALID_TS 1577836800

/* Most messages one save drops when the storage is full */
#define SAVE_MAX_NOSPC_DROPS 8

static K_MUTEX_DEFINE(m_lock);

/* Storage full - drop the oldest message to make room; -ENOSPC when there is
 * none. `freed` tells whether the drop freed storage (not when the message
 * was too small to take any, or other files fill the storage). */
static int drop_for_room(bool *freed)
{
	int ret;

	struct hio_spool_backend_scan scan;
	ret = hio_spool_backend_scan(&scan);
	if (ret) {
		LOG_ERR("Call `hio_spool_backend_scan` failed: %d", ret);
		return ret;
	}

	if (!scan.count) {
		return -ENOSPC;
	}

	uint64_t free_before;
	ret = hio_spool_backend_get_free(&free_before);
	if (ret) {
		LOG_ERR("Call `hio_spool_backend_get_free` failed: %d", ret);
		return ret;
	}

	ret = hio_spool_backend_delete(scan.oldest);
	if (ret) {
		LOG_ERR("Call `hio_spool_backend_delete` failed: %d", ret);
		return ret;
	}

	LOG_WRN("Storage full - dropped the oldest message: %llu", (unsigned long long)scan.oldest);

	uint64_t free_after;
	ret = hio_spool_backend_get_free(&free_after);
	if (ret) {
		LOG_ERR("Call `hio_spool_backend_get_free` failed: %d", ret);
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

	if (size <= 0) {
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

	/* One pass over the storage gives the count, the message to drop and
	 * the identifier the new message must follow */
	struct hio_spool_backend_scan scan;
	ret = hio_spool_backend_scan(&scan);
	if (ret) {
		LOG_ERR("Call `hio_spool_backend_scan` failed: %d", ret);
		return ret;
	}

	bool empty = !scan.count;
	hio_spool_id newest = scan.newest;

	if (scan.count >= size && on_full == HIO_SPOOL_ON_FULL_DROP_NEW) {
		LOG_WRN("Spool full - message refused");
		return -ENOSPC;
	}

	/* Spool full - drop the oldest message(s) to make room for the newest */
	while (scan.count >= size) {
		ret = hio_spool_backend_delete(scan.oldest);
		if (ret) {
			LOG_ERR("Call `hio_spool_backend_delete` failed: %d", ret);
			return ret;
		}

		LOG_WRN("Spool full - dropped the oldest message: %llu",
			(unsigned long long)scan.oldest);

		scan.count--;

		/* More than one drop only after the size was lowered - find the
		 * next oldest (the loop ends when the spool is empty) */
		if (scan.count >= size) {
			ret = hio_spool_backend_scan(&scan);
			if (ret) {
				LOG_ERR("Call `hio_spool_backend_scan` failed: %d", ret);
				return ret;
			}
		}
	}

	/* A drop that frees no storage still makes room in the directory - one
	 * more try, then give up */
	bool freed = true;

	for (int drops = 0;; drops++) {
		ret = hio_spool_backend_save(buf, len, ts, empty ? NULL : &newest, id);
		if (ret != -ENOSPC || on_full != HIO_SPOOL_ON_FULL_DROP_OLDEST) {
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

	struct hio_spool_backend_scan scan;

	k_mutex_lock(&m_lock, K_FOREVER);
	ret = hio_spool_backend_scan(&scan);
	k_mutex_unlock(&m_lock);

	if (ret) {
		return ret;
	}

	if (!scan.count) {
		return -ENOENT;
	}

	*id = scan.oldest;

	return 0;
}

int hio_spool_read_after(hio_spool_id after, hio_spool_id *id)
{
	int ret;

	if (!id) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	ret = hio_spool_backend_next(after, id);
	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_load(hio_spool_id id, struct hio_buf *buf)
{
	int ret;

	if (!buf) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	ret = hio_spool_backend_load(id, buf);
	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_load_cb(hio_spool_id id, hio_spool_chunk_cb cb, void *user_data)
{
	int ret;

	if (!cb) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	ret = hio_spool_backend_load_cb(id, cb, user_data);
	k_mutex_unlock(&m_lock);

	return ret;
}

static int pop(struct hio_buf *buf, hio_spool_id *id)
{
	int ret;

	*id = 0;

	struct hio_spool_backend_scan scan;
	ret = hio_spool_backend_scan(&scan);
	if (ret) {
		LOG_ERR("Call `hio_spool_backend_scan` failed: %d", ret);
		return ret;
	}

	if (!scan.count) {
		return -ENOENT;
	}

	*id = scan.oldest;

	size_t used = hio_buf_get_used(buf);

	/* On error the message stays (the buffer is untouched) */
	ret = hio_spool_backend_load(scan.oldest, buf);
	if (ret) {
		return ret;
	}

	ret = hio_spool_backend_delete(scan.oldest);
	if (ret) {
		LOG_ERR("Call `hio_spool_backend_delete` failed: %d", ret);

		/* The message stays - take it out of the buffer, or a retry
		 * would append it twice */
		(void)hio_buf_seek(buf, used);
		return ret;
	}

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
	ret = hio_spool_backend_delete(id);
	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_count(int *count)
{
	int ret;

	if (!count) {
		return -EINVAL;
	}

	struct hio_spool_backend_scan scan;

	k_mutex_lock(&m_lock, K_FOREVER);
	ret = hio_spool_backend_scan(&scan);
	k_mutex_unlock(&m_lock);

	if (ret) {
		return ret;
	}

	*count = scan.count;

	return 0;
}

int hio_spool_clear(void)
{
	return hio_spool_clear_keep(NULL);
}

int hio_spool_clear_keep(const hio_spool_id *keep)
{
	int ret;

	k_mutex_lock(&m_lock, K_FOREVER);
	ret = hio_spool_backend_clear(keep);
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
	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_get_size(void)
{
	return g_hio_spool_config.size;
}
