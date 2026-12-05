/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* 'lte test outage': a loss of the network simulated while the modem stays
 * registered. While on, the FSM sees no registration and no data leaves: a
 * send waits for its deadline. Off reconnects. */

#include "fsm_helpers.h"
#include "hio_lte_state.h"

#include <hio/hio_lte.h>

#include <zephyr/kernel.h>
#include <zephyr/shell/shell_dummy.h>
#include <zephyr/ztest.h>

#include <errno.h>
#include <string.h>

extern atomic_t fake_flow_send_count;
extern atomic_t fake_flow_start_count;
extern atomic_t fake_flow_open_count;
extern int fake_flow_last_cfun;

#define DEADLINE_MS 500

static uint8_t m_uplink[16];

/* The modem reports a registration, as the flow does: stored, then the event. */
static void modem_registers(enum hio_lte_cereg_param_stat stat, int active_time)
{
	struct hio_lte_cereg_param param = {
		.valid = true,
		.stat = stat,
		.tac = "B4DC",
		.cid = 0xAE520,
		.act = HIO_LTE_CEREG_PARAM_ACT_LTE,
		.active_time = active_time,
		.periodic_tau_ext = active_time < 0 ? -1 : 3600,
	};

	hio_lte_state_set_cereg_param(&param);
	hio_lte_state_add_cereg_event(&param);
	fake_flow_event_cb(HIO_LTE_FSM_EVENT_REGISTERED);
}

/* To READY, with the PSM active time the network granted (-1: none, so the
 * ready state switches the radio off). */
static void bring_up(int active_time)
{
	static const struct hio_lte_socket_config cfg = {.port = 5002, .addr = "192.0.2.1"};

	zassert_ok(hio_lte_enable(&cfg));
	k_sleep(K_MSEC(50));
	fake_flow_event_cb(HIO_LTE_FSM_EVENT_SIMDETECTED);
	k_sleep(K_MSEC(50));
	modem_registers(HIO_LTE_CEREG_PARAM_STAT_REGISTERED_HOME, active_time);
	zassert_ok(hio_lte_wait_for_connected(K_SECONDS(1)), "FSM did not reach READY");
	k_sleep(K_MSEC(50));
	zassert_true(fsm_in("ready"));
}

/* No PSM: wait for the ready state to switch the radio off. */
static void bring_up_radio_off(void)
{
	bring_up(-1);

	for (int i = 0; i < 40 && fake_flow_last_cfun != 4; i++) {
		k_sleep(K_MSEC(50));
	}

	zassert_equal(fake_flow_last_cfun, 4, "no CFUN=4 without PSM");
	zassert_true(fsm_in("ready"));
}

static void assert_cereg_stat(enum hio_lte_cereg_param_stat stat)
{
	struct hio_lte_cereg_param param;

	zassert_ok(hio_lte_get_cereg_param(&param));
	zassert_equal(param.stat, stat, "stored stat %d", param.stat);
}

static void assert_newest_event_stat(enum hio_lte_cereg_param_stat stat)
{
	struct hio_lte_cereg_event event;
	size_t count;

	zassert_ok(hio_lte_get_cereg_history(&event, 1, &count));
	zassert_equal(count, 1);
	zassert_equal(event.stat, stat, "newest history stat %d", event.stat);
}

/* A send that ends on its deadline without anything sent. */
static void assert_send_held(void)
{
	struct hio_lte_send_recv_param param = {
		.send_buf = m_uplink,
		.send_len = sizeof(m_uplink),
		.timeout = K_MSEC(DEADLINE_MS),
	};

	int64_t start = k_uptime_get();

	zassert_equal(hio_lte_send_recv(&param), -ETIMEDOUT);
	zassert_true(k_uptime_get() - start >= DEADLINE_MS, "ended before its deadline");
	zassert_equal(atomic_get(&fake_flow_send_count), 0, "data sent");
}

static const struct shell *m_sh;
static const char *m_out;

