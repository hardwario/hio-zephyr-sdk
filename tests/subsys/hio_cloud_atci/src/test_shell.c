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
#include <limits.h>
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

/* ---- cloud spool export ---- */

ZTEST(hio_cloud_shell_spool, test_shell_export)
{
	stub_page_add(1, STUB_LINE_VECTOR, 0, false);
	stub_page_add(2, STUB_LINE_VECTOR, 0, false);

	zassert_ok(run(&m_test_shell, "cloud spool export"));
	zassert_not_null(strstr(m_output, "1 " STUB_LINE_VECTOR "\r\n2 " STUB_LINE_VECTOR "\r\n"),
			 "output: %s", m_output);
	zassert_not_null(strstr(m_output, "command succeeded"), "output: %s", m_output);
	zassert_equal(g_stub.page_calls, 1);
	zassert_false(g_stub.after_set);
	zassert_equal(g_stub.page_count, INT_MAX);
	zassert_true(K_TIMEOUT_EQ(g_stub.timeout, K_SECONDS(30)), "lock timeout must be 30 s");
	zassert_true(K_TIMEOUT_EQ(g_stub.page_time, K_SECONDS(5)), "page time must be 5 s");
}

ZTEST(hio_cloud_shell_spool, test_shell_export_count_id)
{
	zassert_ok(run(&m_test_shell, "cloud spool export 20 1763461760000"));
	zassert_equal(g_stub.page_count, 20);
	zassert_true(g_stub.after_set);
	zassert_equal(g_stub.after, STUB_ID_VECTOR);

	zassert_ok(run(&m_test_shell, "cloud spool export 3"));
	zassert_equal(g_stub.page_count, 3);
	zassert_false(g_stub.after_set);

	zassert_ok(run(&m_test_shell, "cloud spool export 99999999999"));
	zassert_equal(g_stub.page_count, INT_MAX);
	zassert_equal(g_stub.page_calls, 3);
}

ZTEST(hio_cloud_shell_spool, test_shell_export_empty)
{
	zassert_ok(run(&m_test_shell, "cloud spool export"));
	zassert_not_null(strstr(m_output, "no message"), "output: %s", m_output);
	zassert_not_null(strstr(m_output, "command succeeded"), "output: %s", m_output);
}

ZTEST(hio_cloud_shell_spool, test_shell_export_marker)
{
	char expected[64];

	stub_page_add(1, NULL, -EBADMSG, false);
	stub_page_add(2, STUB_LINE_VECTOR, 0, false);

	snprintf(expected, sizeof(expected), "message 1 not exported: %d", -EBADMSG);
	zassert_ok(run(&m_test_shell, "cloud spool export"));
	zassert_not_null(strstr(m_output, expected), "output: %s", m_output);
	zassert_not_null(strstr(m_output, "2 " STUB_LINE_VECTOR "\r\n"), "output: %s", m_output);
	zassert_is_null(strstr(m_output, "no message"), "output: %s", m_output);
	zassert_not_null(strstr(m_output, "command succeeded"), "output: %s", m_output);
}

/* The shell has no export transaction: its export neither restarts the
 * inactivity timeout nor goes to the window */
ZTEST(hio_cloud_shell_spool, test_shell_export_no_tx)
{
	stub_page_add(1, STUB_LINE_VECTOR, 0, false);
	stub_page_add(2, NULL, -EBADMSG, false);

	zassert_ok(run(&m_test_shell, "cloud spool export"));
	zassert_equal(g_stub.page_calls, 1);
	zassert_equal(g_stub.tx_touch_calls, 0);
	zassert_equal(g_stub.tx_exported_calls, 0);
}

/* Messages, though without a line */
ZTEST(hio_cloud_shell_spool, test_shell_export_only_markers)
{
	stub_page_add(1, NULL, -EBADMSG, false);
	stub_page_add(2, NULL, -EIO, false);

	zassert_ok(run(&m_test_shell, "cloud spool export"));
	zassert_not_null(strstr(m_output, "message 2 not exported"), "output: %s", m_output);
	zassert_is_null(strstr(m_output, "no message"), "output: %s", m_output);
	zassert_not_null(strstr(m_output, "command succeeded"), "output: %s", m_output);
}

ZTEST(hio_cloud_shell_spool, test_shell_export_fatal)
{
	stub_page_add(1, STUB_LINE_VECTOR, 0, false);
	stub_page_add(2, STUB_LINE_VECTOR STUB_LINE_VECTOR, -ENODEV, true);
	g_stub.page[1].pieces = 1;

	zassert_equal(run(&m_test_shell, "cloud spool export"), -ENODEV);
	/* The line cut short ends with a newline */
	zassert_not_null(strstr(m_output, "2 " STUB_LINE_VECTOR "\r\n"), "output: %s", m_output);
	zassert_not_null(strstr(m_output, "export failed: -19"), "output: %s", m_output);
	zassert_is_null(strstr(m_output, "command succeeded"), "output: %s", m_output);
}

