#include "hio_lte_config.h"
#include "hio_lte_flow.h"
#include "hio_lte_state.h"
#include "hio_lte_str.h"
#include "hio_lte_talk.h"
#include "hio_lte_util.h"

/* HIO includes */
#include <hio/hio_rtc.h>
#include <hio/hio_lte.h>

/* Zephyr includes */
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/time_units.h>
#include <zephyr/sys/ring_buffer.h>

/* Standard includes */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

LOG_MODULE_REGISTER(hio_lte, CONFIG_HIO_LTE_LOG_LEVEL);

#define SIMDETECTED_TIMEOUT     K_SECONDS(10)
#define MDMEV_RESET_LOOP_DELAY  K_MINUTES(32)
/* The real bound on waiting for the network to grant a connection (CSCON 1) is
 * SNDTIMEO inside the blocking nrf_send (see hio_lte_util_send_timeout_sec). The
 * FSM timer in the send state is only a watchdog: this guard is added on top of
 * SNDTIMEO so the watchdog fires strictly after the send's own timeout, catching
 * the pathological case where nrf_send wedges and never returns. It also bounds
 * the brief wait for the SEND event once the send succeeds. */
#define SEND_WATCHDOG_GUARD_SEC 1
#define CONEVAL_TIMEOUT         K_SECONDS(30)
#define NCELLMEAS_TIMEOUT       K_SECONDS(60)
/* The caller's wait for the FSM to leave the send/recv IO section is unbounded:
 * SNDTIMEO (up to 120 s) and RCVTIMEO (up to 60 s) bound the section. Past this
 * it logs a warning. */
#define TXN_IDLE_WARN_TIMEOUT   K_SECONDS(130)
/* The bound on the wait of a state for the event it posted to itself to move on:
 * one lost to a full event queue would leave the FSM in that state. */
#define EVENT_GUARD_TIMEOUT     K_SECONDS(5)

#define WORK_Q_STACK_SIZE 4096
#define WORK_Q_PRIORITY   K_LOWEST_APPLICATION_THREAD_PRIO

static struct k_work_q m_work_q;
static K_THREAD_STACK_DEFINE(m_work_q_stack, WORK_Q_STACK_SIZE);

enum fsm_state {
	FSM_STATE_DISABLED = 0,
	FSM_STATE_ERROR,
	FSM_STATE_PREPARE,
	FSM_STATE_ATTACH,
	FSM_STATE_RETRY_DELAY,
	FSM_STATE_RESET_LOOP,
	FSM_STATE_OPEN_SOCKET,
	FSM_STATE_READY,
	FSM_STATE_SLEEP,
	FSM_STATE_SEND,
	FSM_STATE_RECEIVE,
	FSM_STATE_CONEVAL,
	FSM_STATE_NCELLMEAS,
	FSM_STATE_SCAN,
};

struct fsm_state_desc {
	enum fsm_state state;
	int (*on_enter)(void);
	int (*on_leave)(void);
	int (*event_handler)(enum hio_lte_fsm_event event);
};

static struct hio_lte_socket_config m_socket_config = {0};
int m_attach_retry_count = 0;
enum fsm_state m_state;
K_MUTEX_DEFINE(m_state_lock);
struct k_work_delayable m_timeout_work;
struct k_work m_event_dispatch_work;
uint8_t m_event_buf[8];
struct ring_buf m_event_rb;
K_MUTEX_DEFINE(m_event_rb_lock);

static K_EVENT_DEFINE(m_states_event);
#define SEND_RECV_BIT BIT(0)
#define ATTACHED_BIT  BIT(1)
#define CONNECTED_BIT BIT(2)
#define DISABLED_BIT  BIT(3)
#define SCAN_DONE_BIT BIT(4)
#define NCELLMEAS_DONE_BIT BIT(5)
/* Set while the FSM is outside the send/recv IO section (see io_section_enter). */
#define TXN_IDLE_BIT       BIT(6)

#define FLAG_CSCON           BIT(0)
#define FLAG_GNSS_ENABLE     BIT(1)
#define FLAG_CFUN4           BIT(2)
#define FLAG_NCELLMEAS_REQ   BIT(3)
#define FLAG_DTLS_SAVED      BIT(4)
/* Bit index passed to atomic_*_bit, not a mask; BIT(5) would be 32 and index
 * past the 32-bit atomic word, so the next free index is used directly. */
#define FLAG_SOCKET_RECONFIG 5
#define FLAG_SCAN_REQ        6
#define FLAG_SCAN_AUTO       7
/* Set by a request, cleared when a measurement starts or ends: do not wait
 * for the next connection. 8 is FLAG_NCELLMEAS_REQ (BIT(3)). */
#define FLAG_NCELLMEAS_NOW   9
/* Set by hio_lte_reconnect(): a flag, not an event a full queue could drop. */
#define FLAG_RECONNECT       10
/* With FLAG_RECONNECT, the end of the test outage: the transaction it held is
 * sent after the reconnect, not failed by it. */
#define FLAG_OUTAGE_END      11
atomic_t m_flag = ATOMIC_INIT(0);

/* Safety net if a scan step never completes; the scan itself has no timeout. */
#define SCAN_WATCHDOG_TIMEOUT K_MINUTES(15)
/* Each step switches the RAT in CFUN=1, so the modem attaches. With the RRC
 * connection of the attach open the cell search finds only the serving cell:
 * the window for the connection to open, and the bound of the wait for its
 * release. */
#define SCAN_ATTACH_WINDOW    K_SECONDS(10)
#define SCAN_RELEASE_TIMEOUT  K_SECONDS(60)
/* %COPS=? marks the network of the registration as current. */
#define SCAN_REGISTER_WINDOW  K_SECONDS(60)
/* A full scan takes minutes; shorter retry delays would be extended by it. */
#define SCAN_AUTO_MIN_DELAY K_MINUTES(10)

/* In this order; the first step of a RAT switches to it. */
enum scan_step {
	SCAN_STEP_NONE,
	SCAN_STEP_LTEM_CELLS,
	SCAN_STEP_LTEM_PLMN,
	SCAN_STEP_NBIOT_CELLS,
	SCAN_STEP_NBIOT_PLMN,
	SCAN_STEP_DONE,
};

/* Of a step, each with the timer armed. */
enum scan_phase {
	SCAN_PHASE_ATTACH,   /* cells: does the attach open an RRC connection? */
	SCAN_PHASE_RELEASE,  /* cells: waiting for the release of the connection */
	SCAN_PHASE_REGISTER, /* networks: waiting for the registration */
	SCAN_PHASE_SEARCH,   /* the search runs, the timer is its watchdog */
};

static enum hio_lte_scan_mode m_scan_mode;
static enum scan_step m_scan_step;
static enum scan_phase m_scan_phase;
static bool m_scan_to_retry_delay;
static bool m_scan_finished;
static k_timepoint_t m_scan_timer_end;
static k_timepoint_t m_ncellmeas_timer_end;
/* Set while RETRY_DELAY is left for a scan, so its delay resumes after it. */
static bool m_retry_resume;
static k_timepoint_t m_retry_end;
static int m_scan_auto_count;

K_MUTEX_DEFINE(m_send_recv_lock);
struct hio_lte_send_recv_param *m_send_recv_param = NULL;
static int m_send_recv_result;
static int m_send_attempt;

/* The caller may drop m_send_recv_param while the FSM is blocked in send or
 * recv. The FSM works on its own copy (m_txn) and ends the transaction only if
 * it is still the one it took (m_txn_gen changes on publish, drop and end). */
static struct k_spinlock m_txn_lock;
static uint32_t m_txn_gen;
static uint32_t m_txn_gen_taken;
static struct hio_lte_send_recv_param m_txn;
static size_t m_txn_recv_len;
/* The send of the taken transaction succeeded. */
static bool m_txn_sent;
/* The caller's deadline, published with m_send_recv_param. */
static k_timepoint_t m_send_recv_end;

/* Take a copy of the published transaction and its deadline. */
static bool txn_take(k_timepoint_t *end)
{
	bool taken = false;
	k_spinlock_key_t key = k_spin_lock(&m_txn_lock);

	if (m_send_recv_param) {
		m_txn = *m_send_recv_param;
		m_txn_recv_len = 0;
		m_txn.recv_len = &m_txn_recv_len;
		m_txn_sent = false;
		m_txn_gen_taken = m_txn_gen;
		*end = m_send_recv_end;
		taken = true;
	}

	k_spin_unlock(&m_txn_lock, key);
	return taken;
}

static bool txn_current(void)
{
	k_spinlock_key_t key = k_spin_lock(&m_txn_lock);
	bool current = m_send_recv_param && m_txn_gen == m_txn_gen_taken;

	k_spin_unlock(&m_txn_lock, key);
	return current;
}

/* End the transaction; only_taken skips it when the caller has moved on. */
static void txn_end(int result, bool only_taken, bool with_recv_len)
{
	k_spinlock_key_t key = k_spin_lock(&m_txn_lock);

	if (m_send_recv_param && (!only_taken || m_txn_gen == m_txn_gen_taken)) {
		if (with_recv_len) {
			*m_send_recv_param->recv_len = m_txn_recv_len;
		}
		m_send_recv_result = result;
		m_send_recv_param = NULL;
		m_txn_gen++;
		/* Under the lock, so that a caller never wakes up on the end of
		 * an older transaction. */
		k_event_post(&m_states_event, SEND_RECV_BIT);
	}

	k_spin_unlock(&m_txn_lock, key);
}

/* The FSM touches the caller's send_buf and recv_buf only inside the IO section
 * (the flow send and recv), and the caller waits for TXN_IDLE_BIT before it
 * returns. The bit is cleared before the check, while the caller drops its
 * param before the wait: either the FSM sees the drop and skips the section,
 * or the caller sees the cleared bit and waits for the section to end. */
static bool io_section_enter(void)
{
	k_event_clear(&m_states_event, TXN_IDLE_BIT);

	if (!txn_current()) {
		k_event_post(&m_states_event, TXN_IDLE_BIT);
		return false;
	}

	return true;
}

static void io_section_leave(void)
{
	k_event_post(&m_states_event, TXN_IDLE_BIT);
}

struct hio_lte_metrics m_metrics;
K_MUTEX_DEFINE(m_metrics_lock);
static uint32_t m_start = 0;
static uint32_t m_start_cscon1 = 0;

struct hio_lte_cereg_param m_cereg_param;

static sys_slist_t cb_list = SYS_SLIST_STATIC_INIT(&cb_list);
static K_MUTEX_DEFINE(m_cb_lock);

#define ON_ERROR_MAX_FLOW_CHECK_RETRIES 3
static struct {
	enum fsm_state prev_state;
	int flow_check_failures;
	enum fsm_state on_timeout_state;
	uint32_t timeout_s;
} m_error_ctx = {0};

static struct fsm_state_desc *get_fsm_state(enum fsm_state state);
static void reconnect(void);

static struct hio_lte_attach_timeout get_attach_timeout(int attempt)
{
	switch (g_hio_lte_config.attach_policy) {
	case HIO_LTE_ATTACH_POLICY_AGGRESSIVE:
		return hio_lte_flow_attach_policy_periodic(attempt, K_NO_WAIT);
	case HIO_LTE_ATTACH_POLICY_PERIODIC_2H:
		return hio_lte_flow_attach_policy_periodic(attempt, K_HOURS(1));
	case HIO_LTE_ATTACH_POLICY_PERIODIC_6H:
		return hio_lte_flow_attach_policy_periodic(attempt, K_HOURS(5));
	case HIO_LTE_ATTACH_POLICY_PERIODIC_12H:
		return hio_lte_flow_attach_policy_periodic(attempt, K_HOURS(11));
	case HIO_LTE_ATTACH_POLICY_PERIODIC_1D:
		return hio_lte_flow_attach_policy_periodic(attempt, K_HOURS(23));
	case HIO_LTE_ATTACH_POLICY_PROGRESSIVE:
		return hio_lte_flow_attach_policy_progressive(attempt);
	default:
		return hio_lte_flow_attach_policy_periodic(attempt, K_HOURS(1));
	}
}

