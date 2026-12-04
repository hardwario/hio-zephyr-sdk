/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* Data messages stored in the spool by the send functions (CONFIG_HIO_CLOUD_SPOOL)
 * over the RAM fake of the hio_spool library: write-ahead and on-failure, the
 * message in flight, the spool lock and the deadline. Only with TEST_SPOOL. */

#include "fake_backend.h"
#include "fake_spool.h"

#include "hio_cloud_config.h"
#include "hio_cloud_spool.h"

/* HIO includes */
#include <hio/hio_cloud.h>
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/sys/crc.h>
#include <zephyr/ztest.h>

/* Third-party includes */
#include <zcbor_encode.h>

/* Standard includes */
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Calls of the drain of the spool, counted by hio_cloud.c with CONFIG_ZTEST */
extern int hio_cloud_test_drain_calls;

/* UL_UPLOAD_DATA and the decoder hash of the test options */
static const uint8_t m_hdr[HDR_LEN] = {0x06, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};

/* {2: 3} in an indefinite-length map, as encoded by cb_payload() */
static const uint8_t m_cb_payload[] = {0xbf, 0x02, 0x03, 0xff};

/* The wait of the cloud for the spool lock after a transfer [ms] */
#define SPOOL_LOCK_WAIT_MS 30000

static enum hio_cloud_spool_mode m_mode;

static K_SEM_DEFINE(m_held, 0, 1);
static K_SEM_DEFINE(m_unlock, 0, 1);
static K_SEM_DEFINE(m_observe, 0, 1);

/* hold_spool_lock() runs in helper 1 */
static bool m_holding;

/* Seen by observe_lock() once it got the spool lock */
static bool m_observed_inflight;
static hio_spool_id m_observed_id;

static void before(void *fixture)
{
	fake_before(fixture);
	g_fake_spool.size = 10;
	m_mode = g_hio_cloud_config.spool_mode;

	k_sem_reset(&m_held);
	k_sem_reset(&m_unlock);
	k_sem_reset(&m_observe);
	m_holding = false;
	m_observed_inflight = false;
	m_observed_id = 0;

	hio_cloud_test_drain_calls = 0;

	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT));
	hio_cloud_spool_set_inflight(NULL);
	hio_cloud_spool_set_sent(NULL);
	hio_cloud_spool_unlock();
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);
	g_hio_cloud_config.spool_mode = m_mode;

	/* A failed test must not leave the spool lock held */
	if (m_holding) {
		k_sem_give(&m_unlock);
		helper_join(1, K_SECONDS(1), NULL);
	}
}

ZTEST_SUITE(hio_cloud_spool_store, phase_started, NULL, before, after, NULL);

static void set_mode(enum hio_cloud_spool_mode mode)
{
	g_hio_cloud_config.spool_mode = mode;
}

/* Encodes m_cb_payload, counting its calls in *user_data */
static int cb_payload(zcbor_state_t *zs, void *user_data)
{
	(*(int *)user_data)++;

	zcbor_map_start_encode(zs, 1);
	zcbor_uint32_put(zs, 2);
	zcbor_uint32_put(zs, 3);
	zcbor_map_end_encode(zs, 1);

	return 0;
}

/* The same, then sleeps 200 ms */
static int cb_payload_slow(zcbor_state_t *zs, void *user_data)
{
	int ret = cb_payload(zs, user_data);

	k_sleep(K_MSEC(200));

	return ret;
}

static int send_payload_10s(void *arg)
{
	ARG_UNUSED(arg);

	return hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10));
}

static int send_payload_1s(void *arg)
{
	ARG_UNUSED(arg);

	return hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(1));
}

static int send_payload2_10s(void *arg)
{
	ARG_UNUSED(arg);

	return hio_cloud_send_data(g_payload2, sizeof(g_payload2), K_SECONDS(10));
}

/* Sends with K_FOREVER: the callback API with @p arg as its call counter, the
 * buffer API when NULL */
static int send_forever(void *arg)
{
	if (arg) {
		return hio_cloud_send_data_cb(cb_payload, arg, K_FOREVER);
	}

	return hio_cloud_send_data(g_payload, sizeof(g_payload), K_FOREVER);
}

