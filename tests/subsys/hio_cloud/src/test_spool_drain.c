/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* The drain of the spool (CONFIG_HIO_CLOUD_SPOOL) over the RAM fake of the
 * hio_spool library: after a successful send, the stored messages go out oldest
 * first in the rest of the deadline. Most cases run in both spool modes. Only
 * with TEST_SPOOL. */

#include "fake_backend.h"
#include "fake_spool.h"

#include "hio_cloud_config.h"
#include "hio_cloud_spool.h"

/* HIO includes */
#include <hio/hio_cloud.h>
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

/* Third-party includes */
#include <zcbor_encode.h>

/* Standard includes */
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* UL_UPLOAD_DATA and the decoder hash of the test options */
static const uint8_t m_hdr[HDR_LEN] = {0x06, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};

static const enum hio_cloud_spool_mode m_modes[] = {
	HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD,
	HIO_CLOUD_SPOOL_MODE_ON_FAILURE,
};

/* Stored messages F1..F7 at most */
#define MSG_MAX 7

static enum hio_cloud_spool_mode m_mode;

/* Identifiers of F1..F7, see add_msg_as() */
static hio_spool_id m_ids[MSG_MAX];

/* Loads of F1..F7, counted by id_hook() */
static int m_loads[MSG_MAX];

/* What id_hook() does to the calls of one function (load or delete) */
struct hook_rule {
	hio_spool_id id;   /* 0: on any message */
	int err;           /* The calls fail with it */
	k_timeout_t delay; /* Each call takes this long */
	int times;         /* Calls left to affect; < 0 all of them, 0 none */
};

static struct hook_rule m_rules[FAKE_SPOOL_FN_COUNT];

static int id_hook(enum fake_spool_fn fn, hio_spool_id id)
{
	struct hook_rule *r = &m_rules[fn];

	for (int i = 0; i < MSG_MAX; i++) {
		if (fn == FAKE_SPOOL_LOAD && m_ids[i] && m_ids[i] == id) {
			m_loads[i]++;
		}
	}

	if (!r->times || (r->id && id != r->id)) {
		return 0;
	}

	if (r->times > 0) {
		r->times--;
	}

	if (!K_TIMEOUT_EQ(r->delay, K_NO_WAIT)) {
		k_sleep(r->delay);
	}

	return r->err;
}

/* The calls of @p fn on @p id (0: on any message) take @p delay and fail with
 * @p err */
static void hook(enum fake_spool_fn fn, hio_spool_id id, int err, k_timeout_t delay)
{
	m_rules[fn] = (struct hook_rule){.id = id, .err = err, .delay = delay, .times = -1};
}

/* The next call of @p fn on @p id fails with @p err */
static void hook_once(enum fake_spool_fn fn, hio_spool_id id, int err)
{
	m_rules[fn] = (struct hook_rule){.id = id, .err = err, .delay = K_NO_WAIT, .times = 1};
}

static void hook_clear(void)
{
	memset(m_rules, 0, sizeof(m_rules));
}

static K_SEM_DEFINE(m_held, 0, 1);
static K_SEM_DEFINE(m_unlock, 0, 1);

/* hold_spool_lock() runs in helper 1 */
static bool m_holding;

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

/* Starts hold_spool_lock() in helper 1 and waits until it holds the lock */
static void hold_spool_lock_start(void)
{
	m_holding = true;
	helper_start(1, hold_spool_lock, NULL);
	zassert_ok(k_sem_take(&m_held, K_SECONDS(1)));
}

static void hold_spool_lock_end(void)
{
	int ret = INT_MIN;

	k_sem_give(&m_unlock);
	zassert_ok(helper_join(1, K_SECONDS(1), &ret));
	zassert_ok(ret);
	m_holding = false;
}

static void set_inflight(const hio_spool_id *id)
{
	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT), "spool lock held");
	hio_cloud_spool_set_inflight(id);
	hio_cloud_spool_unlock();
}

static void set_sent(const hio_spool_id *id)
{
	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT), "spool lock held");
	hio_cloud_spool_set_sent(id);
	hio_cloud_spool_unlock();
}

static bool get_inflight(hio_spool_id *id)
{
	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT), "spool lock held");

	bool inflight = hio_cloud_spool_get_inflight(id);

	hio_cloud_spool_unlock();

	return inflight;
}