static int run(const char *cmd)
{
	size_t size;

	WAIT_FOR(shell_ready(m_sh), 20000, k_msleep(1));
	shell_backend_dummy_clear_output(m_sh);
	int ret = shell_execute_cmd(m_sh, cmd);
	m_out = shell_backend_dummy_get_output(m_sh, &size);

	return ret;
}

#define assert_out(text) zassert_not_null(strstr(m_out, text), "no '%s' in:\n%s", text, m_out)

/* A caller of higher priority than the test thread: it queues its SEND as soon
 * as the test yields, before the test goes on and before the FSM runs. */
static K_THREAD_STACK_DEFINE(m_sender_stack, 2048);
static struct k_thread m_sender_thread;
static struct hio_lte_send_recv_param m_sender_param;
static int m_sender_ret;
static int64_t m_sender_ms;
static bool m_sender_started;

static void sender_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	int64_t start = k_uptime_get();

	m_sender_ret = hio_lte_send_recv(&m_sender_param);
	m_sender_ms = k_uptime_get() - start;
}

static void sender_start(int timeout_ms)
{
	m_sender_param = (struct hio_lte_send_recv_param){
		.send_buf = m_uplink,
		.send_len = sizeof(m_uplink),
		.timeout = K_MSEC(timeout_ms),
	};

	k_thread_create(&m_sender_thread, m_sender_stack, K_THREAD_STACK_SIZEOF(m_sender_stack),
			sender_entry, NULL, NULL, NULL, CONFIG_ZTEST_THREAD_PRIORITY - 1, 0,
			K_NO_WAIT);
	m_sender_started = true;
	k_yield();
}

static void sender_join(void)
{
	zassert_ok(k_thread_join(&m_sender_thread, K_SECONDS(10)), "caller still waiting");
	m_sender_started = false;
}

static void fsm_down(void)
{
	g_hio_lte_config.test = false;
	zassert_ok(hio_lte_disable());
	zassert_ok(hio_lte_wait_for_disable(K_SECONDS(2)));
	zassert_ok(hio_lte_test_outage(false));
	k_sleep(K_MSEC(50));
}

static void *outage_setup(void)
{
	m_sh = shell_backend_dummy_get_ptr();
	return NULL;
}

static void outage_before(void *fixture)
{
	ARG_UNUSED(fixture);

	fsm_down();
	fake_flow_last_cfun = -1;
	atomic_clear(&fake_flow_send_count);
	atomic_clear(&fake_flow_start_count);
}

static void outage_after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (m_sender_started) {
		(void)k_thread_join(&m_sender_thread, K_SECONDS(10));
		m_sender_started = false;
	}

	fsm_down();
}

ZTEST_SUITE(hio_lte_outage, NULL, outage_setup, outage_before, outage_after, NULL);

/* On in READY: the FSM goes to attach at once, and a send waits for its
 * deadline instead of reaching the modem. */
ZTEST(hio_lte_outage, test_on_in_ready_leaves_for_attach)
{
	bring_up(0);

	zassert_ok(hio_lte_test_outage(true));
	k_sleep(K_MSEC(50));

	zassert_true(fsm_in("attach"), "FSM stayed in READY");
	zassert_equal(hio_lte_wait_for_connected(K_NO_WAIT), -ETIMEDOUT, "still connected");

	assert_send_held();
}

/* The registration of before shows as lost, as after a "+CEREG: 2". */
ZTEST(hio_lte_outage, test_on_shows_searching)
{
	bring_up(0);
	assert_cereg_stat(HIO_LTE_CEREG_PARAM_STAT_REGISTERED_HOME);

	zassert_ok(hio_lte_test_outage(true));

	assert_cereg_stat(HIO_LTE_CEREG_PARAM_STAT_SEARCHING);
	assert_newest_event_stat(HIO_LTE_CEREG_PARAM_STAT_SEARCHING);
}

/* The modem still registers: the FSM, the stored registration and the history
 * see it searching. */
