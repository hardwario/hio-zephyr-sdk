/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* The spool of the cloud (CONFIG_HIO_CLOUD_SPOOL) over the RAM fake of the
 * hio_spool library: K_FOREVER with an active spool, the timeout of
 * hio_cloud_send(), the runtime switch (size 0; -1 keeps the spool active),
 * the preload at init and the config items. Only with TEST_SPOOL. */

#include "fake_backend.h"
#include "fake_spool.h"

#include "hio_cloud_config.h"

/* HIO includes */
#include <hio/hio_cloud.h>
#include <hio/hio_config.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

/* Third-party includes */
#include <zcbor_encode.h>

/* Standard includes */
#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <string.h>

/* Captured by the hio_config_register() stub (src/stubs.c) */
extern const struct hio_config *g_stub_config_module;

/* Encodes 7, counting its calls in *user_data */
static int cb_count(zcbor_state_t *zs, void *user_data)
{
	(*(int *)user_data)++;

	return zcbor_uint32_put(zs, 7) ? 0 : -EIO;
}

static int send_deprecated(const void *buf, size_t len)
{
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
	return hio_cloud_send(buf, len);
#pragma GCC diagnostic pop
}

static void assert_timeout_forever(int idx)
{
	zassert_true(idx < g_fake.uplink_count, "uplink %d missing", idx);
	zassert_true(K_TIMEOUT_EQ(g_fake.uplinks[idx].timeout, K_FOREVER),
		     "uplink %d timeout %lld ticks", idx,
		     (long long)g_fake.uplinks[idx].timeout.ticks);
}

static int m_send_timeout;

static void before(void *fixture)
{
	fake_before(fixture);
	g_fake_spool.size = 10;
	m_send_timeout = g_hio_cloud_config.spool_send_timeout;
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);
	g_hio_cloud_config.spool_send_timeout = m_send_timeout;
}

ZTEST_SUITE(hio_cloud_spool_send, phase_started, NULL, before, after, NULL);

ZTEST(hio_cloud_spool_send, test_forever_refused_when_spool_active)
{
	int calls = 0;
	int ret = INT_MIN;

	zassert_equal(hio_cloud_send_data(g_payload, sizeof(g_payload), K_FOREVER), -EINVAL);
	zassert_equal(hio_cloud_send_data_cb(cb_count, &calls, K_FOREVER), -EINVAL);
	settle();
	zassert_equal(calls, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], 0);
	zassert_equal(g_fake.uplink_count, 0);

	/* Refused without the cloud lock: at once while another send holds it */
	g_fake.uplink_block = 1;
	helper_start(0, send_payload2, NULL);
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));

	int saves = g_fake_spool.calls[FAKE_SPOOL_SAVE];
	int64_t start = k_uptime_get();

	zassert_equal(hio_cloud_send_data(g_payload, sizeof(g_payload), K_FOREVER), -EINVAL);
	zassert_equal(hio_cloud_send_data_cb(cb_count, &calls, K_FOREVER), -EINVAL);
	zassert_true(k_uptime_get() - start < 10);
	zassert_equal(calls, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], saves);

	fake_release();
	zassert_ok(helper_join(0, K_SECONDS(1), &ret));
	zassert_ok(ret);
	zassert_equal(g_fake.uplink_count, 1);
	assert_data_msg(0, g_payload2, sizeof(g_payload2));
}

ZTEST(hio_cloud_spool_send, test_size_unlimited_active)
{
	int calls = 0;

	/* -1: as many messages as fit, the spool is active */
	g_fake_spool.size = -1;

	zassert_equal(hio_cloud_send_data(g_payload, sizeof(g_payload), K_FOREVER), -EINVAL);
	zassert_equal(hio_cloud_send_data_cb(cb_count, &calls, K_FOREVER), -EINVAL);
	zassert_equal(calls, 0);
	zassert_equal(g_fake.uplink_count, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_SAVE], 0);

	/* A failed send is stored */
	g_fake.uplink_ret = -EIO;
	zassert_equal(hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10)),
		      HIO_CLOUD_SEND_SPOOLED);
	zassert_equal(g_fake.uplink_count, 1);
	zassert_equal(fake_spool_stored(), 1);
}

ZTEST(hio_cloud_spool_send, test_forever_allowed_when_size_zero)
{
	int calls = 0;

	g_fake_spool.size = 0;

	zassert_ok(hio_cloud_send_data(g_payload, sizeof(g_payload), K_FOREVER));
	zassert_ok(hio_cloud_send_data_cb(cb_count, &calls, K_FOREVER));
	zassert_equal(calls, 1);
	zassert_equal(g_fake.uplink_count, 2);
	assert_data_msg(0, g_payload, sizeof(g_payload));
	assert_timeout_forever(0);
	assert_timeout_forever(1);
}