int hio_lte_get_curr_attach_info(int *attempt, int *attach_timeout_sec, int *retry_delay_sec,
				 int *remaining_sec)
{
	struct hio_lte_attach_timeout timeout = get_attach_timeout(m_attach_retry_count);
	if (attempt) {
		*attempt = m_attach_retry_count + 1;
	}
	if (attach_timeout_sec) {
		*attach_timeout_sec = k_ticks_to_sec_floor32(timeout.attach_timeout.ticks);
	}
	if (retry_delay_sec) {
		*retry_delay_sec = k_ticks_to_sec_floor32(timeout.retry_delay.ticks);
	}
	if (remaining_sec) {
		k_ticks_t ticks = k_work_delayable_remaining_get(&m_timeout_work);
		*remaining_sec = k_ticks_to_sec_floor32(ticks);
	}
	return 0;
}

int hio_lte_get_socket_mtu(size_t *mtu)
{
	*mtu = HIO_LTE_UDP_MAX_MTU;

	if (m_socket_config.dtls_enabled) {
		int cipher;
		hio_lte_get_dtls_ciphersuite_used(&cipher);
		if (cipher == 0xc0a8) { /* MBEDTLS_TLS_PSK_WITH_AES_128_CCM_8 */
			*mtu -= (HIO_LTE_DTLS_HEADERS_SIZE + 16);
		} else {
			*mtu -= (HIO_LTE_DTLS_HEADERS_SIZE + 60); /* default overhead */
		}
	}

	return 0;
}

static int set_psk(const char *identity, const char *psk_hex)
{
	if (!identity || !psk_hex) {
		return -EINVAL;
	}

	if (strlen(identity) == 0) {
		LOG_ERR("PSK identity is empty");
		return -EINVAL;
	}

	size_t psk_len = strlen(psk_hex);
	if (psk_len == 0 || (psk_len % 2) != 0) {
		LOG_ERR("PSK hex string is invalid");
		return -EINVAL;
	}

	for (size_t i = 0; i < psk_len; i++) {
		char c = psk_hex[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
			LOG_ERR("PSK hex string contains non-hex character");
			return -EINVAL;
		}
	}

	int ret;
	if (m_state == FSM_STATE_DISABLED) {
		ret = hio_lte_flow_start();
		if (ret < 0) {
			LOG_ERR("Problem starting LTE flow failed: %d", ret);
			return ret;
		}
	}

	ret = hio_lte_flow_set_psk(identity, psk_hex);
	if (ret < 0) {
		LOG_ERR("Problem setting PSK failed: %d", ret);
	}

	if (m_state == FSM_STATE_DISABLED) {
		int err = hio_lte_flow_stop();
		if (err < 0) {
			LOG_ERR("Problem stopping LTE flow: %d", err);
		}
	}

	return ret;
}

int hio_lte_set_psk(const char *identity, const char *psk_hex)
{
	k_mutex_lock(&m_state_lock, K_FOREVER);
	bool was_running = (m_state != FSM_STATE_DISABLED);
	int ret = set_psk(identity, psk_hex);
	k_mutex_unlock(&m_state_lock);

	if (was_running) {
		/* Writing %CMNG credentials requires CFUN=4 and set_psk leaves the
		 * modem there; the saved DTLS session also belongs to the old key.
		 * Force a full re-attach and a fresh handshake. */
		atomic_clear_bit(&m_flag, FLAG_DTLS_SAVED);
		int err = hio_lte_reconnect();
		if (err) {
			LOG_ERR("Call `hio_lte_reconnect` failed: %d", err);
		}
	}

	return ret;
}

const char *fsm_state_str(enum fsm_state state)
{
	switch (state) {
	case FSM_STATE_DISABLED:
		return "disabled";
	case FSM_STATE_ERROR:
		return "error";
	case FSM_STATE_PREPARE:
		return "prepare";
	case FSM_STATE_RESET_LOOP:
		return "reset_loop";
	case FSM_STATE_RETRY_DELAY:
		return "retry_delay";
	case FSM_STATE_ATTACH:
		return "attach";
	case FSM_STATE_OPEN_SOCKET:
		return "open_socket";
	case FSM_STATE_READY:
		return "ready";
	case FSM_STATE_SLEEP:
		return "sleep";
	case FSM_STATE_SEND:
		return "send";
	case FSM_STATE_RECEIVE:
		return "receive";
	case FSM_STATE_CONEVAL:
		return "coneval";
	case FSM_STATE_NCELLMEAS:
		return "ncellmeas";
	case FSM_STATE_SCAN:
		return "scan";
	}
	return "unknown";
}

static void start_timer(k_timeout_t timeout)
{
	k_work_schedule(&m_timeout_work, timeout);
}

static void stop_timer(void)
{
	k_work_cancel_delayable(&m_timeout_work);
}

/* When the timer of the state is due, see restart_timer(). */
static k_timepoint_t m_timer_end;

/* start_timer() does not replace a pending timer; this one does, and remembers
 * when it is due. */
static void restart_timer(k_timeout_t timeout)
{
	stop_timer();
	m_timer_end = sys_timepoint_calc(timeout);
	start_timer(timeout);
}

/* A TIMEOUT before the timer of the state is due is a stale one of an earlier
 * state. */
static bool timer_due(void)
{
	return sys_timepoint_expired(m_timer_end);
}

/* 'lte test outage' is on: the FSM is to see the network lost. */
static bool test_outage(void)
{
#if defined(CONFIG_HIO_LTE_TEST_OUTAGE)
	return hio_lte_state_get_test_outage();
#else
	return false;
#endif
}

/* The check of the registration (and of the socket) before a send. Under the
 * test outage the modem is searching, as after a "+CEREG: 2". */
static int flow_check(void)
{
	if (test_outage()) {
		LOG_WRN("Test outage: not registered");
		return -ENETUNREACH;
	}

	return hio_lte_flow_check();
}

static void delegate_event(enum hio_lte_fsm_event event)
{
	/* Under the test outage the modem's registration reads as a search. */
	if (event == HIO_LTE_FSM_EVENT_REGISTERED && test_outage()) {
		LOG_WRN("Test outage: registration taken as searching");
		event = HIO_LTE_FSM_EVENT_DEREGISTERED;
	}

	if (event == HIO_LTE_FSM_EVENT_CSCON_1) {
		atomic_set_bit(&m_flag, FLAG_CSCON);
		m_start_cscon1 = k_uptime_get_32();
	} else if (event == HIO_LTE_FSM_EVENT_CSCON_0) {
		atomic_clear_bit(&m_flag, FLAG_CSCON);
		k_mutex_lock(&m_metrics_lock, K_FOREVER);
		m_metrics.cscon_1_last_duration_ms = k_uptime_get_32() - m_start_cscon1;
		m_metrics.cscon_1_duration_ms += m_metrics.cscon_1_last_duration_ms;
		k_mutex_unlock(&m_metrics_lock);
	}

	k_mutex_lock(&m_event_rb_lock, K_FOREVER);
	int ret = ring_buf_put(&m_event_rb, (uint8_t *)&event, 1);
	k_mutex_unlock(&m_event_rb_lock);

	/* The number of bytes stored. */
	if (!ret) {
		LOG_ERR("Event queue full, %s dropped", hio_lte_str_fsm_event(event));
		return;
	}

	ret = k_work_submit_to_queue(&m_work_q, &m_event_dispatch_work);
	if (ret < 0) {
		LOG_WRN("Failed to submit work to queue");
	}
}

static void hio_lte_notify(enum hio_lte_event event)
{
	struct hio_lte_cb *cb, *tmp;

	/* Recursive for this thread, so a handler can remove its callback. */
	k_mutex_lock(&m_cb_lock, K_FOREVER);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&cb_list, cb, tmp, node) {
		cb->handler(cb, event);
	}

	k_mutex_unlock(&m_cb_lock);
}

static void event_handler(enum hio_lte_fsm_event event)
{
	LOG_INF("event: %s, state: %s", hio_lte_str_fsm_event(event), fsm_state_str(m_state));

	switch (event) {
	case HIO_LTE_FSM_EVENT_CSCON_0:
		hio_lte_notify(HIO_LTE_EVENT_CSCON_0);
		break;
	case HIO_LTE_FSM_EVENT_CSCON_1:
		hio_lte_notify(HIO_LTE_EVENT_CSCON_1);
		break;
	default:
		break;
	}

	struct fsm_state_desc *fsm_state = get_fsm_state(m_state);
	if (fsm_state && fsm_state->event_handler) {
		int ret = fsm_state->event_handler(event);
		if (ret < 0) {
			stop_timer();
			LOG_WRN("failed to handle event, error: %i", ret);
			if (event != HIO_LTE_FSM_EVENT_ERROR) {
				delegate_event(HIO_LTE_FSM_EVENT_ERROR);
			}
		}
	}
}

static inline int leaving_state(enum fsm_state next)
{
	struct fsm_state_desc *fsm_state = get_fsm_state(m_state);
	if (fsm_state && fsm_state->on_leave) {
		LOG_INF("%s", fsm_state_str(m_state));
		int ret = fsm_state->on_leave();
		if (ret < 0) {
			LOG_WRN("failed to leave state, error: %i", ret);
			if (next != FSM_STATE_ERROR) {
				delegate_event(HIO_LTE_FSM_EVENT_ERROR);
			}
			return ret;
		}
	}
	return 0;
}

static void entering_state(struct fsm_state_desc *next_desc)
{
	LOG_INF("%s", fsm_state_str(next_desc->state));

	k_mutex_lock(&m_state_lock, K_FOREVER);
	m_state = next_desc->state;
	k_mutex_unlock(&m_state_lock);
	if (next_desc->on_enter) {
		int ret = next_desc->on_enter();
		if (ret < 0) {
			LOG_WRN("failed to enter state error: %i", ret);
			if (next_desc->state != FSM_STATE_ERROR) {
				delegate_event(HIO_LTE_FSM_EVENT_ERROR);
			}
			return;
		}
	}
}

static void transition_state(enum fsm_state next)
{
	k_mutex_lock(&m_state_lock, K_FOREVER);
	enum fsm_state current = m_state;
	k_mutex_unlock(&m_state_lock);

	if (next == current) {
		LOG_INF("no-op: already in %s", fsm_state_str(next));
		return;
	}

	struct fsm_state_desc *next_desc = get_fsm_state(next);
	if (!next_desc) {
		LOG_ERR("Unknown state: %s %d", fsm_state_str(next), next);
		return;
	}

	if (next == FSM_STATE_ERROR && current == FSM_STATE_ERROR) {
		LOG_WRN("Already in error state, ignoring");
		return;
	}

	if (current == FSM_STATE_ERROR) {
		m_error_ctx.prev_state = current; /* Save previous state before error */
	}

	if (leaving_state(next) == 0) {
		entering_state(next_desc);
	}
}

static void timeout_work_handler(struct k_work *item)
{
	delegate_event(HIO_LTE_FSM_EVENT_TIMEOUT);
}

static void event_dispatch_work_handler(struct k_work *item)
{
	uint8_t events[sizeof(m_event_buf)];
	uint8_t events_cnt;

	/* Ahead of the events queued before the request: they belong to the
	 * modem session it ends. */
	if (atomic_test_and_clear_bit(&m_flag, FLAG_RECONNECT)) {
		reconnect();
	}

	k_mutex_lock(&m_event_rb_lock, K_FOREVER);
	events_cnt = (uint8_t)ring_buf_get(&m_event_rb, events, ARRAY_SIZE(events));
	k_mutex_unlock(&m_event_rb_lock);

	for (uint8_t i = 0; i < events_cnt; i++) {
		event_handler((enum hio_lte_fsm_event)events[i]);
	}
}

int hio_lte_enable(const struct hio_lte_socket_config *socket_config)
{
	if (!socket_config) {
		return -EINVAL;
	}
	k_mutex_lock(&m_state_lock, K_FOREVER);
	memcpy(&m_socket_config, socket_config, sizeof(struct hio_lte_socket_config));
	k_mutex_unlock(&m_state_lock);
	if (g_hio_lte_config.test) {
		LOG_WRN("LTE Test mode enabled");
		return -ENOTSUP;
	}
	delegate_event(HIO_LTE_FSM_EVENT_ENABLE);
	return 0;
}