/* Holds the spool lock from m_held until m_unlock; a helper 1 entry */
static int hold_spool_lock(void *arg)
{
	ARG_UNUSED(arg);

	int ret = hio_cloud_spool_lock(K_NO_WAIT);

	if (ret) {
		return ret;
	}

	k_sem_give(&m_held);
	k_sem_take(&m_unlock, K_MINUTES(2));
	hio_cloud_spool_unlock();

	return 0;
}

/* Holds the spool lock from m_held for the milliseconds in @p arg; a helper 1
 * entry */
static int hold_spool_lock_for(void *arg)
{
	int ret = hio_cloud_spool_lock(K_NO_WAIT);

	if (ret) {
		return ret;
	}

	k_sem_give(&m_held);
	k_sleep(K_MSEC((int)(intptr_t)arg));
	hio_cloud_spool_unlock();

	return 0;
}

/* After m_observe, waits for the spool lock and records the message in flight */
static int observe_lock(void *arg)
{
	ARG_UNUSED(arg);

	if (k_sem_take(&m_observe, K_SECONDS(5))) {
		return -ETIMEDOUT;
	}

	int ret = hio_cloud_spool_lock(K_SECONDS(5));

	if (ret) {
		return ret;
	}

	m_observed_inflight = hio_cloud_spool_get_inflight(&m_observed_id);
	hio_cloud_spool_unlock();

	return 0;
}

/* Save hook: wakes observe_lock() and lets it wait for the spool lock, which the
 * saving thread holds */
static void save_hook_observe(void)
{
	k_sem_give(&m_observe);
	k_sleep(K_MSEC(1));
}

/* Save hook: the save takes 200 ms */
static void save_hook_slow(void)
{
	k_sleep(K_MSEC(200));
}

static uint32_t frame_crc(const uint8_t *payload, size_t len)
{
	uint32_t crc = crc32_ieee_update(0, m_hdr, HDR_LEN);

	return crc32_ieee_update(crc, payload, len);
}

/* Asserts the @p idx-th stored message (oldest first) is the data header
 * followed by @p payload */
static void assert_stored(int idx, const uint8_t *payload, size_t len)
{
	const struct fake_spool_msg *msg = fake_spool_msg(idx);

	zassert_not_null(msg, "message %d not stored", idx);
	zassert_equal(msg->len, HDR_LEN + len, "message %d length %zu", idx, msg->len);
	zassert_equal(msg->crc, frame_crc(payload, len), "message %d differs", idx);
}

static bool get_inflight(hio_spool_id *id)
{
	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT), "spool lock held");

	bool inflight = hio_cloud_spool_get_inflight(id);

	hio_cloud_spool_unlock();

	return inflight;
}

static void assert_no_inflight(void)
{
	zassert_false(get_inflight(NULL), "a message is still in flight");
}

static bool get_sent(hio_spool_id *id)
{
	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT), "spool lock held");

	bool sent = hio_cloud_spool_get_sent(id);

	hio_cloud_spool_unlock();

	return sent;
}

static void assert_drained(int calls)
{
	zassert_equal(hio_cloud_test_drain_calls, calls, "drain called %d times",
		      hio_cloud_test_drain_calls);
}

/* ---- write-ahead ---- */

ZTEST(hio_cloud_spool_store, test_wa_sent_saved_then_deleted)
{
	int ret = INT_MIN;

	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	g_fake.uplink_block = 1;

	helper_start(0, send_payload_10s, NULL);
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));

	/* Stored before the transfer */
	zassert_str_equal(g_fake_spool.log, "S");
	zassert_equal(fake_spool_stored(), 1);
	assert_stored(0, g_payload, sizeof(g_payload));

	fake_release();
	zassert_ok(helper_join(0, K_SECONDS(1), &ret));
	zassert_ok(ret);

	/* Deleted after it, then the spool is drained (empty) */
	zassert_str_equal(g_fake_spool.log, "SDP");
	zassert_equal(fake_spool_stored(), 0);
	zassert_equal(g_fake.uplink_count, 1);
	assert_data_msg(0, g_payload, sizeof(g_payload));
	assert_no_inflight();
	zassert_false(get_sent(NULL));
	assert_drained(1);
}