static bool get_sent(hio_spool_id *id)
{
	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT), "spool lock held");

	bool sent = hio_cloud_spool_get_sent(id);

	hio_cloud_spool_unlock();

	return sent;
}

static void assert_no_inflight(void)
{
	zassert_false(get_inflight(NULL), "a message is still in flight");
}

/* Starts a case in @p mode: the fakes reset, a spool of size 10, nothing in
 * flight or sent */
static void start_case(enum hio_cloud_spool_mode mode)
{
	TC_PRINT("  mode %s\n",
		 mode == HIO_CLOUD_SPOOL_MODE_ON_FAILURE ? "on-failure" : "write-ahead");

	fake_reset();
	fake_spool_reset();
	g_fake_spool.size = 10;
	g_fake_spool.id_hook = id_hook;
	g_hio_cloud_config.spool_mode = mode;

	memset(m_ids, 0, sizeof(m_ids));
	memset(m_loads, 0, sizeof(m_loads));
	hook_clear();
	m_holding = false;
	k_sem_reset(&m_held);
	k_sem_reset(&m_unlock);

	set_inflight(NULL);
	set_sent(NULL);
}

static void before(void *fixture)
{
	fake_before(fixture);
	m_mode = g_hio_cloud_config.spool_mode;
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);
	g_hio_cloud_config.spool_mode = m_mode;
	g_fake_spool.id_hook = NULL;

	/* A failed test must not leave the spool lock held */
	if (m_holding) {
		k_sem_give(&m_unlock);
		helper_join(1, K_SECONDS(1), NULL);
	}
}

ZTEST_SUITE(hio_cloud_spool_drain, phase_started, NULL, before, after, NULL);

/* Stores the message F@p k (1..MSG_MAX) behind the API: the data header
 * followed by {1: k}, or with @p empty no data at all */
static void add_msg_as(int k, bool empty)
{
	uint8_t frame[HDR_LEN + 3];

	memcpy(frame, m_hdr, HDR_LEN);
	frame[HDR_LEN] = 0xa1;
	frame[HDR_LEN + 1] = 0x01;
	frame[HDR_LEN + 2] = k;

	zassert_ok(fake_spool_add(frame, empty ? 0 : sizeof(frame), FAKE_SPOOL_TS, &m_ids[k - 1]));
}

/* Stores F1..F@p count */
static void preload(int count)
{
	for (int k = 1; k <= count; k++) {
		add_msg_as(k, false);
	}
}

/* Asserts the uplink @p idx is F@p k */
static void assert_uplink_msg(int idx, int k)
{
	const uint8_t payload[] = {0xa1, 0x01, k};

	assert_data_msg(idx, payload, sizeof(payload));
}

static void assert_uplink_current(int idx)
{
	assert_data_msg(idx, g_payload, sizeof(g_payload));
}

static int send(k_timeout_t timeout)
{
	return hio_cloud_send_data(g_payload, sizeof(g_payload), timeout);
}

static int send_10s(void *arg)
{
	ARG_UNUSED(arg);

	return send(K_SECONDS(10));
}

static int send_60s(void *arg)
{
	ARG_UNUSED(arg);

	return send(K_SECONDS(60));
}

/* Releases one blocked uplink after 300 ms; a helper entry */
static int release_after_300ms(void *arg)
{
	ARG_UNUSED(arg);

	k_sleep(K_MSEC(300));
	fake_release();

	return 0;
}

/* Encodes {2: 3} */
static int cb_payload(zcbor_state_t *zs, void *user_data)
{
	ARG_UNUSED(user_data);

	zcbor_map_start_encode(zs, 1);
	zcbor_uint32_put(zs, 2);
	zcbor_uint32_put(zs, 3);
	zcbor_map_end_encode(zs, 1);

	return 0;
}

/* After 1 s, sends through the callback API with a 90 s timeout; a helper entry */
static int send_cb_90s(void *arg)
{
	ARG_UNUSED(arg);

	k_sleep(K_SECONDS(1));

	return hio_cloud_send_data_cb(cb_payload, NULL, K_SECONDS(90));
}

/* ---- Order and walk ---- */