int hio_lte_update_socket_config(const struct hio_lte_socket_config *socket_config)
{
	if (!socket_config) {
		return -EINVAL;
	}
	if (g_hio_lte_config.test) {
		LOG_WRN("LTE Test mode enabled");
		return -ENOTSUP;
	}

	k_mutex_lock(&m_state_lock, K_FOREVER);
	memcpy(&m_socket_config, socket_config, sizeof(struct hio_lte_socket_config));
	enum fsm_state current = m_state;
	k_mutex_unlock(&m_state_lock);

	atomic_set_bit(&m_flag, FLAG_SOCKET_RECONFIG);
	/* Saved DTLS session belongs to the old server; force a full handshake
	 * with the new one. */
	atomic_clear_bit(&m_flag, FLAG_DTLS_SAVED);

	if (current == FSM_STATE_DISABLED) {
		/* Not connected yet: the stored config is picked up on next enable. */
		return 0;
	}

	delegate_event(HIO_LTE_FSM_EVENT_SOCKET_RECONFIG);

	return 0;
}

int hio_lte_reconnect(void)
{
	if (g_hio_lte_config.test) {
		LOG_WRN("LTE Test mode enabled");
		return -ENOTSUP;
	}

	k_mutex_lock(&m_state_lock, K_FOREVER);
	enum fsm_state current = m_state;
	k_mutex_unlock(&m_state_lock);

	if (current == FSM_STATE_DISABLED) {
		LOG_WRN("Cannot reconnect, LTE is disabled");
		return -ENODEV;
	}

	/* Only the FSM thread may change the state: from this thread, stopping
	 * the modem would cut a send or recv in progress. A failed submit leaves
	 * the flag to the next dispatch. */
	atomic_set_bit(&m_flag, FLAG_RECONNECT);
	k_work_submit_to_queue(&m_work_q, &m_event_dispatch_work);

	return 0;
}

#if defined(CONFIG_HIO_LTE_TEST_OUTAGE)
/* Only delegates: the FSM thread acts on the event or the reconnect. */
int hio_lte_test_outage(bool on)
{
	if (on && g_hio_lte_config.test) {
		LOG_WRN("LTE Test mode enabled");
		return -ENOTSUP;
	}

	k_mutex_lock(&m_state_lock, K_FOREVER);
	enum fsm_state current = m_state;
	k_mutex_unlock(&m_state_lock);

	if (on && current == FSM_STATE_DISABLED) {
		LOG_WRN("Cannot start the test outage, LTE is disabled");
		return -ENODEV;
	}

	if (!hio_lte_state_set_test_outage(on)) {
		return 0;
	}

	if (on) {
		LOG_WRN("Test outage on: the network is hidden, no data is sent");
		/* The "+CEREG: 2" of a network lost. */
		delegate_event(HIO_LTE_FSM_EVENT_DEREGISTERED);
		return 0;
	}

	LOG_WRN("Test outage off");

	/* Nothing to reconnect: the next enable starts afresh. */
	if (g_hio_lte_config.test || current == FSM_STATE_DISABLED) {
		return 0;
	}

	/* The registration the outage hid is not reported again. */
	atomic_set_bit(&m_flag, FLAG_OUTAGE_END);
	atomic_set_bit(&m_flag, FLAG_RECONNECT);
	k_work_submit_to_queue(&m_work_q, &m_event_dispatch_work);

	return 0;
}

bool hio_lte_test_outage_is_on(void)
{
	return test_outage();
}
#endif

int hio_lte_disable(void)
{
	if (g_hio_lte_config.test) {
		LOG_WRN("LTE Test mode enabled");
		return -ENOTSUP;
	}

	k_mutex_lock(&m_state_lock, K_FOREVER);
	enum fsm_state current = m_state;
	k_mutex_unlock(&m_state_lock);

	if (current == FSM_STATE_DISABLED) {
		/* Already disabled: DISABLED_BIT is already set, so a following
		 * hio_lte_wait_for_disable() returns immediately. */
		return 0;
	}

	/* Clear the ack bit before requesting the transition, so it is set only
	 * when the FSM reaches DISABLED for THIS request. This keeps the split
	 * disable()/wait_for_disable() race-free: after disable() returns the bit
	 * is clean, a DISABLED reached before the caller enters wait_for_disable()
	 * is still observed there (wait does not clear), and a stale post from a
	 * previous cycle cannot be mistaken for this one. */
	k_event_clear(&m_states_event, DISABLED_BIT);

	delegate_event(HIO_LTE_FSM_EVENT_DISABLE);

	return 0;
}

int hio_lte_wait_for_disable(k_timeout_t timeout)
{
	if (k_event_wait(&m_states_event, DISABLED_BIT, false, timeout)) {
		return 0;
	}
	return -ETIMEDOUT;
}

int hio_lte_is_attached(bool *attached)
{
	*attached = k_event_test(&m_states_event, ATTACHED_BIT) ? true : false;
	return 0;
}

int hio_lte_wait_for_connected(k_timeout_t timeout)
{
	if (k_event_wait(&m_states_event, CONNECTED_BIT, false, timeout)) {
		return 0;
	}
	return -ETIMEDOUT;
}

int hio_lte_get_imei(uint64_t *imei)
{
	return hio_lte_state_get_imei(imei);
}

int hio_lte_get_imsi(uint64_t *imsi)
{
	return hio_lte_state_get_imsi(imsi);
}

int hio_lte_get_iccid(char **iccid)
{
	return hio_lte_state_get_iccid(iccid);
}

int hio_lte_get_modem_fw_version(char **version)
{
	return hio_lte_state_get_modem_fw_version(version);
}

int hio_lte_get_ceer(char **ceer)
{
	return hio_lte_state_get_ceer(ceer);
}

/* Until the FSM is out of the IO section that may use the caller's buffers. */
static void wait_txn_idle(void)
{
	if (k_event_wait(&m_states_event, TXN_IDLE_BIT, false, TXN_IDLE_WARN_TIMEOUT)) {
		return;
	}

	LOG_WRN("Still waiting for the FSM to leave the send/recv");

	k_event_wait(&m_states_event, TXN_IDLE_BIT, false, K_FOREVER);
}

int hio_lte_send_recv(const struct hio_lte_send_recv_param *param)
{
	/* Test mode: the modem belongs to the shell, keep the FSM down. */
	if (g_hio_lte_config.test) {
		LOG_WRN("LTE Test mode enabled");
		return -ENOTSUP;
	}

	LOG_INF("send_len: %u", param->send_len);

	k_timepoint_t end = sys_timepoint_calc(param->timeout);

	int lock_ret = k_mutex_lock(&m_send_recv_lock, sys_timepoint_timeout(end));
	if (lock_ret) {
		/* Never proceed without the lock: assigning m_send_recv_param
		 * would retarget an exchange another caller is still blocked on. */
		LOG_WRN("Transaction already in progress, giving up: %d", lock_ret);
		return -EBUSY;
	}

	LOG_DBG("locked");

	k_event_clear(&m_states_event, SEND_RECV_BIT);

	k_spinlock_key_t key = k_spin_lock(&m_txn_lock);
	m_send_recv_param = (struct hio_lte_send_recv_param *)param;
	m_send_recv_end = end;
	m_send_recv_result = 0;
	m_send_attempt = 0;
	m_txn_gen++;
	k_spin_unlock(&m_txn_lock, key);

	delegate_event(HIO_LTE_FSM_EVENT_SEND);

	LOG_DBG("waiting for end transaction");

	k_event_wait(&m_states_event, SEND_RECV_BIT, false, sys_timepoint_timeout(end));

	/* Ownership decides the result, not the time: a transaction the FSM has
	 * ended keeps its result even past the deadline. One that is still ours
	 * is dropped, as param is the caller's stack struct; the cloud transfer
	 * layer owns retransmission. */
	bool dropped = false;
	int result;

	key = k_spin_lock(&m_txn_lock);
	if (m_send_recv_param == param) {
		m_send_recv_param = NULL;
		m_txn_gen++;
		dropped = true;
		result = -ETIMEDOUT;
	} else {
		result = m_send_recv_result;
	}
	k_spin_unlock(&m_txn_lock, key);

	/* The caller's buffers are not touched after the return. */
	wait_txn_idle();

	if (dropped) {
		LOG_WRN("Transaction timed out");
		/* Before the unlock, so that it is queued ahead of the next
		 * transaction. Only the send state acts on it: the state the FSM
		 * is in keeps its own timer. */
		delegate_event(HIO_LTE_FSM_EVENT_SEND_ABORT);
	}

	k_mutex_unlock(&m_send_recv_lock);

	LOG_DBG("unlock");

	return result;
}

int hio_lte_get_conn_param(struct hio_lte_conn_param *param)
{
	return hio_lte_state_get_conn_param(param);
}

int hio_lte_get_cereg_param(struct hio_lte_cereg_param *param)
{
	return hio_lte_state_get_cereg_param(param);
}

int hio_lte_get_metrics(struct hio_lte_metrics *metrics)
{
	if (!metrics) {
		return -EINVAL;
	}
	k_mutex_lock(&m_metrics_lock, K_FOREVER);
	memcpy(metrics, &m_metrics, sizeof(struct hio_lte_metrics));
	k_mutex_unlock(&m_metrics_lock);
	return 0;
}

int hio_lte_get_fsm_state(const char **state)
{
	if (!state) {
		return -EINVAL;
	}
	k_mutex_lock(&m_state_lock, K_FOREVER);
	*state = fsm_state_str(m_state);
	k_mutex_unlock(&m_state_lock);
	return 0;
}

int hio_lte_add_callback(struct hio_lte_cb *cb)
{
	if (!cb || !cb->handler) {
		return -EINVAL;
	}

	int ret = 0;
	struct hio_lte_cb *iter;

	k_mutex_lock(&m_cb_lock, K_FOREVER);

	SYS_SLIST_FOR_EACH_CONTAINER(&cb_list, iter, node) {
		if (iter == cb) {
			ret = -EALREADY;
			break;
		}
	}

	if (!ret) {
		sys_slist_append(&cb_list, &cb->node);
	}

	k_mutex_unlock(&m_cb_lock);

	return ret;
}

int hio_lte_remove_callback(struct hio_lte_cb *cb)
{
	if (!cb) {
		return -EINVAL;
	}

	k_mutex_lock(&m_cb_lock, K_FOREVER);
	bool removed = sys_slist_find_and_remove(&cb_list, &cb->node);
	k_mutex_unlock(&m_cb_lock);

	return removed ? 0 : -ENOENT;
}

int hio_lte_get_ncellmeas_param(struct hio_lte_ncellmeas_param *param)
{
	return hio_lte_state_get_ncellmeas_param(param);
}

int hio_lte_schedule_ncellmeas(void)
{
	int ret = 0;

	if (g_hio_lte_config.test) {
		LOG_WRN("LTE Test mode enabled");
		return -ENOTSUP;
	}

	/* It would wait for the reattach after the scan. */
	k_mutex_lock(&m_state_lock, K_FOREVER);
	bool scan = m_state == FSM_STATE_SCAN || atomic_test_bit(&m_flag, FLAG_SCAN_REQ);
	k_mutex_unlock(&m_state_lock);

	if (scan) {
		return -EBUSY;
	}

	if (atomic_test_and_set_bit(&m_flag, FLAG_NCELLMEAS_REQ)) {
		ret = -EALREADY;
	} else {
		k_event_clear(&m_states_event, NCELLMEAS_DONE_BIT);
	}

	/* Also when requested already: one left by the watchdog waits for the
	 * next connection otherwise. A running one serves it either way. */
	atomic_set_bit(&m_flag, FLAG_NCELLMEAS_NOW);
	delegate_event(HIO_LTE_FSM_EVENT_NCELLMEAS_REQ);

	return ret;
}

int hio_lte_wait_for_ncellmeas(k_timeout_t timeout)
{
	return k_event_wait(&m_states_event, NCELLMEAS_DONE_BIT, false, timeout) ? 0 : -ETIMEDOUT;
}

