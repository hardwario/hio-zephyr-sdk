/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* The poll (hio_cloud_recv) is bounded by one minute: the wait for the cloud lock,
 * the downlink and the uplink of its response count from one deadline */

#include "fake_backend.h"

#include "hio_cloud_msg.h"

/* HIO includes */
#include <hio/hio_cloud.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

/* Standard includes */
#include <errno.h>
#include <limits.h>
#include <stdint.h>

/* POLL_TIMEOUT of hio_cloud.c */
#define POLL_MS 60000

/* Takes a downlink with the poll deadline in hio_cloud_recv() */
#define DOWNLINK_DELAY_MS 20000

ZTEST_SUITE(hio_cloud_poll, phase_started, NULL, fake_before, NULL, NULL);

ZTEST(hio_cloud_poll, test_poll_hang_returns)
{
	g_fake.downlink_hang = true;

	int64_t start = k_uptime_get();

	/* The error of the transfer layer for an expired deadline, passed through */
	zassert_equal(hio_cloud_recv(), -ETIMEDOUT);

	int64_t elapsed = k_uptime_get() - start;

	zassert_true(elapsed <= POLL_MS + 1000, "returned after %lld ms", (long long)elapsed);
	zassert_equal(g_fake.downlink_count, 1);

	/* The lock is released: a send goes through at once */
	assert_lock_free();
	zassert_ok(hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(1)));
	zassert_equal(g_fake.uplink_count, 1);
	assert_data_msg(0, g_payload, sizeof(g_payload));
}

ZTEST(hio_cloud_poll, test_poll_lock_bounded)
{
	int ret = INT_MIN;

	g_fake.uplink_block = 1;

	/* Helper 0 holds the cloud lock in the transfer */
	helper_start(0, send_payload2, NULL);
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));

	int64_t start = k_uptime_get();

	zassert_equal(hio_cloud_recv(), -EAGAIN);

	int64_t elapsed = k_uptime_get() - start;

	zassert_true(elapsed >= POLL_MS && elapsed <= POLL_MS + 1000, "returned after %lld ms",
		     (long long)elapsed);
	zassert_equal(g_fake.downlink_count, 0);

	fake_release();

	zassert_ok(helper_join(0, K_SECONDS(1), &ret));
	zassert_ok(ret);
	zassert_equal(g_fake.uplink_count, 1);
	assert_data_msg(0, g_payload2, sizeof(g_payload2));
}

ZTEST(hio_cloud_poll, test_poll_response_shares_deadline)
{
	g_fake.downlink_shell = true;
	g_fake.downlink_delay = K_MSEC(DOWNLINK_DELAY_MS);

	zassert_ok(hio_cloud_recv());

	zassert_equal(g_fake.downlink_count, 1);
	assert_downlink_timeout_in_ms(0, POLL_MS - 1000, POLL_MS);

	/* The response to the shell command gets the time left, not a new minute */
	zassert_equal(g_fake.uplink_count, 1);
	zassert_equal(g_fake.uplinks[0].head[0], UL_UPLOAD_SHELL);
	assert_timeout_in_ms(0, POLL_MS - DOWNLINK_DELAY_MS - 1000, POLL_MS - DOWNLINK_DELAY_MS);
	assert_lock_free();
}

ZTEST(hio_cloud_poll, test_poll_transfer_bounded)
{
	zassert_ok(hio_cloud_recv());

	zassert_equal(g_fake.downlink_count, 1);
	assert_downlink_timeout_in_ms(0, POLL_MS - 1000, POLL_MS);
	zassert_equal(g_fake.uplink_count, 0);
	assert_lock_free();
}
