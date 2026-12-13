/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* The export transaction of the spool (hio_cloud_spool_tx_*()): the hold of
 * the sends and of the drain, the window of the export, the inactivity
 * timeout (2 s here, see CMakeLists.txt), the disconnect and the clear. Only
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
#include <string.h>

/* Calls of the drain of the spool, counted by hio_cloud.c with CONFIG_ZTEST */
extern int hio_cloud_test_drain_calls;

/* A send of hio_cloud_init() before the end of the preload of the spool
 * (src/main.c) */
extern int g_boot_send_ret;
extern int g_boot_send_uplinks;
extern int g_boot_send_stored;
/* The completion of a commit at the init (src/main.c): the four messages
 * stored before it (the window of the record is the middle two), the record,
 * the state and the result after it */
extern bool g_boot_has[4];
extern bool g_boot_mark_set;
extern enum hio_cloud_spool_tx g_boot_state;
extern int g_boot_result;

/* UL_UPLOAD_DATA and the decoder hash of the test options */
static const uint8_t m_hdr[HDR_LEN] = {0x06, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};

/* Owners of a transaction (ATCI instances) */
static const int m_owner;
static const int m_other;

static enum hio_cloud_spool_mode m_mode;

/* The progress of a delete, recorded by hio_cloud_spool_tx_notify() */
#define NOTIFY_MAX 16

struct notify {
	bool end;
	uint32_t deleted;
	uint32_t total;
	int err;
	int64_t at;
	/* Another thread got the spool lock and the page lock meanwhile (only
	 * with m_notify_probe) */
	bool locks_free;
};

static struct notify m_notify[NOTIFY_MAX];
static int m_notify_n;
static bool m_notify_probe;
/* At the first progress notify: a page of one line from the oldest message,
 * its result */
static bool m_notify_page;
static int m_notify_page_ret;

/* Sleeps in each delete of the fake, and the hook runs at the first one */
static k_timeout_t m_delete_sleep;
static void (*m_delete_hook)(void);
static int m_deletes;

static int probe_line_cb(const char *hex, void *user_data)
{
	return 0;
}

static int probe_end_cb(hio_spool_id id, int err, void *user_data)
{
	return 0;
}

/* Runs a page without waiting (it lists into the identifiers of the pages),
 * which needs only the page lock here; a helper thread entry */
static int probe_page(void *arg)
{
	static const hio_spool_id after = UINT64_MAX - 1;
	hio_spool_id id;

	ARG_UNUSED(arg);

	return hio_cloud_spool_read_page(&after, 1, K_NO_WAIT, K_NO_WAIT, &id, probe_line_cb,
					 probe_end_cb, NULL);
}

/* Takes the spool lock and runs a page without waiting; a helper thread
 * entry */
static int probe_locks(void *arg)
{
	int ret = hio_cloud_spool_lock(K_NO_WAIT);

	ARG_UNUSED(arg);

	if (ret) {
		return ret;
	}

	hio_cloud_spool_unlock();

	return probe_page(NULL);
}

/* Overrides the weak one of hio_cloud_spool.c */
void hio_cloud_spool_tx_notify(bool end, uint32_t deleted, uint32_t total, int err)
{
	int ret = INT_MIN;

	if (m_notify_n >= NOTIFY_MAX) {
		m_notify_n++;
		return;
	}

	struct notify *n = &m_notify[m_notify_n++];

	*n = (struct notify){
		.end = end, .deleted = deleted, .total = total, .err = err, .at = k_uptime_get()};

	if (m_notify_probe) {
		helper_start(1, probe_locks, NULL);
		n->locks_free = !helper_join(1, K_SECONDS(1), &ret) && !ret;
	}

	if (m_notify_page && !end && m_notify_n == 2) {
		hio_spool_id id;

		m_notify_page_ret = hio_cloud_spool_read_page(NULL, 1, K_NO_WAIT, K_NO_WAIT, &id,
							      probe_line_cb, probe_end_cb, NULL);
	}
}

/* mark_set sleeps this long and fails with m_mark_set_err (0: no hook) */
static k_timeout_t m_mark_set_sleep;
static int m_mark_set_err;

/* Listings by the thread of the test (the probes run on a helper thread) */
static int m_lists;
static k_tid_t m_test_thread;

/* The next load begins a transaction of m_owner first */
static bool m_load_begin;
/* The state at the last mark_clear, -1 before any */
static int m_clear_state;

static int delete_hook(enum fake_spool_fn fn, hio_spool_id id)
{
	ARG_UNUSED(id);

	if (fn == FAKE_SPOOL_LIST_AFTER && k_current_get() == m_test_thread) {
		m_lists++;
	}

	if (fn == FAKE_SPOOL_MARK_SET && m_mark_set_err) {
		k_sleep(m_mark_set_sleep);
		return m_mark_set_err;
	}

	if (fn == FAKE_SPOOL_LOAD && m_load_begin) {
		m_load_begin = false;
		zassert_ok(hio_cloud_spool_tx_begin(&m_owner));
	}

	if (fn == FAKE_SPOOL_MARK_CLEAR) {
		m_clear_state = hio_cloud_spool_tx_get(NULL);
	}

	if (fn != FAKE_SPOOL_DELETE) {
		return 0;
	}

	if (!m_deletes++ && m_delete_hook) {
		m_delete_hook();
	}

	if (!K_TIMEOUT_EQ(m_delete_sleep, K_NO_WAIT)) {
		k_sleep(m_delete_sleep);
	}

	return 0;
}

/* The data callback encodes g_payload, the spool callback g_payload2 */
struct ctx {
	int data_calls;
	int spool_calls;
	int spool_ret;
	k_timeout_t data_sleep;
	k_timeout_t spool_sleep;
};

static struct ctx m_ctx;

static int data_cb(zcbor_state_t *zs, void *user_data)
{
	struct ctx *ctx = user_data;

	ctx->data_calls++;
	hio_cloud_cbor_put_raw(zs, g_payload, sizeof(g_payload));

	if (!K_TIMEOUT_EQ(ctx->data_sleep, K_NO_WAIT)) {
		k_sleep(ctx->data_sleep);
	}

	return 0;
}

static int spool_cb(zcbor_state_t *zs, void *user_data)
{
	struct ctx *ctx = user_data;

	ctx->spool_calls++;
	hio_cloud_cbor_put_raw(zs, g_payload2, sizeof(g_payload2));

	if (!K_TIMEOUT_EQ(ctx->spool_sleep, K_NO_WAIT)) {
		k_sleep(ctx->spool_sleep);
	}

	return ctx->spool_ret;
}

static void before(void *fixture)
{
	fake_before(fixture);
	g_fake_spool.size = 10;
	m_mode = g_hio_cloud_config.spool_mode;
	memset(&m_ctx, 0, sizeof(m_ctx));
	hio_cloud_spool_tx_test_set(HIO_CLOUD_SPOOL_TX_IDLE);
	hio_cloud_spool_tx_test_forget();
	m_notify_n = 0;
	m_notify_probe = false;
	m_notify_page = false;
	m_notify_page_ret = INT_MIN;
	m_delete_sleep = K_NO_WAIT;
	m_delete_hook = NULL;
	m_deletes = 0;
	m_mark_set_err = 0;
	m_lists = 0;
	m_test_thread = NULL;
	m_load_begin = false;
	m_clear_state = -1;
	g_fake_spool.id_hook = delete_hook;
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);
	hio_cloud_spool_tx_test_set(HIO_CLOUD_SPOOL_TX_IDLE);

	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT));
	hio_cloud_spool_set_inflight(NULL);
	hio_cloud_spool_set_sent(NULL);
	hio_cloud_spool_unlock();
	g_hio_cloud_config.spool_mode = m_mode;
}

ZTEST_SUITE(hio_cloud_spool_tx, phase_started, NULL, before, after, NULL);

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

static void assert_state(enum hio_cloud_spool_tx state)
{
	enum hio_cloud_spool_tx now = hio_cloud_spool_tx_get(NULL);

	zassert_equal(now, state, "state %d, expected %d", now, state);
}

static void assert_window(hio_spool_id from, hio_spool_id to, uint32_t count)
{
	hio_spool_id f;
	hio_spool_id t;
	uint32_t c;

	hio_cloud_spool_tx_test_window(&f, &t, &c);
	zassert_equal(f, from, "from %llu, expected %llu", f, from);
	zassert_equal(t, to, "to %llu, expected %llu", t, to);
	zassert_equal(c, count, "count %u, expected %u", c, count);
}

/* Puts the transaction into @p state: OPEN through begin */
static void enter_state(enum hio_cloud_spool_tx state)
{
	if (state == HIO_CLOUD_SPOOL_TX_OPEN) {
		zassert_ok(hio_cloud_spool_tx_begin(&m_owner));
	} else {
		hio_cloud_spool_tx_test_set(state);
	}

	assert_state(state);
}