ZTEST(hio_cloud_spool_store, test_wa_transfer_error_spooled)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	g_fake.uplink_ret = -EIO;

	zassert_equal(hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10)),
		      HIO_CLOUD_SEND_SPOOLED);
	zassert_equal(g_fake.uplink_count, 1);
	zassert_str_equal(g_fake_spool.log, "S");
	zassert_equal(fake_spool_stored(), 1);
	assert_stored(0, g_payload, sizeof(g_payload));
	assert_no_inflight();
	assert_drained(0);
}

ZTEST(hio_cloud_spool_store, test_wa_save_error_still_sends)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	fake_spool_fail_next(FAKE_SPOOL_SAVE, -EIO);

	zassert_ok(hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10)));
	zassert_equal(g_fake.uplink_count, 1);
	assert_data_msg(0, g_payload, sizeof(g_payload));
	zassert_str_equal(g_fake_spool.log, "SP");
	zassert_equal(fake_spool_stored(), 0);
	assert_no_inflight();
	/* A failed save does not stop the drain */
	assert_drained(1);
}

ZTEST(hio_cloud_spool_store, test_wa_save_error_and_transfer_error)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	fake_spool_fail_next(FAKE_SPOOL_SAVE, -EIO);
	g_fake.uplink_ret = -ECONNRESET;

	zassert_equal(hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10)),
		      -ECONNRESET);
	zassert_equal(g_fake.uplink_count, 1);
	zassert_str_equal(g_fake_spool.log, "S");
	zassert_equal(fake_spool_stored(), 0);
	assert_no_inflight();
	assert_drained(0);
}

ZTEST(hio_cloud_spool_store, test_wa_save_eagain_sends_without_spool)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	/* The RTC is not set */
	g_fake_spool.rtc_unset = true;

	zassert_ok(hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10)));
	zassert_equal(g_fake.uplink_count, 1);
	assert_data_msg(0, g_payload, sizeof(g_payload));
	zassert_str_equal(g_fake_spool.log, "S");
	zassert_equal(fake_spool_stored(), 0);
	assert_no_inflight();
	/* Sent without the RTC: the spool is left alone */
	assert_drained(0);

	/* Not sent either: the transfer error */
	g_fake.uplink_ret = -EIO;

	zassert_equal(hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10)), -EIO);
	zassert_equal(g_fake.uplink_count, 2);
	zassert_equal(fake_spool_stored(), 0);
	assert_no_inflight();
	assert_drained(0);
}

ZTEST(hio_cloud_spool_store, test_wa_lock_busy_short_deadline_spooled)
{
	int ret = INT_MIN;

	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);

	m_holding = true;
	helper_start(1, hold_spool_lock_for, (void *)(intptr_t)150);
	zassert_ok(k_sem_take(&m_held, K_SECONDS(1)));

	int64_t start = k_uptime_get();

	/* The spool lock stays busy past the deadline: no time is left for a
	 * transfer, so the message is stored once the lock is free */
	zassert_equal(hio_cloud_send_data(g_payload, sizeof(g_payload), K_MSEC(100)),
		      HIO_CLOUD_SEND_SPOOLED);

	int64_t elapsed = k_uptime_get() - start;

	zassert_true(elapsed >= 140 && elapsed < 250, "returned after %lld ms", (long long)elapsed);
	settle();
	zassert_equal(g_fake.uplink_count, 0);
	zassert_str_equal(g_fake_spool.log, "S");
	zassert_equal(fake_spool_stored(), 1);
	assert_stored(0, g_payload, sizeof(g_payload));

	zassert_ok(helper_join(1, K_SECONDS(1), &ret));
	zassert_ok(ret);
	assert_no_inflight();
	assert_drained(0);
}

