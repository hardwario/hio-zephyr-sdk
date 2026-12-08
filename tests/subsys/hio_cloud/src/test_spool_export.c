/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* The export of the spool (hio_cloud_spool_read/pop/delete/clear and
 * hio_cloud_spool_fake) over the RAM fake of the hio_spool library: the line
 * of a stored message, the message in flight and the one sent but not
 * deleted, empty messages, and the locks. Only with TEST_SPOOL. */

#include "fake_backend.h"
#include "fake_spool.h"

#include "hio_cloud_config.h"
#include "hio_cloud_msg.h"
#include "hio_cloud_spool.h"

/* HIO includes */
#include <hio/hio_cloud.h>
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

/* Standard includes */
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Test vector of the export format, see test_spool_line.c */
#define VEC_SN        2159017985U
#define VEC_TOKEN     "98a8856ba6534bd5212176b22f3acbb3"
#define VEC_STORED_AT 1763461760LL
#define VEC_LINE      "0180b0000100000000691c4a800102030405060708a101025c2d4ffbec07c65d"

/* Message type, decoder hash, CBOR */
static const uint8_t VEC_FRAME[] = {
	UL_UPLOAD_DATA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0xa1, 0x01, 0x02,
};

/* Wait for the spool lock of the calls that must not wait for a transfer */
#define WAIT K_MSEC(100)

/* Output of the line callback */
struct out {
	char buf[256];
	size_t len;
	int calls;
	/* The call (1-based) returning fail_ret, 0 for none */
	int fail_at;
	int fail_ret;
	/* Length of the log of the fake spool at the last call */
	size_t log_len;
};

static struct out m_out;

/* No zassert here: the callback runs with the spool locks held */
static int out_cb(const char *hex, void *user_data)
{
	struct out *out = user_data;
	size_t n = strlen(hex);

	out->calls++;
	out->log_len = strlen(g_fake_spool.log);

	if (out->calls == out->fail_at) {
		return out->fail_ret;
	}

	if (out->len + n >= sizeof(out->buf)) {
		return -ENOMEM;
	}

	memcpy(&out->buf[out->len], hex, n + 1);
	out->len += n;

	return 0;
}

static void out_reset(void)
{
	memset(&m_out, 0, sizeof(m_out));
}

static int read_line(const hio_spool_id *after, hio_spool_id *id)
{
	return hio_cloud_spool_read(after, id, out_cb, &m_out, WAIT);
}

static int pop_line(hio_spool_id *id)
{
	return hio_cloud_spool_pop(id, out_cb, &m_out, WAIT);
}

/* Stores the frame of the test vector behind the API */
static hio_spool_id add_vec(void)
{
	hio_spool_id id = 0;

	zassert_ok(fake_spool_add(VEC_FRAME, sizeof(VEC_FRAME), VEC_STORED_AT, &id));

	return id;
}

/* Stores an empty message behind the API (-ENODATA on load) */
static hio_spool_id add_empty(void)
{
	hio_spool_id id = 0;

	zassert_ok(fake_spool_add(VEC_FRAME, 0, VEC_STORED_AT, &id));

	return id;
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

/* ---- Helper 0: a send or a firmware update blocked in its transfer ---- */

static bool m_sending;

static int send_10s(void *arg)
{
	ARG_UNUSED(arg);

	return hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10));
}

static int send_60s(void *arg)
{
	ARG_UNUSED(arg);

	return hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(60));
}

/* Holds the cloud lock (m_lock) for its transfer */
static int firmware_update(void *arg)
{
	ARG_UNUSED(arg);

	return hio_cloud_firmware_update("x");
}

/* Starts @p fn in helper 0 with its first @p blocked uplinks blocked and waits
 * until the first one is */
static void start_blocked(int (*fn)(void *arg), int blocked)
{
	g_fake.uplink_block = blocked;
	m_sending = true;
	helper_start(0, fn, NULL);
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));
}

/* Releases the blocked uplink and joins helper 0, which must succeed */
static void release_and_join(void)
{
	int ret = INT_MIN;

	fake_release();
	zassert_ok(helper_join(0, K_SECONDS(15), &ret));
	m_sending = false;
	zassert_ok(ret);
}

/* Starts a send (write-ahead) of g_payload whose first uplink blocks: the
 * current message is stored and in flight; its identifier into @p id */