static hio_spool_id add_msg(void)
{
	uint8_t frame[HDR_LEN + 1] = {0x06};
	hio_spool_id id;

	zassert_ok(fake_spool_add(frame, sizeof(frame), FAKE_SPOOL_TS, &id));

	return id;
}

/* The three send functions, 0 to 2 */
static int send_by(int api)
{
	switch (api) {
	case 0:
		return hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10));
	case 1:
		return hio_cloud_send_data_cb(data_cb, &m_ctx, K_SECONDS(10));
	default:
		return hio_cloud_send_data_cb_spool_cb(data_cb, spool_cb, &m_ctx, K_SECONDS(10));
	}
}

/* ---- Hold of the sends ---- */

/* Bar 1: in every state but IDLE, a send through the spool stores its
 * message without a transfer (no drain either), in both modes; each callback
 * runs at most once, and with a spool callback the data callback not at all */
ZTEST(hio_cloud_spool_tx, test_held_send_stores)
{
	static const enum hio_cloud_spool_tx states[] = {
		HIO_CLOUD_SPOOL_TX_OPEN,
		HIO_CLOUD_SPOOL_TX_BOOT,
		HIO_CLOUD_SPOOL_TX_DELETING,
		HIO_CLOUD_SPOOL_TX_ERROR,
	};
	static const enum hio_cloud_spool_mode modes[] = {
		HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD,
		HIO_CLOUD_SPOOL_MODE_ON_FAILURE,
	};

	for (size_t s = 0; s < ARRAY_SIZE(states); s++) {
		for (size_t m = 0; m < ARRAY_SIZE(modes); m++) {
			for (int api = 0; api < 3; api++) {
				fake_spool_reset();
				g_fake_spool.size = 10;
				fake_reset();
				memset(&m_ctx, 0, sizeof(m_ctx));
				hio_cloud_spool_tx_test_set(HIO_CLOUD_SPOOL_TX_IDLE);
				g_hio_cloud_config.spool_mode = modes[m];

				hio_spool_id old = add_msg();

				enter_state(states[s]);

				int drains = hio_cloud_test_drain_calls;

				zassert_equal(send_by(api), HIO_CLOUD_SEND_SPOOLED,
					      "state %d mode %d api %d", states[s], modes[m], api);
				zassert_equal(g_fake.uplink_count, 0, "state %d mode %d api %d",
					      states[s], modes[m], api);
				zassert_equal(hio_cloud_test_drain_calls, drains);
				zassert_equal(fake_spool_stored(), 2);
				zassert_true(fake_spool_has(old));

				if (api == 2) {
					zassert_equal(m_ctx.data_calls, 0, "data_cb in vain");
					zassert_equal(m_ctx.spool_calls, 1);
					assert_stored(1, g_payload2, sizeof(g_payload2));
				} else {
					zassert_equal(m_ctx.data_calls, api == 1 ? 1 : 0);
					zassert_equal(m_ctx.spool_calls, 0);
					assert_stored(1, g_payload, sizeof(g_payload));
				}

				assert_state(states[s]);
			}
		}
	}
}

/* Bar 2: a message the hold cannot store (RTC not set, full spool with
 * drop-new, spool callback error) is sent without the spool, without a
 * drain; each callback runs at most once */
ZTEST(hio_cloud_spool_tx, test_held_unstorable_sent)
{
	static const enum hio_cloud_spool_mode modes[] = {
		HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD,
		HIO_CLOUD_SPOOL_MODE_ON_FAILURE,
	};

	for (size_t m = 0; m < ARRAY_SIZE(modes); m++) {
		for (int why = 0; why < 3; why++) {
			for (int api = 0; api < 3; api++) {
				if (why == 2 && api != 2) {
					continue;
				}

				fake_spool_reset();
				g_fake_spool.size = 10;
				fake_reset();
				memset(&m_ctx, 0, sizeof(m_ctx));
				hio_cloud_spool_tx_test_set(HIO_CLOUD_SPOOL_TX_IDLE);
				g_hio_cloud_config.spool_mode = modes[m];

				hio_spool_id old = add_msg();

				if (why == 0) {
					g_fake_spool.rtc_unset = true;
				} else if (why == 1) {
					g_fake_spool.size = 1;
					g_fake_spool.drop_new = true;
				} else {
					m_ctx.spool_ret = -EIO;
				}

				enter_state(HIO_CLOUD_SPOOL_TX_OPEN);

				int drains = hio_cloud_test_drain_calls;

				zassert_ok(send_by(api), "mode %d why %d api %d", modes[m], why,
					   api);
				zassert_equal(g_fake.uplink_count, 1);
				assert_data_msg_crc(0, g_payload, sizeof(g_payload));
				zassert_equal(hio_cloud_test_drain_calls, drains, "drained");
				zassert_equal(fake_spool_stored(), 1);
				zassert_true(fake_spool_has(old));
				zassert_equal(m_ctx.data_calls, api ? 1 : 0);
				zassert_equal(m_ctx.spool_calls, api == 2 ? 1 : 0);
				assert_state(HIO_CLOUD_SPOOL_TX_OPEN);
				zassert_ok(hio_cloud_spool_tx_rollback(&m_owner));
			}
		}
	}
}

/* A message the hold cannot store is not sent once the deadline passed while
 * the data callback encoded it */
ZTEST(hio_cloud_spool_tx, test_held_unstorable_no_time)
{
	g_fake_spool.rtc_unset = true;
	m_ctx.data_sleep = K_MSEC(200);

	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);

	zassert_equal(hio_cloud_send_data_cb_spool_cb(data_cb, spool_cb, &m_ctx, K_MSEC(100)),
		      -ETIMEDOUT);
	zassert_equal(g_fake.uplink_count, 0);
	zassert_equal(m_ctx.data_calls, 1);
	zassert_equal(m_ctx.spool_calls, 1);

	/* No time left once the store failed: the message to send not encoded
	 * in vain */
	memset(&m_ctx, 0, sizeof(m_ctx));
	m_ctx.spool_sleep = K_MSEC(200);

	zassert_equal(hio_cloud_send_data_cb_spool_cb(data_cb, spool_cb, &m_ctx, K_MSEC(100)),
		      -ETIMEDOUT);
	zassert_equal(g_fake.uplink_count, 0);
	zassert_equal(m_ctx.data_calls, 0);
	zassert_equal(m_ctx.spool_calls, 1);
}

static int send_10s(void *arg)
{
	ARG_UNUSED(arg);

	return hio_cloud_send_data(g_payload2, sizeof(g_payload2), K_SECONDS(10));
}

/* Bar 3: a begin during a send stops its drain before the next message; the
 * message in transfer goes on (an accepted duplicate with the export) */
ZTEST(hio_cloud_spool_tx, test_drain_stops_when_held)
{
	int ret = INT_MIN;

	g_hio_cloud_config.spool_mode = HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD;

	hio_spool_id a = add_msg();
	hio_spool_id b = add_msg();

	/* Before the first drained message: the begin during the transfer of
	 * the message of the send */
	g_fake.uplink_block = 1;
	helper_start(0, send_10s, NULL);
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	fake_release();
	zassert_ok(helper_join(0, K_SECONDS(2), &ret));
	zassert_ok(ret);
	zassert_equal(g_fake.uplink_count, 1);
	zassert_true(fake_spool_has(a));
	zassert_true(fake_spool_has(b));

	/* Between two drained messages */
	zassert_ok(hio_cloud_spool_tx_rollback(&m_owner));
	fake_reset();
	g_fake.uplink_block = 2;
	helper_start(0, send_10s, NULL);
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));
	fake_release();
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	fake_release();
	zassert_ok(helper_join(0, K_SECONDS(2), &ret));
	zassert_ok(ret);
	zassert_equal(g_fake.uplink_count, 2);
	zassert_false(fake_spool_has(a), "the drained message in transfer is deleted");
	zassert_true(fake_spool_has(b));
}

/* A begin while the drain loads a message: the drain stops before its
 * transfer, the message stays stored, not in flight */
ZTEST(hio_cloud_spool_tx, test_drain_held_at_load)
{
	hio_spool_id a = add_msg();

	m_load_begin = true;
	zassert_ok(send_by(0));
	zassert_false(m_load_begin, "no load");
	assert_state(HIO_CLOUD_SPOOL_TX_OPEN);
	zassert_equal(g_fake.uplink_count, 1);
	zassert_true(fake_spool_has(a));

	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT));
	zassert_false(hio_cloud_spool_get_inflight(NULL), "left in flight");
	hio_cloud_spool_unlock();
}

