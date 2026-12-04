/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* hio_cloud_send_data_cb_spool_cb(): the spool takes the variant of its own
 * callback, the transfer the one of the data callback, over the RAM fake of
 * the hio_spool library. Only with TEST_SPOOL. */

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

/* UL_UPLOAD_DATA and the decoder hash of the test options */
static const uint8_t m_hdr[HDR_LEN] = {0x06, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};

static enum hio_cloud_spool_mode m_mode;

static K_SEM_DEFINE(m_held, 0, 1);

/* hold_spool_lock_for() runs in helper 1 */
static bool m_holding;

/* send_ctx_10s() runs in helper 0, its uplink blocked */
static bool m_sending;

/* The data callback encodes g_payload, the spool callback g_payload2 */
struct ctx {
	int data_calls;
	int spool_calls;
	int data_ret;           /* Returned by data_cb() */
	int spool_ret;          /* Returned by spool_cb() */
	k_timeout_t data_sleep; /* data_cb() sleeps this long after encoding */
	char order[8];          /* 'D' data_cb(), 'S' spool_cb(), in call order */
	int nested_ret;         /* spool_cb() with nested: its hio_cloud_send_data() */
	bool nested;
};

static struct ctx m_ctx;

static void record(struct ctx *ctx, char c)
{
	size_t len = strlen(ctx->order);

	if (len < sizeof(ctx->order) - 1) {
		ctx->order[len] = c;
	}
}

static int data_cb(zcbor_state_t *zs, void *user_data)
{
	struct ctx *ctx = user_data;

	ctx->data_calls++;
	record(ctx, 'D');

	hio_cloud_cbor_put_raw(zs, g_payload, sizeof(g_payload));

	if (!K_TIMEOUT_EQ(ctx->data_sleep, K_NO_WAIT)) {
		k_sleep(ctx->data_sleep);
	}

	return ctx->data_ret;
}

static int spool_cb(zcbor_state_t *zs, void *user_data)
{
	struct ctx *ctx = user_data;

	ctx->spool_calls++;
	record(ctx, 'S');

	if (ctx->nested) {
		ctx->nested_ret = hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(1));
	}

	hio_cloud_cbor_put_raw(zs, g_payload2, sizeof(g_payload2));

	return ctx->spool_ret;
}

static void before(void *fixture)
{
	fake_before(fixture);
	g_fake_spool.size = 10;
	m_mode = g_hio_cloud_config.spool_mode;

	memset(&m_ctx, 0, sizeof(m_ctx));
	m_ctx.nested_ret = INT_MIN;

	k_sem_reset(&m_held);
	m_holding = false;
	m_sending = false;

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

	/* A failed test must not leave the spool lock or the cloud lock held */
	if (m_holding) {
		helper_join(1, K_SECONDS(1), NULL);
	}

	if (m_sending) {
		fake_release();
		helper_join(0, K_SECONDS(1), NULL);
	}
}

ZTEST_SUITE(hio_cloud_spool_cb, phase_started, NULL, before, after, NULL);

static void set_mode(enum hio_cloud_spool_mode mode)
{
	g_hio_cloud_config.spool_mode = mode;
}

static int send_ctx(k_timeout_t timeout)
{
	return hio_cloud_send_data_cb_spool_cb(data_cb, spool_cb, &m_ctx, timeout);
}

/* send_ctx() with 10 s; a helper 0 entry */
static int send_ctx_10s(void *arg)
{
	ARG_UNUSED(arg);

	return send_ctx(K_SECONDS(10));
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

/* Asserts uplink @p idx is the data variant, as a whole */
static void assert_sent_data_variant(int idx)
{
	assert_data_msg(idx, g_payload, sizeof(g_payload));
	assert_data_msg_crc(idx, g_payload, sizeof(g_payload));
}

static void assert_no_inflight(void)
{
	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT), "spool lock held");

	bool inflight = hio_cloud_spool_get_inflight(NULL);

	hio_cloud_spool_unlock();

	zassert_false(inflight, "a message is still in flight");
}

static void assert_drained(int calls)
{
	zassert_equal(hio_cloud_test_drain_calls, calls, "drain called %d times",
		      hio_cloud_test_drain_calls);
}

/* ---- write-ahead ---- */