ZTEST(hio_cloud_spool_send, test_send_timeout_from_config)
{
	/* The default of the config item (CONFIG_HIO_CLOUD_SPOOL_SEND_TIMEOUT) */
	zassert_equal(g_hio_cloud_config.spool_send_timeout, 300);
	zassert_ok(send_deprecated(g_payload, sizeof(g_payload)));
	assert_timeout_in_ms(0, 299000, 300000);

	/* The runtime item, not the Kconfig default */
	g_hio_cloud_config.spool_send_timeout = 120;
	zassert_ok(send_deprecated(g_payload, sizeof(g_payload)));
	assert_timeout_in_ms(1, 119000, 120000);

	zassert_equal(g_fake.uplink_count, 2);
	assert_data_msg(1, g_payload, sizeof(g_payload));
}

ZTEST(hio_cloud_spool_send, test_size_zero_as_today)
{
	int calls = 0;

	g_fake_spool.size = 0;
	g_fake.uplink_ret = -EIO;

	zassert_equal(hio_cloud_send_data(g_payload, sizeof(g_payload), K_FOREVER), -EIO);
	zassert_equal(hio_cloud_send_data_cb(cb_count, &calls, K_FOREVER), -EIO);
	zassert_equal(send_deprecated(g_payload, sizeof(g_payload)), -EIO);
	zassert_equal(calls, 1);

	zassert_equal(g_fake.uplink_count, 3);
	assert_data_msg(0, g_payload, sizeof(g_payload));
	assert_data_msg(2, g_payload, sizeof(g_payload));
	/* hio_cloud_send() still waits without a limit */
	assert_timeout_forever(2);

	/* Nothing but the switch is read */
	for (int fn = 0; fn < FAKE_SPOOL_FN_COUNT; fn++) {
		if (fn != FAKE_SPOOL_GET_SIZE) {
			zassert_equal(g_fake_spool.calls[fn], 0, "spool function %d called", fn);
		}
	}

	zassert_str_equal(g_fake_spool.log, "");
	zassert_equal(fake_spool_stored(), 0);
}

ZTEST(hio_cloud_spool_send, test_preload_at_init)
{
	/* Only with an active spool at the init; its error (injected by test_main(),
	 * src/main.c) does not stop the init, which this suite needs to run */
	zassert_equal(g_fake_spool_preload_at_init, TEST_SPOOL_INIT_SIZE != 0 ? 1 : 0);
}

static const struct hio_config_item *find_item(const struct hio_config *module, const char *name)
{
	for (int i = 0; i < module->nitems; i++) {
		if (!strcmp(module->items[i].name, name)) {
			return &module->items[i];
		}
	}

	return NULL;
}

ZTEST(hio_cloud_spool_send, test_config_spool_items)
{
	const struct hio_config *module = g_stub_config_module;
	const struct hio_config_item *item;

	/* Registered by hio_cloud_init() */
	zassert_not_null(module);
	zassert_str_equal(module->name, "cloud");
	zassert_equal_ptr(module->final, &g_hio_cloud_config);
	zassert_equal(module->size, sizeof(struct hio_cloud_config));

	item = find_item(module, "spool-mode");
	zassert_not_null(item);
	zassert_equal(item->type, HIO_CONFIG_TYPE_ENUM);
	zassert_equal_ptr(item->variable, (uint8_t *)module->interim +
						  offsetof(struct hio_cloud_config, spool_mode));
	zassert_equal(item->size, sizeof(g_hio_cloud_config.spool_mode));
	zassert_equal(item->max, 2);
	zassert_str_equal(item->enums[HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD], "write-ahead");
	zassert_str_equal(item->enums[HIO_CLOUD_SPOOL_MODE_ON_FAILURE], "on-failure");
	zassert_equal(item->default_enum, TEST_SPOOL_ON_FAILURE ? 1 : 0);

	item = find_item(module, "spool-send-timeout");
	zassert_not_null(item);
	zassert_equal(item->type, HIO_CONFIG_TYPE_INT);
	zassert_equal_ptr(item->variable,
			  (uint8_t *)module->interim +
				  offsetof(struct hio_cloud_config, spool_send_timeout));
	zassert_equal(item->min, 10);
	zassert_equal(item->max, 86400);
	zassert_equal(item->default_int, 300);
}