ZTEST(hio_cloud_spool_drain, test_current_first_then_drain)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(2);

		zassert_ok(send(K_SECONDS(10)));

		/* The current message, then the stored ones oldest first */
		zassert_equal(g_fake.uplink_count, 3);
		assert_uplink_current(0);
		assert_uplink_msg(1, 1);
		assert_uplink_msg(2, 2);
		zassert_equal(fake_spool_stored(), 0);
		assert_no_inflight();
		zassert_false(get_sent(NULL));

		/* peek, then read_after the last one; each loaded, sent and deleted */
		zassert_str_equal(g_fake_spool.log, m_modes[i] == HIO_CLOUD_SPOOL_MODE_ON_FAILURE
							    ? "PLDRLDR"
							    : "SDPLDRLDR");
	}
}

ZTEST(hio_cloud_spool_drain, test_drain_keeps_stored_decoder_hash)
{
	/* Encoded with another decoder, e.g. before a firmware update */
	static const uint8_t frame[] = {0x06, 0x21, 0x22, 0x23, 0x24, 0x25,
					0x26, 0x27, 0x28, 0xa1, 0x01, 0x01};

	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		zassert_ok(fake_spool_add(frame, sizeof(frame), FAKE_SPOOL_TS, NULL));

		zassert_ok(send(K_SECONDS(10)));

		zassert_equal(g_fake.uplink_count, 2);
		assert_uplink_current(0);
		zassert_equal(g_fake.uplinks[1].len, sizeof(frame));
		zassert_mem_equal(g_fake.uplinks[1].head, frame, sizeof(frame));
		zassert_equal(fake_spool_stored(), 0);
	}
}

ZTEST(hio_cloud_spool_drain, test_drain_stops_on_transfer_error)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(2);
		/* The uplink of F1 fails */
		g_fake.uplink_ret = -EIO;
		g_fake.uplink_ret_from = 1;

		/* The drain does not change the result of the send */
		zassert_ok(send(K_SECONDS(10)));

		zassert_equal(g_fake.uplink_count, 2);
		assert_uplink_current(0);
		assert_uplink_msg(1, 1);
		zassert_equal(fake_spool_stored(), 2);
		zassert_true(fake_spool_has(m_ids[0]));
		zassert_true(fake_spool_has(m_ids[1]));
		assert_no_inflight();
		zassert_false(get_sent(NULL));
	}
}

ZTEST(hio_cloud_spool_drain, test_drain_delete_enoent_continues)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(2);
		/* F1 dropped in the meantime, e.g. by a save of another thread */
		hook(FAKE_SPOOL_DELETE, m_ids[0], -ENOENT, K_NO_WAIT);

		zassert_ok(send(K_SECONDS(10)));

		zassert_equal(g_fake.uplink_count, 3);
		assert_uplink_msg(1, 1);
		assert_uplink_msg(2, 2);
		zassert_false(fake_spool_has(m_ids[1]));
		assert_no_inflight();
		zassert_false(get_sent(NULL));
	}
}

ZTEST(hio_cloud_spool_drain, test_drain_peek_eagain_stops)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(2);
		fake_spool_fail_next(FAKE_SPOOL_PEEK, -EAGAIN);

		zassert_ok(send(K_SECONDS(10)));

		zassert_equal(g_fake.uplink_count, 1);
		assert_uplink_current(0);
		zassert_equal(g_fake_spool.calls[FAKE_SPOOL_PEEK], 1);
		zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LOAD], 0);
		zassert_equal(fake_spool_stored(), 2);
		assert_no_inflight();
	}
}

ZTEST(hio_cloud_spool_drain, test_drain_load_eagain_stops)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(2);
		fake_spool_fail_next(FAKE_SPOOL_LOAD, -EAGAIN);

		zassert_ok(send(K_SECONDS(10)));

		/* Not skipped to F2 */
		zassert_equal(g_fake.uplink_count, 1);
		zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LOAD], 1);
		zassert_equal(g_fake_spool.calls[FAKE_SPOOL_READ_AFTER], 0);
		zassert_equal(fake_spool_stored(), 2);
		assert_no_inflight();
	}
}

/* ---- Deadline ---- */

