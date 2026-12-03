/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* The spool state of the cloud (hio_cloud_spool.c): the spool lock, the
 * in-flight message and the message sent but not deleted. Only with
 * TEST_SPOOL. */

#include "fake_backend.h"

#include "hio_cloud_spool.h"

/* HIO includes */
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

/* Standard includes */
#include <errno.h>
#include <limits.h>

static K_SEM_DEFINE(m_held, 0, 1);
static K_SEM_DEFINE(m_unlock, 0, 1);

static void before(void *fixture)
{
	fake_before(fixture);
	k_sem_reset(&m_held);
	k_sem_reset(&m_unlock);

	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT));
	hio_cloud_spool_set_inflight(NULL);
	hio_cloud_spool_set_sent(NULL);
	hio_cloud_spool_unlock();
}

/* The cloud does not touch its spool state before the init */
ZTEST_SUITE(hio_cloud_spool_state, phase_before_init, NULL, before, NULL, NULL);

/* Holds the spool lock until m_unlock; a helper thread entry */
static int hold_spool_lock(void *arg)
{
	int ret = hio_cloud_spool_lock(K_NO_WAIT);

	if (ret) {
		return ret;
	}

	k_sem_give(&m_held);
	/* Bounded, so that a broken test cannot hang the run */
	k_sem_take(&m_unlock, K_SECONDS(2));
	hio_cloud_spool_unlock();

	return 0;
}

ZTEST(hio_cloud_spool_state, test_lock_timeout)
{
	int ret = INT_MIN;

	/* Held by another thread: the mutex is recursive for its owner */
	helper_start(0, hold_spool_lock, NULL);
	zassert_ok(k_sem_take(&m_held, K_SECONDS(1)));

	int64_t start = k_uptime_get();

	zassert_equal(hio_cloud_spool_lock(K_MSEC(50)), -EAGAIN);
	zassert_true(k_uptime_get() - start >= 50);

	/* Not -EBUSY of k_mutex_lock() */
	zassert_equal(hio_cloud_spool_lock(K_NO_WAIT), -EAGAIN);

	/* A waiter gets it once the holder unlocks */
	k_sem_give(&m_unlock);
	zassert_ok(hio_cloud_spool_lock(K_SECONDS(1)));
	hio_cloud_spool_unlock();

	zassert_ok(helper_join(0, K_SECONDS(1), &ret));
	zassert_ok(ret);

	/* Free again: the helper's lock and ours were both released */
	helper_start(0, hold_spool_lock, NULL);
	zassert_ok(k_sem_take(&m_held, K_SECONDS(1)));
	k_sem_give(&m_unlock);
	zassert_ok(helper_join(0, K_SECONDS(1), &ret));
	zassert_ok(ret);
}

ZTEST(hio_cloud_spool_state, test_inflight)
{
	hio_spool_id id = 77;
	hio_spool_id set = 5;

	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT));

	zassert_false(hio_cloud_spool_get_inflight(&id));
	zassert_equal(id, 77, "untouched without a message in flight");
	zassert_false(hio_cloud_spool_get_inflight(NULL));

	hio_cloud_spool_set_inflight(&set);
	/* The identifier is copied */
	set = 6;
	zassert_true(hio_cloud_spool_get_inflight(&id));
	zassert_equal(id, 5);
	zassert_true(hio_cloud_spool_get_inflight(NULL));

	/* Identifier 0 is a value like any other */
	set = 0;
	hio_cloud_spool_set_inflight(&set);
	id = 77;
	zassert_true(hio_cloud_spool_get_inflight(&id));
	zassert_equal(id, 0);

	hio_cloud_spool_set_inflight(NULL);
	id = 77;
	zassert_false(hio_cloud_spool_get_inflight(&id));
	zassert_equal(id, 77);

	/* Independent of the message sent but not deleted */
	zassert_false(hio_cloud_spool_get_sent(NULL));

	hio_cloud_spool_unlock();
}

ZTEST(hio_cloud_spool_state, test_sent)
{
	hio_spool_id id = 77;
	hio_spool_id set = 9;
	hio_spool_id inflight = 3;

	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT));

	zassert_false(hio_cloud_spool_get_sent(&id));
	zassert_equal(id, 77, "untouched without a message sent");
	zassert_false(hio_cloud_spool_get_sent(NULL));

	hio_cloud_spool_set_sent(&set);
	set = 10;
	zassert_true(hio_cloud_spool_get_sent(&id));
	zassert_equal(id, 9);
	zassert_true(hio_cloud_spool_get_sent(NULL));

	/* The two slots are independent */
	hio_cloud_spool_set_inflight(&inflight);
	zassert_true(hio_cloud_spool_get_sent(&id));
	zassert_equal(id, 9);
	zassert_true(hio_cloud_spool_get_inflight(&id));
	zassert_equal(id, 3);

	hio_cloud_spool_set_inflight(NULL);
	zassert_true(hio_cloud_spool_get_sent(&id));
	zassert_equal(id, 9);

	hio_cloud_spool_set_inflight(&inflight);
	hio_cloud_spool_set_sent(NULL);
	id = 77;
	zassert_false(hio_cloud_spool_get_sent(&id));
	zassert_equal(id, 77);
	zassert_true(hio_cloud_spool_get_inflight(&id));
	zassert_equal(id, 3);

	hio_cloud_spool_set_inflight(NULL);
	hio_cloud_spool_unlock();
}