ZTEST(hio_lte_outage, test_registration_taken_as_searching)
{
	bring_up(0);
	zassert_ok(hio_lte_test_outage(true));
	k_sleep(K_MSEC(50));
	atomic_clear(&fake_flow_open_count);

	modem_registers(HIO_LTE_CEREG_PARAM_STAT_REGISTERED_ROAMING, 0);
	k_sleep(K_MSEC(50));
	zassert_true(fsm_in("attach"), "registration not hidden");
	zassert_equal(atomic_get(&fake_flow_open_count), 0, "socket opened");
	zassert_equal(hio_lte_wait_for_connected(K_MSEC(100)), -ETIMEDOUT, "connected");
	assert_cereg_stat(HIO_LTE_CEREG_PARAM_STAT_SEARCHING);
	assert_newest_event_stat(HIO_LTE_CEREG_PARAM_STAT_SEARCHING);

	modem_registers(HIO_LTE_CEREG_PARAM_STAT_REGISTERED_HOME, 0);
	k_sleep(K_MSEC(50));
	zassert_true(fsm_in("attach"), "registration not hidden");
	zassert_equal(atomic_get(&fake_flow_open_count), 0, "socket opened");
	assert_cereg_stat(HIO_LTE_CEREG_PARAM_STAT_SEARCHING);
	assert_newest_event_stat(HIO_LTE_CEREG_PARAM_STAT_SEARCHING);

	assert_send_held();
}

/* Off restarts the modem: its registration counts again and a send goes
 * through. */
ZTEST(hio_lte_outage, test_off_reconnects)
{
	bring_up(0);
	zassert_ok(hio_lte_test_outage(true));
	k_sleep(K_MSEC(50));
	modem_registers(HIO_LTE_CEREG_PARAM_STAT_REGISTERED_HOME, 0);
	k_sleep(K_MSEC(50));
	zassert_true(fsm_in("attach"));
	atomic_clear(&fake_flow_start_count);

	zassert_ok(hio_lte_test_outage(false));
	k_sleep(K_MSEC(50));

	zassert_equal(atomic_get(&fake_flow_start_count), 1, "no reconnect");
	zassert_true(fsm_in("prepare"));

	fake_flow_event_cb(HIO_LTE_FSM_EVENT_SIMDETECTED);
	k_sleep(K_MSEC(50));
	modem_registers(HIO_LTE_CEREG_PARAM_STAT_REGISTERED_HOME, 0);
	zassert_ok(hio_lte_wait_for_connected(K_SECONDS(1)), "FSM did not reach READY");
	k_sleep(K_MSEC(50));
	zassert_true(fsm_in("ready"));
	assert_cereg_stat(HIO_LTE_CEREG_PARAM_STAT_REGISTERED_HOME);

	fake_flow_event_cb(HIO_LTE_FSM_EVENT_CSCON_1);
	k_sleep(K_MSEC(50));

	struct hio_lte_send_recv_param param = {
		.send_buf = m_uplink,
		.send_len = sizeof(m_uplink),
		.timeout = K_SECONDS(2),
	};

	zassert_ok(hio_lte_send_recv(&param));
	zassert_equal(atomic_get(&fake_flow_send_count), 1);
}

/* A send waiting when the outage ends is sent once registered, not failed by
 * the reconnect. */
ZTEST(hio_lte_outage, test_send_waiting_at_off_goes_through)
{
	bring_up(0);
	zassert_ok(hio_lte_test_outage(true));
	k_sleep(K_MSEC(50));

	sender_start(5000);
	k_sleep(K_MSEC(200));
	zassert_equal(atomic_get(&fake_flow_send_count), 0, "data sent");

	zassert_ok(hio_lte_test_outage(false));
	k_sleep(K_MSEC(50));
	fake_flow_event_cb(HIO_LTE_FSM_EVENT_SIMDETECTED);
	k_sleep(K_MSEC(50));
	fake_flow_event_cb(HIO_LTE_FSM_EVENT_CSCON_1);
	modem_registers(HIO_LTE_CEREG_PARAM_STAT_REGISTERED_HOME, 0);

	sender_join();
	zassert_ok(m_sender_ret, "got %d", m_sender_ret);
	zassert_true(m_sender_ms < 5000, "ended on its deadline");
	zassert_equal(atomic_get(&fake_flow_send_count), 1);
}

