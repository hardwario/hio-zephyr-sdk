/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* Link stubs for the hio_spool externals: the RTC returns a time (or an error)
 * set by the test, the config registration only captures the module for
 * inspection. */

/* HIO includes */
#include <hio/hio_config.h>
#include <hio/hio_rtc.h>

/* Standard includes */
#include <stdint.h>

int64_t g_stub_rtc_ts;
int g_stub_rtc_ret;
struct hio_config *g_stub_config_module;

int hio_rtc_get_ts(int64_t *ts)
{
	if (g_stub_rtc_ret) {
		return g_stub_rtc_ret;
	}

	*ts = g_stub_rtc_ts;

	return 0;
}

int hio_config_register(struct hio_config *module)
{
	g_stub_config_module = module;

	return 0;
}
