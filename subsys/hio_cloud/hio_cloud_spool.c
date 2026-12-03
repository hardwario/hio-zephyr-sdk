/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* Spool state of the cloud, built only with CONFIG_HIO_CLOUD_SPOOL */

#include "hio_cloud_spool.h"

/* HIO includes */
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/sys/__assert.h>

/* Standard includes */
#include <errno.h>
#include <stdbool.h>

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
