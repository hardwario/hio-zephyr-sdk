/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#include "fake_backend.h"
#if TEST_SPOOL && !TEST_SPOOL_LFS
#include "fake_spool.h"

#include "hio_cloud_spool.h"
#endif

/* HIO includes */
#include <hio/hio_cloud.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/ztest.h>

/* Standard includes */
#include <errno.h>
#include <limits.h>

#if TEST_SPOOL && !TEST_SPOOL_LFS
/* A send right after hio_cloud_init(), before the init work (on the cloud
 * thread, of the lowest priority) preloads the spool: its result, the uplinks
 * and the stored messages after it, see src/test_spool_tx.c */
int g_boot_send_ret = INT_MIN;
int g_boot_send_uplinks = -1;
int g_boot_send_stored = -1;

/* The completion at the init of a commit cut by a reset: four messages
 * stored before the init, the record over the middle two; after the init,
 * which of them are stored, the record, the state and the result */
bool g_boot_has[4];
bool g_boot_mark_set = true;
enum hio_cloud_spool_tx g_boot_state = HIO_CLOUD_SPOOL_TX_ERROR;
int g_boot_result = INT_MIN;
#endif

static struct hio_cloud_options m_options = {
	.decoder_hash = HASH,
	.encoder_hash = ENCODER_HASH,
};

/* hio_cloud_init() cannot be undone: the suites for the uninitialized subsystem
 * run first, then the subsystem is initialized over the fake transport and the
 * rest runs. If the init fails, the second run is empty and the check that every
 * suite ran fails the test. Suites and tests run in alphabetical order. */
void test_main(void)
{
	struct test_state state = {.started = false};

	ztest_run_all(&state, false, 1, 1);

	fake_reset();

	/* Before the init, which confirms a firmware update */
	mock_fw_setup();

#if TEST_SPOOL_LFS
	/* The init work preloads the spool (size 10) from the file system */
	int ret = spool_lfs_mount();

	if (!ret) {
		ret = hio_cloud_init(&m_options);
	}
#else
#if TEST_SPOOL
	/* The init work preloads an active spool; its error must not stop the init */
	fake_spool_reset();
	g_fake_spool.size = TEST_SPOOL_INIT_SIZE;
	fake_spool_fail_next(FAKE_SPOOL_PRELOAD, -EIO);

	static const uint8_t frame[HDR_LEN + 1] = {0x06};
	hio_spool_id boot_ids[ARRAY_SIZE(g_boot_has)];

	for (int i = 0; i < ARRAY_SIZE(boot_ids); i++) {
		fake_spool_add(frame, sizeof(frame), FAKE_SPOOL_TS, &boot_ids[i]);
	}

	g_fake_spool.mark.set = true;
	g_fake_spool.mark.from = boot_ids[1];
	g_fake_spool.mark.to = boot_ids[2];
	g_fake_spool.mark.count = 2;
#endif

	int ret = hio_cloud_init(&m_options);

#if TEST_SPOOL
	if (!ret && TEST_SPOOL_INIT_SIZE != 0) {
		g_boot_send_ret = hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(5));
		g_boot_send_uplinks = g_fake.uplink_count;
		g_boot_send_stored = fake_spool_stored() - ARRAY_SIZE(g_boot_has);
	}
#endif
#endif

	if (!ret) {
		ret = hio_cloud_wait_initialized(TEST_INIT_TIMEOUT);
	}

	if (ret) {
		printk("hio_cloud init failed: %d\n", ret);
	}

#if TEST_SPOOL && !TEST_SPOOL_LFS
	g_fake_spool_preload_at_init = g_fake_spool.calls[FAKE_SPOOL_PRELOAD];

	for (int i = 0; i < ARRAY_SIZE(boot_ids); i++) {
		g_boot_has[i] = fake_spool_has(boot_ids[i]);
	}

	g_boot_mark_set = g_fake_spool.mark.set;
	g_boot_state = hio_cloud_spool_tx_get(&g_boot_result);
#endif

	state.started = !ret;

	ztest_run_all(&state, false, 1, 1);

	ztest_verify_all_test_suites_ran();
}
