/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#include "mock_backend.h"
#include "stubs.h"

/* HIO includes */
#include <hio/hio_atci.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

/* Standard includes */
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/*
 * The AT$SPOOL command of hio_cloud_atci.c on an ATCI instance over the mock
 * backend of the hio_atci tests, with the export functions stubbed
 * (src/stubs.c). Each test checks the whole response.
 */

HIO_ATCI_DEFINE(test_atci, &mock_backend, 256, 100);

#define WAIT_MS 1000

static char m_snap[MOCK_TX_CAP_SIZE];

/* Sends @p cmd and checks that the response is exactly @p expected */
static void at_expect(const char *cmd, const char *expected)
{
	char line[128];

	mock_tx_reset();
	snprintf(line, sizeof(line), "%s\n", cmd);
	mock_feed(line);

	bool seen = mock_tx_wait_for(expected, WAIT_MS);

	mock_tx_snapshot(m_snap, sizeof(m_snap));
	zassert_true(seen, "%s: expected \"%s\", got \"%s\"", cmd, expected, m_snap);
	zassert_str_equal(m_snap, expected, "%s: expected \"%s\", got \"%s\"", cmd, expected,
			  m_snap);
}

/* The error response of AT$SPOOL: the error number in decimal */
static const char *error_text(int err)
{
	static char text[32];

	snprintf(text, sizeof(text), "ERROR: \"%d\"\r\n\r\n", err);

	return text;
}

static void *suite_setup(void)
{
	int ret = hio_atci_init(&test_atci, NULL, false, 0);
	zassert_ok(ret, "hio_atci_init failed: %d", ret);

	mock_tx_reset();
	mock_feed("AT\n");
	zassert_true(mock_tx_wait_for("OK\r\n", WAIT_MS), "ATCI instance did not become active");

	return NULL;
}

static void test_before(void *fixture)
{
	ARG_UNUSED(fixture);

	stub_reset();
	mock_tx_reset();
}

ZTEST_SUITE(hio_cloud_atci, NULL, suite_setup, test_before, NULL, NULL);

/* The exact text of AT$SPOOL? with the OK: every argument a string literal */
#define QUERY(state, count, size, export, ecount, first, last, frozen, deleted, err)               \
	"$SPOOL: \"state\",\"" state "\"\r\n"                                                      \
	"$SPOOL: \"count\"," count "\r\n"                                                          \
	"$SPOOL: \"size\"," size "\r\n"                                                            \
	"$SPOOL: \"export\",\"" export "\"\r\n"                                                    \
	"$SPOOL: \"export-count\"," ecount "\r\n"                                                  \
	"$SPOOL: \"export-first\"," first "\r\n"                                                   \
	"$SPOOL: \"export-last\"," last "\r\n"                                                     \
	"$SPOOL: \"export-frozen\"," frozen "\r\n"                                                 \
	"$SPOOL: \"export-deleted\"," deleted "\r\n"                                               \
	"$SPOOL: \"export-error\"," err "\r\n"                                                     \
	"OK\r\n"

static void tx_info_set(enum hio_cloud_spool_tx state, uint32_t count, hio_spool_id first,
			hio_spool_id last, bool frozen, uint32_t deleted, int err)
{
	g_stub.tx_info = (struct hio_cloud_spool_tx_info){.state = state,
							  .count = count,
							  .first = first,
							  .last = last,
							  .frozen = frozen,
							  .deleted = deleted,
							  .err = err};
}

/* Idle, no commit since the boot */
ZTEST(hio_cloud_atci, test_query)
{
	g_stub.count = 1681;
	g_stub.size = -1;

	at_expect("AT$SPOOL?", QUERY("ready", "1681", "-1", "idle", "0", "0", "0", "false", "0", "0"));

	g_stub.count = 3;
	g_stub.size = 10;

	at_expect("AT$SPOOL?", QUERY("ready", "3", "10", "idle", "0", "0", "0", "false", "0", "0"));
}

/* ready (idle), held (any other state), off (size 0, wins over held) */
ZTEST(hio_cloud_atci, test_query_state)
{
	g_stub.count = 2;
	g_stub.size = 100;

	tx_info_set(HIO_CLOUD_SPOOL_TX_BOOT, 0, 0, 0, false, 0, 0);
	at_expect("AT$SPOOL?", QUERY("held", "2", "100", "boot", "0", "0", "0", "false", "0", "0"));

	tx_info_set(HIO_CLOUD_SPOOL_TX_OPEN, 0, 0, 0, false, 0, 0);
	at_expect("AT$SPOOL?", QUERY("held", "2", "100", "open", "0", "0", "0", "false", "0", "0"));

	g_stub.size = 0;
	at_expect("AT$SPOOL?", QUERY("off", "2", "0", "open", "0", "0", "0", "false", "0", "0"));

	tx_info_set(HIO_CLOUD_SPOOL_TX_IDLE, 0, 0, 0, false, 0, 0);
	at_expect("AT$SPOOL?", QUERY("off", "2", "0", "idle", "0", "0", "0", "false", "0", "0"));
}