ZTEST(hio_cloud_spool_drain, test_drain_stops_below_floor)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(1);
		g_fake.uplink_delay = K_SECONDS(2);

		/* 4 s left after the current message: under the 5 s floor */
		zassert_ok(send(K_SECONDS(6)));

		zassert_equal(g_fake.uplink_count, 1);
		zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LOAD], 0);
		zassert_equal(fake_spool_stored(), 1);
		assert_no_inflight();
	}
}

ZTEST(hio_cloud_spool_drain, test_drain_floor_checked_after_load)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(1);
		/* The load leaves 4 s of the deadline */
		hook(FAKE_SPOOL_LOAD, m_ids[0], 0, K_SECONDS(6));

		zassert_ok(send(K_SECONDS(10)));

		zassert_equal(g_fake.uplink_count, 1);
		zassert_equal(m_loads[0], 1);
		zassert_true(fake_spool_has(m_ids[0]));
		assert_no_inflight();
	}
}

ZTEST(hio_cloud_spool_drain, test_drain_uses_rest_of_deadline)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(1);
		g_fake.uplink_delay = K_SECONDS(1);

		zassert_ok(hio_cloud_send_data_cb(cb_payload, NULL, K_SECONDS(20)));

		/* F1 gets what the current message left of the 20 s */
		zassert_equal(g_fake.uplink_count, 2);
		assert_uplink_msg(1, 1);
		assert_timeout_in_ms(0, 19900, 20000);
		assert_timeout_in_ms(1, 17500, 19100);
	}
}

ZTEST(hio_cloud_spool_drain, test_send_data_drain_deadline_after_lock)
{
	int ret = INT_MIN;

	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(1);

		/* Helper 0 holds the cloud lock in its transfer for 300 ms; with its
		 * 10 ms deadline it does not drain */
		g_fake.uplink_block = 1;
		helper_start(0, send_payload2, NULL);
		zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));
		helper_start(1, release_after_300ms, NULL);

		zassert_ok(send(K_SECONDS(10)));

		zassert_ok(helper_join(0, K_SECONDS(1), &ret));
		zassert_ok(ret);
		zassert_ok(helper_join(1, K_SECONDS(1), &ret));

		/* The 10 s of the current message and of the drain count from the
		 * cloud lock */
		zassert_equal(g_fake.uplink_count, 3);
		assert_uplink_current(1);
		assert_timeout_in_ms(1, 9900, 10000);
		assert_uplink_msg(2, 1);
		assert_timeout_in_ms(2, 9900, 10000);
		zassert_equal(fake_spool_stored(), 0);
	}
}

/* ---- In flight ---- */

ZTEST(hio_cloud_spool_drain, test_drain_inflight_marks_item)
{
	int ret = INT_MIN;
	hio_spool_id id = 0;

	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(1);
		g_fake.uplink_block = 2;

		helper_start(0, send_10s, NULL);
		zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));
		fake_release();

		/* The uplink of F1 */
		zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));
		zassert_equal(g_fake.uplink_count, 2);
		zassert_true(get_inflight(&id));
		zassert_equal(id, m_ids[0]);

		fake_release();
		zassert_ok(helper_join(0, K_SECONDS(1), &ret));
		zassert_ok(ret);
		assert_no_inflight();
		zassert_false(fake_spool_has(m_ids[0]));
	}
}

ZTEST(hio_cloud_spool_drain, test_drain_clears_stale_inflight)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(2);
		/* Left by a cleanup that did not get the spool lock */
		set_inflight(&m_ids[1]);
		/* The drain stops before it loads anything */
		fake_spool_fail_next(FAKE_SPOOL_PEEK, -EAGAIN);

		zassert_ok(send(K_SECONDS(10)));

		zassert_equal(g_fake.uplink_count, 1);
		assert_no_inflight();
		zassert_equal(fake_spool_stored(), 2);
	}
}

/* ---- write-ahead ---- */

ZTEST(hio_cloud_spool_drain, test_wa_delete_before_drain)
{
	start_case(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	preload(1);

	zassert_ok(send(K_SECONDS(10)));

	/* The current message is deleted before the first load */
	zassert_str_equal(g_fake_spool.log, "SDPLDR");
	zassert_equal(g_fake.uplink_count, 2);
	zassert_equal(fake_spool_stored(), 0);
}

ZTEST(hio_cloud_spool_drain, test_wa_drop_new_full_still_drains)
{
	start_case(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	preload(1);
	/* Full: the save of the current message fails with -ENOSPC */
	g_fake_spool.size = 1;
	g_fake_spool.drop_new = true;

	zassert_ok(send(K_SECONDS(10)));

	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], 1);
	zassert_equal(g_fake.uplink_count, 2);
	assert_uplink_current(0);
	assert_uplink_msg(1, 1);
	zassert_equal(fake_spool_stored(), 0);
	assert_no_inflight();
}

