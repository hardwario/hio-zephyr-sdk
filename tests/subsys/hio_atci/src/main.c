/*
 * Copyright (c) 2025 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#include "mock_backend.h"

/* HIO includes */
#include <hio/hio_atci.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/sys/crc.h>

/* Standard includes */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/*
 * Test layout
 * ===========
 *
 * The hio_atci subsystem is built by the west module (CONFIG_HIO_ATCI=y). This
 * file provides:
 *   - one ATCI instance wired to the mock transport backend of
 *     mock_backend.c (RX ring + TX capture buffer),
 *   - a set of test-only commands registered with HIO_ATCI_CMD_REGISTER,
 *   - the ztest suite.
 *
 * The ATCI core runs its own thread; tests feed bytes into the RX ring and
 * poll the TX capture buffer until the expected substring/bytes appear.
 */

/* Single ATCI instance under test. The symbol name "test_atci" is also the
 * instance name (STRINGIFY(_name)) used by hio_atci_get_by_name. */
HIO_ATCI_DEFINE(test_atci, &mock_backend, 256, 100);

#define WAIT_DEFAULT 1000

/* -------------------------------------------------------------------------- */
/* Test-only commands                                                         */
/* -------------------------------------------------------------------------- */

/* +ERRC: returns whatever error code the test stored. Used to check the exact
 * bytes of the error-line mapping. */
static int m_errc_ret;

static int errc_action(const struct hio_atci *atci)
{
	ARG_UNUSED(atci);
	return m_errc_ret;
}
HIO_ATCI_CMD_REGISTER(test_errc, "+ERRC", HIO_ATCI_CMD_ACL_FLAGS_NONE, errc_action, NULL, NULL,
		      NULL, "error code probe");

/* +T: a command exercising all four handler slots. */
static volatile int m_t_action_calls;
static volatile int m_t_read_calls;
static volatile int m_t_test_calls;
static char m_t_set_arg[64];

static int t_action(const struct hio_atci *atci)
{
	m_t_action_calls++;
	hio_atci_printfln(atci, "+T: action");
	return 0;
}

static int t_set(const struct hio_atci *atci, char *argv)
{
	strncpy(m_t_set_arg, argv ? argv : "", sizeof(m_t_set_arg) - 1);
	m_t_set_arg[sizeof(m_t_set_arg) - 1] = '\0';
	hio_atci_printfln(atci, "+T: set %s", m_t_set_arg);
	return 0;
}

static int t_read(const struct hio_atci *atci)
{
	m_t_read_calls++;
	hio_atci_printfln(atci, "+T: read");
	return 0;
}

static int t_test(const struct hio_atci *atci)
{
	m_t_test_calls++;
	hio_atci_printfln(atci, "+T: test");
	return 0;
}
HIO_ATCI_CMD_REGISTER(test_t, "+T", HIO_ATCI_CMD_ACL_FLAGS_NONE, t_action, t_set, t_read, t_test,
		      "all handlers");

/* $X: a command that emits a deferred URC, then a partial line via two printf
 * calls, finished by println. */
static int x_action(const struct hio_atci *atci)
{
	hio_atci_broadcast("@DEFERRED");
	hio_atci_printf(atci, "$X: ");
	hio_atci_printf(atci, "partial");
	hio_atci_printfln(atci, "-line");
	return 0;
}
HIO_ATCI_CMD_REGISTER(test_x, "$X", HIO_ATCI_CMD_ACL_FLAGS_NONE, x_action, NULL, NULL, NULL,
		      "deferred urc");

/* $SLOW: a command that sleeps mid-output between two printf calls. The ATCI
 * thread holds the instance mutex for the whole duration, so a broadcast from
 * another thread cannot interleave. */
static int slow_action(const struct hio_atci *atci)
{
	hio_atci_printf(atci, "$SLOW: ");
	k_msleep(100);
	hio_atci_printfln(atci, "done");
	return 0;
}
HIO_ATCI_CMD_REGISTER(test_slow, "$SLOW", HIO_ATCI_CMD_ACL_FLAGS_NONE, slow_action, NULL, NULL,
		      NULL, "slow handler");

/* +SEC: a command gated by non-zero auth flags. */
static int sec_action(const struct hio_atci *atci)
{
	hio_atci_printfln(atci, "+SEC: ok");
	return 0;
}
HIO_ATCI_CMD_REGISTER(test_sec, "+SEC", 1, sec_action, NULL, NULL, NULL, "auth-gated probe");