/* The count failed: the key with an empty value, still OK */
ZTEST(hio_cloud_atci, test_query_count_error)
{
	g_stub.count_ret = -EIO;
	g_stub.size = 10;

	at_expect("AT$SPOOL?", QUERY("ready", "", "10", "idle", "0", "0", "0", "false", "0", "0"));
}

ZTEST(hio_cloud_atci, test_query_open)
{
	g_stub.count = 5;
	g_stub.size = 10;

	/* Before the first line */
	tx_info_set(HIO_CLOUD_SPOOL_TX_OPEN, 0, 0, 0, false, 0, 0);
	at_expect("AT$SPOOL?", QUERY("held", "5", "10", "open", "0", "0", "0", "false", "0", "0"));

	tx_info_set(HIO_CLOUD_SPOOL_TX_OPEN, 64, 1797099337000ULL, 1797099341012ULL, false, 0, 0);
	at_expect("AT$SPOOL?", QUERY("held", "5", "10", "open", "64", "1797099337000",
				     "1797099341012", "false", "0", "0"));

	tx_info_set(HIO_CLOUD_SPOOL_TX_OPEN, 64, 1797099337000ULL, 1797099341012ULL, true, 0, 0);
	at_expect("AT$SPOOL?", QUERY("held", "5", "10", "open", "64", "1797099337000",
				     "1797099341012", "true", "0", "0"));
}

ZTEST(hio_cloud_atci, test_query_deleting_error_idle)
{
	g_stub.count = 1681;
	g_stub.size = -1;

	/* The progress of a delete */
	tx_info_set(HIO_CLOUD_SPOOL_TX_DELETING, 64, 1797099337000ULL, 1797099341012ULL, false, 20,
		    0);
	at_expect("AT$SPOOL?", QUERY("held", "1681", "-1", "deleting", "64", "1797099337000",
				     "1797099341012", "false", "20", "0"));

	/* Failed after 20 deletes */
	tx_info_set(HIO_CLOUD_SPOOL_TX_ERROR, 64, 1797099337000ULL, 1797099341012ULL, false, 20,
		    -EIO);
	at_expect("AT$SPOOL?", QUERY("held", "1681", "-1", "error", "64", "1797099337000",
				     "1797099341012", "false", "20", "-5"));

	/* The last commit, deleted */
	tx_info_set(HIO_CLOUD_SPOOL_TX_IDLE, 64, 1797099337000ULL, 1797099341012ULL, false, 64, 0);
	at_expect("AT$SPOOL?", QUERY("ready", "1681", "-1", "idle", "64", "1797099337000",
				     "1797099341012", "false", "64", "0"));

	/* Ids beyond 32 bits print whole, unsigned */
	tx_info_set(HIO_CLOUD_SPOOL_TX_IDLE, 1, 18446744073709551615ULL, 18446744073709551615ULL,
		    false, 1, 0);
	at_expect("AT$SPOOL?", QUERY("ready", "1681", "-1", "idle", "1", "18446744073709551615",
				     "18446744073709551615", "false", "1", "0"));
}

ZTEST(hio_cloud_atci, test_read_line)
{
	g_stub.set_id = true;
	g_stub.id = STUB_ID_VECTOR;
	g_stub.line = STUB_LINE_VECTOR;

	at_expect("AT$SPOOL=\"read\"", "$SPOOL: 1763461760000,\"" STUB_LINE_VECTOR "\"\r\nOK\r\n");

	zassert_equal(g_stub.read_calls, 1);
	zassert_false(g_stub.after_set, "read without <id> must start at the oldest");
	zassert_true(K_TIMEOUT_EQ(g_stub.timeout, K_SECONDS(30)), "lock timeout must be 30 s");
}

ZTEST(hio_cloud_atci, test_read_after_passes_id)
{
	g_stub.ret = -ENOENT;

	at_expect("AT$SPOOL=\"read\",1763461760000", "OK\r\n");

	zassert_equal(g_stub.read_calls, 1);
	zassert_true(g_stub.after_set);
	zassert_equal(g_stub.after, STUB_ID_VECTOR);
}