int hio_lte_scan(enum hio_lte_scan_mode mode)
{
	if (mode > HIO_LTE_SCAN_CELLS) {
		return -EINVAL;
	}

	if (g_hio_lte_config.test) {
		LOG_WRN("LTE Test mode enabled");
		return -ENOTSUP;
	}

	int64_t running;
	int64_t last;
	int ret = 0;

	/* Atomic with the start and the end of a scan: a request joins the
	 * running scan or waits for the next, its done bit cleared. */
	k_mutex_lock(&m_state_lock, K_FOREVER);

	hio_lte_state_get_scan_starts(&running, &last);

	if (m_state == FSM_STATE_DISABLED) {
		ret = -ENODEV;
	} else if (running) {
		/* Not one that ended: the FSM leaves the scan after its end. */
		ret = -EALREADY;
	} else {
		/* Before the flag: the FSM may pick the request up right after it. */
		m_scan_mode = mode;
		atomic_clear_bit(&m_flag, FLAG_SCAN_AUTO);

		if (atomic_test_and_set_bit(&m_flag, FLAG_SCAN_REQ)) {
			ret = -EALREADY;
		} else {
			k_event_clear(&m_states_event, SCAN_DONE_BIT);
		}
	}

	k_mutex_unlock(&m_state_lock);

	if (!ret) {
		delegate_event(HIO_LTE_FSM_EVENT_SCAN);
	}

	return ret;
}

int hio_lte_wait_for_scan(k_timeout_t timeout)
{
	return k_event_wait(&m_states_event, SCAN_DONE_BIT, false, timeout) ? 0 : -ETIMEDOUT;
}

int hio_lte_get_scan_result(struct hio_lte_scan_result *result)
{
	return hio_lte_state_get_scan_result(result);
}

int hio_lte_get_cereg_history(struct hio_lte_cereg_event *events, size_t max, size_t *count)
{
	return hio_lte_state_get_cereg_history(events, max, count);
}

int hio_lte_get_last_reject(struct hio_lte_cereg_event *event)
{
	return hio_lte_state_get_last_reject(event);
}

/* Requested and not tried since: measure without waiting for the next
 * connection. */
static bool ncellmeas_now(void)
{
	return atomic_test_bit(&m_flag, FLAG_NCELLMEAS_REQ) &&
	       atomic_test_bit(&m_flag, FLAG_NCELLMEAS_NOW);
}

/* The done bit while the request is still set: a request made in between is
 * served by this result, never left pending with the bit set. A repeat made
 * while it ran ends with it. */
static void ncellmeas_done(void)
{
	k_event_post(&m_states_event, NCELLMEAS_DONE_BIT);
	atomic_clear_bit(&m_flag, FLAG_NCELLMEAS_NOW);
	atomic_clear_bit(&m_flag, FLAG_NCELLMEAS_REQ);
	hio_lte_notify(HIO_LTE_EVENT_NCELLMEAS_DONE);
}

/* The scan switches the RATs, so it ends with a reattach unless it runs within
 * the attach retry delay. */
static int begin_scan(bool to_retry_delay)
{
	m_scan_to_retry_delay = to_retry_delay;
	transition_state(FSM_STATE_SCAN);
	return 0;
}

/* End any in-flight hio_lte_send_recv transaction towards its caller with the
 * given result and wake it, instead of leaving it blocked until its own timeout.
 * Called on entry to states where the transaction can no longer complete. */
static void abort_pending_send_recv(int result)
{
	txn_end(result, false, false);
}

/* Of the disabled state, and of a reconnect, which does not pass through it.
 * keep_txn: the reconnect at the end of the test outage, after which the
 * transaction the outage held is sent. */
static void shut_down(bool keep_txn)
{
	int ret;

	/* The modem is being shut down, so any pending transaction can no longer
	 * complete. */
	if (!keep_txn) {
		abort_pending_send_recv(-ENOTCONN);
	}

	hio_lte_state_set_radio_off(false);

	ret = hio_lte_flow_stop();
	if (ret < 0) {
		LOG_ERR("Call `hio_lte_flow_stop` failed: %d", ret);
	}

	k_event_clear(&m_states_event, ATTACHED_BIT | CONNECTED_BIT);
	m_error_ctx.flow_check_failures = 0;

	/* A request must not survive into the next enable; release its waiter. */
	if (atomic_test_and_clear_bit(&m_flag, FLAG_SCAN_REQ)) {
		k_event_post(&m_states_event, SCAN_DONE_BIT);
	}
	atomic_clear_bit(&m_flag, FLAG_SCAN_AUTO);
	m_retry_resume = false;

	/* Nor a measurement request (with CONFIG_HIO_LTE_NCELLMEAS the enable
	 * makes a new one). */
	atomic_clear_bit(&m_flag, FLAG_NCELLMEAS_NOW);
	if (atomic_test_and_clear_bit(&m_flag, FLAG_NCELLMEAS_REQ)) {
		k_event_post(&m_states_event, NCELLMEAS_DONE_BIT);
	}
}

static int on_enter_disabled(void)
{
	shut_down(false);

	/* Signal callers blocked in hio_lte_disable() that DISABLED is reached. */
	k_event_post(&m_states_event, DISABLED_BIT);

	return 0;
}

/* What the prepare state needs reset after the modem was shut down. */
static void reset_for_start(void)
{
	memset(&m_error_ctx, 0, sizeof(m_error_ctx));
	m_attach_retry_count = 0;
	m_scan_auto_count = 0;

	atomic_clear_bit(&m_flag, FLAG_CSCON);
	atomic_clear_bit(&m_flag, FLAG_CFUN4);
	atomic_clear_bit(&m_flag, FLAG_DTLS_SAVED);
	// atomic_clear_bit(&m_flag, FLAG_NCELLMEAS_REQ);
	if (IS_ENABLED(CONFIG_HIO_LTE_NCELLMEAS)) {
		atomic_set_bit(&m_flag, FLAG_NCELLMEAS_REQ);
		k_event_clear(&m_states_event, NCELLMEAS_DONE_BIT);
	}
}

static int on_leave_disabled(void)
{
	k_event_clear(&m_states_event, DISABLED_BIT);
	reset_for_start();
	return 0;
}

static bool disable_queued(void)
{
	uint8_t events[sizeof(m_event_buf)];

	k_mutex_lock(&m_event_rb_lock, K_FOREVER);
	uint32_t events_cnt = ring_buf_peek(&m_event_rb, events, sizeof(events));
	k_mutex_unlock(&m_event_rb_lock);

	return memchr(events, HIO_LTE_FSM_EVENT_DISABLE, events_cnt) != NULL;
}

/* Drop the queued events of the modem session a reconnect ends: its URCs, the
 * events its states posted to themselves and the TIMEOUT of its timer. The
 * requests to disable and enable stay, in their order. SEND, SCAN,
 * NCELLMEAS_REQ and SOCKET_RECONFIG go too: a request the shutdown did not end
 * keeps its pending transaction or its flag, which the new cycle picks up. */
static void drop_session_events(void)
{
	uint8_t events[sizeof(m_event_buf)];
	uint8_t cscon[sizeof(m_event_buf)];
	uint32_t kept = 0;
	uint32_t cscon_cnt = 0;

	k_mutex_lock(&m_event_rb_lock, K_FOREVER);
	uint32_t events_cnt = ring_buf_get(&m_event_rb, events, sizeof(events));

	for (uint32_t i = 0; i < events_cnt; i++) {
		if (events[i] == HIO_LTE_FSM_EVENT_DISABLE ||
		    events[i] == HIO_LTE_FSM_EVENT_ENABLE) {
			events[kept++] = events[i];
		} else if (events[i] == HIO_LTE_FSM_EVENT_CSCON_0 ||
			   events[i] == HIO_LTE_FSM_EVENT_CSCON_1) {
			cscon[cscon_cnt++] = events[i];
		}
	}

	ring_buf_put(&m_event_rb, events, kept);
	k_mutex_unlock(&m_event_rb_lock);

	/* The callbacks still hear of the connection of the old session. */
	for (uint32_t i = 0; i < cscon_cnt; i++) {
		hio_lte_notify(cscon[i] == HIO_LTE_FSM_EVENT_CSCON_0 ? HIO_LTE_EVENT_CSCON_0
								     : HIO_LTE_EVENT_CSCON_1);
	}
}

/* Requested by hio_lte_reconnect(): leave the current state, shut the modem
 * down and go on to prepare. Not through the disabled state: other threads
 * would take it for a disable, so a hio_lte_disable() meanwhile would return at
 * once and be lost, and a queued one would be acknowledged before the restart.
 * A disable queued already wins without a restart, one requested during the
 * reconnect is handled after it. */
static void reconnect(void)
{
	bool outage_end = IS_ENABLED(CONFIG_HIO_LTE_TEST_OUTAGE) &&
			  atomic_test_and_clear_bit(&m_flag, FLAG_OUTAGE_END);

	LOG_INF("reconnect, state: %s", fsm_state_str(m_state));

	/* Disabled since the request: stay so. */
	if (m_state == FSM_STATE_DISABLED) {
		return;
	}

	/* No restart of the modem just before the disable. */
	if (disable_queued()) {
		LOG_INF("reconnect skipped, disable queued");
		return;
	}

	stop_timer();

	if (leaving_state(FSM_STATE_PREPARE) < 0) {
		return;
	}

	shut_down(outage_end);
	/* After the stop, so that the URCs of the modem going down go too. */
	drop_session_events();
	reset_for_start();
	entering_state(get_fsm_state(FSM_STATE_PREPARE));
}

static int disabled_event_handler(enum hio_lte_fsm_event event)
{
	switch (event) {
	case HIO_LTE_FSM_EVENT_ENABLE:
		transition_state(FSM_STATE_PREPARE);
		break;
	case HIO_LTE_FSM_EVENT_SEND:
		/* Fail the transaction instead of waking the modem for it. */
		abort_pending_send_recv(-ENOTCONN);
		break;
	case HIO_LTE_FSM_EVENT_DISABLE:
		/* Already disabled: re-post so a caller that requested disable
		 * exactly while we were entering DISABLED still wakes up. */
		k_event_post(&m_states_event, DISABLED_BIT);
		break;
	default:
		/* Anything else is stale (timers, URCs, READY from CONEVAL, ...).
		 * Only ENABLE may power the modem up again. */
		break;
	}
	return 0;
}

static int on_enter_error(void)
{
	hio_lte_state_set_radio_off(false);

	m_error_ctx.on_timeout_state = FSM_STATE_PREPARE; /* Default timeout state */
	/* A scan left for ERROR does not return to its retry delay. */
	m_retry_resume = false;

	int ret = flow_check();
	if (ret == 0) {
		m_error_ctx.flow_check_failures = 0;

		LOG_INF("Flow check successful, resuming operation in 5 seconds");
		m_error_ctx.on_timeout_state = FSM_STATE_READY;
		start_timer(K_SECONDS(5));
		return 0;
	}

	k_event_clear(&m_states_event, ATTACHED_BIT | CONNECTED_BIT);

	/* Flow check failed: the socket is unusable (e.g. DTLS handshake fails in
	 * nrf_connect, so the FSM never reaches READY/SEND to run the pending
	 * transaction). End any pending transaction with -ENOTCONN instead of
	 * looping OPEN_SOCKET->ERROR forever; the cloud transfer layer waits on
	 * -ENOTCONN and eventually switches address. Both error branches below
	 * (retry open and fallback restart) leave the socket unusable, so end it
	 * here. The "flow check OK, resume in 5 s" branch returned above and keeps
	 * the pending param for on_enter_ready() to re-send. */
	abort_pending_send_recv(-ENOTCONN);

	if (ret == -ENOTSOCK) {
		m_error_ctx.flow_check_failures++;

		LOG_INF("failed (attempt %d/%d): %d", m_error_ctx.flow_check_failures,
			ON_ERROR_MAX_FLOW_CHECK_RETRIES, ret);

		if (m_error_ctx.flow_check_failures < ON_ERROR_MAX_FLOW_CHECK_RETRIES) {
			LOG_ERR("Socket error, retrying open in 5 seconds");
			m_error_ctx.on_timeout_state = FSM_STATE_OPEN_SOCKET;
			start_timer(K_SECONDS(5));
			return 0;
		}

		LOG_ERR("Max retries reached, taking fallback action");
		m_error_ctx.flow_check_failures = 0; /* Reset counter */
	}

	ret = hio_lte_flow_stop();
	if (ret) {
		LOG_ERR("Call `hio_lte_flow_stop` failed: %d", ret);
	}

	m_error_ctx.timeout_s += 10;
	if (m_error_ctx.timeout_s > 600) { /* Max 10 minutes */
		m_error_ctx.timeout_s = 600;
	}

	LOG_INF("Waiting %u seconds before next reconnect attempt", m_error_ctx.timeout_s);
	start_timer(K_SECONDS(m_error_ctx.timeout_s));

	return 0;
}