/* Bar 6: after a rollback the sends go out again, with the drain */
ZTEST(hio_cloud_spool_tx, test_rollback_resumes)
{
	g_hio_cloud_config.spool_mode = HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD;

	hio_spool_id a = add_msg();

	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	zassert_equal(send_by(0), HIO_CLOUD_SEND_SPOOLED);
	zassert_ok(hio_cloud_spool_tx_rollback(&m_owner));
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 0, "deleted on rollback");
	zassert_equal(fake_spool_stored(), 2);

	/* The send, then the two stored */
	zassert_ok(send_by(0));
	zassert_equal(g_fake.uplink_count, 3);
	zassert_false(fake_spool_has(a));
	zassert_equal(fake_spool_stored(), 0);

	/* Also in IDLE and BOOT */
	zassert_ok(hio_cloud_spool_tx_rollback(&m_owner));
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	enter_state(HIO_CLOUD_SPOOL_TX_BOOT);
	zassert_ok(hio_cloud_spool_tx_rollback(&m_owner));
	assert_state(HIO_CLOUD_SPOOL_TX_BOOT);
}

/* Bar 6: no rollback after a commit; another owner cannot roll back */
ZTEST(hio_cloud_spool_tx, test_rollback_refused)
{
	enter_state(HIO_CLOUD_SPOOL_TX_DELETING);
	zassert_equal(hio_cloud_spool_tx_rollback(&m_owner), -EPERM);
	assert_state(HIO_CLOUD_SPOOL_TX_DELETING);

	enter_state(HIO_CLOUD_SPOOL_TX_ERROR);
	zassert_equal(hio_cloud_spool_tx_rollback(&m_owner), -EPERM);
	assert_state(HIO_CLOUD_SPOOL_TX_ERROR);

	hio_cloud_spool_tx_test_set(HIO_CLOUD_SPOOL_TX_IDLE);
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	zassert_equal(hio_cloud_spool_tx_rollback(&m_other), -EBUSY);
	assert_state(HIO_CLOUD_SPOOL_TX_OPEN);
}

/* Bar 7: begin only in IDLE, or again by the owner of the open one; a refused
 * one leaves the window of a commit */
ZTEST(hio_cloud_spool_tx, test_begin_refused)
{
	static const enum hio_cloud_spool_tx states[] = {
		HIO_CLOUD_SPOOL_TX_BOOT,
		HIO_CLOUD_SPOOL_TX_DELETING,
		HIO_CLOUD_SPOOL_TX_ERROR,
	};

	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	hio_cloud_spool_tx_exported(&m_owner, NULL, 5, 0);

	for (size_t i = 0; i < ARRAY_SIZE(states); i++) {
		enter_state(states[i]);
		zassert_equal(hio_cloud_spool_tx_begin(&m_owner), -EBUSY);
		assert_state(states[i]);
		assert_window(5, 5, 1);
	}

	hio_cloud_spool_tx_test_set(HIO_CLOUD_SPOOL_TX_IDLE);
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	zassert_equal(hio_cloud_spool_tx_begin(&m_other), -EBUSY);
	zassert_ok(hio_cloud_spool_tx_begin(&m_owner));
	assert_state(HIO_CLOUD_SPOOL_TX_OPEN);
}

/* ---- The window ---- */

/* Bar 5: an arbitrary start, a page continues the window only from within
 * it, a repeated page counts nothing twice, another owner and a closed
 * transaction change nothing, begin empties the window, again by the owner
 * not */
ZTEST(hio_cloud_spool_tx, test_exp_window)
{
	hio_spool_id after;

	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	assert_window(0, 0, 0);

	after = 5;
	hio_cloud_spool_tx_exported(&m_owner, &after, 7, 0);
	assert_window(7, 7, 1);
	hio_cloud_spool_tx_exported(&m_owner, &after, 8, 0);
	assert_window(7, 8, 2);

	/* Not from within the window */
	after = 9;
	hio_cloud_spool_tx_exported(&m_owner, &after, 10, 0);
	assert_window(7, 8, 2);

	/* From its end */
	after = 8;
	hio_cloud_spool_tx_exported(&m_owner, &after, 10, 0);
	assert_window(7, 10, 3);

	/* Repeated from the oldest one: older, then within, then after it */
	hio_cloud_spool_tx_exported(&m_owner, NULL, 3, 0);
	hio_cloud_spool_tx_exported(&m_owner, NULL, 7, 0);
	hio_cloud_spool_tx_exported(&m_owner, NULL, 8, 0);
	hio_cloud_spool_tx_exported(&m_owner, NULL, 10, 0);
	assert_window(7, 10, 3);
	hio_cloud_spool_tx_exported(&m_owner, NULL, 12, 0);
	assert_window(7, 12, 4);

	/* Repeated from within */
	after = 7;
	hio_cloud_spool_tx_exported(&m_owner, &after, 8, 0);
	hio_cloud_spool_tx_exported(&m_owner, &after, 10, 0);
	hio_cloud_spool_tx_exported(&m_owner, &after, 12, 0);
	assert_window(7, 12, 4);

	/* Another owner, also its markers */
	after = 12;
	hio_cloud_spool_tx_exported(&m_other, &after, 13, 0);
	hio_cloud_spool_tx_exported(&m_other, &after, 14, -EBADMSG);
	assert_window(7, 12, 4);

	/* Begin again by the owner */
	zassert_ok(hio_cloud_spool_tx_begin(&m_owner));
	assert_window(7, 12, 4);
	hio_cloud_spool_tx_exported(&m_owner, &after, 13, 0);
	assert_window(7, 13, 5);

	/* A closed transaction */
	zassert_ok(hio_cloud_spool_tx_rollback(&m_owner));
	after = 13;
	hio_cloud_spool_tx_exported(&m_owner, &after, 14, 0);
	assert_window(7, 13, 5);

	/* A new one starts empty */
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	assert_window(0, 0, 0);
	hio_cloud_spool_tx_exported(&m_owner, NULL, 20, 0);
	assert_window(20, 20, 1);
}

/* Bar 5: a marker freezes the window for the rest of the transaction, also
 * one before the first line */
ZTEST(hio_cloud_spool_tx, test_exp_marker)
{
	hio_spool_id after = 5;

	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	hio_cloud_spool_tx_exported(&m_owner, NULL, 5, 0);
	hio_cloud_spool_tx_exported(&m_owner, NULL, 6, -EBADMSG);
	hio_cloud_spool_tx_exported(&m_owner, NULL, 7, 0);
	assert_window(5, 5, 1);

	after = 6;
	hio_cloud_spool_tx_exported(&m_owner, &after, 7, 0);
	zassert_ok(hio_cloud_spool_tx_begin(&m_owner));
	hio_cloud_spool_tx_exported(&m_owner, &after, 7, 0);
	assert_window(5, 5, 1);

	zassert_ok(hio_cloud_spool_tx_rollback(&m_owner));
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	hio_cloud_spool_tx_exported(&m_owner, NULL, 8, -EIO);
	hio_cloud_spool_tx_exported(&m_owner, NULL, 9, 0);
	assert_window(0, 0, 0);
}

/* ---- Inactivity timeout and disconnect ---- */

/* Bar 6: the timeout ends an open transaction, nothing deleted, the sends go
 * on; begin and a page of the owner restart it, of another owner not */
ZTEST(hio_cloud_spool_tx, test_timeout)
{
	hio_spool_id a = add_msg();

	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	k_sleep(K_MSEC(1500));
	assert_state(HIO_CLOUD_SPOOL_TX_OPEN);
	k_sleep(K_MSEC(700));
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 0);
	zassert_true(fake_spool_has(a));

	zassert_ok(send_by(0));
	zassert_equal(g_fake.uplink_count, 2);
	zassert_equal(fake_spool_stored(), 0);

	/* Restarted by a page and by begin of the owner */
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	k_sleep(K_MSEC(1500));
	hio_cloud_spool_tx_touch(&m_owner);
	k_sleep(K_MSEC(1500));
	zassert_ok(hio_cloud_spool_tx_begin(&m_owner));
	k_sleep(K_MSEC(1500));
	assert_state(HIO_CLOUD_SPOOL_TX_OPEN);
	k_sleep(K_MSEC(700));
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);

	/* Not by a page of another owner */
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	k_sleep(K_MSEC(1500));
	hio_cloud_spool_tx_touch(&m_other);
	k_sleep(K_MSEC(700));
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
}

static K_SEM_DEFINE(m_workq_blocked, 0, 1);
static K_SEM_DEFINE(m_workq_release, 0, 1);

static void block_workq(struct k_work *work)
{
	ARG_UNUSED(work);

	k_sem_give(&m_workq_blocked);
	k_sem_take(&m_workq_release, K_SECONDS(5));
}

static K_WORK_DEFINE(m_block_work, block_workq);

/* The timeout already queued when a page restarts it does not end the
 * transaction */
ZTEST(hio_cloud_spool_tx, test_timeout_queued_restarted)
{
	k_sem_reset(&m_workq_blocked);
	k_sem_reset(&m_workq_release);

	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	k_work_submit(&m_block_work);
	zassert_ok(k_sem_take(&m_workq_blocked, K_SECONDS(1)));

	/* Expired: queued behind the blocker */
	k_sleep(K_MSEC(2200));
	hio_cloud_spool_tx_touch(&m_owner);
	k_sem_give(&m_workq_release);
	k_sleep(K_MSEC(100));
	assert_state(HIO_CLOUD_SPOOL_TX_OPEN);

	k_sleep(K_MSEC(2000));
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
}

