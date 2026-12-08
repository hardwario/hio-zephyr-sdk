/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#include "stubs.h"

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_dummy.h>
#include <zephyr/ztest.h>

/* Standard includes */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

/*
 * The `cloud spool` shell commands of hio_cloud_shell.c with the export
 * functions stubbed (src/stubs.c). The commands run on a shell instance of
 * their own (with the transport of the dummy backend, for its output buffer):
 * the dummy backend itself (AT$SHELL, the shell of the cloud) refuses all of
 * them but `count`.
 */

SHELL_DUMMY_DEFINE(m_test_transport);
SHELL_DEFINE(m_test_shell, "", &m_test_transport, 256, 0, SHELL_FLAG_OLF_CRLF);

static const char *m_output;

/* Runs @p cmd on @p sh (NULL: the dummy backend), the output into m_output */
static int run(const struct shell *sh, const char *cmd)
{
	size_t size;

	if (!sh) {
		sh = shell_backend_dummy_get_ptr();
	}

	shell_backend_dummy_clear_output(sh);

	int ret = shell_execute_cmd(sh, cmd);

	m_output = shell_backend_dummy_get_output(sh, &size);

	return ret;
}

static void *suite_setup(void)
{
	static const struct shell_backend_config_flags cfg_flags =
		SHELL_DEFAULT_BACKEND_CONFIG_FLAGS;

	int ret = shell_init(&m_test_shell, NULL, cfg_flags, false, 0);
	zassert_ok(ret, "shell_init failed: %d", ret);

	/* Let the shell thread start (its prompt) before the first command */
	k_sleep(K_MSEC(100));

	return NULL;
}

static void test_before(void *fixture)
{
	ARG_UNUSED(fixture);

	stub_reset();
}

ZTEST_SUITE(hio_cloud_shell_spool, NULL, suite_setup, test_before, NULL, NULL);

ZTEST(hio_cloud_shell_spool, test_shell_count)
{
	g_stub.count = 3;
	g_stub.size = 10;

	zassert_ok(run(&m_test_shell, "cloud spool count"));
	zassert_not_null(strstr(m_output, "count: 3"), "output: %s", m_output);
	zassert_not_null(strstr(m_output, "size: 10"), "output: %s", m_output);
}

ZTEST(hio_cloud_shell_spool, test_shell_count_size_unlimited)
{
	g_stub.count = 3;
	g_stub.size = -1;

	zassert_ok(run(&m_test_shell, "cloud spool count"));
	zassert_not_null(strstr(m_output, "size: -1"), "output: %s", m_output);
}

ZTEST(hio_cloud_shell_spool, test_shell_read)
{
	g_stub.set_id = true;
	g_stub.id = STUB_ID_VECTOR;
	g_stub.line = STUB_LINE_VECTOR;

	zassert_ok(run(&m_test_shell, "cloud spool read"));
	zassert_not_null(strstr(m_output, "1763461760000 " STUB_LINE_VECTOR "\r\n"), "output: %s",
			 m_output);
	zassert_equal(g_stub.read_calls, 1);
	zassert_false(g_stub.after_set);
	zassert_true(K_TIMEOUT_EQ(g_stub.timeout, K_SECONDS(30)), "lock timeout must be 30 s");
}

ZTEST(hio_cloud_shell_spool, test_shell_read_after)
{
	g_stub.ret = -ENOENT;

	zassert_ok(run(&m_test_shell, "cloud spool read 1763461760000"));
	zassert_equal(g_stub.read_calls, 1);
	zassert_true(g_stub.after_set);
	zassert_equal(g_stub.after, STUB_ID_VECTOR);

	zassert_not_ok(run(&m_test_shell, "cloud spool read x1"));
	zassert_equal(g_stub.read_calls, 1);
}

ZTEST(hio_cloud_shell_spool, test_shell_read_long_line)
{
	static char line[2048 + 1];

	for (size_t i = 0; i < sizeof(line) - 1; i++) {
		line[i] = "0123456789abcdef"[i % 16];
	}

	g_stub.set_id = true;
	g_stub.id = 5;
	g_stub.line = line;

	zassert_ok(run(&m_test_shell, "cloud spool read"));
	zassert_not_null(strstr(m_output, "5 "), "output: %s", m_output);
	zassert_not_null(strstr(m_output, line), "output: %s", m_output);
}

ZTEST(hio_cloud_shell_spool, test_shell_pop)
{
	g_stub.set_id = true;
	g_stub.id = 7;
	g_stub.line = STUB_LINE_VECTOR;

	zassert_ok(run(&m_test_shell, "cloud spool pop"));
	zassert_not_null(strstr(m_output, "7 " STUB_LINE_VECTOR "\r\n"), "output: %s", m_output);
	zassert_equal(g_stub.pop_calls, 1);
}