ZTEST(hio_cloud_spool_store, test_wa_lock_busy_long_deadline_sends_without_spool)
{
	int ret = INT_MIN;

	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);

	m_holding = true;
	helper_start(1, hold_spool_lock, NULL);
	zassert_ok(k_sem_take(&m_held, K_SECONDS(1)));

	int64_t start = k_uptime_get();

	/* The save gives up on the spool lock after its 30 s; the rest of the
	 * deadline goes to the transfer */
	zassert_ok(hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(120)));

	int64_t elapsed = k_uptime_get() - start;

	zassert_true(elapsed >= SPOOL_LOCK_WAIT_MS && elapsed < SPOOL_LOCK_WAIT_MS + 1000,
		     "returned after %lld ms", (long long)elapsed);
	zassert_equal(g_fake.uplink_count, 1);
	assert_data_msg(0, g_payload, sizeof(g_payload));
	assert_timeout_in_ms(0, 89000, 90000);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], 0);
	zassert_equal(fake_spool_stored(), 0);
	assert_drained(0);

	k_sem_give(&m_unlock);
	zassert_ok(helper_join(1, K_SECONDS(1), &ret));
	zassert_ok(ret);
	assert_no_inflight();
}

ZTEST(hio_cloud_spool_store, test_wa_save_error_deadline_expired_etimedout)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	g_fake_spool.save_hook = save_hook_slow;
	fake_spool_fail_next(FAKE_SPOOL_SAVE, -EIO);

	/* The failed save took the time left: neither sent nor stored */
	zassert_equal(hio_cloud_send_data(g_payload, sizeof(g_payload), K_MSEC(100)), -ETIMEDOUT);
	settle();
	zassert_equal(g_fake.uplink_count, 0);
	zassert_str_equal(g_fake_spool.log, "S");
	zassert_equal(fake_spool_stored(), 0);
	assert_no_inflight();
	assert_drained(0);
}

ZTEST(hio_cloud_spool_store, test_wa_cb_sent_saved_then_deleted)
{
	int calls = 0;

	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);

	zassert_ok(hio_cloud_send_data_cb(cb_payload, &calls, K_SECONDS(10)));
	zassert_equal(calls, 1);
	zassert_equal(g_fake.uplink_count, 1);
	assert_data_msg(0, m_cb_payload, sizeof(m_cb_payload));
	zassert_str_equal(g_fake_spool.log, "SDP");
	zassert_equal(fake_spool_stored(), 0);
	assert_no_inflight();
	assert_drained(1);
}

ZTEST(hio_cloud_spool_store, test_wa_delete_enoent_counts_as_deleted)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	/* E.g. dropped by a save of another thread (drop-oldest), which leaves
	 * the spool empty; the fake keeps it, so the drain is told so */
	fake_spool_fail_next(FAKE_SPOOL_DELETE, -ENOENT);
	fake_spool_fail_next(FAKE_SPOOL_PEEK, -ENOENT);

	zassert_ok(hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10)));
	zassert_equal(g_fake.uplink_count, 1);
	zassert_str_equal(g_fake_spool.log, "SDP");
	assert_no_inflight();
	zassert_false(get_sent(NULL));
	assert_drained(1);
}

ZTEST(hio_cloud_spool_store, test_wa_delete_error_marks_sent)
{
	hio_spool_id id = 0;

	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	fake_spool_fail_next(FAKE_SPOOL_DELETE, -EIO);

	/* Sent, but still stored: marked sent instead of in flight, no drain */
	zassert_ok(hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10)));
	zassert_equal(g_fake.uplink_count, 1);
	zassert_str_equal(g_fake_spool.log, "SD");
	zassert_equal(fake_spool_stored(), 1);
	assert_stored(0, g_payload, sizeof(g_payload));
	assert_no_inflight();
	zassert_true(get_sent(&id));
	zassert_equal(id, fake_spool_msg(0)->id);
	assert_drained(0);
}

ZTEST(hio_cloud_spool_store, test_wa_send_data_deadline_after_lock)
{
	int ret = INT_MIN;

	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);

	/* Helper 0 holds the cloud lock in its transfer for 2 s */
	g_fake.uplink_block = 1;
	helper_start(0, send_payload2_10s, NULL);
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));

	helper_start(1, send_payload_1s, NULL);
	k_sleep(K_SECONDS(2));
	fake_release();

	zassert_ok(helper_join(0, K_SECONDS(1), &ret));
	zassert_ok(ret);
	zassert_ok(helper_join(1, K_SECONDS(2), &ret));

	/* The second second counts from the cloud lock, not from the call; it
	 * is too short for the drain */
	zassert_ok(ret);
	zassert_equal(g_fake.uplink_count, 2);
	assert_data_msg(1, g_payload, sizeof(g_payload));
	assert_timeout_in_ms(1, 990, 1000);
	zassert_str_equal(g_fake_spool.log, "SDPSD");
	zassert_equal(fake_spool_stored(), 0);
}