static int on_leave_error(void)
{
	/* on_enter_error always arms a timer; cancel it on leave so a stale ERROR
	 * timeout cannot fire in the next state (e.g. after ERROR --DISABLE-->
	 * DISABLED, where it would otherwise reactivate the modem). */
	stop_timer();
	return 0;
}

static int error_event_handler(enum hio_lte_fsm_event event)
{
	switch (event) {
	case HIO_LTE_FSM_EVENT_TIMEOUT:
		transition_state(m_error_ctx.on_timeout_state);
		break;
	case HIO_LTE_FSM_EVENT_DISABLE:
		transition_state(FSM_STATE_DISABLED);
		break;
	default:
		break;
	}
	return 0;
}

static int on_enter_prepare(void)
{
	int ret;

	ret = hio_lte_flow_start();
	if (ret < 0) {
		LOG_ERR("Call `hio_lte_flow_start` failed: %d", ret);
		return ret;
	}

	ret = hio_lte_flow_prepare();
	if (ret < 0) {
		LOG_ERR("Call `hio_lte_flow_prepare` failed: %d", ret);
		return ret;
	}

	ret = hio_lte_flow_cfun(1);
	if (ret < 0) {
		LOG_ERR("Call `hio_lte_flow_cfun` failed: %d", ret);
		return ret;
	}

	restart_timer(SIMDETECTED_TIMEOUT);

	return 0;
}

static int prepare_event_handler(enum hio_lte_fsm_event event)
{
	switch (event) {
	case HIO_LTE_FSM_EVENT_SIMDETECTED:
		stop_timer();
		int ret = hio_lte_flow_sim_info();
		if (ret < 0) {
			LOG_ERR("Call `hio_lte_flow_sim_info` failed: %d", ret);
			return ret;
		}

		ret = hio_lte_flow_sim_fplmn();
		if (ret) {
			if (ret == -EAGAIN) {
				break;
			} else if (ret == -EOPNOTSUPP) {
				LOG_WRN("FPLMN Erase not supported, continuing");
			} else {
				LOG_ERR("Call `hio_lte_flow_sim_fplmn` failed: %d", ret);
				return ret;
			}
		}
		transition_state(FSM_STATE_ATTACH);
		break;
	case HIO_LTE_FSM_EVENT_RESET_LOOP:
		transition_state(FSM_STATE_RESET_LOOP);
		break;
	case HIO_LTE_FSM_EVENT_TIMEOUT:
	case HIO_LTE_FSM_EVENT_ERROR:
		transition_state(FSM_STATE_ERROR);
		break;
	case HIO_LTE_FSM_EVENT_DISABLE:
		transition_state(FSM_STATE_DISABLED);
		break;
	default:
		break;
	}
	return 0;
}

static int on_leave_prepare(void)
{
	stop_timer();
	return 0;
}

static int on_enter_reset_loop(void)
{
	int ret;

	ret = hio_lte_flow_cfun(4);
	if (ret < 0) {
		LOG_ERR("Call `hio_lte_flow_cfun` failed: %d", ret);
		return ret;
	}

	k_sleep(K_SECONDS(5));

	start_timer(MDMEV_RESET_LOOP_DELAY);

	m_attach_retry_count = 0;
	m_scan_auto_count = 0;

	return 0;
}

static int reset_loop_event_handler(enum hio_lte_fsm_event event)
{
	switch (event) {
	case HIO_LTE_FSM_EVENT_TIMEOUT:
		transition_state(FSM_STATE_PREPARE);
		break;
	case HIO_LTE_FSM_EVENT_ERROR:
		transition_state(FSM_STATE_ERROR);
		break;
	case HIO_LTE_FSM_EVENT_DISABLE:
		transition_state(FSM_STATE_DISABLED);
		break;
	default:
		break;
	}
	return 0;
}

static int on_leave_reset_loop(void)
{
	/* for: nrf9160
	int ret = hio_lte_flow_cfun(0);
	if (ret < 0) {
		LOG_ERR("Call `hio_lte_flow_cfun` failed: %d", ret);
		return ret;
	}

	k_sleep(K_SECONDS(5));

	ret = hio_lte_flow_cfun(1);
	if (ret < 0) {
		LOG_ERR("Call `hio_lte_flow_cfun` failed: %d", ret);
		return ret;
	}
	*/

	int ret = hio_lte_flow_stop();
	if (ret < 0) {
		LOG_ERR("Call `hio_lte_flow_stop` failed: %d", ret);
	}

	start_timer(K_SECONDS(10));

	return 0;
}

static int on_enter_retry_delay(void)
{
	int ret = hio_lte_flow_cfun(4);
	if (ret < 0) {
		LOG_WRN("Call `hio_lte_flow_cfun` failed: %d", ret);
	}

	k_sleep(K_SECONDS(5));

	if (m_retry_resume) {
		m_retry_resume = false;
		LOG_INF("Resuming attach retry delay");
		start_timer(sys_timepoint_timeout(m_retry_end));
		return 0;
	}

	struct hio_lte_attach_timeout timeout = get_attach_timeout(m_attach_retry_count);

	LOG_INF("Waiting %lld minutes before attach retry",
		k_ticks_to_ms_floor64(timeout.retry_delay.ticks) / MSEC_PER_SEC / 60);

	m_retry_end = sys_timepoint_calc(timeout.retry_delay);
	start_timer(timeout.retry_delay);

	m_start = k_uptime_get_32();

#if defined(CONFIG_HIO_LTE_SCAN_AUTO)
	/* The scan fills the delay, so it only runs in a long enough one. */
	if (timeout.retry_delay.ticks >= SCAN_AUTO_MIN_DELAY.ticks &&
	    m_scan_auto_count++ % CONFIG_HIO_LTE_SCAN_AUTO_EVERY == 0) {
		/* Atomic with hio_lte_scan(). */
		k_mutex_lock(&m_state_lock, K_FOREVER);
		if (!atomic_test_and_set_bit(&m_flag, FLAG_SCAN_REQ)) {
			m_scan_mode = HIO_LTE_SCAN_ALL;
			atomic_set_bit(&m_flag, FLAG_SCAN_AUTO);
			/* A caller waits for this one. */
			k_event_clear(&m_states_event, SCAN_DONE_BIT);
		}
		k_mutex_unlock(&m_state_lock);
	}
#endif

	if (atomic_test_bit(&m_flag, FLAG_SCAN_REQ)) {
		delegate_event(HIO_LTE_FSM_EVENT_SCAN);
	}

	return 0;
}

static int retry_delay_event_handler(enum hio_lte_fsm_event event)
{
	switch (event) {
	case HIO_LTE_FSM_EVENT_TIMEOUT:
		transition_state(FSM_STATE_PREPARE);
		break;
	case HIO_LTE_FSM_EVENT_SCAN: {
		m_retry_resume = true;
		return begin_scan(true);
	}
	case HIO_LTE_FSM_EVENT_ERROR:
		transition_state(FSM_STATE_ERROR);
		break;
	case HIO_LTE_FSM_EVENT_DISABLE:
		transition_state(FSM_STATE_DISABLED);
		break;
	default:
		break;
	}
	return 0;
}

static int on_leave_retry_delay(void)
{
	stop_timer();
	if (!m_retry_resume) {
		m_attach_retry_count++; /* Increment retry count */
	}
	return 0;
}

static int on_enter_attach(void)
{
	hio_lte_state_set_radio_off(false);

	k_mutex_lock(&m_metrics_lock, K_FOREVER);
	m_metrics.attach_count++;
	int ret = hio_rtc_get_ts(&m_metrics.attach_last_ts);
	if (ret) {
		LOG_WRN("Call `hio_rtc_get_ts` failed: %d", ret);
	}
	k_mutex_unlock(&m_metrics_lock);

	m_start = k_uptime_get_32();

	k_event_clear(&m_states_event, ATTACHED_BIT | CONNECTED_BIT);

	struct hio_lte_attach_timeout timeout = get_attach_timeout(m_attach_retry_count);

	LOG_INF("Try to attach with timeout %lld s",
		k_ticks_to_ms_floor64(timeout.attach_timeout.ticks) / MSEC_PER_SEC);

	start_timer(timeout.attach_timeout);

	if (atomic_test_bit(&m_flag, FLAG_SCAN_REQ)) {
		delegate_event(HIO_LTE_FSM_EVENT_SCAN);
	}

	return 0;
}

static int attach_event_handler(enum hio_lte_fsm_event event)
{
	switch (event) {
	case HIO_LTE_FSM_EVENT_SCAN:
		return begin_scan(false);
	case HIO_LTE_FSM_EVENT_REGISTERED:
		m_attach_retry_count = 0;
		m_scan_auto_count = 0;
		k_mutex_lock(&m_metrics_lock, K_FOREVER);
		m_metrics.attach_last_duration_ms = k_uptime_get_32() - m_start;
		m_metrics.attach_duration_ms += m_metrics.attach_last_duration_ms;
		k_mutex_unlock(&m_metrics_lock);
		k_event_post(&m_states_event, ATTACHED_BIT);
		transition_state(FSM_STATE_OPEN_SOCKET);
		break;
	case HIO_LTE_FSM_EVENT_RESET_LOOP:
		transition_state(FSM_STATE_RESET_LOOP);
		break;
	case HIO_LTE_FSM_EVENT_TIMEOUT:
		k_mutex_lock(&m_metrics_lock, K_FOREVER);
		m_metrics.attach_fail_count++;
		m_metrics.attach_last_duration_ms = k_uptime_get_32() - m_start;
		m_metrics.attach_duration_ms += m_metrics.attach_last_duration_ms;
		k_mutex_unlock(&m_metrics_lock);
		transition_state(FSM_STATE_RETRY_DELAY);
		break;
	case HIO_LTE_FSM_EVENT_ERROR:
		transition_state(FSM_STATE_ERROR);
		break;
	case HIO_LTE_FSM_EVENT_DISABLE:
		transition_state(FSM_STATE_DISABLED);
		break;
	default:
		break;
	}
	return 0;
}

static int on_leave_attach(void)
{
	stop_timer();
	return 0;
}

static int on_enter_open_socket(void)
{
	/* Consume a pending reconfig here: the socket about to be opened already
	 * uses the latest config, so states that reach OPEN_SOCKET on their own
	 * (ATTACH, ERROR, RETRY_DELAY, ...) need no extra reopen. */
	atomic_test_and_clear_bit(&m_flag, FLAG_SOCKET_RECONFIG);

	/* Only the guard of a socket opened counts, see below. */
	stop_timer();
	m_timer_end = sys_timepoint_calc(K_FOREVER);

	struct hio_lte_socket_config socket_config;
	k_mutex_lock(&m_state_lock, K_FOREVER);
	memcpy(&socket_config, &m_socket_config, sizeof(socket_config));
	k_mutex_unlock(&m_state_lock);

	if (strcmp(socket_config.addr, "127.0.0.1") == 0) {
		LOG_WRN("Using loopback address, skipping socket open");

		int ret = hio_lte_flow_coneval();
		if (ret < 0) {
			LOG_WRN("Call `hio_lte_flow_coneval` failed: %d", ret);
		}

		return 0;
	}

	bool dtls_saved = atomic_test_and_clear_bit(&m_flag, FLAG_DTLS_SAVED);

	int ret = hio_lte_flow_open_socket(&socket_config, dtls_saved);
	if (ret < 0) {
		LOG_ERR("Call `hio_lte_flow_open_socket` failed: %d", ret);
		return ret;
	}

	/* Its TIMEOUT stands in for a SOCKET_OPENED lost. */
	restart_timer(EVENT_GUARD_TIMEOUT);
	delegate_event(HIO_LTE_FSM_EVENT_SOCKET_OPENED);

	return 0;
}

static int open_socket_event_handler(enum hio_lte_fsm_event event)
{
	switch (event) {
	case HIO_LTE_FSM_EVENT_TIMEOUT:
		/* Not the guard: a stale timer of the previous state. */
		if (!timer_due()) {
			break;
		}
		__fallthrough;
	case HIO_LTE_FSM_EVENT_SOCKET_OPENED:
		k_event_post(&m_states_event, CONNECTED_BIT);
		transition_state(FSM_STATE_CONEVAL);
		break;
	case HIO_LTE_FSM_EVENT_DEREGISTERED:
		transition_state(FSM_STATE_ATTACH);
		break;
	case HIO_LTE_FSM_EVENT_ERROR:
		transition_state(FSM_STATE_ERROR);
		break;
	case HIO_LTE_FSM_EVENT_DISABLE:
		transition_state(FSM_STATE_DISABLED);
		break;
	default:
		break;
	}
	return 0;
}