/* $ERR: a command that reports its failure with hio_atci_error() (like the
 * login and config commands do), which sets ctx->ret_printed. */
static int err_action(const struct hio_atci *atci)
{
	hio_atci_error(atci, "\"boom\"");
	return -EINVAL;
}
HIO_ATCI_CMD_REGISTER(test_err, "$ERR", HIO_ATCI_CMD_ACL_FLAGS_NONE, err_action, NULL, NULL,
		      NULL, "hio_atci_error probe");

/* $DEFER: defers defer_fn() with hio_atci_defer(), which prints a line after
 * the response. Every call of hio_atci_defer() and of defer_fn() is
 * recorded. */
static struct {
	int ret_null;   /* hio_atci_defer() with no function, from the handler */
	int ret;        /* hio_atci_defer() of defer_fn() */
	int ret_second; /* hio_atci_defer() of defer_fn_second() */
	int ret_in_fn;  /* hio_atci_defer() from defer_fn() */
	int calls;
	int second_calls;
	const struct hio_atci *atci;
	void *user_data;
	char seen[256]; /* TX capture when defer_fn() starts */
	bool wait;      /* defer_fn() waits for m_defer_go */
	int wait_ret;
	int handler_ret;     /* returned by the handler */
	bool urc_in_handler; /* the handler broadcasts @IN_HANDLER */
	bool urc_in_fn;      /* defer_fn() broadcasts @IN_FN */
} m_defer;

static K_SEM_DEFINE(m_defer_started, 0, 1);
static K_SEM_DEFINE(m_defer_go, 0, 1);

static void defer_fn(const struct hio_atci *atci, void *user_data)
{
	m_defer.calls++;
	m_defer.atci = atci;
	m_defer.user_data = user_data;
	mock_tx_snapshot(m_defer.seen, sizeof(m_defer.seen));
	m_defer.ret_in_fn = hio_atci_defer(atci, defer_fn, NULL);

	if (m_defer.wait) {
		k_sem_give(&m_defer_started);
		/* Bounded: a broadcast blocked by the ATCI thread shows as a
		 * timeout instead of a hang */
		m_defer.wait_ret = k_sem_take(&m_defer_go, K_MSEC(500));
	}

	if (m_defer.urc_in_fn) {
		hio_atci_broadcast("@IN_FN");
	}

	hio_atci_printfln(atci, "$DEFER: done");
}

static void defer_fn_second(const struct hio_atci *atci, void *user_data)
{
	ARG_UNUSED(atci);
	ARG_UNUSED(user_data);
	m_defer.second_calls++;
}

static int defer_action(const struct hio_atci *atci)
{
	m_defer.ret_null = hio_atci_defer(atci, NULL, NULL);
	m_defer.ret = hio_atci_defer(atci, defer_fn, &m_defer);
	m_defer.ret_second = hio_atci_defer(atci, defer_fn_second, NULL);
	hio_atci_printfln(atci, "$DEFER: queued");

	if (m_defer.urc_in_handler) {
		hio_atci_broadcast("@IN_HANDLER");
	}

	return m_defer.handler_ret;
}
HIO_ATCI_CMD_REGISTER(test_defer, "$DEFER", HIO_ATCI_CMD_ACL_FLAGS_NONE, defer_action, NULL,
		      NULL, NULL, "deferred function");

/* A second instance on the mock backend, never initialized: only its backend
 * event is faked, to tell the instances apart in the disable listener */
HIO_ATCI_DEFINE(test_atci_other, &mock_backend, 256, 100);

/* Two disable listeners, each recording its calls */
static int m_disabled_calls[2];
static const struct hio_atci *m_disabled_atci[2];

static void on_disabled_a(const struct hio_atci *atci)
{
	m_disabled_calls[0]++;
	m_disabled_atci[0] = atci;
}
HIO_ATCI_DISABLE_LISTENER_DEFINE(test_listener_a, on_disabled_a);

static void on_disabled_b(const struct hio_atci *atci)
{
	m_disabled_calls[1]++;
	m_disabled_atci[1] = atci;
}
HIO_ATCI_DISABLE_LISTENER_DEFINE(test_listener_b, on_disabled_b);

/* Auth callback mirroring hio_atci_login: gate flagged commands on the
 * per-instance session state. */
static int auth_check_like_login(const struct hio_atci *atci, const struct hio_atci_cmd *cmd,
				 enum hio_atci_cmd_type type, void *user_data)
{
	ARG_UNUSED(type);
	ARG_UNUSED(user_data);