static void start_send_blocked(int (*fn)(void *arg), int blocked, hio_spool_id *id)
{
	start_blocked(fn, blocked);
	zassert_true(get_inflight(id));
}

/* Starts a send of g_payload with F1, F2 stored before: the send goes out,
 * then the drain blocks in the uplink of F1, which is in flight */
static void start_drain_blocked(hio_spool_id f1)
{
	hio_spool_id id = 0;

	start_blocked(send_10s, 2);
	fake_release();
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));
	zassert_equal(g_fake.uplink_count, 2);
	zassert_true(get_inflight(&id));
	zassert_equal(id, f1);
}

/* ---- Helper 1: the spool lock held by another thread ---- */

static K_SEM_DEFINE(m_held, 0, 1);
static K_SEM_DEFINE(m_unlock, 0, 1);

static bool m_holding;

/* Holds the spool lock from m_held until m_unlock */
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
	m_holding = false;
	zassert_ok(ret);
}

/* ---- Suite ---- */

static enum hio_cloud_spool_mode m_mode;

static void before(void *fixture)
{
	fake_before(fixture);

	/* A send stores its message before the transfer, which marks it in flight */
	m_mode = g_hio_cloud_config.spool_mode;
	g_hio_cloud_config.spool_mode = HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD;
	g_fake_spool.size = 10;
	g_stub_serial_number = VEC_SN;
	g_stub_claim_token = VEC_TOKEN;

	out_reset();
	m_sending = false;
	m_holding = false;
	k_sem_reset(&m_held);
	k_sem_reset(&m_unlock);

	set_inflight(NULL);
	set_sent(NULL);
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	/* A failed test must not leave a helper blocked */
	if (m_holding) {
		k_sem_give(&m_unlock);
		helper_join(1, K_SECONDS(1), NULL);
	}

	if (m_sending) {
		for (int i = 0; i < 4; i++) {
			fake_release();
		}

		helper_join(0, K_SECONDS(15), NULL);
	}

	g_hio_cloud_config.spool_mode = m_mode;
	g_stub_serial_number = STUB_SERIAL_NUMBER;
	g_stub_claim_token = STUB_CLAIM_TOKEN;
	g_stub_info_state = 0;
	g_stub_claim_token_ret = 0;
}

ZTEST_SUITE(hio_cloud_spool_export, phase_started, NULL, before, after, NULL);

/* ---- The line ---- */

ZTEST(hio_cloud_spool_export, test_read_oldest_line)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	add_vec();

	zassert_ok(read_line(NULL, &id));
	zassert_str_equal(m_out.buf, VEC_LINE);
	zassert_equal(id, id1);
	zassert_equal(fake_spool_stored(), 2);
}

ZTEST(hio_cloud_spool_export, test_read_after)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();
	hio_spool_id id = 0;

	zassert_ok(read_line(&id1, &id));
	zassert_equal(id, id2);
	zassert_str_equal(m_out.buf, VEC_LINE);

	out_reset();
	zassert_equal(read_line(&id2, &id), -ENOENT);
	zassert_equal(m_out.calls, 0);
	zassert_equal(fake_spool_stored(), 2);
}

ZTEST(hio_cloud_spool_export, test_read_empty_enoent)
{
	hio_spool_id id = 0;

	zassert_equal(read_line(NULL, &id), -ENOENT);
	zassert_equal(pop_line(&id), -ENOENT);
	zassert_equal(m_out.calls, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LOAD_CB], 0);
}

ZTEST(hio_cloud_spool_export, test_pop_deletes_after_output)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();
	hio_spool_id id = 0;

	zassert_ok(pop_line(&id));
	zassert_equal(id, id1);
	zassert_str_equal(m_out.buf, VEC_LINE);
	zassert_false(fake_spool_has(id1));
	zassert_true(fake_spool_has(id2));

	/* The delete follows the last piece of the line */
	const char *del = strchr(g_fake_spool.log, 'D');

	zassert_not_null(del, "no delete: %s", g_fake_spool.log);
	zassert_true(del - g_fake_spool.log >= m_out.log_len, "delete before the output: %s",
		     g_fake_spool.log);
}