/* Bar 6: neither the timeout nor the disconnect acts after a commit */
ZTEST(hio_cloud_spool_tx, test_timeout_disconnect_after_commit)
{
	static const enum hio_cloud_spool_tx states[] = {
		HIO_CLOUD_SPOOL_TX_DELETING,
		HIO_CLOUD_SPOOL_TX_ERROR,
	};

	for (size_t i = 0; i < ARRAY_SIZE(states); i++) {
		hio_cloud_spool_tx_test_set(HIO_CLOUD_SPOOL_TX_IDLE);

		/* The timeout scheduled */
		enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
		hio_cloud_spool_tx_test_set(states[i]);

		hio_cloud_spool_tx_disconnected(&m_owner);
		assert_state(states[i]);
		k_sleep(K_MSEC(2200));
		assert_state(states[i]);
	}
}

/* Bar 6: the disconnect of the owner ends an open transaction, nothing
 * deleted, the sends go on; of another one not */
ZTEST(hio_cloud_spool_tx, test_disconnect)
{
	hio_spool_id a = add_msg();

	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	hio_cloud_spool_tx_disconnected(&m_other);
	assert_state(HIO_CLOUD_SPOOL_TX_OPEN);

	hio_cloud_spool_tx_disconnected(&m_owner);
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 0);
	zassert_true(fake_spool_has(a));

	zassert_ok(send_by(0));
	zassert_equal(g_fake.uplink_count, 2);
	zassert_equal(fake_spool_stored(), 0);
}

/* ---- Clear ---- */

/* A clear ends an open transaction, and one after a failed commit with its
 * record; the sends go on */
ZTEST(hio_cloud_spool_tx, test_clear_ends)
{
	add_msg();
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	zassert_ok(hio_cloud_spool_clear(K_NO_WAIT));
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_equal(fake_spool_stored(), 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_MARK_CLEAR], 0, "record not known set");

	add_msg();
	zassert_ok(hio_spool_mark_set(1, 2, 2));
	enter_state(HIO_CLOUD_SPOOL_TX_ERROR);
	zassert_ok(hio_cloud_spool_clear(K_NO_WAIT));
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_equal(fake_spool_stored(), 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_MARK_CLEAR], 1);
	zassert_false(g_fake_spool.mark.set);

	zassert_ok(send_by(0));
	zassert_equal(g_fake.uplink_count, 1);
}

/* A failed clear leaves the transaction; in DELETING and BOOT a clear leaves
 * it too */
ZTEST(hio_cloud_spool_tx, test_clear_keeps)
{
	add_msg();
	enter_state(HIO_CLOUD_SPOOL_TX_ERROR);
	fake_spool_fail_next(FAKE_SPOOL_CLEAR_KEEP, -EIO);
	zassert_equal(hio_cloud_spool_clear(K_NO_WAIT), -EIO);
	assert_state(HIO_CLOUD_SPOOL_TX_ERROR);

	hio_cloud_spool_tx_test_set(HIO_CLOUD_SPOOL_TX_IDLE);
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	fake_spool_fail_next(FAKE_SPOOL_CLEAR_KEEP, -EIO);
	zassert_equal(hio_cloud_spool_clear(K_NO_WAIT), -EIO);
	assert_state(HIO_CLOUD_SPOOL_TX_OPEN);

	static const enum hio_cloud_spool_tx states[] = {
		HIO_CLOUD_SPOOL_TX_DELETING,
		HIO_CLOUD_SPOOL_TX_BOOT,
	};

	for (size_t i = 0; i < ARRAY_SIZE(states); i++) {
		enter_state(states[i]);
		zassert_ok(hio_cloud_spool_clear(K_NO_WAIT));
		assert_state(states[i]);
	}

	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_MARK_CLEAR], 0);
}

/* A clear in ERROR whose record is not cleared fails: ERROR stays (held, the
 * record kept); the record is cleared in DELETING; a clear again ends it */
ZTEST(hio_cloud_spool_tx, test_clear_record_error)
{
	add_msg();
	zassert_ok(hio_spool_mark_set(1, 2, 2));
	enter_state(HIO_CLOUD_SPOOL_TX_ERROR);
	fake_spool_fail_next(FAKE_SPOOL_MARK_CLEAR, -EIO);
	zassert_equal(hio_cloud_spool_clear(K_NO_WAIT), -EIO);
	zassert_equal(m_clear_state, HIO_CLOUD_SPOOL_TX_DELETING);
	assert_state(HIO_CLOUD_SPOOL_TX_ERROR);
	zassert_true(g_fake_spool.mark.set);
	zassert_equal(fake_spool_stored(), 0);
	zassert_equal(send_by(0), HIO_CLOUD_SEND_SPOOLED);

	m_clear_state = -1;
	zassert_ok(hio_cloud_spool_clear(K_NO_WAIT));
	zassert_equal(m_clear_state, HIO_CLOUD_SPOOL_TX_DELETING);
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_false(g_fake_spool.mark.set);
}

/* ---- The init ---- */

/* Bar 11: a send between hio_cloud_init() and the end of the preload of the
 * spool only stores its message (with the spool active at the init) */
ZTEST(hio_cloud_spool_tx, test_boot_send_stored)
{
	if (TEST_SPOOL_INIT_SIZE == 0) {
		ztest_test_skip();
	}

	zassert_equal(g_boot_send_ret, HIO_CLOUD_SEND_SPOOLED);
	zassert_equal(g_boot_send_uplinks, 0);
	zassert_equal(g_boot_send_stored, 1);
}

/* hio_cloud_init() holds from IDLE, ends an open transaction and leaves a
 * committed one; the end of the preload releases only BOOT */
ZTEST(hio_cloud_spool_tx, test_boot_transitions)
{
	hio_cloud_spool_tx_boot();
	assert_state(HIO_CLOUD_SPOOL_TX_BOOT);
	hio_cloud_spool_tx_boot_done();
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);

	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	hio_cloud_spool_tx_boot();
	assert_state(HIO_CLOUD_SPOOL_TX_BOOT);

	static const enum hio_cloud_spool_tx states[] = {
		HIO_CLOUD_SPOOL_TX_DELETING,
		HIO_CLOUD_SPOOL_TX_ERROR,
	};

	for (size_t i = 0; i < ARRAY_SIZE(states); i++) {
		enter_state(states[i]);
		hio_cloud_spool_tx_boot();
		assert_state(states[i]);
		hio_cloud_spool_tx_boot_done();
		assert_state(states[i]);
	}

	hio_cloud_spool_tx_test_set(HIO_CLOUD_SPOOL_TX_IDLE);
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	hio_cloud_spool_tx_boot_done();
	assert_state(HIO_CLOUD_SPOOL_TX_OPEN);
}

/* ---- Commit ---- */

static void assert_notify(int idx, bool end, uint32_t deleted, uint32_t total, int err)
{
	zassert_true(idx < m_notify_n, "notify %d missing", idx);

	const struct notify *n = &m_notify[idx];

	zassert_equal(n->end, end, "notify %d end %d", idx, n->end);
	zassert_equal(n->deleted, deleted, "notify %d deleted %u", idx, n->deleted);
	if (!end) {
		zassert_equal(n->total, total, "notify %d total %u", idx, n->total);
	}
	zassert_equal(n->err, err, "notify %d err %d", idx, n->err);
}

static void assert_result(int expected)
{
	int result;

	hio_cloud_spool_tx_get(&result);
	zassert_equal(result, expected, "result %d, expected %d", result, expected);
}

/* Opens a transaction of m_owner whose window is ids[first..last], continued
 * from ids[first - 1] (from the oldest one for first 0) */
static void export_window(const hio_spool_id *ids, int first, int last)
{
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);

	for (int i = first; i <= last; i++) {
		hio_cloud_spool_tx_exported(&m_owner, first ? &ids[first - 1] : NULL, ids[i], 0);
	}

	assert_window(ids[first], ids[last], last - first + 1);
}

static void set_marks(const hio_spool_id *inflight, const hio_spool_id *sent)
{
	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT));
	hio_cloud_spool_set_inflight(inflight);
	hio_cloud_spool_set_sent(sent);
	hio_cloud_spool_unlock();
}

static bool m_page_lock_held;

/* At the first delete: whether another thread gets the page lock */
static void check_page_lock(void)
{
	int ret = INT_MIN;

	helper_start(1, probe_page, NULL);
	zassert_ok(helper_join(1, K_SECONDS(1), &ret));
	m_page_lock_held = ret == -EAGAIN;
}

/* Bar 4, 9, 12: the commit stores the record of the window, then its delete
 * deletes exactly the window: not the message before it nor after it, not
 * the one in flight, the one sent but not deleted too; the record is cleared,
 * the progress reported with no lock held, the result kept */