ZTEST(hio_cloud_spool_cb, test_wa_spool_variant_saved_data_variant_sent)
{
	int ret = INT_MIN;

	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	g_fake.uplink_block = 1;

	m_sending = true;
	helper_start(0, send_ctx_10s, NULL);
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));

	/* The spool variant is stored before the data variant is encoded */
	zassert_str_equal(m_ctx.order, "SD");
	zassert_str_equal(g_fake_spool.log, "S");
	zassert_equal(fake_spool_stored(), 1);
	assert_stored(0, g_payload2, sizeof(g_payload2));

	fake_release();
	m_sending = false;
	zassert_ok(helper_join(0, K_SECONDS(1), &ret));
	zassert_ok(ret);

	/* The data variant is sent, the stored one deleted, then the drain */
	zassert_equal(g_fake.uplink_count, 1);
	assert_sent_data_variant(0);
	zassert_str_equal(g_fake_spool.log, "SDP");
	zassert_equal(fake_spool_stored(), 0);
	zassert_equal(m_ctx.data_calls, 1);
	zassert_equal(m_ctx.spool_calls, 1);
	assert_no_inflight();
	assert_drained(1);
}

ZTEST(hio_cloud_spool_cb, test_wa_spool_variant_kept_on_error)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	g_fake.uplink_ret = -EIO;

	zassert_equal(send_ctx(K_SECONDS(10)), HIO_CLOUD_SEND_SPOOLED);
	zassert_str_equal(m_ctx.order, "SD");
	zassert_equal(g_fake.uplink_count, 1);
	assert_sent_data_variant(0);
	zassert_str_equal(g_fake_spool.log, "S");
	zassert_equal(fake_spool_stored(), 1);
	assert_stored(0, g_payload2, sizeof(g_payload2));
	assert_no_inflight();
	assert_drained(0);
	assert_lock_free();
}

ZTEST(hio_cloud_spool_cb, test_wa_data_cb_error_after_spool_saved)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	m_ctx.data_ret = -EINVAL;

	/* The stored spool variant stays: the message is stored (M1) */
	zassert_equal(send_ctx(K_SECONDS(10)), HIO_CLOUD_SEND_SPOOLED);
	zassert_str_equal(m_ctx.order, "SD");
	settle();
	zassert_equal(g_fake.uplink_count, 0);
	zassert_str_equal(g_fake_spool.log, "S");
	zassert_equal(fake_spool_stored(), 1);
	assert_stored(0, g_payload2, sizeof(g_payload2));
	assert_no_inflight();
	assert_drained(0);
	assert_lock_free();
}

ZTEST(hio_cloud_spool_cb, test_wa_data_cb_deadline_expired_spooled)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	m_ctx.data_sleep = K_MSEC(200);

	/* The deadline expires while the data variant is encoded: no transfer,
	 * the stored spool variant stays */
	zassert_equal(send_ctx(K_MSEC(100)), HIO_CLOUD_SEND_SPOOLED);
	zassert_str_equal(m_ctx.order, "SD");
	settle();
	zassert_equal(g_fake.uplink_count, 0);
	zassert_str_equal(g_fake_spool.log, "S");
	assert_stored(0, g_payload2, sizeof(g_payload2));
	assert_no_inflight();
	assert_lock_free();
}

ZTEST(hio_cloud_spool_cb, test_wa_lock_busy_until_deadline_saves_spool_variant)
{
	int ret = INT_MIN;

	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);

	m_holding = true;
	helper_start(1, hold_spool_lock_for, (void *)(intptr_t)150);
	zassert_ok(k_sem_take(&m_held, K_SECONDS(1)));

	/* The spool lock stays busy past the deadline: the spool variant is
	 * stored once it is free, the data variant is never encoded */
	zassert_equal(send_ctx(K_MSEC(100)), HIO_CLOUD_SEND_SPOOLED);
	zassert_str_equal(m_ctx.order, "S");
	settle();
	zassert_equal(g_fake.uplink_count, 0);
	zassert_str_equal(g_fake_spool.log, "S");
	zassert_equal(fake_spool_stored(), 1);
	assert_stored(0, g_payload2, sizeof(g_payload2));

	zassert_ok(helper_join(1, K_SECONDS(1), &ret));
	zassert_ok(ret);
	assert_no_inflight();
	assert_drained(0);
}