ZTEST(hio_cloud_atci, test_read_empty)
{
	g_stub.ret = -ENOENT;

	at_expect("AT$SPOOL=\"read\"", "OK\r\n");

	zassert_equal(g_stub.read_calls, 1);
}

static char m_long_line[2048 + 1];
static char m_long_expected[2048 + 64];
static size_t m_hook_tx_len[2];
static char m_hook_snap[2][128];

static void long_line_hook(int piece)
{
	if (piece < (int)ARRAY_SIZE(m_hook_tx_len)) {
		m_hook_tx_len[piece] =
			mock_tx_snapshot(m_hook_snap[piece], sizeof(m_hook_snap[piece]));
	}
}

ZTEST(hio_cloud_atci, test_long_line_streamed)
{
	for (size_t i = 0; i < sizeof(m_long_line) - 1; i++) {
		m_long_line[i] = "0123456789abcdef"[i % 16];
	}
	m_long_line[sizeof(m_long_line) - 1] = '\0';

	g_stub.set_id = true;
	g_stub.id = 5;
	g_stub.line = m_long_line;
	g_stub.hook = long_line_hook;

	snprintf(m_long_expected, sizeof(m_long_expected), "$SPOOL: 5,\"%s\"\r\nOK\r\n",
		 m_long_line);

	at_expect("AT$SPOOL=\"read\"", m_long_expected);

	/* Nothing before the first piece; the prefix goes out with it, the
	 * pieces go out as they come */
	zassert_equal(m_hook_tx_len[0], 0, "output before the first piece: \"%s\"", m_hook_snap[0]);
	zassert_equal(m_hook_tx_len[1], strlen("$SPOOL: 5,\"") + 64);
	zassert_mem_equal(m_hook_snap[1], "$SPOOL: 5,\"", strlen("$SPOOL: 5,\""));
	zassert_mem_equal(&m_hook_snap[1][strlen("$SPOOL: 5,\"")], m_long_line, 64);
}

ZTEST(hio_cloud_atci, test_pop_ok)
{
	g_stub.set_id = true;
	g_stub.id = 7;
	g_stub.line = STUB_LINE_VECTOR;

	at_expect("AT$SPOOL=\"pop\"", "$SPOOL: 7,\"" STUB_LINE_VECTOR "\"\r\nOK\r\n");

	zassert_equal(g_stub.pop_calls, 1);
	zassert_equal(g_stub.read_calls, 0);
	zassert_true(K_TIMEOUT_EQ(g_stub.timeout, K_SECONDS(30)), "lock timeout must be 30 s");
}

ZTEST(hio_cloud_atci, test_pop_empty)
{
	g_stub.ret = -ENOENT;

	at_expect("AT$SPOOL=\"pop\"", "OK\r\n");
}

ZTEST(hio_cloud_atci, test_pop_bad_item_reports_id)
{
	char expected[64];

	g_stub.set_id = true;
	g_stub.id = 5;
	g_stub.ret = -EBADMSG;

	snprintf(expected, sizeof(expected), "$SPOOL: 5,\"\"\r\n%s", error_text(-EBADMSG));
	at_expect("AT$SPOOL=\"pop\"", expected);
}

ZTEST(hio_cloud_atci, test_read_bad_item_reports_id)
{
	char expected[64];

	g_stub.set_id = true;
	g_stub.id = 6;
	g_stub.ret = -ERANGE;

	snprintf(expected, sizeof(expected), "$SPOOL: 6,\"\"\r\n%s", error_text(-ERANGE));
	at_expect("AT$SPOOL=\"read\"", expected);
}

ZTEST(hio_cloud_atci, test_pop_busy)
{
	char expected[64];

	g_stub.set_id = true;
	g_stub.id = 9;
	g_stub.ret = -EBUSY;

	snprintf(expected, sizeof(expected), "$SPOOL: 9,\"\"\r\n%s", error_text(-EBUSY));
	at_expect("AT$SPOOL=\"pop\"", expected);
}

ZTEST(hio_cloud_atci, test_pop_lock_timeout)
{
	g_stub.ret = -EAGAIN;

	at_expect("AT$SPOOL=\"pop\"", error_text(-EAGAIN));
}

ZTEST(hio_cloud_atci, test_pop_error_mid_line_closed)
{
	g_stub.set_id = true;
	g_stub.id = 3;
	g_stub.line = STUB_LINE_VECTOR STUB_LINE_VECTOR;
	g_stub.pieces = 1;
	g_stub.ret = -EIO;

	at_expect("AT$SPOOL=\"pop\"",
		  "$SPOOL: 3,\"" STUB_LINE_VECTOR "\"\r\nERROR: \"-5\"\r\n\r\n");
}