ZTEST(hio_cloud_spool_tx, test_commit_deletes_window)
{
	hio_spool_id ids[6];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_msg();
	}

	export_window(ids, 1, 4);
	set_marks(&ids[2], &ids[3]);

	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));
	assert_state(HIO_CLOUD_SPOOL_TX_DELETING);
	zassert_true(g_fake_spool.mark.set);
	zassert_equal(g_fake_spool.mark.from, ids[1]);
	zassert_equal(g_fake_spool.mark.to, ids[4]);
	zassert_equal(g_fake_spool.mark.count, 4);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 0, "deleted before the OK");

	m_notify_probe = true;
	m_page_lock_held = false;
	m_delete_hook = check_page_lock;
	hio_cloud_spool_tx_run();

	zassert_true(m_page_lock_held, "deleted without the page lock");
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_true(fake_spool_has(ids[0]));
	zassert_false(fake_spool_has(ids[1]));
	zassert_true(fake_spool_has(ids[2]), "the message in flight deleted");
	zassert_false(fake_spool_has(ids[3]));
	zassert_false(fake_spool_has(ids[4]));
	zassert_true(fake_spool_has(ids[5]));
	zassert_false(g_fake_spool.mark.set, "record not cleared");

	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT));
	zassert_false(hio_cloud_spool_get_sent(NULL), "sent mark left");
	hio_cloud_spool_unlock();

	/* The sent message reached the cloud: not counted */
	zassert_equal(m_notify_n, 2);
	assert_notify(0, false, 0, 4, 0);
	assert_notify(1, true, 2, 0, 0);
	zassert_true(m_notify[0].locks_free, "a lock held at the notify");
	zassert_true(m_notify[1].locks_free, "a lock held at the notify");
	assert_result(2);

	/* Nothing more to run */
	hio_cloud_spool_tx_run();
	zassert_equal(m_notify_n, 2);
}

/* Bar 5: a commit without an export ends at once, nothing deleted, no
 * record; a marker freezes the window, the commit deletes only before it */
ZTEST(hio_cloud_spool_tx, test_commit_empty_and_marker)
{
	hio_spool_id ids[3];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_msg();
	}

	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));
	hio_cloud_spool_tx_run();
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_equal(fake_spool_stored(), 3);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_MARK_SET], 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_MARK_CLEAR], 0);
	zassert_equal(m_notify_n, 1);
	assert_notify(0, true, 0, 0, 0);
	assert_result(0);

	m_notify_n = 0;
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	hio_cloud_spool_tx_exported(&m_owner, NULL, ids[0], 0);
	hio_cloud_spool_tx_exported(&m_owner, NULL, ids[1], -EBADMSG);
	hio_cloud_spool_tx_exported(&m_owner, NULL, ids[2], 0);
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));
	hio_cloud_spool_tx_run();
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_false(fake_spool_has(ids[0]));
	zassert_true(fake_spool_has(ids[1]));
	zassert_true(fake_spool_has(ids[2]));
	assert_notify(0, false, 0, 1, 0);
	assert_notify(1, true, 1, 0, 0);
	assert_result(1);
}

/* Bar 7: no commit without an open transaction (or one after a failed
 * delete), nor by another owner */
ZTEST(hio_cloud_spool_tx, test_commit_refused)
{
	static const enum hio_cloud_spool_tx states[] = {
		HIO_CLOUD_SPOOL_TX_IDLE,
		HIO_CLOUD_SPOOL_TX_BOOT,
		HIO_CLOUD_SPOOL_TX_DELETING,
	};
	hio_spool_id id = add_msg();

	for (size_t i = 0; i < ARRAY_SIZE(states); i++) {
		enter_state(states[i]);
		zassert_equal(hio_cloud_spool_tx_commit(&m_owner), -ENOENT);
		assert_state(states[i]);
	}

	hio_cloud_spool_tx_test_set(HIO_CLOUD_SPOOL_TX_IDLE);
	export_window(&id, 0, 0);
	zassert_equal(hio_cloud_spool_tx_commit(&m_other), -EBUSY);
	assert_state(HIO_CLOUD_SPOOL_TX_OPEN);

	/* After a timeout */
	k_sleep(K_MSEC(2200));
	zassert_equal(hio_cloud_spool_tx_commit(&m_owner), -ENOENT);
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);

	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_MARK_SET], 0);
	zassert_true(fake_spool_has(id));
}

static void check_record_set(void)
{
	zassert_true(g_fake_spool.mark.set, "deleted before the record");
}

/* Bar 9: the record is stored before the first delete; a record not stored
 * fails the commit, which leaves the transaction open with its timeout */
ZTEST(hio_cloud_spool_tx, test_commit_record)
{
	hio_spool_id id = add_msg();

	export_window(&id, 0, 0);
	fake_spool_fail_next(FAKE_SPOOL_MARK_SET, -EIO);
	zassert_equal(hio_cloud_spool_tx_commit(&m_owner), -EIO);
	assert_state(HIO_CLOUD_SPOOL_TX_OPEN);
	hio_cloud_spool_tx_run();
	zassert_true(fake_spool_has(id));
	zassert_equal(m_notify_n, 0);

	/* The timeout ends it */
	k_sleep(K_MSEC(2200));
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);

	/* The timeout due while the record is stored */
	export_window(&id, 0, 0);
	m_mark_set_err = -EIO;
	m_mark_set_sleep = K_MSEC(2200);
	zassert_equal(hio_cloud_spool_tx_commit(&m_owner), -EIO);
	assert_state(HIO_CLOUD_SPOOL_TX_OPEN);
	k_sleep(K_MSEC(1500));
	assert_state(HIO_CLOUD_SPOOL_TX_OPEN);
	k_sleep(K_MSEC(700));
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	m_mark_set_err = 0;

	m_delete_hook = check_record_set;
	export_window(&id, 0, 0);
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));
	hio_cloud_spool_tx_run();
	zassert_false(fake_spool_has(id));
	zassert_equal(m_deletes, 1);
}

/* A failed set that stored the record all the same: the commit succeeds */
ZTEST(hio_cloud_spool_tx, test_commit_record_stored)
{
	hio_spool_id ids[2];

	ids[0] = add_msg();
	ids[1] = add_msg();

	export_window(ids, 0, 1);
	g_fake_spool.mark_set_stored_err = -EIO;
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));
	assert_state(HIO_CLOUD_SPOOL_TX_DELETING);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_MARK_GET], 1);
	zassert_equal(fake_spool_stored(), 2, "deleted before the OK");

	hio_cloud_spool_tx_run();
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	assert_result(2);
	zassert_equal(fake_spool_stored(), 0);
	zassert_false(g_fake_spool.mark.set);
}

/* A failed set with no record read again, or another one (each differs from
 * the window in one field): OPEN again with the error, nothing deleted */
ZTEST(hio_cloud_spool_tx, test_commit_record_other)
{
	hio_spool_id ids[2];

	ids[0] = add_msg();
	ids[1] = add_msg();

	const struct {
		hio_spool_id from;
		hio_spool_id to;
		uint32_t count;
	} others[] = {
		{ids[0] + 100, ids[1], 2},
		{ids[0], ids[1] + 100, 2},
		{ids[0], ids[1], 3},
	};

	export_window(ids, 0, 1);

	for (size_t i = 0; i <= ARRAY_SIZE(others); i++) {
		g_fake_spool.mark.set = i < ARRAY_SIZE(others);
		if (g_fake_spool.mark.set) {
			g_fake_spool.mark.from = others[i].from;
			g_fake_spool.mark.to = others[i].to;
			g_fake_spool.mark.count = others[i].count;
		}

		fake_spool_fail_next(FAKE_SPOOL_MARK_SET, -EIO);
		zassert_equal(hio_cloud_spool_tx_commit(&m_owner), -EIO, "record %zu", i);
		assert_state(HIO_CLOUD_SPOOL_TX_OPEN);
		assert_result(0);
	}

	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_MARK_GET], ARRAY_SIZE(others) + 1);
	hio_cloud_spool_tx_run();
	zassert_equal(fake_spool_stored(), 2);
	zassert_equal(m_notify_n, 0);
}

/* A failed set whose record cannot be read: ERROR with the error of the set,
 * held, no timeout; a commit again (of any instance) deletes the window */
ZTEST(hio_cloud_spool_tx, test_commit_record_unknown)
{
	hio_spool_id ids[2];

	ids[0] = add_msg();
	ids[1] = add_msg();

	export_window(ids, 0, 1);
	fake_spool_fail_next(FAKE_SPOOL_MARK_SET, -EIO);
	fake_spool_fail_next(FAKE_SPOOL_MARK_GET, -EBADF);
	zassert_equal(hio_cloud_spool_tx_commit(&m_owner), -EIO);
	assert_state(HIO_CLOUD_SPOOL_TX_ERROR);
	assert_result(-EIO);
	zassert_equal(fake_spool_stored(), 2);
	zassert_equal(m_notify_n, 0);

	k_sleep(K_MSEC(2200));
	assert_state(HIO_CLOUD_SPOOL_TX_ERROR);
	zassert_equal(send_by(0), HIO_CLOUD_SEND_SPOOLED);

	zassert_ok(hio_cloud_spool_tx_commit(&m_other));
	hio_cloud_spool_tx_run();
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	assert_result(2);
	zassert_false(fake_spool_has(ids[0]));
	zassert_false(fake_spool_has(ids[1]));
	zassert_equal(fake_spool_stored(), 1, "the message of the send");
	zassert_false(g_fake_spool.mark.set);
}