ZTEST(hio_cloud_spool_store, test_wa_cb_deadline_expired_after_encode_spooled)
{
	int calls = 0;

	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);

	zassert_equal(hio_cloud_send_data_cb(cb_payload_slow, &calls, K_MSEC(100)),
		      HIO_CLOUD_SEND_SPOOLED);
	zassert_equal(calls, 1);
	settle();
	zassert_equal(g_fake.uplink_count, 0);
	zassert_equal(fake_spool_stored(), 1);
	assert_stored(0, m_cb_payload, sizeof(m_cb_payload));
	assert_no_inflight();
	assert_lock_free();
}

ZTEST(hio_cloud_spool_store, test_wa_deadline_expired_in_save_spooled)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	g_fake_spool.save_hook = save_hook_slow;

	zassert_equal(hio_cloud_send_data(g_payload, sizeof(g_payload), K_MSEC(100)),
		      HIO_CLOUD_SEND_SPOOLED);
	settle();
	zassert_equal(g_fake.uplink_count, 0);
	zassert_str_equal(g_fake_spool.log, "S");
	zassert_equal(fake_spool_stored(), 1);
	assert_stored(0, g_payload, sizeof(g_payload));
	assert_no_inflight();
}

ZTEST(hio_cloud_spool_store, test_wa_inflight_during_transfer)
{
	int ret = INT_MIN;
	hio_spool_id id = 0;

	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	g_fake.uplink_block = 1;

	helper_start(0, send_payload_10s, NULL);
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));

	zassert_true(get_inflight(&id));
	zassert_not_null(fake_spool_msg(0));
	zassert_equal(id, fake_spool_msg(0)->id);

	fake_release();
	zassert_ok(helper_join(0, K_SECONDS(1), &ret));
	zassert_ok(ret);
	assert_no_inflight();
}

ZTEST(hio_cloud_spool_store, test_wa_spool_lock_not_held_during_transfer)
{
	int ret = INT_MIN;

	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	g_fake.uplink_block = 1;

	helper_start(0, send_payload_10s, NULL);
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));

	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT), "spool lock held across the transfer");
	hio_cloud_spool_unlock();

	fake_release();
	zassert_ok(helper_join(0, K_SECONDS(1), &ret));
	zassert_ok(ret);
}

ZTEST(hio_cloud_spool_store, test_wa_save_and_inflight_one_hold)
{
	int ret = INT_MIN;

	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	g_fake_spool.save_hook = save_hook_observe;

	/* Helper 1 waits for the spool lock from inside the save: the first to get
	 * it after the save must see the saved message in flight */
	helper_start(1, observe_lock, NULL);

	zassert_ok(hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10)));
	zassert_ok(helper_join(1, K_SECONDS(1), &ret));
	zassert_ok(ret);

	zassert_true(m_observed_inflight, "saved message not in flight when the lock was released");
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], 1);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 1);
	zassert_not_equal(m_observed_id, 0);
	zassert_false(fake_spool_has(m_observed_id));
	assert_no_inflight();
}

ZTEST(hio_cloud_spool_store, test_cleanup_lock_timeout_leaves_item)
{
	int ret = INT_MIN;
	hio_spool_id id = 0;

	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	g_fake.uplink_block = 1;

	helper_start(0, send_payload_10s, NULL);
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));

	/* Helper 1 takes the spool lock during the transfer */
	m_holding = true;
	helper_start(1, hold_spool_lock, NULL);
	zassert_ok(k_sem_take(&m_held, K_SECONDS(1)));

	int64_t start = k_uptime_get();

	fake_release();
	zassert_ok(helper_join(0, K_SECONDS(40), &ret));

	int64_t elapsed = k_uptime_get() - start;

	/* Sent; the cleanup gave up after its wait and left the message stored */
	zassert_ok(ret);
	zassert_true(elapsed >= SPOOL_LOCK_WAIT_MS && elapsed < SPOOL_LOCK_WAIT_MS + 1000,
		     "returned after %lld ms", (long long)elapsed);
	zassert_equal(g_fake.uplink_count, 1);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 0);
	zassert_equal(fake_spool_stored(), 1);
	assert_stored(0, g_payload, sizeof(g_payload));

	k_sem_give(&m_unlock);
	zassert_ok(helper_join(1, K_SECONDS(1), &ret));
	zassert_ok(ret);

	/* Its in-flight mark could not be cleared without the lock: the next send
	 * replaces it */
	zassert_true(get_inflight(&id));
	zassert_equal(id, fake_spool_msg(0)->id);

	assert_drained(0);

	/* The drain of the next send sends it again (the accepted duplicate) */
	zassert_ok(hio_cloud_send_data(g_payload2, sizeof(g_payload2), K_SECONDS(10)));
	assert_no_inflight();
	zassert_equal(g_fake.uplink_count, 3);
	assert_data_msg(2, g_payload, sizeof(g_payload));
	zassert_equal(fake_spool_stored(), 0);
	assert_drained(1);
}