ZTEST(hio_cloud_spool_export, test_pop_cb_error_keeps_item)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	m_out.fail_at = 1;
	m_out.fail_ret = -EIO;

	zassert_equal(pop_line(&id), -EIO);
	zassert_equal(id, id1);
	zassert_equal(m_out.calls, 1);
	zassert_true(fake_spool_has(id1));
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 0);
}

/* The delete after the whole line fails: the error, the message stays */
ZTEST(hio_cloud_spool_export, test_pop_final_delete_error)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	fake_spool_fail_next(FAKE_SPOOL_DELETE, -EIO);

	zassert_equal(pop_line(&id), -EIO);
	zassert_equal(id, id1);
	zassert_str_equal(m_out.buf, VEC_LINE);
	zassert_true(fake_spool_has(id1));
}

ZTEST(hio_cloud_spool_export, test_pop_bad_item_kept_id_reported)
{
	uint8_t frame[sizeof(VEC_FRAME)];
	hio_spool_id bad;
	hio_spool_id old;
	hio_spool_id id = 0;

	/* Not a data message */
	memcpy(frame, VEC_FRAME, sizeof(frame));
	frame[0] = 0x07;
	zassert_ok(fake_spool_add(frame, sizeof(frame), VEC_STORED_AT, &bad));

	zassert_equal(pop_line(&id), -EBADMSG);
	zassert_true(hio_cloud_spool_msg_err(-EBADMSG));
	zassert_equal(id, bad);
	id = 0;
	zassert_equal(read_line(NULL, &id), -EBADMSG);
	zassert_equal(id, bad);
	zassert_true(fake_spool_has(bad));

	/* Stored with the RTC not set */
	zassert_ok(fake_spool_add(VEC_FRAME, sizeof(VEC_FRAME), 946684799, &old));

	id = 0;
	zassert_equal(read_line(&bad, &id), -ERANGE);
	zassert_true(hio_cloud_spool_msg_err(-ERANGE));
	zassert_equal(id, old);
	zassert_true(fake_spool_has(old));

	zassert_equal(m_out.calls, 0);
	zassert_equal(fake_spool_stored(), 2);
}

/* H1: hio_info_get_serial_number_uint32() fails for the serial number 0
 * (-EINVAL), as the stub does */
ZTEST(hio_cloud_spool_export, test_read_sn_zero_enodev)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	g_stub_serial_number = 0;

	zassert_equal(read_line(NULL, &id), -ENODEV);
	zassert_equal(id, id1);
	/* Set, but no marker: every message would get it */
	zassert_false(hio_cloud_spool_msg_err(-ENODEV));
	zassert_equal(pop_line(&id), -ENODEV);
	zassert_equal(m_out.calls, 0);
	zassert_true(fake_spool_has(id1));
}

/* H1: hio_info fails with the state of the PIB until it is loaded */
ZTEST(hio_cloud_spool_export, test_read_pib_not_loaded_enodev)
{
	static const int states[] = {-EAGAIN, -EINVAL, -EIO, -ENOTSUP};
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	for (int i = 0; i < ARRAY_SIZE(states); i++) {
		g_stub_info_state = states[i];

		zassert_equal(read_line(NULL, &id), -ENODEV, "state %d", states[i]);
		zassert_equal(id, id1);
		zassert_equal(pop_line(&id), -ENODEV, "state %d", states[i]);
	}

	zassert_equal(m_out.calls, 0);
	zassert_true(fake_spool_has(id1));
}

/* H1: an error of the claim token getter */
ZTEST(hio_cloud_spool_export, test_read_token_error_eacces)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	g_stub_claim_token_ret = -EIO;

	zassert_equal(read_line(NULL, &id), -EACCES);
	zassert_false(hio_cloud_spool_msg_err(-EACCES));
	zassert_equal(pop_line(&id), -EACCES);
	zassert_equal(m_out.calls, 0);
	zassert_true(fake_spool_has(id1));
}