/* The delete deletes the window of the commit, whatever a late call of the
 * owner (one that checked OPEN before the commit) does to the window after
 * it; so does a commit again after ERROR */
ZTEST(hio_cloud_spool_tx, test_commit_window_kept)
{
	hio_spool_id ids[3];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_msg();
	}

	export_window(ids, 0, 0);
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));

	/* The late calls, as if still OPEN */
	hio_cloud_spool_tx_test_set(HIO_CLOUD_SPOOL_TX_OPEN);
	hio_cloud_spool_tx_exported(&m_owner, &ids[0], ids[1], 0);
	hio_cloud_spool_tx_exported(&m_owner, &ids[1], ids[2], 0);
	assert_window(ids[0], ids[2], 3);
	hio_cloud_spool_tx_test_set(HIO_CLOUD_SPOOL_TX_DELETING);

	fake_spool_fail_next(FAKE_SPOOL_MARK_CLEAR, -EIO);
	hio_cloud_spool_tx_run();
	assert_state(HIO_CLOUD_SPOOL_TX_ERROR);
	zassert_false(fake_spool_has(ids[0]));
	zassert_true(fake_spool_has(ids[1]));
	zassert_true(fake_spool_has(ids[2]));

	/* A commit again: the window of the commit, its record cleared */
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));
	hio_cloud_spool_tx_run();
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	assert_result(0);
	zassert_true(fake_spool_has(ids[1]));
	zassert_true(fake_spool_has(ids[2]));
	zassert_false(g_fake_spool.mark.set);
}

/* Bar 8, 12: a failed delete leaves ERROR: held, the record kept; another
 * commit (of any instance) finishes it; also a record not cleared */
ZTEST(hio_cloud_spool_tx, test_commit_delete_error)
{
	hio_spool_id ids[3];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_msg();
	}

	export_window(ids, 0, 2);
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));
	fake_spool_fail_next(FAKE_SPOOL_DELETE, -EIO);
	hio_cloud_spool_tx_run();

	assert_state(HIO_CLOUD_SPOOL_TX_ERROR);
	assert_result(-EIO);
	assert_notify(1, true, 0, 0, -EIO);
	zassert_true(g_fake_spool.mark.set);
	zassert_equal(fake_spool_stored(), 3);

	/* Held; no rollback nor begin */
	zassert_equal(send_by(0), HIO_CLOUD_SEND_SPOOLED);
	zassert_equal(g_fake.uplink_count, 0);
	zassert_equal(hio_cloud_spool_tx_rollback(&m_owner), -EPERM);
	zassert_equal(hio_cloud_spool_tx_begin(&m_owner), -EBUSY);

	/* The record not cleared after the delete */
	m_notify_n = 0;
	zassert_ok(hio_cloud_spool_tx_commit(&m_other));
	assert_state(HIO_CLOUD_SPOOL_TX_DELETING);
	fake_spool_fail_next(FAKE_SPOOL_MARK_CLEAR, -EIO);
	hio_cloud_spool_tx_run();
	assert_state(HIO_CLOUD_SPOOL_TX_ERROR);
	assert_result(-EIO);
	assert_notify(1, true, 3, 0, -EIO);
	zassert_equal(fake_spool_stored(), 1, "the window not deleted");
	zassert_true(fake_spool_has(ids[2] + 1));

	m_notify_n = 0;
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));
	hio_cloud_spool_tx_run();
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	assert_result(0);
	assert_notify(0, false, 0, 3, 0);
	assert_notify(1, true, 0, 0, 0);
	zassert_false(g_fake_spool.mark.set);

	/* The sends go on */
	zassert_ok(send_by(0));
	zassert_equal(fake_spool_stored(), 0);
}

/* Clear in ERROR: IDLE, the record cleared, the sends go on */
ZTEST(hio_cloud_spool_tx, test_clear_after_delete_error)
{
	hio_spool_id id = add_msg();

	export_window(&id, 0, 0);
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));
	fake_spool_fail_next(FAKE_SPOOL_DELETE, -EIO);
	hio_cloud_spool_tx_run();
	assert_state(HIO_CLOUD_SPOOL_TX_ERROR);

	zassert_ok(hio_cloud_spool_clear(K_NO_WAIT));
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_false(g_fake_spool.mark.set);
	zassert_equal(fake_spool_stored(), 0);

	zassert_ok(send_by(0));
	zassert_equal(g_fake.uplink_count, 1);
}

static void disconnect_owner(void)
{
	hio_cloud_spool_tx_disconnected(&m_owner);
	zassert_equal(hio_cloud_spool_tx_rollback(&m_owner), -EPERM);
	assert_state(HIO_CLOUD_SPOOL_TX_DELETING);
}

/* Bar 6: the disconnect during the delete does not stop it */
ZTEST(hio_cloud_spool_tx, test_disconnect_while_deleting)
{
	hio_spool_id ids[3];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_msg();
	}

	export_window(ids, 0, 2);
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));
	m_delete_hook = disconnect_owner;
	hio_cloud_spool_tx_run();

	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_equal(fake_spool_stored(), 0);
	assert_result(3);
}

/* Bar 14: the progress at the start (0 of the total), then at most every
 * 2 s, checked after each message, never going down, and the end last; the
 * delete goes on after a page listed meanwhile */
ZTEST(hio_cloud_spool_tx, test_commit_progress)
{
	hio_spool_id ids[FAKE_SPOOL_SLOTS];

	g_fake_spool.size = FAKE_SPOOL_SLOTS;

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_msg();
	}

	export_window(ids, 0, ARRAY_SIZE(ids) - 1);
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));

	m_notify_probe = true;
	m_delete_sleep = K_MSEC(700);
	m_test_thread = k_current_get();

	int64_t start = k_uptime_get();

	hio_cloud_spool_tx_run();

	zassert_equal(fake_spool_stored(), 0);
	zassert_true(m_notify_n >= 4, "%d notifies", m_notify_n);
	/* One listing, and one more after each progress notify only */
	zassert_true(m_lists <= m_notify_n - 1, "%d listings for %d notifies", m_lists, m_notify_n);
	zassert_true(m_notify_n <= NOTIFY_MAX);
	assert_notify(0, false, 0, ARRAY_SIZE(ids), 0);
	zassert_true(m_notify[0].at - start < 100, "first notify after %lld ms",
		     m_notify[0].at - start);
	assert_notify(m_notify_n - 1, true, ARRAY_SIZE(ids), 0, 0);

	for (int i = 1; i < m_notify_n - 1; i++) {
		int64_t gap = m_notify[i].at - m_notify[i - 1].at;

		zassert_false(m_notify[i].end);
		zassert_equal(m_notify[i].total, ARRAY_SIZE(ids));
		zassert_true(m_notify[i].deleted >= m_notify[i - 1].deleted);
		zassert_true(gap >= 2000, "notify %d after %lld ms", i, gap);
		/* After the first message past the period, which takes 700 ms */
		zassert_true(gap < 2000 + 800, "notify %d after %lld ms", i, gap);
		zassert_true(m_notify[i].locks_free, "a lock held at notify %d", i);
	}
}

/* Efficiency of the delete: after a notify it goes on with its listing while
 * no other page listed, and it ends with the last message of the window, so
 * one listing deletes a window up to the newest message with two notifies on
 * the way (the second one after that last message) */
ZTEST(hio_cloud_spool_tx, test_commit_resumes_listing)
{
	hio_spool_id ids[6];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_msg();
	}

	export_window(ids, 0, ARRAY_SIZE(ids) - 1);
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));

	m_delete_sleep = K_MSEC(700);
	m_test_thread = k_current_get();
	hio_cloud_spool_tx_run();

	zassert_equal(fake_spool_stored(), 0);
	zassert_equal(m_notify_n, 4);
	assert_notify(1, false, 3, ARRAY_SIZE(ids), 0);
	assert_notify(2, false, ARRAY_SIZE(ids), ARRAY_SIZE(ids), 0);
	assert_notify(3, true, ARRAY_SIZE(ids), 0, 0);
	zassert_equal(m_lists, 1, "%d listings", m_lists);
}

/* Bar 4: the last message of the window gone before the delete (sent and
 * deleted meanwhile): the delete stops at the end of the window all the
 * same, the message after it stays */
ZTEST(hio_cloud_spool_tx, test_commit_window_end_gone)
{
	hio_spool_id ids[4];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_msg();
	}

	export_window(ids, 0, 2);
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));
	zassert_ok(hio_cloud_spool_delete(ids[2], K_NO_WAIT));

	hio_cloud_spool_tx_run();

	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_false(fake_spool_has(ids[0]));
	zassert_false(fake_spool_has(ids[1]));
	zassert_true(fake_spool_has(ids[3]), "a message after the window deleted");
	assert_result(2);
}

