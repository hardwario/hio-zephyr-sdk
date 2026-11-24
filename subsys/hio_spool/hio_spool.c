/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#include "hio_spool_backend.h"
#include "hio_spool_config.h"

/* HIO includes */
#include <hio/hio_buf.h>
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

/* Standard includes */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>

LOG_MODULE_REGISTER(hio_spool, CONFIG_HIO_SPOOL_LOG_LEVEL);

/*
 * Front-end of the spool: argument checks, the size limit and the mutex over
 * the storage backend (hio_spool_backend.h).
 */

static K_MUTEX_DEFINE(m_lock);

static int save(const void *buf, size_t len, hio_spool_id *id)
{
	int ret;
	int size = g_hio_spool_config.size;

	if (size <= 0) {
		LOG_DBG("Spool is disabled (size is 0)");
		return -ENOSPC;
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

	return hio_spool_backend_save(buf, len, empty ? NULL : &newest, id);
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
	int ret;

	k_mutex_lock(&m_lock, K_FOREVER);
	ret = hio_spool_backend_clear();
	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_get_size(void)
{
	return g_hio_spool_config.size;
}