/* On while on and off while off change nothing. */
ZTEST(hio_lte_outage, test_on_off_idempotent)
{
	bring_up(0);

	zassert_ok(hio_lte_test_outage(false));
	k_sleep(K_MSEC(50));
	zassert_equal(atomic_get(&fake_flow_start_count), 1, "reconnected while off");
	zassert_true(fsm_in("ready"));
	zassert_false(hio_lte_test_outage_is_on());

	zassert_ok(hio_lte_test_outage(true));
	zassert_ok(hio_lte_test_outage(true));
	k_sleep(K_MSEC(50));
	zassert_true(hio_lte_test_outage_is_on());
	zassert_true(fsm_in("attach"));

	zassert_ok(hio_lte_test_outage(false));
	k_sleep(K_MSEC(50));
	zassert_ok(hio_lte_test_outage(false));
	k_sleep(K_MSEC(50));
	zassert_false(hio_lte_test_outage_is_on());
	zassert_equal(atomic_get(&fake_flow_start_count), 2, "not one reconnect");
}

/* Without PSM the ready state has switched the radio off and ignores a loss of
 * the network: the outage switches it on for the attach. */
ZTEST(hio_lte_outage, test_on_with_radio_off_in_ready)
{
	bring_up_radio_off();

	zassert_ok(hio_lte_test_outage(true));
	k_sleep(K_MSEC(50));

	zassert_true(fsm_in("attach"), "FSM stayed in READY");
	zassert_equal(fake_flow_last_cfun, 1, "radio left off");

	assert_send_held();
}

/* The same in sleep, where the radio-off ready state goes. */
ZTEST(hio_lte_outage, test_on_with_radio_off_in_sleep)
{
	bring_up_radio_off();
	fake_flow_event_cb(HIO_LTE_FSM_EVENT_XMODEMSLEEP);
	k_sleep(K_MSEC(50));
	zassert_true(fsm_in("sleep"));

	zassert_ok(hio_lte_test_outage(true));
	k_sleep(K_MSEC(50));

	zassert_true(fsm_in("attach"), "FSM stayed in SLEEP");
	zassert_equal(fake_flow_last_cfun, 1, "radio left off");

	assert_send_held();
}

/* In PSM. */
ZTEST(hio_lte_outage, test_on_in_psm_sleep)
{
	bring_up(0);
	fake_flow_event_cb(HIO_LTE_FSM_EVENT_XMODEMSLEEP);
	k_sleep(K_MSEC(50));
	zassert_true(fsm_in("sleep"));

	zassert_ok(hio_lte_test_outage(true));
	k_sleep(K_MSEC(50));

	zassert_true(fsm_in("attach"), "FSM stayed in SLEEP");

	assert_send_held();
}

/* A send queued in PSM sleep just before the outage: sleep would take it
 * straight to the send state. */
ZTEST(hio_lte_outage, test_send_queued_in_psm_sleep_before_on)
{
	bring_up(0);
	fake_flow_event_cb(HIO_LTE_FSM_EVENT_XMODEMSLEEP);
	k_sleep(K_MSEC(50));
	zassert_true(fsm_in("sleep"));

	sender_start(DEADLINE_MS);
	zassert_ok(hio_lte_test_outage(true));

	sender_join();
	zassert_equal(m_sender_ret, -ETIMEDOUT, "got %d", m_sender_ret);
	zassert_true(m_sender_ms >= DEADLINE_MS, "ended before its deadline");
	zassert_equal(atomic_get(&fake_flow_send_count), 0, "data sent");
	zassert_true(fsm_in("attach"));
}

/* A send queued in READY just before the outage waits for its deadline (as in
 * attach), not failed at once through the error state. */