/* Errors that would come for every message: no $SPOOL line, so that the
 * message is not taken for one that cannot be exported. BL12: the number,
 * not the text of the ATCI core (e.g. "Permission denied" for -EACCES). */
ZTEST(hio_cloud_atci, test_read_system_errors_no_marker)
{
	static const int errs[] = {-ENODEV, -EACCES, -EINVAL, -ENOMEM, -EAGAIN};

	g_stub.set_id = true;
	g_stub.id = 4;

	for (size_t i = 0; i < ARRAY_SIZE(errs); i++) {
		g_stub.ret = errs[i];

		at_expect("AT$SPOOL=\"read\"", error_text(errs[i]));
		at_expect("AT$SPOOL=\"pop\"", error_text(errs[i]));

		/* From the export, not from the parser (-EINVAL) */
		zassert_equal(g_stub.read_calls, (int)i + 1, "err %d", errs[i]);
		zassert_equal(g_stub.pop_calls, (int)i + 1, "err %d", errs[i]);
	}
}

/* Errors of the content and of the storage concern the message */
ZTEST(hio_cloud_atci, test_read_message_errors_marker)
{
	static const int errs[] = {-EBADMSG, -EFBIG, -ERANGE, -EFAULT, -EIO, -ENOENT};
	char expected[64];

	g_stub.set_id = true;
	g_stub.id = STUB_ID_VECTOR;

	for (size_t i = 0; i < ARRAY_SIZE(errs); i++) {
		g_stub.ret = errs[i];

		snprintf(expected, sizeof(expected), "$SPOOL: 1763461760000,\"\"\r\n%s",
			 error_text(errs[i]));
		at_expect("AT$SPOOL=\"read\"", expected);
	}
}

/* A storage error of pop concerns the message too (it stays stored) */
ZTEST(hio_cloud_atci, test_pop_storage_error_marker)
{
	char expected[64];

	g_stub.set_id = true;
	g_stub.id = STUB_ID_VECTOR;
	g_stub.ret = -EIO;

	snprintf(expected, sizeof(expected), "$SPOOL: 1763461760000,\"\"\r\n%s",
		 error_text(-EIO));
	at_expect("AT$SPOOL=\"pop\"", expected);
	zassert_equal(g_stub.pop_calls, 1);
}

/* A line cut short by an error of the device: closed, and no marker */
ZTEST(hio_cloud_atci, test_read_system_error_mid_line_closed)
{
	char expected[128];

	g_stub.set_id = true;
	g_stub.id = 3;
	g_stub.line = STUB_LINE_VECTOR STUB_LINE_VECTOR;
	g_stub.pieces = 1;
	g_stub.ret = -ENODEV;

	snprintf(expected, sizeof(expected), "$SPOOL: 3,\"" STUB_LINE_VECTOR "\"\r\n%s",
		 error_text(-ENODEV));
	at_expect("AT$SPOOL=\"read\"", expected);
}

/* A storage error before a message was picked: no identifier */
ZTEST(hio_cloud_atci, test_read_error_without_id)
{
	g_stub.ret = -EIO;

	at_expect("AT$SPOOL=\"read\"", "ERROR: \"-5\"\r\n\r\n");
}

ZTEST(hio_cloud_atci, test_delete)
{
	at_expect("AT$SPOOL=\"delete\",1763461760000", "OK\r\n");

	zassert_equal(g_stub.delete_calls, 1);
	zassert_equal(g_stub.delete_id, STUB_ID_VECTOR);
	zassert_true(K_TIMEOUT_EQ(g_stub.timeout, K_SECONDS(30)), "lock timeout must be 30 s");
}

ZTEST(hio_cloud_atci, test_delete_enoent)
{
	g_stub.ret = -ENOENT;

	at_expect("AT$SPOOL=\"delete\",5", error_text(-ENOENT));

	zassert_equal(g_stub.delete_id, 5);
}

ZTEST(hio_cloud_atci, test_delete_busy)
{
	g_stub.ret = -EBUSY;

	at_expect("AT$SPOOL=\"delete\",5", error_text(-EBUSY));
}

ZTEST(hio_cloud_atci, test_clear)
{
	at_expect("AT$SPOOL=\"clear\"", "OK\r\n");

	zassert_equal(g_stub.clear_calls, 1);
	zassert_true(K_TIMEOUT_EQ(g_stub.timeout, K_SECONDS(30)), "lock timeout must be 30 s");
}