	if (!cmd || cmd->auth_flags == 0) {
		return 0;
	}

	return hio_atci_auth_get(atci) ? 0 : -EACCES;
}

/* -------------------------------------------------------------------------- */
/* CRC helper                                                                 */
/* -------------------------------------------------------------------------- */

/* Build "<cmd>\t<8-hex-CRC>". crc32_ieee_update(0, cmd, len) is the STANDARD
 * CRC-32 (zlib-compatible): the Zephyr implementation applies the 0xFFFFFFFF
 * init and final XOR internally, so host tooling can use plain zlib crc32. */
static void build_crc_cmd(char *dst, size_t dst_size, const char *cmd)
{
	uint32_t crc = crc32_ieee_update(0, (const uint8_t *)cmd, strlen(cmd));
	snprintf(dst, dst_size, "%s\t%08X", cmd, crc);
}

/* -------------------------------------------------------------------------- */
/* Suite setup                                                                */
/* -------------------------------------------------------------------------- */

static void *suite_setup(void)
{
	int ret = hio_atci_init(&test_atci, NULL, false, 0);
	zassert_ok(ret, "hio_atci_init failed: %d", ret);

	/* Wait for the thread to reach the ACTIVE state by checking that a
	 * trivial command is answered. */
	mock_tx_reset();
	mock_feed("AT\n");
	zassert_true(mock_tx_wait_for("OK\r\n", WAIT_DEFAULT),
		     "ATCI instance did not become active");

	return NULL;
}

static void test_before(void *fixture)
{
	ARG_UNUSED(fixture);
	mock_tx_reset();

	/* Defensively reset CRC mode so a failed restore in a CRC test cannot
	 * corrupt subsequent tests. Default build is CRC disabled. */
	test_atci.ctx->crc_mode = 0;
	test_atci.ctx->crc = 0;

	m_errc_ret = 0;
	m_t_action_calls = 0;
	m_t_read_calls = 0;
	m_t_test_calls = 0;
	m_t_set_arg[0] = '\0';

	memset(&m_defer, 0, sizeof(m_defer));
	k_sem_reset(&m_defer_started);
	k_sem_reset(&m_defer_go);

	memset(m_disabled_calls, 0, sizeof(m_disabled_calls));
	memset(m_disabled_atci, 0, sizeof(m_disabled_atci));
}

ZTEST_SUITE(hio_atci, NULL, suite_setup, test_before, NULL, NULL);

/* -------------------------------------------------------------------------- */
/* Tests                                                                      */
/* -------------------------------------------------------------------------- */

/* 1. "AT\n" -> "OK\r\n". */
ZTEST(hio_atci, test_at_ok)
{
	mock_feed("AT\n");
	zassert_true(mock_tx_wait_for("OK\r\n", WAIT_DEFAULT), "no OK response");

	char snap[256];
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "OK\r\n", "unexpected response: '%s'", snap);
}

/* 2. Unknown command vs malformed command. */
ZTEST(hio_atci, test_command_not_found_and_invalid)
{
	mock_feed("ATXX\n");
	zassert_true(mock_tx_wait_for("ERROR: \"Command not found\"\r\n", WAIT_DEFAULT),
		     "expected Command not found");

	mock_tx_reset();

	/* Does not start with "AT" -> -ENOMSG -> "Invalid command". */
	mock_feed("XX\n");
	zassert_true(mock_tx_wait_for("ERROR: \"Invalid command\"\r\n", WAIT_DEFAULT),
		     "expected Invalid command");
}

/* 3. Exact-byte error-code mapping regression (-EIO, -ENOMEM). */
ZTEST(hio_atci, test_error_code_mapping_exact_bytes)
{
	char snap[256];

	m_errc_ret = -EIO;
	mock_feed("AT+ERRC\n");
	zassert_true(mock_tx_wait_for("ERROR: \"I/O error\"\r\n", WAIT_DEFAULT),
		     "no response for -EIO");
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "ERROR: \"I/O error\"\r\n", "EIO line wrong: '%s'", snap);

	mock_tx_reset();

	m_errc_ret = -ENOMEM;
	mock_feed("AT+ERRC\n");
	zassert_true(mock_tx_wait_for("ERROR: \"Out of memory\"\r\n", WAIT_DEFAULT),
		     "no response for -ENOMEM");
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "ERROR: \"Out of memory\"\r\n", "ENOMEM line wrong: '%s'", snap);
}