ZTEST(hio_cloud_spool_store, test_wa_transfer_error_cleanup_lock_timeout_spooled)
{
	int ret = INT_MIN;

	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	g_fake.uplink_block = 1;
	g_fake.uplink_ret = -EIO;

	helper_start(0, send_payload_10s, NULL);
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));

	/* Helper 1 takes the spool lock during the transfer */
	m_holding = true;
	helper_start(1, hold_spool_lock, NULL);
	zassert_ok(k_sem_take(&m_held, K_SECONDS(1)));

	int64_t start = k_uptime_get();

	fake_release();
	zassert_ok(helper_join(0, K_SECONDS(40), &ret));

	int64_t elapsed = k_uptime_get() - start;

	/* Not sent and stored, whatever the cleanup */
	zassert_equal(ret, HIO_CLOUD_SEND_SPOOLED);
	zassert_true(elapsed >= SPOOL_LOCK_WAIT_MS && elapsed < SPOOL_LOCK_WAIT_MS + 1000,
		     "returned after %lld ms", (long long)elapsed);
	zassert_equal(g_fake.uplink_count, 1);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 0);
	zassert_equal(fake_spool_stored(), 1);
	assert_stored(0, g_payload, sizeof(g_payload));
	assert_drained(0);

	k_sem_give(&m_unlock);
	zassert_ok(helper_join(1, K_SECONDS(1), &ret));
	zassert_ok(ret);
}

/* ---- on-failure ---- */

ZTEST(hio_cloud_spool_store, test_of_sent_nothing_saved)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_ON_FAILURE);

	zassert_ok(hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10)));
	zassert_equal(g_fake.uplink_count, 1);
	assert_data_msg(0, g_payload, sizeof(g_payload));
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], 0);
	zassert_equal(fake_spool_stored(), 0);
	assert_no_inflight();
	assert_drained(1);
}

ZTEST(hio_cloud_spool_store, test_of_transfer_error_saves_exact_frame)
{
	static uint8_t payload[4000];

	for (size_t i = 0; i < sizeof(payload); i++) {
		payload[i] = (uint8_t)(i * 7 + 3);
	}

	set_mode(HIO_CLOUD_SPOOL_MODE_ON_FAILURE);
	g_fake.uplink_ret = -EIO;

	zassert_equal(hio_cloud_send_data(payload, sizeof(payload), K_SECONDS(10)),
		      HIO_CLOUD_SEND_SPOOLED);
	zassert_equal(g_fake.uplink_count, 1);
	assert_data_msg_crc(0, payload, sizeof(payload));
	zassert_str_equal(g_fake_spool.log, "S");
	zassert_equal(fake_spool_stored(), 1);
	assert_stored(0, payload, sizeof(payload));
	assert_no_inflight();
	assert_drained(0);
}

ZTEST(hio_cloud_spool_store, test_of_save_error_returns_transfer_error)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_ON_FAILURE);
	g_fake.uplink_ret = -EIO;
	fake_spool_fail_next(FAKE_SPOOL_SAVE, -ENOSPC);

	zassert_equal(hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10)), -EIO);
	zassert_equal(g_fake.uplink_count, 1);
	zassert_str_equal(g_fake_spool.log, "S");
	zassert_equal(fake_spool_stored(), 0);
	assert_no_inflight();
}