ZTEST(hio_cloud_atci, test_fake_default_1)
{
	at_expect("AT$SPOOL=\"fake\"", "OK\r\n");

	zassert_equal(g_stub.fake_calls, 1);
	zassert_equal(g_stub.fake_count, 1);

	at_expect("AT$SPOOL=\"fake\",3", "OK\r\n");

	zassert_equal(g_stub.fake_calls, 2);
	zassert_equal(g_stub.fake_count, 3);
}

ZTEST(hio_cloud_atci, test_fake_range)
{
	at_expect("AT$SPOOL=\"fake\",0", error_text(-EINVAL));
	at_expect("AT$SPOOL=\"fake\",101", error_text(-EINVAL));
	at_expect("AT$SPOOL=\"fake\",-1", error_text(-EINVAL));

	zassert_equal(g_stub.fake_calls, 0);

	at_expect("AT$SPOOL=\"fake\",100", "OK\r\n");

	zassert_equal(g_stub.fake_calls, 1);
	zassert_equal(g_stub.fake_count, 100);
}

ZTEST(hio_cloud_atci, test_test_cmd)
{
	at_expect("AT$SPOOL=?", "$SPOOL: (\"read\",\"export\",\"pop\",\"delete\",\"clear\","
				"\"fake\",\"begin\",\"commit\",\"rollback\")\r\nOK\r\n");
}

ZTEST(hio_cloud_atci, test_unknown_subcommand)
{
	at_expect("AT$SPOOL=\"foo\"", error_text(-EINVAL));
	at_expect("AT$SPOOL=\"readx\"", error_text(-EINVAL));
	at_expect("AT$SPOOL=read", error_text(-EINVAL));
}

ZTEST(hio_cloud_atci, test_bad_arguments)
{
	at_expect("AT$SPOOL=\"read\",", error_text(-EINVAL));
	at_expect("AT$SPOOL=\"read\",12x", error_text(-EINVAL));
	at_expect("AT$SPOOL=\"read\",18446744073709551616", error_text(-EINVAL));
	at_expect("AT$SPOOL=\"read\",1,2", error_text(-EINVAL));
	at_expect("AT$SPOOL=\"pop\",1", error_text(-EINVAL));
	at_expect("AT$SPOOL=\"delete\"", error_text(-EINVAL));
	at_expect("AT$SPOOL=\"delete\",-1", error_text(-EINVAL));
	at_expect("AT$SPOOL=\"clear\",1", error_text(-EINVAL));
	at_expect("AT$SPOOL=\"fake\",", error_text(-EINVAL));

	zassert_equal(g_stub.read_calls + g_stub.pop_calls + g_stub.delete_calls +
			      g_stub.clear_calls + g_stub.fake_calls,
		      0);

	/* The largest identifier */
	g_stub.ret = -ENOENT;
	at_expect("AT$SPOOL=\"read\",18446744073709551615", "OK\r\n");
	zassert_equal(g_stub.after, UINT64_MAX);
}

/* ---- AT$SPOOL="export" ---- */

/* The line of the message @p id of the test vector */
#define EXPORT_LINE(id) "$SPOOL: " id ",\"" STUB_LINE_VECTOR "\"\r\n"

ZTEST(hio_cloud_atci, test_export_lines)
{
	stub_page_add(1, STUB_LINE_VECTOR, 0, false);
	stub_page_add(2, STUB_LINE_VECTOR, 0, false);
	stub_page_add(3, STUB_LINE_VECTOR, 0, false);

	at_expect("AT$SPOOL=\"export\"",
		  EXPORT_LINE("1") EXPORT_LINE("2") EXPORT_LINE("3") "OK\r\n");

	zassert_equal(g_stub.page_calls, 1);
	zassert_false(g_stub.after_set, "export without <id> must start at the oldest");
	zassert_equal(g_stub.page_count, INT_MAX);
	zassert_true(K_TIMEOUT_EQ(g_stub.timeout, K_SECONDS(30)), "lock timeout must be 30 s");
	zassert_true(K_TIMEOUT_EQ(g_stub.page_time, K_SECONDS(5)), "page time must be 5 s");
}