ZTEST(hio_cloud_spool_cb, test_spool_cb_error_wa_still_sends)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	m_ctx.spool_ret = -EINVAL;

	/* As after a failed save: sent without the spool, then the drain */
	zassert_ok(send_ctx(K_SECONDS(10)));
	zassert_str_equal(m_ctx.order, "SD");
	zassert_equal(g_fake.uplink_count, 1);
	assert_sent_data_variant(0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], 0);
	zassert_equal(fake_spool_stored(), 0);
	assert_no_inflight();
	assert_drained(1);
}

ZTEST(hio_cloud_spool_cb, test_spool_cb_nested_send_edeadlk)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD);
	m_ctx.nested = true;

	/* The spool callback runs as an encode callback */
	zassert_ok(send_ctx(K_SECONDS(10)));
	zassert_equal(m_ctx.nested_ret, -EDEADLK);
	zassert_equal(g_fake.uplink_count, 1);
	assert_sent_data_variant(0);
	assert_no_inflight();
}

/* ---- on-failure ---- */

ZTEST(hio_cloud_spool_cb, test_of_spool_variant_saved_on_error)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_ON_FAILURE);
	g_fake.uplink_ret = -EIO;

	zassert_equal(send_ctx(K_SECONDS(10)), HIO_CLOUD_SEND_SPOOLED);

	/* The spool variant is encoded only after the transfer failed */
	zassert_str_equal(m_ctx.order, "DS");
	zassert_equal(g_fake.uplink_count, 1);
	assert_sent_data_variant(0);
	zassert_str_equal(g_fake_spool.log, "S");
	zassert_equal(fake_spool_stored(), 1);
	assert_stored(0, g_payload2, sizeof(g_payload2));
	assert_no_inflight();
	assert_drained(0);
	assert_lock_free();
}

ZTEST(hio_cloud_spool_cb, test_of_spool_cb_not_called_on_success)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_ON_FAILURE);

	zassert_ok(send_ctx(K_SECONDS(10)));
	zassert_str_equal(m_ctx.order, "D");
	zassert_equal(m_ctx.spool_calls, 0);
	zassert_equal(g_fake.uplink_count, 1);
	assert_sent_data_variant(0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], 0);
	assert_no_inflight();
	assert_drained(1);
}

ZTEST(hio_cloud_spool_cb, test_spool_cb_error_of_returns_transfer_error)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_ON_FAILURE);
	g_fake.uplink_ret = -EIO;
	m_ctx.spool_ret = -EINVAL;

	zassert_equal(send_ctx(K_SECONDS(10)), -EIO);
	zassert_str_equal(m_ctx.order, "DS");
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], 0);
	zassert_equal(fake_spool_stored(), 0);
	assert_no_inflight();
	assert_lock_free();
}

ZTEST(hio_cloud_spool_cb, test_of_spool_cb_deadline_expired_saves_spool_variant)
{
	set_mode(HIO_CLOUD_SPOOL_MODE_ON_FAILURE);
	m_ctx.data_sleep = K_MSEC(200);

	/* The deadline expires while the data variant is encoded: the spool
	 * variant is stored instead of the data variant */
	zassert_equal(send_ctx(K_MSEC(100)), HIO_CLOUD_SEND_SPOOLED);
	zassert_str_equal(m_ctx.order, "DS");
	zassert_equal(m_ctx.spool_calls, 1);
	settle();
	zassert_equal(g_fake.uplink_count, 0);
	zassert_str_equal(g_fake_spool.log, "S");
	zassert_equal(fake_spool_stored(), 1);
	assert_stored(0, g_payload2, sizeof(g_payload2));
	assert_no_inflight();
	assert_lock_free();
}

/* ---- both modes ---- */

ZTEST(hio_cloud_spool_cb, test_no_wait_saves_spool_variant)
{
	static const enum hio_cloud_spool_mode modes[] = {HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD,
							  HIO_CLOUD_SPOOL_MODE_ON_FAILURE};

	for (size_t i = 0; i < ARRAY_SIZE(modes); i++) {
		fake_spool_reset();
		g_fake_spool.size = 10;
		memset(&m_ctx, 0, sizeof(m_ctx));
		set_mode(modes[i]);

		/* No time to send: only the spool variant is encoded, and stored */
		zassert_equal(send_ctx(K_NO_WAIT), HIO_CLOUD_SEND_SPOOLED, "mode %d", modes[i]);
		zassert_str_equal(m_ctx.order, "S", "mode %d", modes[i]);
		zassert_str_equal(g_fake_spool.log, "S", "mode %d", modes[i]);
		zassert_equal(fake_spool_stored(), 1, "mode %d", modes[i]);
		assert_stored(0, g_payload2, sizeof(g_payload2));
		assert_no_inflight();
	}

	settle();
	zassert_equal(g_fake.uplink_count, 0);
	assert_lock_free();
}