ZTEST(hio_cloud_spool_store, test_of_save_lock_timeout_returns_transfer_error)
{
	int ret = INT_MIN;

	set_mode(HIO_CLOUD_SPOOL_MODE_ON_FAILURE);
	g_fake.uplink_ret = -EIO;

	m_holding = true;
	helper_start(1, hold_spool_lock, NULL);
	zassert_ok(k_sem_take(&m_held, K_SECONDS(1)));

	int64_t start = k_uptime_get();

	zassert_equal(hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10)), -EIO);

	int64_t elapsed = k_uptime_get() - start;

	zassert_true(elapsed >= SPOOL_LOCK_WAIT_MS && elapsed < SPOOL_LOCK_WAIT_MS + 1000,
		     "returned after %lld ms", (long long)elapsed);
	zassert_equal(g_fake.uplink_count, 1);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], 0);

	k_sem_give(&m_unlock);
	zassert_ok(helper_join(1, K_SECONDS(1), &ret));
	zassert_ok(ret);
	zassert_equal(fake_spool_stored(), 0);
}

ZTEST(hio_cloud_spool_store, test_of_cb_deadline_expired_after_encode_spooled)
{
	int calls = 0;

	set_mode(HIO_CLOUD_SPOOL_MODE_ON_FAILURE);

	zassert_equal(hio_cloud_send_data_cb(cb_payload_slow, &calls, K_MSEC(100)),
		      HIO_CLOUD_SEND_SPOOLED);
	zassert_equal(calls, 1);
	settle();
	zassert_equal(g_fake.uplink_count, 0);
	zassert_str_equal(g_fake_spool.log, "S");
	zassert_equal(fake_spool_stored(), 1);
	assert_stored(0, m_cb_payload, sizeof(m_cb_payload));
	assert_no_inflight();
	assert_lock_free();
}

/* ---- Both modes ---- */

ZTEST(hio_cloud_spool_store, test_no_wait_spooled_both_apis)
{
	static const enum hio_cloud_spool_mode modes[] = {
		HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD,
		HIO_CLOUD_SPOOL_MODE_ON_FAILURE,
	};

	for (int i = 0; i < ARRAY_SIZE(modes); i++) {
		int calls = 0;

		set_mode(modes[i]);

		/* No time for a transfer: encoded and stored */
		zassert_equal(hio_cloud_send_data(g_payload, sizeof(g_payload), K_NO_WAIT),
			      HIO_CLOUD_SEND_SPOOLED, "mode %d", modes[i]);
		zassert_equal(hio_cloud_send_data_cb(cb_payload, &calls, K_NO_WAIT),
			      HIO_CLOUD_SEND_SPOOLED, "mode %d", modes[i]);
		zassert_equal(calls, 1);
		assert_no_inflight();
	}

	settle();
	zassert_equal(g_fake.uplink_count, 0);
	zassert_equal(fake_spool_stored(), 4);
	assert_stored(0, g_payload, sizeof(g_payload));
	assert_stored(1, m_cb_payload, sizeof(m_cb_payload));
	assert_stored(2, g_payload, sizeof(g_payload));
	assert_stored(3, m_cb_payload, sizeof(m_cb_payload));
	assert_lock_free();
	assert_drained(0);
}

ZTEST(hio_cloud_spool_store, test_no_time_save_error_etimedout)
{
	static const enum hio_cloud_spool_mode modes[] = {
		HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD,
		HIO_CLOUD_SPOOL_MODE_ON_FAILURE,
	};

	for (int i = 0; i < ARRAY_SIZE(modes); i++) {
		int calls = 0;

		set_mode(modes[i]);

		/* No time for a transfer and the save fails: neither sent nor stored */
		fake_spool_fail_next(FAKE_SPOOL_SAVE, -EIO);
		zassert_equal(hio_cloud_send_data(g_payload, sizeof(g_payload), K_NO_WAIT),
			      -ETIMEDOUT, "mode %d", modes[i]);
		fake_spool_fail_next(FAKE_SPOOL_SAVE, -ENOSPC);
		zassert_equal(hio_cloud_send_data_cb(cb_payload, &calls, K_NO_WAIT), -ETIMEDOUT,
			      "mode %d", modes[i]);
		zassert_equal(calls, 1);
		assert_no_inflight();
	}

	settle();
	zassert_equal(g_fake.uplink_count, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], 4);
	zassert_equal(fake_spool_stored(), 0);
	assert_drained(0);
}