ZTEST(hio_cloud_atci, test_export_count_and_id)
{
	at_expect("AT$SPOOL=\"export\",20,1763461760000", "OK\r\n");

	zassert_equal(g_stub.page_calls, 1);
	zassert_equal(g_stub.page_count, 20);
	zassert_true(g_stub.after_set);
	zassert_equal(g_stub.after, STUB_ID_VECTOR);

	/* Only the count; one above INT_MAX is cut to it */
	at_expect("AT$SPOOL=\"export\",1", "OK\r\n");
	zassert_equal(g_stub.page_count, 1);
	zassert_false(g_stub.after_set);

	at_expect("AT$SPOOL=\"export\",2147483648", "OK\r\n");
	zassert_equal(g_stub.page_count, INT_MAX);
}

ZTEST(hio_cloud_atci, test_export_after_max)
{
	at_expect("AT$SPOOL=\"export\",5,18446744073709551615", "OK\r\n");

	zassert_equal(g_stub.page_calls, 1);
	zassert_true(g_stub.after_set);
	zassert_equal(g_stub.after, UINT64_MAX);
	zassert_equal(g_stub.page_count, 5);
}

ZTEST(hio_cloud_atci, test_export_empty)
{
	at_expect("AT$SPOOL=\"export\"", "OK\r\n");

	zassert_equal(g_stub.page_calls, 1);
}

ZTEST(hio_cloud_atci, test_export_marker_continues)
{
	stub_page_add(1, STUB_LINE_VECTOR, 0, false);
	stub_page_add(2, NULL, -EBADMSG, false);
	stub_page_add(3, STUB_LINE_VECTOR, 0, false);

	at_expect("AT$SPOOL=\"export\"",
		  EXPORT_LINE("1") "$SPOOL: 2,\"\"\r\n" EXPORT_LINE("3") "OK\r\n");
}

/* An error of the device after lines: no marker */
ZTEST(hio_cloud_atci, test_export_fatal_after_lines)
{
	char expected[256];

	stub_page_add(1, STUB_LINE_VECTOR, 0, false);
	stub_page_add(2, NULL, -ENODEV, true);

	snprintf(expected, sizeof(expected), EXPORT_LINE("1") "%s", error_text(-ENODEV));
	at_expect("AT$SPOOL=\"export\"", expected);
}

/* A line cut short by an error: closed, and no marker */
ZTEST(hio_cloud_atci, test_export_fatal_mid_line_closed)
{
	/* Also errors that end the page only after output (-EFAULT, -ENOENT) */
	static const int errs[] = {-EIO, -EFAULT, -ENOENT};
	char expected[256];

	for (size_t i = 0; i < ARRAY_SIZE(errs); i++) {
		stub_reset();
		stub_page_add(1, STUB_LINE_VECTOR, 0, false);
		stub_page_add(2, STUB_LINE_VECTOR STUB_LINE_VECTOR, errs[i], true);
		g_stub.page[1].pieces = 1;

		snprintf(expected, sizeof(expected), EXPORT_LINE("1") EXPORT_LINE("2") "%s",
			 error_text(errs[i]));
		at_expect("AT$SPOOL=\"export\"", expected);
	}
}

ZTEST(hio_cloud_atci, test_export_lock_timeout)
{
	g_stub.ret = -EAGAIN;

	at_expect("AT$SPOOL=\"export\"", error_text(-EAGAIN));
}

ZTEST(hio_cloud_atci, test_export_invalid_args)
{
	static const char *const cmds[] = {
		"AT$SPOOL=\"export\",0",
		"AT$SPOOL=\"export\",-1",
		"AT$SPOOL=\"export\",x",
		"AT$SPOOL=\"export\",",
		"AT$SPOOL=\"export\",,1",
		"AT$SPOOL=\"export\",2,",
		"AT$SPOOL=\"export\",2,abc",
		"AT$SPOOL=\"export\",2,1,3",
		"AT$SPOOL=\"export\",1,18446744073709551616",
		"AT$SPOOL=\"export\",1x",
	};

	for (size_t i = 0; i < ARRAY_SIZE(cmds); i++) {
		at_expect(cmds[i], error_text(-EINVAL));
	}

	zassert_equal(g_stub.page_calls, 0);
}

/* ---- Export transaction ---- */

ZTEST(hio_cloud_atci, test_tx_begin)
{
	at_expect("AT$SPOOL=\"begin\"", "OK\r\n");

	zassert_equal(g_stub.tx_begin_calls, 1);
	zassert_equal_ptr(g_stub.tx_owner, &test_atci, "the owner is the instance");

	g_stub.tx_ret = -EBUSY;
	at_expect("AT$SPOOL=\"begin\"", error_text(-EBUSY));

	zassert_equal(g_stub.tx_begin_calls, 2);
	zassert_equal(g_stub.tx_rollback_calls, 0);
}