/* A page that lists a few messages during a notify, into the identifiers
 * the delete goes on with: its short listing is not the end of the spool,
 * the delete goes on to the end of the window */
ZTEST(hio_cloud_spool_tx, test_commit_short_page_meanwhile)
{
	hio_spool_id ids[6];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_msg();
	}

	export_window(ids, 0, ARRAY_SIZE(ids) - 1);
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));

	m_delete_sleep = K_MSEC(700);
	m_notify_page = true;
	hio_cloud_spool_tx_run();

	zassert_ok(m_notify_page_ret);
	zassert_equal(fake_spool_stored(), 0);
	assert_result(ARRAY_SIZE(ids));
}

/* The deletes so far when a page waiting for the page lock got it */
static int m_deletes_at_page;

static int wait_page(void *arg)
{
	static const hio_spool_id after = UINT64_MAX - 1;
	hio_spool_id id;
	int ret;

	ARG_UNUSED(arg);

	ret = hio_cloud_spool_read_page(&after, 1, K_SECONDS(5), K_NO_WAIT, &id, probe_line_cb,
					probe_end_cb, NULL);
	m_deletes_at_page = m_deletes;

	return ret;
}

static void start_wait_page(void)
{
	helper_start(1, wait_page, NULL);
}

/* The delete keeps the page lock from message to message until a notify is
 * due: a page waiting for it gets it after the last message */
ZTEST(hio_cloud_spool_tx, test_commit_keeps_page_lock)
{
	hio_spool_id ids[4];
	int ret = INT_MIN;

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_msg();
	}

	export_window(ids, 0, ARRAY_SIZE(ids) - 1);
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));

	m_delete_sleep = K_MSEC(100);
	m_delete_hook = start_wait_page;
	hio_cloud_spool_tx_run();

	zassert_ok(helper_join(1, K_SECONDS(5), &ret));
	zassert_ok(ret);
	zassert_equal(m_deletes_at_page, ARRAY_SIZE(ids), "the page lock released after %d",
		      m_deletes_at_page);
	zassert_equal(m_notify_n, 2);
}

/* The delete after a commit cannot run (no deferred call): ERROR with the
 * error, nothing deleted, the record kept; a commit again deletes the window */
ZTEST(hio_cloud_spool_tx, test_commit_not_run)
{
	hio_spool_id ids[2];

	ids[0] = add_msg();
	ids[1] = add_msg();

	export_window(ids, 0, 1);
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));
	hio_cloud_spool_tx_failed(-EBUSY);

	assert_state(HIO_CLOUD_SPOOL_TX_ERROR);
	assert_result(-EBUSY);
	zassert_true(g_fake_spool.mark.set);
	zassert_equal(fake_spool_stored(), 2);

	/* Only in DELETING */
	hio_cloud_spool_tx_failed(-EIO);
	assert_result(-EBUSY);

	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));
	hio_cloud_spool_tx_run();

	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	assert_result(2);
	zassert_equal(fake_spool_stored(), 0);
	zassert_false(g_fake_spool.mark.set);

	hio_cloud_spool_tx_failed(-EIO);
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
}

/* ---- Completion at the boot ---- */

/* Bar 10: a record found at the boot: its window is deleted, the message
 * before it and after it stay, the record is cleared, IDLE */
ZTEST(hio_cloud_spool_tx, test_boot_completes)
{
	hio_spool_id ids[5];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_msg();
	}

	zassert_ok(hio_spool_mark_set(ids[1], ids[3], 3));
	enter_state(HIO_CLOUD_SPOOL_TX_BOOT);
	hio_cloud_spool_tx_boot_done();

	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_true(fake_spool_has(ids[0]));
	zassert_false(fake_spool_has(ids[1]));
	zassert_false(fake_spool_has(ids[2]));
	zassert_false(fake_spool_has(ids[3]));
	zassert_true(fake_spool_has(ids[4]));
	zassert_false(g_fake_spool.mark.set);
	assert_notify(0, false, 0, 3, 0);
	assert_notify(1, true, 3, 0, 0);
	assert_result(3);
}

/* Bar 10: no record, or one that cannot be read: IDLE, nothing deleted, the
 * record left alone */
ZTEST(hio_cloud_spool_tx, test_boot_no_record)
{
	static const int errs[] = {0, -ENODEV, -EIO};

	add_msg();

	for (size_t i = 0; i < ARRAY_SIZE(errs); i++) {
		enter_state(HIO_CLOUD_SPOOL_TX_BOOT);
		if (errs[i]) {
			zassert_ok(hio_spool_mark_set(1, 100, 1));
			fake_spool_fail_next(FAKE_SPOOL_MARK_GET, errs[i]);
		}

		hio_cloud_spool_tx_boot_done();

		assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	}

	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_MARK_GET], 3);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_MARK_CLEAR], 0);
	zassert_equal(m_notify_n, 0);
}

/* Bar 10: a failed delete at the boot: IDLE (the sends go on), the record
 * stays for the next boot */
ZTEST(hio_cloud_spool_tx, test_boot_delete_error)
{
	hio_spool_id id = add_msg();

	zassert_ok(hio_spool_mark_set(id, id, 1));
	enter_state(HIO_CLOUD_SPOOL_TX_BOOT);
	fake_spool_fail_next(FAKE_SPOOL_DELETE, -EIO);
	hio_cloud_spool_tx_boot_done();

	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_true(g_fake_spool.mark.set);
	zassert_true(fake_spool_has(id));
	assert_notify(1, true, 0, 0, -EIO);
	assert_result(-EIO);

	/* The next boot */
	m_notify_n = 0;
	enter_state(HIO_CLOUD_SPOOL_TX_BOOT);
	hio_cloud_spool_tx_boot_done();
	assert_state(HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_false(g_fake_spool.mark.set);
	zassert_false(fake_spool_has(id));
}

/* A commit before the init: its own delete finishes it, not the boot */
ZTEST(hio_cloud_spool_tx, test_boot_after_commit)
{
	hio_spool_id id = add_msg();

	zassert_ok(hio_spool_mark_set(id, id, 1));
	enter_state(HIO_CLOUD_SPOOL_TX_DELETING);
	hio_cloud_spool_tx_boot_done();

	assert_state(HIO_CLOUD_SPOOL_TX_DELETING);
	zassert_true(fake_spool_has(id));
	zassert_true(g_fake_spool.mark.set);
}

/* Bar 10, 11: at the init (src/main.c), the record of a window of two of
 * four messages and a send before the preload: the window is deleted, the
 * others stay, the record is cleared; also with the spool disabled (size 0,
 * nothing stored by the send then) */
ZTEST(hio_cloud_spool_tx, test_boot_completion_at_init)
{
	zassert_true(g_boot_has[0]);
	zassert_false(g_boot_has[1]);
	zassert_false(g_boot_has[2]);
	zassert_true(g_boot_has[3]);
	zassert_false(g_boot_mark_set);
	zassert_equal(g_boot_state, HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_equal(g_boot_result, 2);
}

/* ---- The snapshot of AT$SPOOL? ---- */

static void assert_info(enum hio_cloud_spool_tx state, uint32_t count, hio_spool_id first,
			hio_spool_id last, bool frozen, uint32_t deleted, int err)
{
	struct hio_cloud_spool_tx_info info;

	/* Not zeroed: every field is set */
	memset(&info, 0xff, sizeof(info));
	hio_cloud_spool_tx_info_get(&info);

	zassert_equal(info.state, state, "state %d, expected %d", info.state, state);
	zassert_equal(info.count, count, "count %u, expected %u", info.count, count);
	zassert_equal(info.first, first, "first %llu, expected %llu", info.first, first);
	zassert_equal(info.last, last, "last %llu, expected %llu", info.last, last);
	zassert_equal(info.frozen, frozen, "frozen %d", info.frozen);
	zassert_equal(info.deleted, deleted, "deleted %u, expected %u", info.deleted, deleted);
	zassert_equal(info.err, err, "err %d, expected %d", info.err, err);
}

/* The info seen by each delete (before it), and the error of the delete
 * number m_info_fail (-1: none) */
#define INFO_MAX 8
static struct hio_cloud_spool_tx_info m_info[INFO_MAX];
static int m_info_fail;

static int info_hook(enum fake_spool_fn fn, hio_spool_id id)
{
	if (fn == FAKE_SPOOL_DELETE && m_deletes < INFO_MAX) {
		hio_cloud_spool_tx_info_get(&m_info[m_deletes]);

		if (m_deletes == m_info_fail) {
			m_deletes++;
			return -EIO;
		}
	}

	return delete_hook(fn, id);
}

/* Idle without a commit since the boot, BOOT, and OPEN with an empty window,
 * with a window, and frozen by a marker (a rollback ends it: IDLE shows no
 * window of the export) */
ZTEST(hio_cloud_spool_tx, test_info_idle_boot_open)
{
	hio_spool_id ids[3];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_msg();
	}

	assert_info(HIO_CLOUD_SPOOL_TX_IDLE, 0, 0, 0, false, 0, 0);

	enter_state(HIO_CLOUD_SPOOL_TX_BOOT);
	assert_info(HIO_CLOUD_SPOOL_TX_BOOT, 0, 0, 0, false, 0, 0);
	hio_cloud_spool_tx_test_set(HIO_CLOUD_SPOOL_TX_IDLE);

	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	assert_info(HIO_CLOUD_SPOOL_TX_OPEN, 0, 0, 0, false, 0, 0);

	hio_cloud_spool_tx_exported(&m_owner, NULL, ids[0], 0);
	assert_info(HIO_CLOUD_SPOOL_TX_OPEN, 1, ids[0], ids[0], false, 0, 0);

	hio_cloud_spool_tx_exported(&m_owner, NULL, ids[1], 0);
	assert_info(HIO_CLOUD_SPOOL_TX_OPEN, 2, ids[0], ids[1], false, 0, 0);

	hio_cloud_spool_tx_exported(&m_owner, NULL, ids[2], -EBADMSG);
	assert_info(HIO_CLOUD_SPOOL_TX_OPEN, 2, ids[0], ids[1], true, 0, 0);

	/* A new transaction: the window of the old one is gone */
	zassert_ok(hio_cloud_spool_tx_rollback(&m_owner));
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	assert_info(HIO_CLOUD_SPOOL_TX_OPEN, 0, 0, 0, false, 0, 0);
}

/* A commit: DELETING shows the window and the progress of the delete (its
 * count after each message, never the frozen flag), IDLE the window and the
 * count of the last run, with no error; a frozen window of OPEN is not
 * frozen at the commit */
ZTEST(hio_cloud_spool_tx, test_info_commit)
{
	hio_spool_id ids[4];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_msg();
	}

	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	hio_cloud_spool_tx_exported(&m_owner, NULL, ids[0], 0);
	hio_cloud_spool_tx_exported(&m_owner, NULL, ids[1], 0);
	hio_cloud_spool_tx_exported(&m_owner, NULL, ids[2], 0);
	hio_cloud_spool_tx_exported(&m_owner, NULL, ids[3], -EBADMSG);
	assert_info(HIO_CLOUD_SPOOL_TX_OPEN, 3, ids[0], ids[2], true, 0, 0);

	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));
	assert_info(HIO_CLOUD_SPOOL_TX_DELETING, 3, ids[0], ids[2], false, 0, 0);

	m_info_fail = -1;
	g_fake_spool.id_hook = info_hook;
	hio_cloud_spool_tx_run();

	zassert_equal(m_deletes, 3);

	for (int i = 0; i < 3; i++) {
		zassert_equal(m_info[i].state, HIO_CLOUD_SPOOL_TX_DELETING);
		zassert_equal(m_info[i].count, 3);
		zassert_equal(m_info[i].first, ids[0]);
		zassert_equal(m_info[i].last, ids[2]);
		zassert_false(m_info[i].frozen);
		zassert_equal(m_info[i].deleted, i, "delete %d saw %u", i, m_info[i].deleted);
		zassert_equal(m_info[i].err, 0);
	}

	assert_info(HIO_CLOUD_SPOOL_TX_IDLE, 3, ids[0], ids[2], false, 3, 0);

	/* A rollback of a later transaction keeps the last commit */
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	assert_info(HIO_CLOUD_SPOOL_TX_OPEN, 0, 0, 0, false, 0, 0);
	zassert_ok(hio_cloud_spool_tx_rollback(&m_owner));
	assert_info(HIO_CLOUD_SPOOL_TX_IDLE, 3, ids[0], ids[2], false, 3, 0);
}