ZTEST(hio_cloud_spool_export, test_read_token_unset_eacces)
{
	static const char *const tokens[] = {
		/* The default of hio_info */
		"(unset)",
		"98a8856ba6534bd5212176b22f3acbb",
		"98a8856ba6534bd5212176b22f3acbb3a",
		"98a8856ba6534bd5212176b22f3acbbz",
		"",
	};
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	for (int i = 0; i < ARRAY_SIZE(tokens); i++) {
		g_stub_claim_token = tokens[i];

		zassert_equal(read_line(NULL, &id), -EACCES, "token %s", tokens[i]);
		zassert_equal(pop_line(&id), -EACCES, "token %s", tokens[i]);
	}

	zassert_equal(m_out.calls, 0);
	zassert_true(fake_spool_has(id1));
}

/* ---- Empty messages ---- */

ZTEST(hio_cloud_spool_export, test_export_deletes_empty_item)
{
	hio_spool_id empty = add_empty();
	hio_spool_id id2 = add_vec();
	hio_spool_id id = 0;

	zassert_ok(pop_line(&id));
	zassert_equal(id, id2);
	zassert_str_equal(m_out.buf, VEC_LINE);
	zassert_equal(fake_spool_stored(), 0);

	empty = add_empty();
	id2 = add_vec();
	out_reset();

	zassert_ok(read_line(NULL, &id));
	zassert_equal(id, id2);
	zassert_str_equal(m_out.buf, VEC_LINE);
	zassert_false(fake_spool_has(empty));
	zassert_true(fake_spool_has(id2));
}

/* L1: -ENOENT of the walk leaves *id untouched, also after an empty message
 * was deleted on the way */
ZTEST(hio_cloud_spool_export, test_id_untouched_when_nothing_left)
{
	hio_spool_id id = 777;

	add_empty();
	zassert_equal(read_line(NULL, &id), -ENOENT);
	zassert_equal(id, 777);

	add_empty();
	zassert_equal(pop_line(&id), -ENOENT);
	zassert_equal(id, 777);

	zassert_equal(fake_spool_stored(), 0);
	zassert_equal(m_out.calls, 0);
}

/* L1: an unreadable head is reported with its identifier, so that it can be
 * skipped and tried again later */
ZTEST(hio_cloud_spool_export, test_pop_unreadable_head_id_set)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	fake_spool_fail_next(FAKE_SPOOL_LOAD_CB, -EIO);
	zassert_equal(pop_line(&id), -EIO);
	zassert_true(hio_cloud_spool_msg_err(-EIO));
	zassert_equal(id, id1);

	id = 0;
	fake_spool_fail_next(FAKE_SPOOL_GET_STORED_AT, -EIO);
	zassert_equal(read_line(NULL, &id), -EIO);
	zassert_equal(id, id1);

	zassert_equal(m_out.calls, 0);
	zassert_true(fake_spool_has(id1));
}

/* L2: -ENODATA from elsewhere than the load of the message is no empty message */
ZTEST(hio_cloud_spool_export, test_enodata_outside_load_keeps_item)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	fake_spool_fail_next(FAKE_SPOOL_GET_STORED_AT, -ENODATA);
	zassert_equal(pop_line(&id), -ENODATA);
	zassert_equal(id, id1);

	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 0);
	zassert_true(fake_spool_has(id1));
}

/* -ENODATA of the line callback is its error, not an empty message */
ZTEST(hio_cloud_spool_export, test_cb_enodata_keeps_item)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	m_out.fail_at = 1;
	m_out.fail_ret = -ENODATA;
	zassert_equal(pop_line(&id), -ENODATA);
	zassert_equal(id, id1);

	out_reset();
	m_out.fail_at = 1;
	m_out.fail_ret = -ENODATA;
	zassert_equal(read_line(NULL, &id), -ENODATA);
	zassert_equal(id, id1);

	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 0);
	zassert_true(fake_spool_has(id1));
}

/* BM6: an empty message that cannot be deleted stops pop with its error, and
 * read goes past it; each message is visited once */
ZTEST(hio_cloud_spool_export, test_export_empty_item_delete_error)
{
	hio_spool_id empty = add_empty();
	hio_spool_id id2 = add_vec();
	hio_spool_id id = 0;

	fake_spool_fail_next(FAKE_SPOOL_DELETE, -EIO);

	zassert_equal(pop_line(&id), -EIO);
	zassert_equal(id, empty);
	zassert_equal(m_out.calls, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 1);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LOAD_CB], 1);
	zassert_equal(fake_spool_stored(), 2);

	fake_spool_fail_next(FAKE_SPOOL_DELETE, -EIO);
	id = 0;

	zassert_ok(read_line(NULL, &id));
	zassert_equal(id, id2);
	zassert_str_equal(m_out.buf, VEC_LINE);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 2);
	/* The empty message once, the line in two reads */
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LOAD_CB], 4);
	zassert_true(fake_spool_has(empty));
	zassert_equal(fake_spool_stored(), 2);
}