ZTEST(hio_lte_outage, test_send_queued_in_ready_before_on)
{
	bring_up(0);

	sender_start(DEADLINE_MS);
	zassert_ok(hio_lte_test_outage(true));

	sender_join();
	zassert_equal(m_sender_ret, -ETIMEDOUT, "got %d", m_sender_ret);
	zassert_true(m_sender_ms >= DEADLINE_MS, "ended before its deadline");
	zassert_equal(atomic_get(&fake_flow_send_count), 0, "data sent");
	zassert_true(fsm_in("attach"));
}

/* The measurement state ignores a loss of the network: the ready state it ends
 * in leaves for attach. */
ZTEST(hio_lte_outage, test_on_during_ncellmeas)
{
	bring_up(0);
	fsm_boot_ncellmeas();
	zassert_equal(hio_lte_schedule_ncellmeas(), 0);
	k_sleep(K_MSEC(50));
	zassert_true(fsm_in("ncellmeas"));

	zassert_ok(hio_lte_test_outage(true));
	k_sleep(K_MSEC(50));
	zassert_true(fsm_in("ncellmeas"));

	fake_flow_event_cb(HIO_LTE_FSM_EVENT_NCELLMEAS);
	k_sleep(K_MSEC(50));
	zassert_true(fsm_in("attach"), "FSM stayed in READY");

	assert_send_held();
}

/* The check of the error state sees no registration either: no resume to READY
 * after 5 s, the modem is restarted later. */
ZTEST(hio_lte_outage, test_error_check_sees_no_registration)
{
	bring_up(0);
	zassert_ok(hio_lte_test_outage(true));
	k_sleep(K_MSEC(50));

	fake_flow_event_cb(HIO_LTE_FSM_EVENT_ERROR);
	k_sleep(K_MSEC(50));
	zassert_true(fsm_in("error"));

	k_sleep(K_MSEC(5500));
	zassert_true(fsm_in("error"), "resumed on the check");
}

/* Off while LTE is disabled only ends it: the modem stays off. */
ZTEST(hio_lte_outage, test_off_while_disabled)
{
	bring_up(0);
	zassert_ok(hio_lte_test_outage(true));
	zassert_ok(hio_lte_disable());
	zassert_ok(hio_lte_wait_for_disable(K_SECONDS(2)));
	atomic_clear(&fake_flow_start_count);

	zassert_ok(hio_lte_test_outage(false));
	k_sleep(K_MSEC(50));

	zassert_false(hio_lte_test_outage_is_on());
	zassert_true(fsm_in("disabled"));
	zassert_equal(atomic_get(&fake_flow_start_count), 0, "modem started");
}

ZTEST(hio_lte_outage, test_refused_when_disabled_or_in_test_mode)
{
	zassert_equal(hio_lte_test_outage(true), -ENODEV);
	zassert_false(hio_lte_test_outage_is_on());

	zassert_not_equal(run("lte test outage on"), 0);
	assert_out("LTE is disabled");
	zassert_false(hio_lte_test_outage_is_on());

	g_hio_lte_config.test = true;

	zassert_equal(hio_lte_test_outage(true), -ENOTSUP);
	zassert_not_equal(run("lte test outage on"), 0);
	assert_out("not supported in test mode");
	zassert_false(hio_lte_test_outage_is_on());

	g_hio_lte_config.test = false;
}

ZTEST(hio_lte_outage, test_shell)
{
	zassert_ok(run("lte test outage"));
	assert_out("off");

	bring_up(0);

	zassert_ok(run("lte test outage on"));
	zassert_true(hio_lte_test_outage_is_on());
	k_sleep(K_MSEC(50));
	zassert_true(fsm_in("attach"));

	zassert_ok(run("lte test outage"));
	assert_out("on");

	zassert_not_equal(run("lte test outage maybe"), 0);
	assert_out("invalid argument");
	zassert_true(hio_lte_test_outage_is_on());

	zassert_ok(run("lte test outage off"));
	zassert_false(hio_lte_test_outage_is_on());

	zassert_ok(run("lte test outage"));
	assert_out("off");
}