ZTEST(hio_cloud_spool_cb, test_spool_cb_null_equals_send_data_cb)
{
	static const enum hio_cloud_spool_mode modes[] = {HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD,
							  HIO_CLOUD_SPOOL_MODE_ON_FAILURE};

	for (size_t i = 0; i < ARRAY_SIZE(modes); i++) {
		fake_reset();
		fake_spool_reset();
		g_fake_spool.size = 10;
		memset(&m_ctx, 0, sizeof(m_ctx));
		set_mode(modes[i]);
		g_fake.uplink_ret = -EIO;

		zassert_equal(hio_cloud_send_data_cb(data_cb, &m_ctx, K_SECONDS(10)),
			      HIO_CLOUD_SEND_SPOOLED, "mode %d", modes[i]);
		zassert_equal(hio_cloud_send_data_cb_spool_cb(data_cb, NULL, &m_ctx, K_SECONDS(10)),
			      HIO_CLOUD_SEND_SPOOLED, "mode %d", modes[i]);

		/* The same bytes sent and stored, the data variant */
		zassert_str_equal(m_ctx.order, "DD", "mode %d", modes[i]);
		zassert_equal(g_fake.uplink_count, 2, "mode %d", modes[i]);
		assert_sent_data_variant(0);
		assert_sent_data_variant(1);
		zassert_str_equal(g_fake_spool.log, "SS", "mode %d", modes[i]);
		zassert_equal(fake_spool_stored(), 2, "mode %d", modes[i]);
		assert_stored(0, g_payload, sizeof(g_payload));
		assert_stored(1, g_payload, sizeof(g_payload));
		assert_no_inflight();
	}
}

ZTEST(hio_cloud_spool_cb, test_spool_disabled_spool_cb_never_called)
{
	static const enum hio_cloud_spool_mode modes[] = {HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD,
							  HIO_CLOUD_SPOOL_MODE_ON_FAILURE};

	g_fake_spool.size = 0;

	for (size_t i = 0; i < ARRAY_SIZE(modes); i++) {
		set_mode(modes[i]);

		/* Without the spool, also K_FOREVER: the path of send_data_cb */
		g_fake.uplink_ret = 0;
		zassert_ok(send_ctx(K_FOREVER), "mode %d", modes[i]);

		g_fake.uplink_ret = -EIO;
		zassert_equal(send_ctx(K_SECONDS(10)), -EIO, "mode %d", modes[i]);

		zassert_equal(send_ctx(K_NO_WAIT), -ETIMEDOUT, "mode %d", modes[i]);
	}

	zassert_equal(m_ctx.spool_calls, 0);
	zassert_str_equal(m_ctx.order, "DDDD");
	zassert_equal(g_fake.uplink_count, 4);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], 0);
	zassert_equal(fake_spool_stored(), 0);
	assert_drained(0);
	assert_lock_free();
}

ZTEST(hio_cloud_spool_cb, test_spool_cb_data_cb_null_einval)
{
	zassert_equal(hio_cloud_send_data_cb_spool_cb(NULL, spool_cb, &m_ctx, K_SECONDS(10)),
		      -EINVAL);
	zassert_equal(hio_cloud_send_data_cb_spool_cb(NULL, NULL, &m_ctx, K_SECONDS(10)), -EINVAL);
	zassert_equal(m_ctx.spool_calls, 0);
	settle();
	zassert_equal(g_fake.uplink_count, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], 0);
}

ZTEST(hio_cloud_spool_cb, test_spool_cb_forever_refused)
{
	/* Refused before the cloud lock: no callback, nothing sent or stored */
	zassert_equal(send_ctx(K_FOREVER), -EINVAL);
	zassert_equal(m_ctx.data_calls, 0);
	zassert_equal(m_ctx.spool_calls, 0);
	settle();
	zassert_equal(g_fake.uplink_count, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], 0);
	assert_lock_free();
}