/* ---- Load errors ---- */

ZTEST(hio_cloud_spool_drain, test_drain_skips_on_transient_error)
{
	/* Errors that do not prove the message bad (e.g. no free file slot) */
	static const int errs[] = {-ENOMEM, -EIO, -ENOENT, -EILSEQ};

	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		for (int e = 0; e < ARRAY_SIZE(errs); e++) {
			start_case(m_modes[i]);
			preload(2);
			hook(FAKE_SPOOL_LOAD, m_ids[0], errs[e], K_NO_WAIT);

			zassert_ok(send(K_SECONDS(10)));

			/* F1 stays for a later drain, F2 goes out */
			zassert_true(fake_spool_has(m_ids[0]), "error %d", errs[e]);
			zassert_equal(g_fake.uplink_count, 2, "error %d", errs[e]);
			assert_uplink_msg(1, 2);
			zassert_false(fake_spool_has(m_ids[1]));
			assert_no_inflight();
		}
	}
}

ZTEST(hio_cloud_spool_drain, test_drain_drops_empty_and_corrupt)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		for (int corrupt = 0; corrupt < 2; corrupt++) {
			start_case(m_modes[i]);

			if (corrupt) {
				/* LFS_ERR_CORRUPT */
				preload(2);
				hook(FAKE_SPOOL_LOAD, m_ids[0], -EFAULT, K_NO_WAIT);
			} else {
				/* -ENODATA */
				add_msg_as(1, true);
				add_msg_as(2, false);
			}

			zassert_ok(send(K_SECONDS(10)));

			zassert_false(fake_spool_has(m_ids[0]), "corrupt %d", corrupt);
			zassert_equal(g_fake.uplink_count, 2);
			assert_uplink_msg(1, 2);
			zassert_equal(fake_spool_stored(), 0);
			assert_no_inflight();
		}
	}
}

ZTEST(hio_cloud_spool_drain, test_drain_skips_too_big)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(2);
		/* E.g. stored before the transfer buffer was made smaller: left to
		 * the export, which streams it */
		hook(FAKE_SPOOL_LOAD, m_ids[0], -EFBIG, K_NO_WAIT);

		zassert_ok(send(K_SECONDS(10)));

		zassert_true(fake_spool_has(m_ids[0]));
		zassert_equal(g_fake.uplink_count, 2);
		assert_uplink_msg(1, 2);
		zassert_false(fake_spool_has(m_ids[1]));
		assert_no_inflight();
	}
}

ZTEST(hio_cloud_spool_drain, test_drain_visits_each_once)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(3);
		/* Every load fails and takes 100 ms */
		hook(FAKE_SPOOL_LOAD, 0, -EIO, K_MSEC(100));

		zassert_ok(send(K_SECONDS(10)));

		zassert_equal(g_fake.uplink_count, 1);

		for (int k = 0; k < 3; k++) {
			zassert_equal(m_loads[k], 1, "F%d loaded %d times", k + 1, m_loads[k]);
		}

		zassert_equal(g_fake_spool.calls[FAKE_SPOOL_PEEK], 1);
		zassert_equal(g_fake_spool.calls[FAKE_SPOOL_READ_AFTER], 3);
		zassert_equal(fake_spool_stored(), 3);
		assert_no_inflight();
	}
}

/* ---- Sent, not deleted ---- */

ZTEST(hio_cloud_spool_drain, test_drain_delete_error_stops)
{
	hio_spool_id id = 0;

	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(2);
		hook(FAKE_SPOOL_DELETE, m_ids[0], -EIO, K_NO_WAIT);

		zassert_ok(send(K_SECONDS(10)));

		/* F1 sent once, F2 not at all */
		zassert_equal(g_fake.uplink_count, 2);
		assert_uplink_msg(1, 1);
		zassert_equal(fake_spool_stored(), 2);
		assert_no_inflight();
		zassert_true(get_sent(&id));
		zassert_equal(id, m_ids[0]);
	}
}