/* 4. Dispatch to action/set/read/test. */
ZTEST(hio_atci, test_dispatch_all_handlers)
{
	char snap[256];

	/* AT+T -> action */
	mock_feed("AT+T\n");
	zassert_true(mock_tx_wait_for("OK\r\n", WAIT_DEFAULT), "action: no OK");
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "+T: action\r\nOK\r\n", "action output wrong: '%s'", snap);
	zassert_equal(m_t_action_calls, 1, "action not called once");

	/* AT+T=abc -> set receives "abc" */
	mock_tx_reset();
	mock_feed("AT+T=abc\n");
	zassert_true(mock_tx_wait_for("OK\r\n", WAIT_DEFAULT), "set: no OK");
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "+T: set abc\r\nOK\r\n", "set output wrong: '%s'", snap);
	zassert_str_equal(m_t_set_arg, "abc", "set arg wrong: '%s'", m_t_set_arg);

	/* AT+T? -> read */
	mock_tx_reset();
	mock_feed("AT+T?\n");
	zassert_true(mock_tx_wait_for("OK\r\n", WAIT_DEFAULT), "read: no OK");
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "+T: read\r\nOK\r\n", "read output wrong: '%s'", snap);
	zassert_equal(m_t_read_calls, 1, "read not called once");

	/* AT+T=? -> test */
	mock_tx_reset();
	mock_feed("AT+T=?\n");
	zassert_true(mock_tx_wait_for("OK\r\n", WAIT_DEFAULT), "test: no OK");
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "+T: test\r\nOK\r\n", "test output wrong: '%s'", snap);
	zassert_equal(m_t_test_calls, 1, "test not called once");
}

/* 5. AT$CRC set/read consistency. */
ZTEST(hio_atci, test_crc_set_read_consistency)
{
	char snap[256];

	/* Enable strict CRC. The mode changes inside the set handler, i.e.
	 * before the response is framed, so the "OK" of THIS command already
	 * carries a CRC trailer — wait for the OK substring only. */
	mock_feed("AT$CRC=1\n");
	zassert_true(mock_tx_wait_for("OK", WAIT_DEFAULT), "AT$CRC=1 no OK");

	/* AT$CRC? must report 1 (regression: used to be inverted). The command
	 * now needs a valid CRC trailer because strict mode is active. */
	mock_tx_reset();
	{
		char cmd[64];
		build_crc_cmd(cmd, sizeof(cmd), "AT$CRC?");
		strcat(cmd, "\n");
		mock_feed(cmd);
	}
	/* In strict mode the CRC trailer "\t%08X\r\n" is appended to the FINAL
	 * line of the response (OK) only; intermediate lines printed by the
	 * handler end with plain CRLF and the CRC accumulates across the whole
	 * response. */
	zassert_true(mock_tx_wait_for("OK\t", WAIT_DEFAULT), "expected OK with CRC trailer");
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_not_null(strstr(snap, "$CRC: 1\r\n"), "missing '$CRC: 1' line: '%s'", snap);

	/* Disable CRC again (valid CRC required because strict mode active). */
	mock_tx_reset();
	{
		char cmd[64];
		build_crc_cmd(cmd, sizeof(cmd), "AT$CRC=0");
		strcat(cmd, "\n");
		mock_feed(cmd);
	}
	zassert_true(mock_tx_wait_for("OK", WAIT_DEFAULT), "AT$CRC=0 no OK");

	/* Now in plain mode: AT$CRC? -> "$CRC: 0\r\nOK\r\n" exactly. */
	mock_tx_reset();
	mock_feed("AT$CRC?\n");
	zassert_true(mock_tx_wait_for("OK\r\n", WAIT_DEFAULT), "AT$CRC? no OK");
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "$CRC: 0\r\nOK\r\n", "plain $CRC read wrong: '%s'", snap);
}