ZTEST(hio_cloud_spool_store, test_spool_decided_before_lock)
{
	int calls = 0;
	void *args[] = {NULL, &calls};

	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);

	/* The buffer API, then the callback API */
	for (int i = 0; i < ARRAY_SIZE(args); i++) {
		int ret = INT_MIN;

		/* Helper 0 holds the cloud lock in its transfer, without the spool */
		g_fake_spool.size = 0;
		g_fake.uplink_block = 1;
		helper_start(0, send_payload2_10s, NULL);
		zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));

		/* Helper 1 passes the K_FOREVER check with the spool off and waits
		 * for the cloud lock; then the spool is switched on */
		helper_start(1, send_forever, args[i]);
		k_sleep(K_MSEC(10));
		g_fake_spool.size = 10;
		fake_release();

		zassert_ok(helper_join(0, K_SECONDS(1), &ret));
		zassert_ok(ret);
		zassert_ok(helper_join(1, K_SECONDS(1), &ret));
		zassert_ok(ret, "api %d", i);
	}

	/* Sent as decided before the lock: without the spool and the deadline */
	zassert_equal(calls, 1);
	zassert_equal(g_fake.uplink_count, 4);
	assert_data_msg(1, g_payload, sizeof(g_payload));
	assert_data_msg(3, m_cb_payload, sizeof(m_cb_payload));
	zassert_true(K_TIMEOUT_EQ(g_fake.uplinks[1].timeout, K_FOREVER));
	zassert_true(K_TIMEOUT_EQ(g_fake.uplinks[3].timeout, K_FOREVER));
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], 0);
	assert_drained(0);
}

/* ---- The cloud lock (R16) ---- */

ZTEST(hio_cloud_spool_store, test_lock_timeout_eagain_not_stored)
{
	int calls = 0;
	int ret = INT_MIN;

	/* Helper 0 holds the cloud lock in its transfer */
	g_fake.uplink_block = 1;
	helper_start(0, send_payload2_10s, NULL);
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));

	int saves = g_fake_spool.calls[FAKE_SPOOL_SAVE];
	int stored = fake_spool_stored();
	int64_t start = k_uptime_get();

	zassert_equal(hio_cloud_send_data_cb(cb_payload, &calls, K_MSEC(100)), -EAGAIN);
	zassert_true(k_uptime_get() - start >= 100);
	zassert_equal(calls, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], saves);
	zassert_equal(fake_spool_stored(), stored);

	fake_release();
	zassert_ok(helper_join(0, K_SECONDS(1), &ret));
	zassert_ok(ret);
	zassert_equal(g_fake.uplink_count, 1);
	assert_data_msg(0, g_payload2, sizeof(g_payload2));
	zassert_equal(fake_spool_stored(), 0);
}

ZTEST(hio_cloud_spool_store, test_send_waits_for_poll_then_spools)
{
	int calls = 0;

	/* The default mode of the build: a poll holds the cloud lock for its
	 * minute, then the send fails and stores */
	g_fake.downlink_hang = true;
	g_fake.uplink_ret = -EIO;

	int64_t start = k_uptime_get();

	zassert_ok(hio_cloud_poll_immediately());
	/* Lets the work queue take the cloud lock and hang in the downlink */
	k_sleep(K_MSEC(10));
	zassert_equal(g_fake.downlink_count, 0);

	zassert_equal(hio_cloud_send_data_cb(cb_payload, &calls, K_SECONDS(120)),
		      HIO_CLOUD_SEND_SPOOLED);

	int64_t elapsed = k_uptime_get() - start;

	/* The uplink came after the poll gave up */
	zassert_true(elapsed >= 60000 && elapsed < 61000, "returned after %lld ms",
		     (long long)elapsed);
	zassert_equal(calls, 1);
	zassert_equal(g_fake.downlink_count, 1);
	zassert_equal(g_fake.uplink_count, 1);
	zassert_equal(fake_spool_stored(), 1);
	assert_stored(0, m_cb_payload, sizeof(m_cb_payload));
	assert_no_inflight();
}