ZTEST(hio_cloud_spool_drain, test_sent_slot_not_resent)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(2);
		hook(FAKE_SPOOL_DELETE, m_ids[0], -EIO, K_NO_WAIT);

		zassert_ok(send(K_SECONDS(10)));
		zassert_equal(g_fake.uplink_count, 2);
		zassert_true(get_sent(NULL));

		/* The next send deletes F1 first, then drains F2 */
		hook_clear();

		zassert_ok(send(K_SECONDS(10)));

		zassert_equal(g_fake.uplink_count, 4);
		assert_uplink_current(2);
		assert_uplink_msg(3, 2);
		zassert_equal(fake_spool_stored(), 0);
		zassert_false(get_sent(NULL));
		assert_no_inflight();
	}
}

ZTEST(hio_cloud_spool_drain, test_sent_slot_delete_error_stops)
{
	hio_spool_id id = 0;

	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(2);
		set_sent(&m_ids[0]);
		hook(FAKE_SPOOL_DELETE, m_ids[0], -EIO, K_NO_WAIT);

		zassert_ok(send(K_SECONDS(10)));

		/* Neither F1 again nor F2 */
		zassert_equal(g_fake.uplink_count, 1);
		zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LOAD], 0);
		zassert_equal(fake_spool_stored(), 2);
		zassert_true(get_sent(&id));
		zassert_equal(id, m_ids[0]);
		assert_no_inflight();
	}
}

/* ---- Downlink ---- */

ZTEST(hio_cloud_spool_drain, test_drain_downlink_polled_once)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(2);
		/* Every uplink announces a downlink; the delay lets the poll worker
		 * run during the send */
		g_fake.uplink_has_downlink = true;
		g_fake.uplink_delay = K_MSEC(10);

		zassert_ok(send(K_SECONDS(10)));
		zassert_equal(g_fake.uplink_count, 3);

		/* Fetched once by the poll worker, after the send */
		zassert_ok(fake_wait_downlink(K_SECONDS(1)));
		settle();
		zassert_equal(g_fake.downlink_count, 1);
		zassert_not_equal(g_fake.downlink_thread, k_current_get());
	}
}

ZTEST(hio_cloud_spool_drain, test_drain_downlink_of_drained_message)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(1);
		/* Only the uplink of F1 announces a downlink */
		g_fake.uplink_downlink_mask = BIT(1);

		zassert_ok(send(K_SECONDS(10)));
		zassert_equal(g_fake.uplink_count, 2);

		zassert_ok(fake_wait_downlink(K_SECONDS(1)));
		settle();
		zassert_equal(g_fake.downlink_count, 1);
	}
}

/* ---- Sent slot across sends (M1) ---- */

ZTEST(hio_cloud_spool_drain, test_sent_slot_kept_across_sends)
{
	hio_spool_id id = 0;

	start_case(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	preload(2);

	/* Send 1: F1 drained, its delete fails */
	hook(FAKE_SPOOL_DELETE, m_ids[0], -EIO, K_NO_WAIT);
	zassert_ok(send(K_SECONDS(10)));
	zassert_equal(g_fake.uplink_count, 2);
	assert_uplink_msg(1, 1);
	zassert_true(get_sent(&id));
	zassert_equal(id, m_ids[0]);

	/* Send 2: every delete fails */
	hook(FAKE_SPOOL_DELETE, 0, -EIO, K_NO_WAIT);
	zassert_ok(send(K_SECONDS(10)));
	zassert_equal(g_fake.uplink_count, 3);
	assert_uplink_current(2);
	zassert_true(get_sent(&id));
	zassert_equal(id, m_ids[0], "slot overwritten");

	/* Send 3: F1 is deleted, never sent again; F2 goes out */
	hook_clear();
	zassert_ok(send(K_SECONDS(10)));
	zassert_equal(g_fake.uplink_count, 5);
	assert_uplink_current(3);
	assert_uplink_msg(4, 2);
	zassert_equal(fake_spool_stored(), 0);
	zassert_false(get_sent(NULL));
	assert_no_inflight();
}

ZTEST(hio_cloud_spool_drain, test_wa_slot_busy_sends_without_spool)
{
	hio_spool_id id = 0;

	start_case(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	preload(1);
	set_sent(&m_ids[0]);
	hook(FAKE_SPOOL_DELETE, m_ids[0], -EIO, K_NO_WAIT);

	/* Sent without the spool, and no drain */
	zassert_ok(send(K_SECONDS(10)));
	zassert_equal(g_fake.uplink_count, 1);
	assert_uplink_current(0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_PEEK], 0);
	zassert_equal(fake_spool_stored(), 1);
	zassert_true(get_sent(&id));
	zassert_equal(id, m_ids[0]);
	assert_no_inflight();

	/* Not sent either: the transfer error, nothing stored */
	g_fake.uplink_ret = -EIO;
	zassert_equal(send(K_SECONDS(10)), -EIO);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], 0);
	zassert_equal(fake_spool_stored(), 1);
	assert_no_inflight();
}