/* ---- The message in flight (C1, H4, R25) ---- */

ZTEST(hio_cloud_spool_export, test_export_other_items_while_send_blocked)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id cur = 0;
	hio_spool_id id = 0;

	start_send_blocked(send_60s, 1, &cur);

	/* The send holds the cloud lock for its transfer, not the spool lock */
	zassert_ok(read_line(NULL, &id));
	zassert_equal(id, id1);
	zassert_str_equal(m_out.buf, VEC_LINE);

	out_reset();
	id = 0;
	zassert_ok(pop_line(&id));
	zassert_equal(id, id1);
	zassert_str_equal(m_out.buf, VEC_LINE);

	/* Only the message in flight */
	zassert_equal(fake_spool_stored(), 1);
	zassert_true(fake_spool_has(cur));

	release_and_join();
	zassert_equal(fake_spool_stored(), 0);
}

ZTEST(hio_cloud_spool_export, test_export_skips_inflight_item)
{
	hio_spool_id cur = 0;
	hio_spool_id id = 0;

	start_send_blocked(send_10s, 1, &cur);

	zassert_equal(read_line(NULL, &id), -ENOENT);
	zassert_equal(id, 0);
	zassert_equal(m_out.calls, 0);
	zassert_true(fake_spool_has(cur));

	release_and_join();
}

ZTEST(hio_cloud_spool_export, test_pop_inflight_oldest_busy)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();
	hio_spool_id id = 0;

	start_drain_blocked(id1);

	zassert_equal(pop_line(&id), -EBUSY);
	zassert_true(hio_cloud_spool_msg_err(-EBUSY));
	zassert_equal(id, id1);
	zassert_equal(m_out.calls, 0);
	zassert_true(fake_spool_has(id1));
	zassert_true(fake_spool_has(id2));

	release_and_join();
}

ZTEST(hio_cloud_spool_export, test_delete_inflight_item_busy)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();

	start_drain_blocked(id1);

	zassert_equal(hio_cloud_spool_delete(id1, WAIT), -EBUSY);
	zassert_true(fake_spool_has(id1));
	zassert_ok(hio_cloud_spool_delete(id2, WAIT));
	zassert_false(fake_spool_has(id2));
	zassert_equal(hio_cloud_spool_delete(id2, WAIT), -ENOENT);

	release_and_join();
	zassert_equal(fake_spool_stored(), 0);
}

ZTEST(hio_cloud_spool_export, test_clear_keeps_inflight_item)
{
	hio_spool_id cur = 0;

	add_vec();
	add_vec();
	start_send_blocked(send_10s, 1, &cur);

	zassert_ok(hio_cloud_spool_clear(WAIT));
	zassert_equal(fake_spool_stored(), 1);
	zassert_true(fake_spool_has(cur));

	/* The send deletes it */
	release_and_join();
	zassert_equal(fake_spool_stored(), 0);
}

/* ---- The message sent but not deleted (BH2) ---- */

ZTEST(hio_cloud_spool_export, test_read_skips_sent_item)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();
	hio_spool_id id = 0;

	set_sent(&id1);

	zassert_ok(read_line(NULL, &id));
	zassert_equal(id, id2);
	zassert_str_equal(m_out.buf, VEC_LINE);

	out_reset();
	zassert_equal(read_line(&id2, &id), -ENOENT);

	zassert_equal(fake_spool_stored(), 2);
	zassert_true(get_sent(&id));
	zassert_equal(id, id1);
}

ZTEST(hio_cloud_spool_export, test_pop_sent_item_deleted_and_next_returned)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();
	hio_spool_id id = 0;

	set_sent(&id1);

	zassert_ok(pop_line(&id));
	zassert_equal(id, id2);
	zassert_str_equal(m_out.buf, VEC_LINE);
	zassert_equal(fake_spool_stored(), 0);
	zassert_false(get_sent(NULL));

	/* -ENOENT of its delete: deleted already */
	id1 = add_vec();
	id2 = add_vec();
	set_sent(&id1);
	fake_spool_fail_next(FAKE_SPOOL_DELETE, -ENOENT);
	out_reset();

	zassert_ok(pop_line(&id));
	zassert_equal(id, id2);
	zassert_false(get_sent(NULL));
	zassert_false(fake_spool_has(id2));
}