ZTEST(hio_cloud_atci, test_tx_rollback)
{
	at_expect("AT$SPOOL=\"rollback\"", "OK\r\n");

	zassert_equal(g_stub.tx_rollback_calls, 1);
	zassert_equal_ptr(g_stub.tx_owner, &test_atci, "the owner is the instance");

	g_stub.tx_ret = -EPERM;
	at_expect("AT$SPOOL=\"rollback\"", error_text(-EPERM));

	zassert_equal(g_stub.tx_rollback_calls, 2);
	zassert_equal(g_stub.tx_begin_calls, 0);
}

/* The subcommand "state" is gone: it fails like any unknown one */
ZTEST(hio_cloud_atci, test_tx_state_removed)
{
	at_expect("AT$SPOOL=\"state\"", error_text(-EINVAL));

	zassert_equal(g_stub.tx_begin_calls + g_stub.tx_rollback_calls, 0);
}

ZTEST(hio_cloud_atci, test_tx_bad_arguments)
{
	static const char *const cmds[] = {
		"AT$SPOOL=\"begin\",1", "AT$SPOOL=\"begin\",",    "AT$SPOOL=\"rollback\",x",
		"AT$SPOOL=\"state\",0", "AT$SPOOL=\"rollbackx\"", "AT$SPOOL=\"stat\"",
		"AT$SPOOL=\"beginn\"",  "AT$SPOOL=\"commit\",1",  "AT$SPOOL=\"commit\",",
	};

	for (size_t i = 0; i < ARRAY_SIZE(cmds); i++) {
		at_expect(cmds[i], error_text(-EINVAL));
	}

	zassert_equal(g_stub.tx_begin_calls + g_stub.tx_rollback_calls + g_stub.tx_commit_calls, 0);
}

/* Bar 4, 14: the commit answers OK once its record is stored, then its
 * delete runs on the ATCI thread, and its progress and end go out as URCs */
ZTEST(hio_cloud_atci, test_tx_commit)
{
	g_stub.tx_run_steps = 3;
	g_stub.tx_run_total = 5;

	at_expect("AT$SPOOL=\"commit\"", "OK\r\n"
					 "@SPOOL: \"deleting\",0,5\r\n"
					 "@SPOOL: \"deleting\",1,5\r\n"
					 "@SPOOL: \"end\",2\r\n");

	zassert_equal(g_stub.tx_commit_calls, 1);
	zassert_equal_ptr(g_stub.tx_owner, &test_atci, "the owner is the instance");
	zassert_equal(g_stub.tx_run_calls, 1);
	zassert_equal(g_stub.tx_failed_calls, 0);
	zassert_equal_ptr(g_stub.tx_run_thread, test_atci.thread, "not on the ATCI thread");
	zassert_equal(g_stub.tx_run_tx_len, strlen("OK\r\n"), "the delete ran before the OK");

	/* An empty window */
	stub_reset();
	g_stub.tx_run_steps = 1;

	at_expect("AT$SPOOL=\"commit\"", "OK\r\n@SPOOL: \"end\",0\r\n");

	/* The next command after the delete */
	at_expect("AT$SPOOL=\"rollback\"", "OK\r\n");
}

/* Bar 8: a failed delete ends with the error URC */
ZTEST(hio_cloud_atci, test_tx_commit_delete_error)
{
	g_stub.tx_run_steps = 2;
	g_stub.tx_run_total = 5;
	g_stub.tx_run_err = -EIO;

	at_expect("AT$SPOOL=\"commit\"", "OK\r\n"
					 "@SPOOL: \"deleting\",0,5\r\n"
					 "@SPOOL: \"end\",\"error\",-5\r\n");
}

/* A commit whose delete cannot be deferred: no delete before the answer, the
 * error, ERROR (hio_cloud_spool_tx_failed()) */
ZTEST(hio_cloud_atci, test_tx_commit_no_defer)
{
	g_stub.tx_commit_defer = true;

	at_expect("AT$SPOOL=\"commit\"", error_text(-EBUSY));
	/* The deferred function of the command ran before the next one */
	at_expect("AT$SPOOL=\"rollback\"", "OK\r\n");

	zassert_equal(g_stub.tx_run_calls, 0);
	zassert_equal(g_stub.tx_failed_calls, 1);
	zassert_equal(g_stub.tx_failed_err, -EBUSY);
	zassert_equal(g_stub.tx_commit_defer_runs, 1);
}

/* Bar 7: a refused commit (no transaction, another owner, the record not
 * stored) answers the error and deletes nothing */