ZTEST(hio_cloud_spool_drain, test_drain_sent_slot_enoent_clears)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(2);

		/* Gone already, e.g. dropped by a save */
		hio_spool_id gone = m_ids[1] + 1000;

		set_sent(&gone);

		zassert_ok(send(K_SECONDS(10)));

		zassert_false(get_sent(NULL));
		zassert_equal(g_fake.uplink_count, 3);
		assert_uplink_msg(1, 1);
		assert_uplink_msg(2, 2);
		zassert_equal(fake_spool_stored(), 0);
	}
}

/* ---- Drain budget and floor (M2, M3) ---- */

ZTEST(hio_cloud_spool_drain, test_drain_budget_bounds_lock)
{
	int ret = INT_MIN;

	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		/* Six uplinks of 15 s each: 90 s of drain */
		preload(6);
		g_fake.uplink_delay = K_SECONDS(15);

		/* Helper 0 waits for the cloud lock with 90 s; the drain stops
		 * 60 s after it started (CONFIG_HIO_CLOUD_SPOOL_DRAIN_MAX), at 75 s */
		helper_start(0, send_cb_90s, NULL);

		zassert_ok(send(K_SECONDS(300)));

		zassert_ok(helper_join(0, K_SECONDS(120), &ret));
		zassert_ok(ret, "second sender: %d", ret);

		/* The current message and F1..F4, then the second sender */
		zassert_equal(g_fake.uplink_count, 6);
		assert_uplink_msg(4, 4);
		assert_data_msg(5, (const uint8_t[]){0xbf, 0x02, 0x03, 0xff}, 4);
		zassert_true(fake_spool_has(m_ids[4]));
		zassert_true(fake_spool_has(m_ids[5]));
	}
}

ZTEST(hio_cloud_spool_drain, test_drain_floor_scales_with_fragments)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(1);
		/* F1 (12 bytes) takes three fragments: 15 s */
		g_fake.fragment_size = 4;

		zassert_ok(send(K_SECONDS(10)));

		zassert_equal(g_fake.uplink_count, 1);
		zassert_equal(m_loads[0], 1);
		zassert_true(fake_spool_has(m_ids[0]));
		assert_no_inflight();

		/* With the time for them it goes out */
		zassert_ok(send(K_SECONDS(20)));

		zassert_equal(g_fake.uplink_count, 3);
		assert_uplink_msg(2, 1);
		zassert_false(fake_spool_has(m_ids[0]));
	}
}

/* ---- Start of the drain (L1) ---- */

ZTEST(hio_cloud_spool_drain, test_drain_cleanup_without_time)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(2);
		set_sent(&m_ids[0]);
		/* Left by a cleanup that did not get the spool lock */
		set_inflight(&m_ids[1]);

		/* Under 5 s left after the current message: no message is drained,
		 * but the slot and the stale mark are cleaned up */
		zassert_ok(send(K_SECONDS(4)));

		zassert_equal(g_fake.uplink_count, 1);
		zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LOAD], 0);
		zassert_false(get_sent(NULL));
		zassert_false(fake_spool_has(m_ids[0]));
		zassert_true(fake_spool_has(m_ids[1]));
		assert_no_inflight();
	}
}

/* ---- Corrupt messages (L2) ---- */