ZTEST(hio_cloud_shell_spool, test_shell_export_invalid)
{
	static const char *const cmds[] = {
		"cloud spool export 0",   "cloud spool export -1",   "cloud spool export x",
		"cloud spool export 2x",  "cloud spool export 2 abc", "cloud spool export 2 1 3",
		"cloud spool export \"\"",
	};

	for (size_t i = 0; i < ARRAY_SIZE(cmds); i++) {
		zassert_not_ok(run(&m_test_shell, cmds[i]), "%s", cmds[i]);
	}

	zassert_equal(g_stub.page_calls, 0);
}

ZTEST(hio_cloud_shell_spool, test_shell_export_refused_on_dummy)
{
	stub_page_add(1, STUB_LINE_VECTOR, 0, false);

	zassert_equal(run(NULL, "cloud spool export"), -ENOTSUP);
	zassert_not_null(strstr(m_output, "AT$SPOOL"), "output: %s", m_output);
	zassert_equal(run(NULL, "cloud spool export 2 5"), -ENOTSUP);
	zassert_equal(g_stub.page_calls, 0);
}

/* Whether @p lines are in m_output in this order, one after another */
static void expect_lines(const char *const *lines, size_t n)
{
	const char *p = m_output;

	for (size_t i = 0; i < n; i++) {
		const char *at = strstr(p, lines[i]);

		zassert_not_null(at, "line `%s` missing or out of order: %s", lines[i], m_output);
		p = at + strlen(lines[i]);
	}
}

ZTEST(hio_cloud_shell_spool, test_shell_state_ready)
{
	g_stub.count = 300;
	g_stub.size = -1;
	g_stub.tx_info = (struct hio_cloud_spool_tx_info){
		.state = HIO_CLOUD_SPOOL_TX_IDLE,
		.count = 300,
		.first = 1797176738000ULL,
		.last = 1797176802000ULL,
		.deleted = 236,
	};

	zassert_ok(run(&m_test_shell, "cloud spool state"));

	static const char *const lines[] = {
		"state: ready\r\n",        "count: 300\r\n",
		"size: -1\r\n",            "export: idle\r\n",
		"export-count: 300\r\n",   "export-first: 1797176738000\r\n",
		"export-last: 1797176802000\r\n", "export-frozen: false\r\n",
		"export-deleted: 236\r\n", "export-error: 0\r\n",
		"command succeeded",
	};
	expect_lines(lines, ARRAY_SIZE(lines));
}

ZTEST(hio_cloud_shell_spool, test_shell_state_held)
{
	g_stub.count = 2;
	g_stub.size = 100;
	g_stub.tx_info = (struct hio_cloud_spool_tx_info){
		.state = HIO_CLOUD_SPOOL_TX_OPEN,
		.count = 5,
		.first = 10,
		.last = 20,
		.frozen = true,
	};

	zassert_ok(run(&m_test_shell, "cloud spool state"));

	static const char *const lines[] = {
		"state: held\r\n",       "count: 2\r\n",         "size: 100\r\n",
		"export: open\r\n",      "export-count: 5\r\n",  "export-first: 10\r\n",
		"export-last: 20\r\n",   "export-frozen: true\r\n",
		"export-deleted: 0\r\n", "export-error: 0\r\n",  "command succeeded",
	};
	expect_lines(lines, ARRAY_SIZE(lines));
}

ZTEST(hio_cloud_shell_spool, test_shell_state_off_wins_over_held)
{
	g_stub.count = 0;
	g_stub.size = 0;
	g_stub.tx_info.state = HIO_CLOUD_SPOOL_TX_OPEN;

	zassert_ok(run(&m_test_shell, "cloud spool state"));
	zassert_not_null(strstr(m_output, "state: off\r\n"), "output: %s", m_output);
	zassert_not_null(strstr(m_output, "export: open\r\n"), "output: %s", m_output);
	zassert_is_null(strstr(m_output, "held"), "output: %s", m_output);
}

ZTEST(hio_cloud_shell_spool, test_shell_state_count_error)
{
	g_stub.count_ret = -EIO;
	g_stub.size = 10;

	zassert_ok(run(&m_test_shell, "cloud spool state"));
	zassert_not_null(strstr(m_output, "count: \r\nsize: 10\r\n"), "output: %s", m_output);
	zassert_not_null(strstr(m_output, "command succeeded"), "output: %s", m_output);
}