ZTEST(hio_cloud_atci, test_tx_commit_refused)
{
	static const int errs[] = {-ENOENT, -EBUSY, -EIO};

	for (size_t i = 0; i < ARRAY_SIZE(errs); i++) {
		g_stub.tx_commit_ret = errs[i];

		at_expect("AT$SPOOL=\"commit\"", error_text(errs[i]));
	}

	zassert_equal(g_stub.tx_commit_calls, ARRAY_SIZE(errs));
	zassert_equal(g_stub.tx_run_calls, 0);
}

/* A page restarts the inactivity timeout of the transaction of the instance
 * before it starts, and each line closed whole and each marker goes to its
 * window with the bound of the page */
ZTEST(hio_cloud_atci, test_tx_export_window)
{
	stub_page_add(10, STUB_LINE_VECTOR, 0, false);
	stub_page_add(11, NULL, -EBADMSG, false);
	stub_page_add(12, STUB_LINE_VECTOR, 0, false);

	at_expect("AT$SPOOL=\"export\",5,9", "$SPOOL: 10,\"" STUB_LINE_VECTOR "\"\r\n"
					     "$SPOOL: 11,\"\"\r\n"
					     "$SPOOL: 12,\"" STUB_LINE_VECTOR "\"\r\nOK\r\n");

	zassert_equal(g_stub.tx_touch_calls, 1);
	zassert_equal(g_stub.tx_touch_page_calls, 0, "touched after the page");
	zassert_equal(g_stub.tx_exported_calls, 3);

	static const struct {
		hio_spool_id id;
		int err;
	} calls[] = {{10, 0}, {11, -EBADMSG}, {12, 0}};

	for (int i = 0; i < 3; i++) {
		const struct stub_tx_exported *e = &g_stub.tx_exported[i];

		zassert_equal_ptr(e->owner, &test_atci);
		zassert_true(e->after_set);
		zassert_equal(e->after, 9);
		zassert_equal(e->id, calls[i].id);
		zassert_equal(e->err, calls[i].err);
	}

	/* A line goes to the window once it is closed */
	zassert_true(g_stub.tx_exported[0].tx_len > 3);
	zassert_mem_equal(&m_mock.tx_buf[g_stub.tx_exported[0].tx_len - 3], "\"\r\n", 3);

	/* From the oldest one */
	stub_reset();
	stub_page_add(10, STUB_LINE_VECTOR, 0, false);

	at_expect("AT$SPOOL=\"export\"", "$SPOOL: 10,\"" STUB_LINE_VECTOR "\"\r\nOK\r\n");

	zassert_equal(g_stub.tx_touch_calls, 1);
	zassert_equal(g_stub.tx_exported_calls, 1);
	zassert_false(g_stub.tx_exported[0].after_set);
}

/* A line cut short and an error that ends the page do not go to the window */
ZTEST(hio_cloud_atci, test_tx_export_cut_line)
{
	stub_page_add(1, STUB_LINE_VECTOR, 0, false);
	stub_page_add(2, STUB_LINE_VECTOR STUB_LINE_VECTOR, -EIO, true);
	g_stub.page[1].pieces = 1;

	at_expect("AT$SPOOL=\"export\"", "$SPOOL: 1,\"" STUB_LINE_VECTOR "\"\r\n"
					 "$SPOOL: 2,\"" STUB_LINE_VECTOR "\"\r\n"
					 "ERROR: \"-5\"\r\n\r\n");

	zassert_equal(g_stub.tx_exported_calls, 1);
	zassert_equal(g_stub.tx_exported[0].id, 1);

	stub_reset();
	stub_page_add(2, NULL, -ENODEV, true);

	at_expect("AT$SPOOL=\"export\"", error_text(-ENODEV));

	zassert_equal(g_stub.tx_exported_calls, 0);
}

/* The end of the session of an instance ends its transaction */
ZTEST(hio_cloud_atci, test_tx_disconnect)
{
	m_mock.handler(HIO_ATCI_BACKEND_EVT_TX_RDY, m_mock.handler_ctx);
	zassert_equal(g_stub.tx_disconnected_calls, 0);

	m_mock.handler(HIO_ATCI_BACKEND_EVT_DISABLED, m_mock.handler_ctx);

	zassert_equal(g_stub.tx_disconnected_calls, 1);
	zassert_equal_ptr(g_stub.tx_owner, &test_atci, "the owner is the instance");

	/* Still active */
	at_expect("AT$SPOOL=\"begin\"", "OK\r\n");
}