/* 6. Strict CRC roundtrip: valid / wrong / missing. */
ZTEST(hio_atci, test_crc_strict_roundtrip)
{
	char cmd[64];
	char snap[256];

	/* Enter strict mode. */
	mock_feed("AT$CRC=1\n");
	zassert_true(mock_tx_wait_for("OK", WAIT_DEFAULT), "AT$CRC=1 no OK");

	/* Valid CRC -> OK with trailer. */
	mock_tx_reset();
	build_crc_cmd(cmd, sizeof(cmd), "AT");
	strcat(cmd, "\n");
	mock_feed(cmd);
	zassert_true(mock_tx_wait_for("OK\t", WAIT_DEFAULT), "valid CRC: no OK with trailer");

	/* Wrong CRC -> CRC mismatch. */
	mock_tx_reset();
	mock_feed("AT\t00000000\n");
	zassert_true(mock_tx_wait_for("ERROR: \"CRC mismatch\"", WAIT_DEFAULT),
		     "wrong CRC: expected mismatch");

	/* Missing CRC (too short / no tab) -> Invalid CRC format. */
	mock_tx_reset();
	mock_feed("AT+T\n");
	zassert_true(mock_tx_wait_for("ERROR: \"Invalid CRC format\"", WAIT_DEFAULT),
		     "missing CRC: expected format error");

	/* Restore disabled mode (valid CRC still required). */
	mock_tx_reset();
	build_crc_cmd(cmd, sizeof(cmd), "AT$CRC=0");
	strcat(cmd, "\n");
	mock_feed(cmd);
	zassert_true(mock_tx_wait_for("OK", WAIT_DEFAULT), "restore AT$CRC=0 no OK");

	/* Confirm plain framing is back. */
	mock_tx_reset();
	mock_feed("AT\n");
	zassert_true(mock_tx_wait_for("OK\r\n", WAIT_DEFAULT), "plain framing not restored");
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "OK\r\n", "plain framing wrong: '%s'", snap);
}

/* 7. Cross-thread URC with no command in flight. */
ZTEST(hio_atci, test_urc_cross_thread)
{
	int ret = hio_atci_broadcast("@TEST");
	zassert_ok(ret, "broadcast failed: %d", ret);

	zassert_true(mock_tx_wait_for("@TEST\r\n", WAIT_DEFAULT), "URC not emitted");

	char snap[256];
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "@TEST\r\n", "URC line wrong: '%s'", snap);
}

/* 8. Deferred URC: broadcast issued from inside a handler is flushed AFTER the
 *    complete response. */
ZTEST(hio_atci, test_urc_deferred_after_response)
{
	mock_feed("AT$X\n");
	zassert_true(mock_tx_wait_for("@DEFERRED\r\n", WAIT_DEFAULT), "deferred URC missing");

	char snap[256];
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "$X: partial-line\r\nOK\r\n@DEFERRED\r\n",
			  "deferred ordering wrong: '%s'", snap);
}

/* 9. URC vs long handler from another thread: the response line stays
 *    contiguous and the URC only appears after "OK\r\n". */
ZTEST(hio_atci, test_urc_vs_long_handler)
{
	mock_feed("AT$SLOW\n");

	/* Wait until the handler has emitted its partial line. That proves the
	 * ATCI thread is inside the handler holding the instance mutex (and now
	 * sleeping), so the upcoming broadcast is guaranteed to block rather than
	 * race ahead of the response. */
	zassert_true(mock_tx_wait_for("$SLOW: ", WAIT_DEFAULT), "handler did not start");

	/* This blocks on the instance mutex until the handler (and response
	 * framing) completes. */
	int ret = hio_atci_broadcast("@URC");
	zassert_ok(ret, "broadcast failed: %d", ret);

	zassert_true(mock_tx_wait_for("@URC\r\n", WAIT_DEFAULT), "URC missing");

	char snap[256];
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "$SLOW: done\r\nOK\r\n@URC\r\n",
			  "URC interleaved into response: '%s'", snap);
}

/* 10. Command buffer overflow discards the long garbage line. */
ZTEST(hio_atci, test_cmd_buffer_overflow)
{
	/* process_ch stores a char while cmd_buff_len < BUFF_SIZE - 1, otherwise
	 * it logs an overflow and clears the buffer (resetting len to 0). The
	 * fill/clear cycle therefore has period BUFF_SIZE: after every
	 * BUFF_SIZE characters the buffer is back to empty. Feeding an exact
	 * multiple of BUFF_SIZE leaves the buffer empty, so the following "\n"
	 * sees len < 2 in process() and emits nothing. The subsequent "AT\n"
	 * then yields exactly one OK. */
	static char garbage[2 * CONFIG_HIO_ATCI_CMD_BUFF_SIZE + 1];
	memset(garbage, 'A', 2 * CONFIG_HIO_ATCI_CMD_BUFF_SIZE);
	garbage[2 * CONFIG_HIO_ATCI_CMD_BUFF_SIZE] = '\0';

	mock_feed(garbage);
	mock_feed("\n");
	mock_feed("AT\n");

	zassert_true(mock_tx_wait_for("OK\r\n", WAIT_DEFAULT), "no OK after overflow");

	char snap[256];
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "OK\r\n", "overflow produced extra output: '%s'", snap);
}