/* Close the current socket and reopen it on the (already updated) socket
 * config. The old server's DTLS session must not be saved or reused, so pass
 * false — this also skips the 1 s CONN_SAVE delay. Caller has already cleared
 * FLAG_SOCKET_RECONFIG. */
static int reopen_socket_on_reconfig(void)
{
	int ret = hio_lte_flow_close_socket(false);
	if (ret < 0) {
		LOG_ERR("Call `hio_lte_flow_close_socket` failed: %d", ret);
	}

	transition_state(FSM_STATE_OPEN_SOCKET);

	return 0;
}

/* Under the test outage ready and sleep take a send or the loss of the network
 * to attach, also with the radio off, which they otherwise switch on only for a
 * send. A transaction stays for the next registration. */
static int outage_attach(void)
{
	if (atomic_test_bit(&m_flag, FLAG_CFUN4)) {
		int ret = hio_lte_flow_cfun(1);
		if (ret < 0) {
			LOG_ERR("Call `hio_lte_flow_cfun` failed: %d", ret);
			return ret;
		}
		atomic_clear_bit(&m_flag, FLAG_CFUN4);
	}

	transition_state(FSM_STATE_ATTACH);

	return 0;
}

static int on_enter_ready(void)
{
	/* Under the test outage: the loss of the network a state ignored (the
	 * measurement) is due here. */
	if (test_outage()) {
		delegate_event(HIO_LTE_FSM_EVENT_DEREGISTERED);
		return 0;
	}

	/* Only poke: the flag is consumed (test-and-clear) by the event handler,
	 * so the reopen runs from the event context like every other transition,
	 * not reentrantly from inside entering_state(). Test without clearing so
	 * the handler still sees the flag. */
	if (atomic_test_bit(&m_flag, FLAG_SOCKET_RECONFIG)) {
		delegate_event(HIO_LTE_FSM_EVENT_SOCKET_RECONFIG);
		return 0;
	}

	if (atomic_test_bit(&m_flag, FLAG_SCAN_REQ)) {
		delegate_event(HIO_LTE_FSM_EVENT_SCAN);
	}

	if (m_send_recv_param) {
		delegate_event(HIO_LTE_FSM_EVENT_SEND);
	}

	if (ncellmeas_now()) {
		delegate_event(HIO_LTE_FSM_EVENT_NCELLMEAS_REQ);
	}

	start_timer(K_MSEC(500));

	return 0;
}

static int ready_event_handler(enum hio_lte_fsm_event event)
{
	switch (event) {
	case HIO_LTE_FSM_EVENT_SCAN:
		return begin_scan(false);
	case HIO_LTE_FSM_EVENT_SOCKET_RECONFIG:
		if (atomic_test_and_clear_bit(&m_flag, FLAG_SOCKET_RECONFIG)) {
			stop_timer();
			return reopen_socket_on_reconfig();
		}
		break;
	case HIO_LTE_FSM_EVENT_SEND:
		/* Not to the check: its failure would end the transaction. */
		if (test_outage()) {
			return outage_attach();
		}
		if (atomic_test_bit(&m_flag, FLAG_CFUN4)) {
			return 0; /* ignore SEND event */
		}
		stop_timer();
		int ret = flow_check();
		if (ret < 0) {
			return ret;
		}
		transition_state(FSM_STATE_SEND);
		break;
	case HIO_LTE_FSM_EVENT_DEREGISTERED:
		if (test_outage()) {
			return outage_attach();
		}
		if (atomic_test_bit(&m_flag, FLAG_CFUN4)) {
			return 0; /* ignore DEREGISTERED event */
		}
		transition_state(FSM_STATE_ATTACH);
		break;
	case HIO_LTE_FSM_EVENT_CSCON_0:
		if (atomic_test_bit(&m_flag, FLAG_NCELLMEAS_REQ)) {
			transition_state(FSM_STATE_NCELLMEAS);
		}
		break;
	case HIO_LTE_FSM_EVENT_NCELLMEAS:
		/* The result just after the watchdog. */
		if (atomic_test_bit(&m_flag, FLAG_NCELLMEAS_REQ)) {
			ncellmeas_done();
			start_timer(K_MSEC(500)); /* The radio off without PSM. */
		}
		break;
	case HIO_LTE_FSM_EVENT_NCELLMEAS_REQ:
		/* With the connection open its release starts it, with the radio
		 * off the sleep state does. */
		if (ncellmeas_now() && !atomic_test_bit(&m_flag, FLAG_CSCON) &&
		    !atomic_test_bit(&m_flag, FLAG_CFUN4)) {
			transition_state(FSM_STATE_NCELLMEAS);
		}
		break;
	case HIO_LTE_FSM_EVENT_XMODEMSLEEP:
		transition_state(FSM_STATE_SLEEP);
		break;
	case HIO_LTE_FSM_EVENT_ERROR:
		transition_state(FSM_STATE_ERROR);
		break;
	case HIO_LTE_FSM_EVENT_DISABLE:
		transition_state(FSM_STATE_DISABLED);
		break;
	case HIO_LTE_FSM_EVENT_TIMEOUT:
		if (atomic_test_bit(&m_flag, FLAG_NCELLMEAS_REQ)) {
			return 0; /* ignore TIMEOUT event, wait for CSCON_0 */
		}
		hio_lte_state_get_cereg_param(&m_cereg_param);
		if (m_cereg_param.active_time == -1) {
			int ret = hio_lte_flow_close_socket(m_socket_config.dtls_enabled);
			if (!ret && m_socket_config.dtls_enabled) {
				atomic_set_bit(&m_flag, FLAG_DTLS_SAVED);
			}
			LOG_WRN("PSM is not supported, disabling LTE modem to save power");
			/* Before the command: the modem reports "+CEREG: 0" right away. */
			hio_lte_state_set_radio_off(true);
			ret = hio_lte_flow_cfun(4);
			if (ret < 0) {
				LOG_ERR("Call `hio_lte_flow_cfun` failed: %d", ret);
				hio_lte_state_set_radio_off(false);
				return ret;
			}
			atomic_set_bit(&m_flag, FLAG_CFUN4);
		}
		return 0;
	default:
		break;
	}
	return 0;
}

static int on_leave_ready(void)
{
	stop_timer();
	return 0;
}

static int on_enter_sleep(void)
{
	if (atomic_test_bit(&m_flag, FLAG_SCAN_REQ)) {
		delegate_event(HIO_LTE_FSM_EVENT_SCAN);
	}

	if (m_send_recv_param) {
		delegate_event(HIO_LTE_FSM_EVENT_SEND);
	}

	if (ncellmeas_now()) {
		delegate_event(HIO_LTE_FSM_EVENT_NCELLMEAS_REQ);
	}

	return 0;
}

static int sleep_event_handler(enum hio_lte_fsm_event event)
{
	switch (event) {
	case HIO_LTE_FSM_EVENT_SCAN:
		return begin_scan(false);
	case HIO_LTE_FSM_EVENT_DEREGISTERED:
		if (test_outage()) {
			return outage_attach();
		}
		break;
	case HIO_LTE_FSM_EVENT_NCELLMEAS_REQ:
		if (!ncellmeas_now()) {
			break;
		}
		/* In PSM the modem measures as it is, with the radio off it
		 * attaches first. */
		if (!atomic_test_bit(&m_flag, FLAG_CFUN4)) {
			transition_state(FSM_STATE_NCELLMEAS);
			break;
		}
		__fallthrough;
	case HIO_LTE_FSM_EVENT_SEND:
		__fallthrough;
	case HIO_LTE_FSM_EVENT_READY:
		if (atomic_test_bit(&m_flag, FLAG_CFUN4)) {
			int ret = hio_lte_flow_cfun(1); /* Exit power save mode */
			if (ret < 0) {
				LOG_ERR("Call `hio_lte_flow_cfun` failed: %d", ret);
				return ret;
			}
			atomic_clear_bit(&m_flag, FLAG_CFUN4);
			transition_state(FSM_STATE_ATTACH);
			return 0;
		}
		if (event == HIO_LTE_FSM_EVENT_SEND) {
			transition_state(FSM_STATE_SEND);
		} else {
			transition_state(FSM_STATE_READY);
		}
		break;
	case HIO_LTE_FSM_EVENT_ERROR:
		transition_state(FSM_STATE_ERROR);
		break;
	case HIO_LTE_FSM_EVENT_DISABLE:
		transition_state(FSM_STATE_DISABLED);
		break;
	default:
		break;
	}
	return 0;
}

static int on_enter_send(void)
{
	int ret;
	k_timepoint_t end;

	/* No data leaves under the test outage, whatever state sent the FSM
	 * here: as after a "+CEREG: 2", the transaction waits for the next
	 * registration (or for its deadline). */
	if (test_outage()) {
		LOG_WRN("Test outage: send held");
		delegate_event(HIO_LTE_FSM_EVENT_DEREGISTERED);
		return 0;
	}

	if (!txn_take(&end)) {
		delegate_event(HIO_LTE_FSM_EVENT_READY);
		return 0;
	}

	k_mutex_lock(&m_metrics_lock, K_FOREVER);
	ret = hio_rtc_get_ts(&m_metrics.uplink_last_ts);
	if (ret) {
		LOG_ERR("Call `hio_rtc_get_ts` failed: %d", ret);
	}
	k_mutex_unlock(&m_metrics_lock);

	m_send_attempt++;

	/* nrf_send with NRF_MSG_WAITACK blocks until the data is on-air, which
	 * spans the whole time-to-CSCON-1 (the modem only attempts a connection
	 * in response to a send). Bound that wait by SNDTIMEO derived from the
	 * caller's remaining deadline, capped at the hard ceiling: a send must
	 * never block past the caller's own deadline, but K_FOREVER transfers
	 * still get the full ceiling. */
	k_timeout_t remaining = sys_timepoint_timeout(end);
	int remaining_sec =
		K_TIMEOUT_EQ(remaining, K_FOREVER) ? -1 : k_ticks_to_sec_ceil32(remaining.ticks);
	int sndtimeo_sec = hio_lte_util_send_timeout_sec(remaining_sec);

	ret = hio_lte_flow_set_sndtimeo(sndtimeo_sec);
	if (ret < 0) {
		LOG_ERR("Call `hio_lte_flow_set_sndtimeo` failed: %d", ret);
		return ret;
	}

	/* Watchdog armed BEFORE the (blocking) send: SNDTIMEO is the real bound,
	 * so this only fires in the pathological case where nrf_send wedges and
	 * never returns. The extra second keeps it strictly after SNDTIMEO so a
	 * normal on-air timeout is reported by the send, not pre-empted here.
	 * The normal path stops this timer right after the send returns. */
	restart_timer(K_SECONDS(sndtimeo_sec + SEND_WATCHDOG_GUARD_SEC));

	/* Dropped by the caller meanwhile: its buffer may be reused already. */
	if (!io_section_enter()) {
		stop_timer();
		delegate_event(HIO_LTE_FSM_EVENT_READY);
		return 0;
	}

	ret = hio_lte_flow_send(&m_txn);

	io_section_leave();

	/* Only a send that ran counts, not one skipped for a caller gone. */
	k_mutex_lock(&m_metrics_lock, K_FOREVER);
	m_metrics.uplink_count++;
	m_metrics.uplink_bytes += m_txn.send_len;
	if (ret < 0) {
		m_metrics.uplink_errors++;
	}
	k_mutex_unlock(&m_metrics_lock);

	if (ret < 0) {
		/* Stands in for the ERROR queued on the return if it gets lost:
		 * the state no longer takes SEND or CSCON 1 for a delivery. */
		restart_timer(EVENT_GUARD_TIMEOUT);
		LOG_ERR("Call `hio_lte_flow_send` failed: %d", ret);
		return ret;
	}

	m_txn_sent = true;

	/* Send delivered on-air, so CSCON 1 has been granted. Re-arm the timer
	 * as a short bound on the SEND event delivery that moves us on to
	 * RECEIVE/CONEVAL. */
	start_timer(K_SECONDS(SEND_WATCHDOG_GUARD_SEC));

	if (atomic_test_bit(&m_flag, FLAG_CSCON)) {
		delegate_event(HIO_LTE_FSM_EVENT_SEND);
	}

	return 0;
}