/* A failed delete: ERROR shows the window, the messages deleted before the
 * error and the error; a commit again counts only its own deletes (not the
 * ones of the failed run), then IDLE shows them; a later commit of an empty
 * window resets the count */
ZTEST(hio_cloud_spool_tx, test_info_error_commit_again)
{
	hio_spool_id ids[5];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_msg();
	}

	export_window(ids, 0, 4);
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));

	/* The third delete fails: two deleted before it */
	m_info_fail = 2;
	g_fake_spool.id_hook = info_hook;
	hio_cloud_spool_tx_run();

	assert_info(HIO_CLOUD_SPOOL_TX_ERROR, 5, ids[0], ids[4], false, 2, -EIO);

	/* A commit again: DELETING at once with the new run's own count */
	zassert_ok(hio_cloud_spool_tx_commit(&m_other));
	m_deletes = 0;
	m_info_fail = -1;
	hio_cloud_spool_tx_run();

	/* Its first delete saw 0, not the 2 of the failed run */
	zassert_equal(m_info[0].state, HIO_CLOUD_SPOOL_TX_DELETING);
	zassert_equal(m_info[0].deleted, 0, "saw %u", m_info[0].deleted);
	assert_info(HIO_CLOUD_SPOOL_TX_IDLE, 5, ids[0], ids[4], false, 3, 0);

	/* An empty commit: no delete run, the count of the last run is 0 */
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));
	hio_cloud_spool_tx_run();
	assert_info(HIO_CLOUD_SPOOL_TX_IDLE, 0, 0, 0, false, 0, 0);
}

/* The completion at the boot: the window of the record (not zeros) and its
 * deletes show in IDLE afterwards, and DELETING saw them while it ran; a
 * failed one shows its error and the deletes before it */
ZTEST(hio_cloud_spool_tx, test_info_boot_completion)
{
	hio_spool_id ids[5];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_msg();
	}

	zassert_ok(hio_spool_mark_set(ids[1], ids[3], 3));
	enter_state(HIO_CLOUD_SPOOL_TX_BOOT);
	m_info_fail = -1;
	g_fake_spool.id_hook = info_hook;
	hio_cloud_spool_tx_boot_done();

	zassert_equal(m_info[0].state, HIO_CLOUD_SPOOL_TX_DELETING);
	zassert_equal(m_info[0].count, 3);
	zassert_equal(m_info[0].first, ids[1]);
	zassert_equal(m_info[0].last, ids[3]);
	zassert_equal(m_info[0].deleted, 0);
	assert_info(HIO_CLOUD_SPOOL_TX_IDLE, 3, ids[1], ids[3], false, 3, 0);

	/* A failed one at its second delete */
	zassert_ok(hio_spool_mark_set(ids[0], ids[4], 2));
	enter_state(HIO_CLOUD_SPOOL_TX_BOOT);
	m_deletes = 0;
	m_info_fail = 1;
	hio_cloud_spool_tx_boot_done();

	assert_info(HIO_CLOUD_SPOOL_TX_IDLE, 2, ids[0], ids[4], false, 1, -EIO);
}

/* A commit whose record fails to be stored (nothing stored, or another
 * record) goes back to OPEN: no delete ran, so after the rollback IDLE shows
 * the window and the deletes of the previous commit, not this attempt; a
 * commit whose record is not read keeps its window (a commit again deletes it) */
ZTEST(hio_cloud_spool_tx, test_info_commit_back_to_open)
{
	hio_spool_id ids[5];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_msg();
	}

	/* The previous commit: ids[0..1] deleted */
	export_window(ids, 0, 1);
	zassert_ok(hio_cloud_spool_tx_commit(&m_owner));
	hio_cloud_spool_tx_run();
	assert_info(HIO_CLOUD_SPOOL_TX_IDLE, 2, ids[0], ids[1], false, 2, 0);

	/* The attempt over ids[2..4]: the set fails, no record */
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	for (int i = 2; i < 5; i++) {
		hio_cloud_spool_tx_exported(&m_owner, i == 2 ? NULL : &ids[i - 1], ids[i], 0);
	}

	g_fake_spool.mark.set = false;
	fake_spool_fail_next(FAKE_SPOOL_MARK_SET, -EIO);
	zassert_equal(hio_cloud_spool_tx_commit(&m_owner), -EIO);
	assert_info(HIO_CLOUD_SPOOL_TX_OPEN, 3, ids[2], ids[4], false, 0, 0);

	zassert_ok(hio_cloud_spool_tx_rollback(&m_owner));
	assert_info(HIO_CLOUD_SPOOL_TX_IDLE, 2, ids[0], ids[1], false, 2, 0);

	/* The record not read: ERROR with the window of the attempt */
	enter_state(HIO_CLOUD_SPOOL_TX_OPEN);
	hio_cloud_spool_tx_exported(&m_owner, NULL, ids[2], 0);
	fake_spool_fail_next(FAKE_SPOOL_MARK_SET, -EIO);
	fake_spool_fail_next(FAKE_SPOOL_MARK_GET, -EIO);
	zassert_equal(hio_cloud_spool_tx_commit(&m_owner), -EIO);
	assert_info(HIO_CLOUD_SPOOL_TX_ERROR, 1, ids[2], ids[2], false, 2, -EIO);
}