ZTEST(hio_cloud_shell_spool, test_shell_pop_error_reports_id)
{
	g_stub.set_id = true;
	g_stub.id = 9;
	g_stub.ret = -EBUSY;

	zassert_equal(run(&m_test_shell, "cloud spool pop"), -EBUSY);
	zassert_not_null(strstr(m_output, "9"), "output: %s", m_output);
	zassert_not_null(strstr(m_output, "-16"), "output: %s", m_output);
}

/* An error of the content: reported with the identifier of the message */
ZTEST(hio_cloud_shell_spool, test_shell_read_content_error_reports_id)
{
	char expected[64];

	g_stub.set_id = true;
	g_stub.id = STUB_ID_VECTOR;
	g_stub.ret = -EBADMSG;

	snprintf(expected, sizeof(expected), "read of message 1763461760000 failed: %d",
		 -EBADMSG);
	zassert_equal(run(&m_test_shell, "cloud spool read"), -EBADMSG);
	zassert_not_null(strstr(m_output, expected), "output: %s", m_output);
	zassert_equal(g_stub.read_calls, 1);
}

/* An error of the device: reported without the identifier of the message */
ZTEST(hio_cloud_shell_spool, test_shell_read_system_error_no_id)
{
	g_stub.set_id = true;
	g_stub.id = 4242;
	g_stub.ret = -ENODEV;

	zassert_equal(run(&m_test_shell, "cloud spool read"), -ENODEV);
	zassert_is_null(strstr(m_output, "4242"), "output: %s", m_output);
	zassert_not_null(strstr(m_output, "-19"), "output: %s", m_output);

	zassert_equal(run(&m_test_shell, "cloud spool pop"), -ENODEV);
	zassert_is_null(strstr(m_output, "4242"), "output: %s", m_output);
}

ZTEST(hio_cloud_shell_spool, test_shell_delete_busy)
{
	g_stub.ret = -EBUSY;

	zassert_not_ok(run(&m_test_shell, "cloud spool delete 5"));
	zassert_equal(g_stub.delete_calls, 1);
	zassert_equal(g_stub.delete_id, 5);
}

ZTEST(hio_cloud_shell_spool, test_shell_delete)
{
	zassert_ok(run(&m_test_shell, "cloud spool delete 1763461760000"));
	zassert_equal(g_stub.delete_id, STUB_ID_VECTOR);
	zassert_true(K_TIMEOUT_EQ(g_stub.timeout, K_SECONDS(30)), "lock timeout must be 30 s");
}

ZTEST(hio_cloud_shell_spool, test_shell_clear)
{
	zassert_ok(run(&m_test_shell, "cloud spool clear"));
	zassert_equal(g_stub.clear_calls, 1);
}

ZTEST(hio_cloud_shell_spool, test_shell_fake)
{
	zassert_ok(run(&m_test_shell, "cloud spool fake 2"));
	zassert_equal(g_stub.fake_calls, 1);
	zassert_equal(g_stub.fake_count, 2);

	zassert_ok(run(&m_test_shell, "cloud spool fake"));
	zassert_equal(g_stub.fake_calls, 2);
	zassert_equal(g_stub.fake_count, 1);

	zassert_not_ok(run(&m_test_shell, "cloud spool fake 0"));
	zassert_not_ok(run(&m_test_shell, "cloud spool fake 101"));
	zassert_equal(g_stub.fake_calls, 2);
}

/* BM2: the dummy backend runs a command in the thread of its caller (AT$SHELL,
 * the shell of the cloud), so it gets only `count` */
ZTEST(hio_cloud_shell_spool, test_shell_dummy_refused)
{
	static const char *const refused[] = {
		"cloud spool read",     "cloud spool read 5", "cloud spool pop",
		"cloud spool delete 5", "cloud spool clear",  "cloud spool fake 2",
	};

	g_stub.set_id = true;
	g_stub.id = 5;
	g_stub.line = STUB_LINE_VECTOR;

	for (size_t i = 0; i < ARRAY_SIZE(refused); i++) {
		zassert_equal(run(NULL, refused[i]), -ENOTSUP, "%s", refused[i]);
		zassert_not_null(strstr(m_output, "AT$SPOOL"), "%s: %s", refused[i], m_output);
	}

	zassert_equal(g_stub.read_calls + g_stub.pop_calls + g_stub.delete_calls +
			      g_stub.clear_calls + g_stub.fake_calls,
		      0);

	g_stub.count = 4;
	zassert_ok(run(NULL, "cloud spool count"));
	zassert_not_null(strstr(m_output, "count: 4"), "output: %s", m_output);
}