/* 11. ESC clears the command buffer. */
ZTEST(hio_atci, test_esc_clears_buffer)
{
	mock_feed("ATGARBAGE\x1b");
	mock_feed("AT\n");

	zassert_true(mock_tx_wait_for("OK\r\n", WAIT_DEFAULT), "no OK after ESC");

	char snap[256];
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "OK\r\n", "ESC did not clear buffer: '%s'", snap);
}

/* 12. hio_atci_get_by_name: exact match only, no prefix matching. */
ZTEST(hio_atci, test_get_by_name_exact)
{
	const struct hio_atci *atci = NULL;

	int ret = hio_atci_get_by_name("test_atci", &atci);
	zassert_ok(ret, "exact name lookup failed: %d", ret);
	zassert_not_null(atci, "instance pointer not set");

	/* A strict prefix must NOT match (regression: used to prefix-match). */
	atci = NULL;
	ret = hio_atci_get_by_name("test_atc", &atci);
	zassert_equal(ret, -ENOENT, "prefix lookup should fail, got %d", ret);
}

/* 13. Per-instance auth gating + auto-logout on backend disconnect. */
ZTEST(hio_atci, test_auth_gating_and_disconnect_logout)
{
	/* The default auth callback denies any command with non-zero flags. */
	mock_feed("AT+SEC\n");
	zassert_true(mock_tx_wait_for("ERROR: \"Permission denied\"\r\n", WAIT_DEFAULT),
		     "expected permission denied with default callback");

	/* Login-like callback gating on the per-instance session state. */
	hio_atci_set_auth_check_cb(auth_check_like_login, NULL);

	mock_tx_reset();
	mock_feed("AT+SEC\n");
	zassert_true(mock_tx_wait_for("ERROR: \"Permission denied\"\r\n", WAIT_DEFAULT),
		     "expected permission denied before login");

	/* Login. */
	hio_atci_auth_set(&test_atci, true);
	zassert_true(hio_atci_auth_get(&test_atci), "auth state not set");

	mock_tx_reset();
	mock_feed("AT+SEC\n");
	zassert_true(mock_tx_wait_for("+SEC: ok\r\nOK\r\n", WAIT_DEFAULT),
		     "expected success after login");

	/* Backend disconnect must end the session automatically. */
	m_mock.handler(HIO_ATCI_BACKEND_EVT_DISABLED, m_mock.handler_ctx);
	zassert_false(hio_atci_auth_get(&test_atci), "session not cleared on disconnect");

	mock_tx_reset();
	mock_feed("AT+SEC\n");
	zassert_true(mock_tx_wait_for("ERROR: \"Permission denied\"\r\n", WAIT_DEFAULT),
		     "expected permission denied after disconnect");
}

/* Run AT$ERR (its handler prints via hio_atci_error) and wait until its
 * response, including the final endline, is complete. */
static void run_err_cmd(void)
{
	mock_tx_reset();
	mock_feed("AT$ERR\n");
	zassert_true(mock_tx_wait_for("ERROR: \"boom\"\r\n\r\n", WAIT_DEFAULT),
		     "AT$ERR: no complete response");
	mock_tx_reset();
}

/* 14. A command answered via hio_atci_error() must not suppress the status
 *     line of the next command that fails or succeeds before dispatch (bare
 *     "AT", unknown command, CRC error). Regression: ret_printed stayed set
 *     and those commands got only the endline, no OK/ERROR. */
ZTEST(hio_atci, test_status_after_hio_atci_error)
{
	char snap[256];

	run_err_cmd();
	mock_feed("AT\n");
	zassert_true(mock_tx_wait_for("OK\r\n", WAIT_DEFAULT), "bare AT: no OK after error");
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "OK\r\n", "bare AT output wrong: '%s'", snap);

	run_err_cmd();
	mock_feed("ATXX\n");
	zassert_true(mock_tx_wait_for("ERROR: \"Command not found\"\r\n", WAIT_DEFAULT),
		     "unknown command: no status after error");
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "ERROR: \"Command not found\"\r\n",
			  "unknown command output wrong: '%s'", snap);

	run_err_cmd();
	mock_feed("XX\n");
	zassert_true(mock_tx_wait_for("ERROR: \"Invalid command\"\r\n", WAIT_DEFAULT),
		     "invalid command: no status after error");

	/* Strict CRC mode, switched directly (the ATCI thread is idle). */
	run_err_cmd();
	test_atci.ctx->crc_mode = 1;
	mock_feed("AT\t00000000\n");
	/* The CRC trailer is the last write of the response; wait for it so
	 * the mode is not restored while the response is still being framed. */
	bool seen = mock_tx_wait_for("ERROR: \"CRC mismatch\"\t", WAIT_DEFAULT);
	test_atci.ctx->crc_mode = 0;
	zassert_true(seen, "bad CRC: no status after error");
}