static int send_event_handler(enum hio_lte_fsm_event event)
{
	switch (event) {
	case HIO_LTE_FSM_EVENT_CSCON_0:
		transition_state(FSM_STATE_READY);
		break;
	case HIO_LTE_FSM_EVENT_CSCON_1:
		__fallthrough;
	case HIO_LTE_FSM_EVENT_SEND:
		/* No delivery if the send failed (its ERROR follows) or did not
		 * run. The caller's SEND of the next transaction or the one of
		 * the ready state can be queued meanwhile. */
		if (!m_txn_sent && txn_current()) {
			break;
		}
		stop_timer();
		if (txn_current()) {
			LOG_INF("Send event on send state");
			if (m_txn.recv_buf) {
				transition_state(FSM_STATE_RECEIVE);
			} else {
				if (m_txn.rai) {
					k_sleep(K_MSEC(500));
				}
				txn_end(0, true, false);
				transition_state(FSM_STATE_CONEVAL);
			}
		} else {
			transition_state(FSM_STATE_READY);
		}
		break;
	case HIO_LTE_FSM_EVENT_SEND_ABORT:
		/* The caller gave up on the transaction this state works on. */
		if (!txn_current()) {
			transition_state(FSM_STATE_READY);
		}
		break;
	case HIO_LTE_FSM_EVENT_TIMEOUT:
		/* Not the watchdog: the timer of the ready state, due before the
		 * SEND that stopped it was handled. */
		if (!timer_due()) {
			break;
		}
		__fallthrough;
	case HIO_LTE_FSM_EVENT_READY:
		/* Reaching TIMEOUT in the SEND state means the network never
		 * granted a connection (CSCON 1) for this attempt — had it, the
		 * FSM would have moved on to RECEIVE/CONEVAL. Retry up to
		 * retry_count more times, then end the transaction. The error is
		 * -ENOTCONN (not -ETIMEDOUT) so the caller can tell "the network
		 * did not let us transmit" from "we transmitted but the reply was
		 * lost" and back off differently. First attempt is
		 * m_send_attempt == 1, so the budget is 1 + retry_count. After a
		 * failed send it is the guard of an ERROR lost, and the send
		 * counted its uplink error already. A send skipped for a caller
		 * gone is no uplink error. */
		if (txn_current()) {
			if (m_txn_sent) {
				k_mutex_lock(&m_metrics_lock, K_FOREVER);
				m_metrics.uplink_errors++;
				k_mutex_unlock(&m_metrics_lock);
			}

			if (m_send_attempt > m_txn.retry_count) {
				LOG_WRN("Send gave up after %d attempt(s): no connection granted",
					m_send_attempt);
				txn_end(-ENOTCONN, true, false);
			}
		}
		transition_state(FSM_STATE_READY);
		break;
	case HIO_LTE_FSM_EVENT_DEREGISTERED:
		transition_state(FSM_STATE_ATTACH);
		break;
	case HIO_LTE_FSM_EVENT_ERROR:
		transition_state(FSM_STATE_ERROR);
		break;
	case HIO_LTE_FSM_EVENT_DISABLE:
		transition_state(FSM_STATE_DISABLED);
		break;
	default:
		break;
	}
	return 0;
}

static int on_leave_send(void)
{
	stop_timer();
	return 0;
}

static int on_enter_receive(void)
{
	int ret;
	LOG_INF("on_enter_receive");

	/* Every way out posts the event that moves the FSM on (an error return
	 * posts ERROR); nothing else would if it got lost. No guard runs
	 * during the recv: its TIMEOUT would wait in the queue. */
	if (!txn_current()) {
		restart_timer(EVENT_GUARD_TIMEOUT);
		delegate_event(HIO_LTE_FSM_EVENT_READY);
		return 0;
	}

	k_mutex_lock(&m_metrics_lock, K_FOREVER);
	ret = hio_rtc_get_ts(&m_metrics.downlink_last_ts);
	if (ret) {
		LOG_ERR("Call `hio_rtc_get_ts` failed: %d", ret);
	}
	k_mutex_unlock(&m_metrics_lock);

	if (!io_section_enter()) {
		restart_timer(EVENT_GUARD_TIMEOUT);
		delegate_event(HIO_LTE_FSM_EVENT_READY);
		return 0;
	}

	ret = hio_lte_flow_recv(&m_txn);

	io_section_leave();

	/* From the end of the recv, which takes up to RCVTIMEO. */
	restart_timer(EVENT_GUARD_TIMEOUT);

	k_mutex_lock(&m_metrics_lock, K_FOREVER);
	m_metrics.downlink_count++;
	if (ret < 0) {
		m_metrics.downlink_errors++;
	} else {
		m_metrics.downlink_bytes += m_txn_recv_len;
	}
	k_mutex_unlock(&m_metrics_lock);

	if (ret < 0) {
		LOG_ERR("Call `hio_lte_flow_recv` failed: %d", ret);

		/* End the transaction: the reply did not arrive in the RCVTIMEO
		 * window. Report -ETIMEDOUT to the caller instead of letting the
		 * FSM recover and silently re-send the pending param forever; the
		 * cloud transfer layer owns the retransmission. Do this before
		 * returning into the ERROR recovery path. */
		txn_end(-ETIMEDOUT, true, false);

		return ret;
	}

	k_sleep(K_MSEC(100));
	delegate_event(HIO_LTE_FSM_EVENT_RECV);

	txn_end(0, true, true);

	return 0;
}

static int receive_event_handler(enum hio_lte_fsm_event event)
{
	switch (event) {
	case HIO_LTE_FSM_EVENT_TIMEOUT:
		/* Not due: a stale timer of the send state, or the first guard
		 * during a long recv. */
		if (!timer_due()) {
			break;
		}
		transition_state(FSM_STATE_READY);
		break;
	case HIO_LTE_FSM_EVENT_RECV:
		if (!m_send_recv_param) {
			transition_state(FSM_STATE_CONEVAL);
			return 0;
		}
		__fallthrough;
	case HIO_LTE_FSM_EVENT_READY:
		transition_state(FSM_STATE_READY);
		break;
	case HIO_LTE_FSM_EVENT_DEREGISTERED:
		transition_state(FSM_STATE_ATTACH);
		break;
	case HIO_LTE_FSM_EVENT_ERROR:
		transition_state(FSM_STATE_ERROR);
		break;
	case HIO_LTE_FSM_EVENT_DISABLE:
		transition_state(FSM_STATE_DISABLED);
		break;
	default:
		break;
	}
	return 0;
}

static int on_enter_coneval(void)
{
	int ret = hio_lte_flow_coneval();
	if (ret < 0) {
		LOG_WRN("Call `hio_lte_flow_coneval` failed: %d", ret);
	}

	/* Nothing else moves the FSM on if the READY gets lost. */
	restart_timer(EVENT_GUARD_TIMEOUT);
	delegate_event(HIO_LTE_FSM_EVENT_READY);

	return 0;
}

/* Of a state that arms a guard on the event it posts to itself. */
static int on_leave_guarded(void)
{
	stop_timer();
	return 0;
}

static int coneval_event_handler(enum hio_lte_fsm_event event)
{
	switch (event) {
	case HIO_LTE_FSM_EVENT_SOCKET_RECONFIG:
		if (atomic_test_and_clear_bit(&m_flag, FLAG_SOCKET_RECONFIG)) {
			return reopen_socket_on_reconfig();
		}
		break;
	case HIO_LTE_FSM_EVENT_READY:
		__fallthrough;
	case HIO_LTE_FSM_EVENT_TIMEOUT:
		transition_state(FSM_STATE_READY);
		break;
	case HIO_LTE_FSM_EVENT_DEREGISTERED:
		transition_state(FSM_STATE_ATTACH);
		break;
	case HIO_LTE_FSM_EVENT_ERROR:
		transition_state(FSM_STATE_ERROR);
		break;
	case HIO_LTE_FSM_EVENT_DISABLE:
		transition_state(FSM_STATE_DISABLED);
		break;
	default:
		break;
	}
	return 0;
}

/* A refused AT%NCELLMEAS sends no result: end the request as failed. */
static void ncellmeas_refused_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	k_mutex_lock(&m_state_lock, K_FOREVER);
	bool measuring = m_state == FSM_STATE_NCELLMEAS;
	k_mutex_unlock(&m_state_lock);

	if (!measuring) {
		return;
	}

	hio_lte_state_set_ncellmeas_param(
		&(struct hio_lte_ncellmeas_param){.valid = true, .status = 1});
	delegate_event(HIO_LTE_FSM_EVENT_NCELLMEAS);
}

static K_WORK_DEFINE(m_ncellmeas_refused_work, ncellmeas_refused_work_handler);

/* ISR context. */
static void ncellmeas_resp_handler(const char *resp)
{
	if (strstr(resp, "ERROR")) {
		LOG_WRN("NCELLMEAS refused: %.*s", (int)strcspn(resp, "\r\n"), resp);
		k_work_submit_to_queue(&m_work_q, &m_ncellmeas_refused_work);
	}
}

static int on_enter_ncellmeas(void)
{
	atomic_clear_bit(&m_flag, FLAG_NCELLMEAS_NOW);
	/* start_timer() does not replace a pending timer. */
	stop_timer();
	m_ncellmeas_timer_end = sys_timepoint_calc(NCELLMEAS_TIMEOUT);
	start_timer(NCELLMEAS_TIMEOUT);

	int ret = hio_lte_talk_ncellmeas_cb(5, HIO_LTE_NCELLMEAS_CELL_MAX, ncellmeas_resp_handler);
	if (ret < 0) {
		LOG_ERR("Enable NCELLMEAS failed: %d", ret);
		return ret;
	}

	return 0;
}

static int ncellmeas_event_handler(enum hio_lte_fsm_event event)
{
	switch (event) {
	case HIO_LTE_FSM_EVENT_TIMEOUT:
		/* Not the watchdog: a stale timer of the previous state. */
		if (!sys_timepoint_expired(m_ncellmeas_timer_end)) {
			break;
		}
		/* Waits for the next connection, also when repeated meanwhile. */
		atomic_clear_bit(&m_flag, FLAG_NCELLMEAS_NOW);
		transition_state(FSM_STATE_READY);
		break;
	case HIO_LTE_FSM_EVENT_NCELLMEAS:
		ncellmeas_done();
		transition_state(FSM_STATE_READY);
		break;
	case HIO_LTE_FSM_EVENT_ERROR:
		transition_state(FSM_STATE_ERROR);
		break;
	case HIO_LTE_FSM_EVENT_DISABLE:
		transition_state(FSM_STATE_DISABLED);
		break;
	default:
		break;
	}
	return 0;
}

static int on_leave_ncellmeas(void)
{
	stop_timer();

	int ret = hio_lte_flow_cmd("AT%NCELLMEASSTOP");
	if (ret < 0) {
		LOG_WRN("Disable NCELLMEAS failed: %d", ret);
	}

	return 0;
}

static void scan_arm(k_timeout_t timeout)
{
	/* start_timer() does not replace a pending timer. */
	stop_timer();
	m_scan_timer_end = sys_timepoint_calc(timeout);
	start_timer(timeout);
}

/* The stamp before the waiters see the end, atomic with hio_lte_scan(): a
 * request after it waits for the next scan, with the done bit cleared. */
static void scan_done(void)
{
	k_mutex_lock(&m_state_lock, K_FOREVER);
	hio_lte_state_scan_end();
	k_event_post(&m_states_event, SCAN_DONE_BIT);
	k_mutex_unlock(&m_state_lock);

	hio_lte_notify(HIO_LTE_EVENT_SCAN_DONE);
}

static void scan_finish(void)
{
	hio_lte_flow_scan_end();
	m_scan_finished = true;
	scan_done();

	if (m_scan_to_retry_delay) {
		transition_state(FSM_STATE_RETRY_DELAY);
		return;
	}

	transition_state(FSM_STATE_PREPARE);
}

static bool scan_config_has(const char *rat)
{
	return strstr(g_hio_lte_config.mode, rat) != NULL;
}

static bool scan_step_plmn(enum scan_step step)
{
	return step == SCAN_STEP_LTEM_PLMN || step == SCAN_STEP_NBIOT_PLMN;
}