ZTEST(hio_cloud_spool_drain, test_drain_corrupt_retried)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		for (int persistent = 0; persistent < 2; persistent++) {
			start_case(m_modes[i]);
			preload(2);

			if (persistent) {
				hook(FAKE_SPOOL_LOAD, m_ids[0], -EFAULT, K_NO_WAIT);
			} else {
				hook_once(FAKE_SPOOL_LOAD, m_ids[0], -EFAULT);
			}

			zassert_ok(send(K_SECONDS(10)));

			/* Loaded again before it is given up */
			zassert_equal(m_loads[0], 2, "persistent %d", persistent);
			zassert_equal(g_fake.uplink_count, persistent ? 2 : 3);
			assert_uplink_msg(persistent ? 1 : 2, 2);
			zassert_equal(fake_spool_stored(), 0);
		}
	}
}

ZTEST(hio_cloud_spool_drain, test_drain_corrupt_delete_error_continues)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(2);
		hook(FAKE_SPOOL_LOAD, m_ids[0], -EFAULT, K_NO_WAIT);
		hook(FAKE_SPOOL_DELETE, m_ids[0], -EIO, K_NO_WAIT);

		zassert_ok(send(K_SECONDS(10)));

		/* F1 stays, not marked sent; F2 goes out */
		zassert_true(fake_spool_has(m_ids[0]));
		zassert_false(get_sent(NULL));
		zassert_equal(g_fake.uplink_count, 2);
		assert_uplink_msg(1, 2);
		assert_no_inflight();
	}
}

/* ---- Other ends of the drain ---- */

ZTEST(hio_cloud_spool_drain, test_drain_read_after_error_stops)
{
	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(2);
		fake_spool_fail_next(FAKE_SPOOL_READ_AFTER, -EIO);

		zassert_ok(send(K_SECONDS(10)));

		zassert_equal(g_fake.uplink_count, 2);
		assert_uplink_msg(1, 1);
		zassert_true(fake_spool_has(m_ids[1]));
		assert_no_inflight();
	}
}

ZTEST(hio_cloud_spool_drain, test_drain_spool_lock_busy)
{
	int ret = INT_MIN;

	/* on-failure: the drain is the first to need the spool lock after the
	 * transfer of the current message */
	start_case(HIO_CLOUD_SPOOL_MODE_ON_FAILURE);
	preload(1);
	g_fake.uplink_block = 1;

	helper_start(0, send_10s, NULL);
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));
	hold_spool_lock_start();

	int64_t start = k_uptime_get();

	fake_release();
	zassert_ok(helper_join(0, K_SECONDS(15), &ret));

	int64_t elapsed = k_uptime_get() - start;

	/* The wait for the spool lock ends at the deadline, nothing is drained */
	zassert_ok(ret);
	zassert_true(elapsed >= 9000 && elapsed <= 10500, "returned after %lld ms",
		     (long long)elapsed);
	zassert_equal(g_fake.uplink_count, 1);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LOAD], 0);
	zassert_true(fake_spool_has(m_ids[0]));

	hold_spool_lock_end();
}

ZTEST(hio_cloud_spool_drain, test_drain_cleanup_lock_timeout)
{
	int ret = INT_MIN;
	hio_spool_id id = 0;

	for (int i = 0; i < ARRAY_SIZE(m_modes); i++) {
		start_case(m_modes[i]);
		preload(2);
		g_fake.uplink_block = 2;

		helper_start(0, send_60s, NULL);
		zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));
		fake_release();

		/* The uplink of F1; the spool lock is taken meanwhile */
		zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));
		hold_spool_lock_start();

		int64_t start = k_uptime_get();

		fake_release();
		zassert_ok(helper_join(0, K_SECONDS(40), &ret));

		int64_t elapsed = k_uptime_get() - start;

		/* The cleanup gave up after its 30 s; the drain stopped */
		zassert_ok(ret);
		zassert_true(elapsed >= 30000 && elapsed < 31000, "returned after %lld ms",
			     (long long)elapsed);
		zassert_equal(g_fake.uplink_count, 2);
		zassert_true(fake_spool_has(m_ids[0]));
		zassert_true(fake_spool_has(m_ids[1]));

		hold_spool_lock_end();

		/* F1 stays marked in flight until the next send */
		zassert_true(get_inflight(&id));
		zassert_equal(id, m_ids[0]);
	}
}
