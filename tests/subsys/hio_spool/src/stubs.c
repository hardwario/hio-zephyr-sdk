/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* Link stubs for the hio_spool externals: the RTC returns a time set by the
 * test, the config registration only captures the module for inspection. */

/* HIO includes */
#include <hio/hio_config.h>
#include <hio/hio_rtc.h>

/* Standard includes */
#include <stdint.h>

int64_t g_stub_rtc_ts;
struct hio_config *g_stub_config_module;

int hio_rtc_get_ts(int64_t *ts)
{
	*ts = g_stub_rtc_ts;

	return 0;
}

int hio_config_register(struct hio_config *module)
{
	g_stub_config_module = module;

	return 0;
}