/* Run AT$DEFER (plus `extra` in the same input) and wait for `last` */
static void run_defer(const char *extra, const char *last)
{
	char input[64];

	snprintf(input, sizeof(input), "AT$DEFER\n%s", extra);
	mock_feed(input);
	zassert_true(mock_tx_wait_for(last, WAIT_DEFAULT), "no '%s'", last);
}

/* 15. A deferred function runs once on the ATCI thread, after the complete
 *     response, and may print after it. */
ZTEST(hio_atci, test_defer_runs_once_after_response)
{
	char snap[256];

	run_defer("", "$DEFER: done\r\n");

	zassert_ok(m_defer.ret);
	zassert_equal(m_defer.calls, 1);
	zassert_equal_ptr(m_defer.atci, &test_atci);
	zassert_equal_ptr(m_defer.user_data, &m_defer);
	zassert_str_equal(m_defer.seen, "$DEFER: queued\r\nOK\r\n",
			  "ran before the response was complete: '%s'", m_defer.seen);

	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "$DEFER: queued\r\nOK\r\n$DEFER: done\r\n", "output: '%s'", snap);

	/* Not again with the next command */
	mock_tx_reset();
	mock_feed("AT\n");
	zassert_true(mock_tx_wait_for("OK\r\n", WAIT_DEFAULT));
	zassert_equal(m_defer.calls, 1);
}

/* 16. One deferred function per command; no function is -EINVAL. */
ZTEST(hio_atci, test_defer_second_ebusy)
{
	run_defer("", "$DEFER: done\r\n");

	zassert_equal(m_defer.ret_null, -EINVAL);
	zassert_equal(m_defer.ret_second, -EBUSY);
	zassert_equal(m_defer.second_calls, 0);
	zassert_equal(m_defer.calls, 1);
}

/* 17. hio_atci_defer() outside a command handler of the instance: from the
 *     deferred function, from another thread while the instance is idle and
 *     while it runs a command. */
ZTEST(hio_atci, test_defer_outside_handler_einval)
{
	run_defer("", "$DEFER: done\r\n");
	zassert_equal(m_defer.ret_in_fn, -EINVAL);

	zassert_equal(hio_atci_defer(&test_atci, defer_fn_second, NULL), -EINVAL);
	zassert_equal(hio_atci_defer(NULL, defer_fn_second, NULL), -EINVAL);

	/* The handler of $SLOW sleeps with the command in progress */
	mock_tx_reset();
	mock_feed("AT$SLOW\n");
	zassert_true(mock_tx_wait_for("$SLOW: ", WAIT_DEFAULT), "handler did not start");
	zassert_equal(hio_atci_defer(&test_atci, defer_fn_second, NULL), -EINVAL);
	zassert_true(mock_tx_wait_for("OK\r\n", WAIT_DEFAULT));

	/* Nothing was deferred by the refused calls */
	mock_tx_reset();
	mock_feed("AT\n");
	zassert_true(mock_tx_wait_for("OK\r\n", WAIT_DEFAULT));
	zassert_equal(m_defer.calls, 1);
	zassert_equal(m_defer.second_calls, 0);
}

/* 18. While the deferred function runs, a broadcast from another thread is not
 *     blocked by the ATCI thread and comes out right away. */
ZTEST(hio_atci, test_defer_broadcast_not_blocked)
{
	char snap[256];

	m_defer.wait = true;
	mock_feed("AT$DEFER\n");
	zassert_ok(k_sem_take(&m_defer_started, K_MSEC(WAIT_DEFAULT)), "not started");

	zassert_ok(hio_atci_broadcast("@DURING"));
	k_sem_give(&m_defer_go);

	zassert_true(mock_tx_wait_for("$DEFER: done\r\n", WAIT_DEFAULT));
	zassert_ok(m_defer.wait_ret, "the broadcast waited for the deferred function");

	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "$DEFER: queued\r\nOK\r\n@DURING\r\n$DEFER: done\r\n",
			  "output: '%s'", snap);
}

/* 19. Input received with the deferring command is processed after the
 *     deferred function, without more input. */