ZTEST(hio_cloud_spool_export, test_pop_sent_item_delete_error_busy)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	add_vec();
	set_sent(&id1);
	fake_spool_fail_next(FAKE_SPOOL_DELETE, -EIO);

	zassert_equal(pop_line(&id), -EBUSY);
	zassert_equal(id, id1);
	zassert_equal(m_out.calls, 0);
	zassert_equal(fake_spool_stored(), 2);
	zassert_true(get_sent(&id));
	zassert_equal(id, id1);
}

ZTEST(hio_cloud_spool_export, test_delete_sent_item_clears_slot)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	set_sent(&id1);

	/* A failed delete keeps the mark */
	fake_spool_fail_next(FAKE_SPOOL_DELETE, -EIO);
	zassert_equal(hio_cloud_spool_delete(id1, WAIT), -EIO);
	zassert_true(get_sent(&id));
	zassert_equal(id, id1);

	/* Deleted, but the cloud has it: its line must not be uploaded */
	zassert_equal(hio_cloud_spool_delete(id1, WAIT), -ENOENT);
	zassert_false(get_sent(NULL));
	zassert_equal(fake_spool_stored(), 0);
}

/* M1: the integrator reads X, then a drain sends X and fails to delete it: the
 * delete of the integrator must not report a message to upload */
ZTEST(hio_cloud_spool_export, test_read_drain_delete_sent_enoent)
{
	hio_spool_id x = add_vec();
	hio_spool_id id = 0;

	zassert_ok(read_line(NULL, &id));
	zassert_equal(id, x);

	/* on-failure: the only delete of the send is the one of the drain */
	g_hio_cloud_config.spool_mode = HIO_CLOUD_SPOOL_MODE_ON_FAILURE;
	fake_spool_fail_next(FAKE_SPOOL_DELETE, -EIO);
	zassert_ok(hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10)));
	zassert_equal(g_fake.uplink_count, 2);
	zassert_true(get_sent(&id));
	zassert_equal(id, x);

	zassert_equal(hio_cloud_spool_delete(x, WAIT), -ENOENT);
	zassert_false(fake_spool_has(x));
	zassert_false(get_sent(NULL));
}

/* The integrator reads X while a drain sends it: -EBUSY during the transfer,
 * -ENOENT once the drain deleted it */
ZTEST(hio_cloud_spool_export, test_read_drain_delete_sequence)
{
	hio_spool_id x = add_vec();
	hio_spool_id y = add_vec();
	hio_spool_id id = 0;

	zassert_ok(read_line(NULL, &id));
	zassert_equal(id, x);

	start_drain_blocked(x);
	zassert_equal(hio_cloud_spool_delete(x, WAIT), -EBUSY);
	release_and_join();

	zassert_equal(hio_cloud_spool_delete(x, WAIT), -ENOENT);
	zassert_false(fake_spool_has(y), "the drain sent the next one too");
}

ZTEST(hio_cloud_spool_export, test_clear_clears_sent_slot)
{
	hio_spool_id id1 = add_vec();

	add_vec();
	set_sent(&id1);

	zassert_ok(hio_cloud_spool_clear(WAIT));
	zassert_false(get_sent(NULL));
	zassert_equal(fake_spool_stored(), 0);
}

ZTEST(hio_cloud_spool_export, test_clear_error_keeps_sent_slot)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	add_vec();
	set_sent(&id1);
	fake_spool_fail_next(FAKE_SPOOL_CLEAR_KEEP, -EIO);

	zassert_equal(hio_cloud_spool_clear(WAIT), -EIO);
	zassert_true(get_sent(&id));
	zassert_equal(id, id1);
	zassert_equal(fake_spool_stored(), 2);
}

/* ---- Locks ---- */