static uint8_t scan_step_act(enum scan_step step)
{
	switch (step) {
	case SCAN_STEP_LTEM_CELLS:
	case SCAN_STEP_LTEM_PLMN:
		return HIO_LTE_CEREG_PARAM_ACT_LTE;
	case SCAN_STEP_NBIOT_CELLS:
	case SCAN_STEP_NBIOT_PLMN:
		return HIO_LTE_CEREG_PARAM_ACT_NBIOT;
	default:
		return 0;
	}
}

/* Steps follow the LTE mode config: per configured RAT a cell search and a
 * network search. */
static bool scan_step_wanted(enum scan_step step)
{
	bool plmn = scan_step_plmn(step);
	bool nbiot = scan_step_act(step) == HIO_LTE_CEREG_PARAM_ACT_NBIOT;

	if (m_scan_mode == (plmn ? HIO_LTE_SCAN_CELLS : HIO_LTE_SCAN_PLMN)) {
		return false;
	}

	return scan_config_has(nbiot ? "nb-iot" : "lte-m");
}

static bool scan_registered(void);
static void scan_step_start(void);

static void scan_next(void)
{
	uint8_t prev_act = scan_step_act(m_scan_step);

	do {
		m_scan_step++;
	} while (m_scan_step < SCAN_STEP_DONE && !scan_step_wanted(m_scan_step));

	if (m_scan_step == SCAN_STEP_DONE) {
		scan_finish();
		return;
	}

	uint8_t act = scan_step_act(m_scan_step);
	bool switched = act != prev_act;

	if (switched) {
		int ret = hio_lte_flow_scan_rat(act == HIO_LTE_CEREG_PARAM_ACT_LTE,
						act == HIO_LTE_CEREG_PARAM_ACT_NBIOT);
		if (ret < 0) {
			LOG_ERR("Call `hio_lte_flow_scan_rat` failed: %d", ret);
		}
	}

	if (!scan_step_plmn(m_scan_step)) {
		m_scan_phase = SCAN_PHASE_ATTACH;
		scan_arm(SCAN_ATTACH_WINDOW);
		return;
	}

	/* After the cell search the attach of its RAT may have registered;
	 * after a switch, the registration reported may be of the previous RAT. */
	m_scan_phase = SCAN_PHASE_REGISTER;
	if (!switched && scan_registered()) {
		scan_step_start();
		return;
	}
	scan_arm(SCAN_REGISTER_WINDOW);
}

static void scan_wait_release(void)
{
	m_scan_phase = SCAN_PHASE_RELEASE;
	scan_arm(SCAN_RELEASE_TIMEOUT);
}

static void scan_step_start(void)
{
	m_scan_phase = SCAN_PHASE_SEARCH;
	scan_arm(SCAN_WATCHDOG_TIMEOUT);

	switch (m_scan_step) {
	case SCAN_STEP_LTEM_CELLS:
		if (hio_lte_flow_scan_cells_start(HIO_LTE_CEREG_PARAM_ACT_LTE)) {
			scan_next();
		}
		break;
	case SCAN_STEP_NBIOT_CELLS:
		if (hio_lte_flow_scan_cells_start(HIO_LTE_CEREG_PARAM_ACT_NBIOT)) {
			scan_next();
		}
		break;
	case SCAN_STEP_LTEM_PLMN:
	case SCAN_STEP_NBIOT_PLMN:
		/* Completes through COPS_DONE, also on failure. */
		hio_lte_flow_scan_plmn_start(scan_step_act(m_scan_step));
		break;
	default:
		break;
	}
}

static bool scan_in_cells_step(void)
{
	return m_scan_phase == SCAN_PHASE_SEARCH &&
	       (m_scan_step == SCAN_STEP_LTEM_CELLS || m_scan_step == SCAN_STEP_NBIOT_CELLS);
}

/* A REGISTERED of the previous RAT comes while the modem reports none. */
static bool scan_registered(void)
{
	struct hio_lte_cereg_param param;

	hio_lte_state_get_cereg_param(&param);

	return param.stat == HIO_LTE_CEREG_PARAM_STAT_REGISTERED_HOME ||
	       param.stat == HIO_LTE_CEREG_PARAM_STAT_REGISTERED_ROAMING;
}

static void scan_timeout(void)
{
	switch (m_scan_phase) {
	case SCAN_PHASE_ATTACH:
		/* Its CSCON 1 may wait behind the timeout. */
		if (atomic_test_bit(&m_flag, FLAG_CSCON)) {
			scan_wait_release();
		} else {
			scan_step_start();
		}
		break;
	case SCAN_PHASE_RELEASE:
		LOG_WRN("RRC connection not released, searching cells anyway");
		scan_step_start();
		break;
	case SCAN_PHASE_REGISTER:
		LOG_WRN("Not registered, searching networks anyway");
		scan_step_start();
		break;
	case SCAN_PHASE_SEARCH:
		if (scan_in_cells_step()) {
			LOG_WRN("Cell search did not finish, stopping it");
			hio_lte_flow_cmd("AT%NCELLMEASSTOP");
			scan_next();
			break;
		}
		/* Any AT command would now wait for %COPS=? forever. */
		LOG_ERR("PLMN scan response did not arrive, shutting the modem down");
		hio_lte_flow_abort();
		transition_state(FSM_STATE_ERROR);
		break;
	}
}

static int on_enter_scan(void)
{
	/* Running before the request is taken, atomic with hio_lte_scan(): a
	 * request made since is this scan's. */
	k_mutex_lock(&m_state_lock, K_FOREVER);
	hio_lte_state_scan_start();
	atomic_clear_bit(&m_flag, FLAG_SCAN_REQ);
	k_mutex_unlock(&m_state_lock);

	/* Superseded: the scan ends with a reattach or in RETRY_DELAY. */
	bool radio_off = atomic_test_and_clear_bit(&m_flag, FLAG_CFUN4);
	hio_lte_state_set_radio_off(false);

	/* Already in CFUN=4, the first switch brings no "+CEREG: 0": the
	 * registration kept from before must not count for its RAT. */
	if (radio_off) {
		hio_lte_state_forget_registration();
	}

	hio_lte_flow_scan_begin(m_scan_mode, atomic_test_and_clear_bit(&m_flag, FLAG_SCAN_AUTO));
	m_scan_finished = false;

	/* Not connected while scanning: callers wait in wait_for_connected()
	 * instead of each timing out on a SEND the scan ignores. -EBUSY is a
	 * local refusal, not counted towards cloud address failover. */
	k_event_clear(&m_states_event, ATTACHED_BIT | CONNECTED_BIT);
	abort_pending_send_recv(-EBUSY);

	/* The modem refuses both searches in CFUN=2 (mfw 2.0.2): the steps run
	 * in CFUN=1 in one RAT, %COPS=? lists only the networks of the RAT of the
	 * registration (mfw 2.0.2). */
	m_scan_step = SCAN_STEP_NONE;
	scan_next();

	return 0;
}

static int on_leave_scan(void)
{
	stop_timer();

	if (!m_scan_finished) {
		hio_lte_flow_scan_abort();
		scan_done();
	}

	return 0;
}

static int scan_event_handler(enum hio_lte_fsm_event event)
{
	switch (event) {
	case HIO_LTE_FSM_EVENT_TIMEOUT:
		/* Ignore a stale timeout of the previous state or phase. */
		if (sys_timepoint_expired(m_scan_timer_end)) {
			scan_timeout();
		}
		break;
	case HIO_LTE_FSM_EVENT_CSCON_1:
		/* Not stale (of the previous RAT): still connected. */
		if (m_scan_phase == SCAN_PHASE_ATTACH && atomic_test_bit(&m_flag, FLAG_CSCON)) {
			scan_wait_release();
		}
		break;
	case HIO_LTE_FSM_EVENT_CSCON_0:
		/* Not stale: still released. */
		if (m_scan_phase == SCAN_PHASE_RELEASE && !atomic_test_bit(&m_flag, FLAG_CSCON)) {
			scan_step_start();
		}
		break;
	case HIO_LTE_FSM_EVENT_REGISTERED:
		if (m_scan_phase == SCAN_PHASE_REGISTER && scan_registered()) {
			scan_step_start();
		}
		break;
	case HIO_LTE_FSM_EVENT_SEND:
		abort_pending_send_recv(-EBUSY);
		break;
	case HIO_LTE_FSM_EVENT_NCELLMEAS:
		if (scan_in_cells_step()) {
			scan_next();
		}
		break;
	case HIO_LTE_FSM_EVENT_COPS_DONE:
		if (m_scan_phase == SCAN_PHASE_SEARCH && scan_step_plmn(m_scan_step)) {
			scan_next();
		}
		break;
	case HIO_LTE_FSM_EVENT_ERROR:
		transition_state(FSM_STATE_ERROR);
		break;
	case HIO_LTE_FSM_EVENT_DISABLE:
		transition_state(FSM_STATE_DISABLED);
		break;
	default:
		break;
	}
	return 0;
}

/* clang-format off */
static struct fsm_state_desc m_fsm_states[] = {
	{FSM_STATE_DISABLED, on_enter_disabled, on_leave_disabled, disabled_event_handler},
	{FSM_STATE_ERROR, on_enter_error, on_leave_error, error_event_handler},
	{FSM_STATE_PREPARE, on_enter_prepare, on_leave_prepare, prepare_event_handler},
	{FSM_STATE_ATTACH, on_enter_attach, on_leave_attach, attach_event_handler},
	{FSM_STATE_RETRY_DELAY, on_enter_retry_delay, on_leave_retry_delay, retry_delay_event_handler},
	{FSM_STATE_RESET_LOOP, on_enter_reset_loop, on_leave_reset_loop, reset_loop_event_handler},
	{FSM_STATE_OPEN_SOCKET, on_enter_open_socket, on_leave_guarded, open_socket_event_handler},
	{FSM_STATE_READY, on_enter_ready, on_leave_ready, ready_event_handler},
	{FSM_STATE_SLEEP, on_enter_sleep, NULL, sleep_event_handler},
	{FSM_STATE_SEND, on_enter_send, on_leave_send, send_event_handler},
	{FSM_STATE_RECEIVE, on_enter_receive, on_leave_guarded, receive_event_handler},
	{FSM_STATE_CONEVAL, on_enter_coneval, on_leave_guarded, coneval_event_handler},
	{FSM_STATE_NCELLMEAS, on_enter_ncellmeas, on_leave_ncellmeas, ncellmeas_event_handler},
	{FSM_STATE_SCAN, on_enter_scan, on_leave_scan, scan_event_handler},
};
/* clang-format on */

static struct fsm_state_desc *get_fsm_state(enum fsm_state state)
{
	for (size_t i = 0; i < ARRAY_SIZE(m_fsm_states); i++) {
		if (m_fsm_states[i].state == state) {
			return &m_fsm_states[i];
		}
	}

	LOG_ERR("Unknown state: %s %d", fsm_state_str(state), state);

	return NULL;
}

static int init(void)
{
	int ret;

	LOG_INF("System initialization");

	sys_slist_init(&cb_list);

	ret = hio_lte_config_init();
	if (ret) {
		LOG_ERR("Call `hio_lte_config_init` failed: %d", ret);
		return ret;
	}

	ret = hio_lte_flow_init(delegate_event);
	if (ret) {
		LOG_ERR("Call `hio_lte_flow_init` failed: %d", ret);
		return ret;
	}

	m_state = FSM_STATE_DISABLED;
	/* on_enter_disabled() does not run for the initial state. Nothing is
	 * requested yet, and no send or recv is in progress. */
	k_event_post(&m_states_event, DISABLED_BIT | NCELLMEAS_DONE_BIT | TXN_IDLE_BIT);

	k_work_queue_init(&m_work_q);

	k_work_queue_start(&m_work_q, m_work_q_stack, K_THREAD_STACK_SIZEOF(m_work_q_stack),
			   WORK_Q_PRIORITY, NULL);
	k_thread_name_set(&m_work_q.thread, "hio_lte");

	k_work_init_delayable(&m_timeout_work, timeout_work_handler);
	k_work_init(&m_event_dispatch_work, event_dispatch_work_handler);
	ring_buf_init(&m_event_rb, sizeof(m_event_buf), m_event_buf);

	return 0;
}

SYS_INIT(init, APPLICATION, CONFIG_HIO_LTE_INIT_PRIORITY);