ZTEST(hio_atci, test_defer_runs_before_next_command)
{
	char snap[256];

	run_defer("AT+T\n", "+T: action\r\nOK\r\n");

	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "$DEFER: queued\r\nOK\r\n$DEFER: done\r\n+T: action\r\nOK\r\n",
			  "output: '%s'", snap);
	zassert_equal(m_defer.calls, 1);
	zassert_equal(m_t_action_calls, 1);
}

/* 20. Disable listeners hear HIO_ATCI_BACKEND_EVT_DISABLED, with the instance
 *     whose backend reported it, and no other event. */
ZTEST(hio_atci, test_disable_listener)
{
	/* RX_RDY, then TX_RDY */
	mock_feed("AT\n");
	zassert_true(mock_tx_wait_for("OK\r\n", WAIT_DEFAULT));
	m_mock.handler(HIO_ATCI_BACKEND_EVT_TX_RDY, m_mock.handler_ctx);
	zassert_equal(m_disabled_calls[0], 0);
	zassert_equal(m_disabled_calls[1], 0);

	m_mock.handler(HIO_ATCI_BACKEND_EVT_DISABLED, m_mock.handler_ctx);
	zassert_equal(m_disabled_calls[0], 1);
	zassert_equal(m_disabled_calls[1], 1);
	zassert_equal_ptr(m_disabled_atci[0], &test_atci);
	zassert_equal_ptr(m_disabled_atci[1], &test_atci);

	/* The other instance, as its backend would pass it back */
	m_mock.handler(HIO_ATCI_BACKEND_EVT_DISABLED, (void *)&test_atci_other);
	zassert_equal(m_disabled_calls[0], 2);
	zassert_equal_ptr(m_disabled_atci[0], &test_atci_other);
	zassert_equal_ptr(m_disabled_atci[1], &test_atci_other);
}

/* 21. The deferred function runs also when the handler fails after the
 *     defer. */
ZTEST(hio_atci, test_defer_handler_error_still_runs)
{
	char snap[256];

	m_defer.handler_ret = -EINVAL;
	run_defer("", "$DEFER: done\r\n");

	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, "$DEFER: queued\r\nERROR: \"Invalid argument\"\r\n$DEFER: done\r\n",
			  "output: '%s'", snap);
	zassert_equal(m_defer.calls, 1);
}

/* 22. A URC the deferring handler broadcast comes out before the deferred
 *     function runs. */
ZTEST(hio_atci, test_defer_after_handler_urc)
{
	m_defer.urc_in_handler = true;
	run_defer("", "$DEFER: done\r\n");

	zassert_str_equal(m_defer.seen, "$DEFER: queued\r\nOK\r\n@IN_HANDLER\r\n",
			  "seen by the deferred function: '%s'", m_defer.seen);
}

/* 23. CRC mode: the response carries its CRC, a URC of the deferred function
 *     its own, its plain output none, and the next command's CRC does not
 *     include that output. */
ZTEST(hio_atci, test_defer_crc_mode)
{
	static const char resp[] = "$DEFER: queued\r\nOK";
	char cmd[64];
	char want[160];
	char snap[256];

	test_atci.ctx->crc_mode = 1;
	m_defer.urc_in_fn = true;

	build_crc_cmd(cmd, sizeof(cmd), "AT$DEFER");
	strcat(cmd, "\n");
	mock_feed(cmd);
	zassert_true(mock_tx_wait_for("$DEFER: done\r\n", WAIT_DEFAULT));

	snprintf(want, sizeof(want), "%s\t%08X\r\n@IN_FN\t%08X\r\n$DEFER: done\r\n", resp,
		 crc32_ieee_update(0, (const uint8_t *)resp, strlen(resp)),
		 crc32_ieee_update(0, (const uint8_t *)"@IN_FN", 6));
	mock_tx_snapshot(snap, sizeof(snap));
	zassert_str_equal(snap, want, "output: '%s'", snap);

	snprintf(want, sizeof(want), "OK\t%08X\r\n",
		 crc32_ieee_update(0, (const uint8_t *)"OK", 2));
	mock_tx_reset();
	build_crc_cmd(cmd, sizeof(cmd), "AT");
	strcat(cmd, "\n");
	mock_feed(cmd);
	bool seen = mock_tx_wait_for(want, WAIT_DEFAULT);

	mock_tx_snapshot(snap, sizeof(snap));
	test_atci.ctx->crc_mode = 0;
	zassert_true(seen, "next response: '%s'", snap);
}