ZTEST(hio_cloud_spool_export, test_export_while_cloud_lock_held)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	/* The firmware update holds the cloud lock for its transfer */
	start_blocked(firmware_update, 1);

	zassert_ok(read_line(NULL, &id));
	zassert_equal(id, id1);
	zassert_str_equal(m_out.buf, VEC_LINE);

	zassert_ok(hio_cloud_spool_fake(1, WAIT));
	zassert_equal(fake_spool_stored(), 2);

	out_reset();
	zassert_ok(pop_line(&id));
	zassert_equal(id, id1);
	zassert_ok(hio_cloud_spool_delete(fake_spool_msg(0)->id, WAIT));
	zassert_equal(fake_spool_stored(), 0);

	add_vec();
	zassert_ok(hio_cloud_spool_clear(WAIT));
	zassert_equal(fake_spool_stored(), 0);

	release_and_join();
}

/* BL11: the spool lock held by another thread (it is recursive) */
ZTEST(hio_cloud_spool_export, test_export_spool_lock_timeout)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	hold_spool_lock_start();

	zassert_equal(read_line(NULL, &id), -EAGAIN);
	zassert_equal(pop_line(&id), -EAGAIN);
	zassert_equal(hio_cloud_spool_delete(id1, WAIT), -EAGAIN);
	zassert_equal(hio_cloud_spool_clear(WAIT), -EAGAIN);
	zassert_equal(hio_cloud_spool_fake(1, WAIT), -EAGAIN);

	zassert_equal(id, 0);
	zassert_equal(m_out.calls, 0);
	zassert_equal(g_fake_spool.log[0], '\0', "spool called: %s", g_fake_spool.log);

	hold_spool_lock_end();
	zassert_equal(fake_spool_stored(), 1);
}

/* ---- Test messages ---- */

ZTEST(hio_cloud_spool_export, test_fake_saves_frames)
{
	zassert_ok(hio_cloud_spool_fake(3, WAIT));
	zassert_equal(fake_spool_stored(), 3);

	for (int i = 0; i < 3; i++) {
		const struct fake_spool_msg *msg = fake_spool_msg(i);
		uint8_t frame[HDR_LEN + 16] = {UL_UPLOAD_DATA};

		memset(&frame[HDR_LEN], i, 16);

		zassert_not_null(msg);
		zassert_equal(msg->len, sizeof(frame), "message %d of %zu B", i, msg->len);
		zassert_equal(msg->crc, crc32_ieee(frame, sizeof(frame)), "message %d differs", i);
	}

	zassert_equal(hio_cloud_spool_fake(0, WAIT), -EINVAL);
	zassert_equal(hio_cloud_spool_fake(-1, WAIT), -EINVAL);
	zassert_equal(hio_cloud_spool_fake(101, WAIT), -EINVAL);
	zassert_equal(fake_spool_stored(), 3);
	zassert_str_equal(g_fake_spool.log, "SSS");
}

/* BL4: a thread waiting for the spool lock gets it between the messages */

static int m_fake_saves;
static int m_fake_seen;

/* Takes the spool lock and notes how many messages are stored by then */
static int probe_spool_lock(void *arg)
{
	ARG_UNUSED(arg);

	int ret = hio_cloud_spool_lock(K_SECONDS(5));

	if (ret) {
		return ret;
	}

	m_fake_seen = fake_spool_stored();
	hio_cloud_spool_unlock();

	return 0;
}

/* At the end of the first save, with the spool lock held by
 * hio_cloud_spool_fake(): starts probe_spool_lock(), which waits for it */
static void fake_save_hook(void)
{
	if (++m_fake_saves == 1) {
		helper_start(1, probe_spool_lock, NULL);
		k_sleep(K_MSEC(10));
	}
}

ZTEST(hio_cloud_spool_export, test_fake_lock_per_item)
{
	int ret = INT_MIN;

	m_fake_saves = 0;
	m_fake_seen = -1;
	g_fake_spool.save_hook = fake_save_hook;

	zassert_ok(hio_cloud_spool_fake(3, K_SECONDS(1)));

	zassert_ok(helper_join(1, K_SECONDS(1), &ret));
	zassert_ok(ret);
	/* The lock passed to the waiting thread after the first message */
	zassert_equal(m_fake_seen, 1, "the waiting thread got the lock after %d messages",
		      m_fake_seen);
	zassert_equal(fake_spool_stored(), 3);
}
