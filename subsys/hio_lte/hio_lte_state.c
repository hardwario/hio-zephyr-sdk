#include "hio_lte_state.h"

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

/* Standard includes */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static K_MUTEX_DEFINE(m_lock);

static uint64_t m_imei = 0;
static uint64_t m_imsi = 0;
static char m_iccid[22 + 1] = {0};
static char m_fw_version[64] = {0};
static char m_ceer[64 + 1] = {0};
static struct hio_lte_conn_param m_conn_param = {0};
static struct hio_lte_cereg_param m_cereg_param = {0};
static struct hio_lte_rai_param m_rai_param = {0};
static struct hio_lte_ncellmeas_param m_ncellmeas_param = {0};
static struct hio_lte_scan_result m_scan_result = {0};
static int64_t m_scan_running_ms;
static int64_t m_scan_last_ms;
static uint32_t m_ncellmeas_count;

/* Ring of CEREG changes; m_cereg_head is the next slot to write. */
static struct hio_lte_cereg_event m_cereg_history[CONFIG_HIO_LTE_CEREG_HISTORY];
static size_t m_cereg_head;
static size_t m_cereg_len;
static struct hio_lte_cereg_event m_last_reject;
static bool m_last_reject_valid;
static bool m_radio_off;
static int m_dtls_ciphersuite_used = 0;

#if defined(CONFIG_HIO_LTE_TEST_OUTAGE)
/* Set under m_lock: a registration stored meanwhile is hidden either here or
 * by the start of the outage. */
static atomic_t m_test_outage;
#endif

/* Under m_lock: the test outage keeps a registration as a search. */
static bool test_outage_hides(int stat)
{
#if defined(CONFIG_HIO_LTE_TEST_OUTAGE)
	return atomic_get(&m_test_outage) && (stat == HIO_LTE_CEREG_PARAM_STAT_REGISTERED_HOME ||
					      stat == HIO_LTE_CEREG_PARAM_STAT_REGISTERED_ROAMING);
#else
	ARG_UNUSED(stat);
	return false;
#endif
}

int hio_lte_state_get_imei(uint64_t *imei)
{
	if (!imei) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	*imei = m_imei;

	k_mutex_unlock(&m_lock);

	return *imei ? 0 : -ENODATA;
}

void hio_lte_state_set_imei(uint64_t imei)
{
	k_mutex_lock(&m_lock, K_FOREVER);

	m_imei = imei;

	k_mutex_unlock(&m_lock);
}

int hio_lte_state_get_imsi(uint64_t *imsi)
{
	if (!imsi) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	*imsi = m_imsi;

	k_mutex_unlock(&m_lock);

	return *imsi ? 0 : -ENODATA;
}

void hio_lte_state_set_imsi(uint64_t imsi)
{
	k_mutex_lock(&m_lock, K_FOREVER);

	m_imsi = imsi;

	k_mutex_unlock(&m_lock);
}

int hio_lte_state_get_iccid(char **iccid)
{
	if (!iccid) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	*iccid = m_iccid;

	k_mutex_unlock(&m_lock);

	return *iccid[0] != 0 ? 0 : -ENODATA;
}

void hio_lte_state_set_iccid(const char *iccid)
{
	if (!iccid) {
		return;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	strncpy(m_iccid, iccid, sizeof(m_iccid) - 1);
	m_iccid[sizeof(m_iccid) - 1] = '\0';

	k_mutex_unlock(&m_lock);
}

int hio_lte_state_get_modem_fw_version(char **version)
{
	if (!version) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	*version = m_fw_version;

	k_mutex_unlock(&m_lock);

	return m_fw_version[0] != 0 ? 0 : -ENODATA;
}

void hio_lte_state_set_modem_fw_version(const char *version)
{
	if (!version) {
		return;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	strncpy(m_fw_version, version, sizeof(m_fw_version) - 1);
	m_fw_version[sizeof(m_fw_version) - 1] = '\0';

	k_mutex_unlock(&m_lock);
}

int hio_lte_state_get_ceer(char **ceer)
{
	if (!ceer) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	*ceer = m_ceer;

	k_mutex_unlock(&m_lock);

	return m_ceer[0] != 0 ? 0 : -ENODATA;
}

void hio_lte_state_set_ceer(const char *ceer)
{
	if (!ceer) {
		return;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	strncpy(m_ceer, ceer, sizeof(m_ceer) - 1);
	m_ceer[sizeof(m_ceer) - 1] = '\0';

	k_mutex_unlock(&m_lock);
}

int hio_lte_state_get_conn_param(struct hio_lte_conn_param *param)
{
	if (!param) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	memcpy(param, &m_conn_param, sizeof(m_conn_param));

	k_mutex_unlock(&m_lock);

	return 0;
}

void hio_lte_state_set_conn_param(const struct hio_lte_conn_param *param)
{
	if (!param) {
		return;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	memcpy(&m_conn_param, param, sizeof(m_conn_param));

	k_mutex_unlock(&m_lock);
}

int hio_lte_state_get_cereg_param(struct hio_lte_cereg_param *param)
{
	if (!param) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	memcpy(param, &m_cereg_param, sizeof(m_cereg_param));

	k_mutex_unlock(&m_lock);

	return 0;
}

void hio_lte_state_set_cereg_param(const struct hio_lte_cereg_param *param)
{
	if (!param) {
		return;
	}

	bool registered = param->stat == HIO_LTE_CEREG_PARAM_STAT_REGISTERED_HOME ||
			  param->stat == HIO_LTE_CEREG_PARAM_STAT_REGISTERED_ROAMING;

	k_mutex_lock(&m_lock, K_FOREVER);

	/* The "+CEREG: 0" of our own CFUN=4 says nothing about the network. */
	if (registered || !m_radio_off) {
		memcpy(&m_cereg_param, param, sizeof(m_cereg_param));
		if (test_outage_hides(m_cereg_param.stat)) {
			m_cereg_param.stat = HIO_LTE_CEREG_PARAM_STAT_SEARCHING;
		}
	}

	k_mutex_unlock(&m_lock);
}

void hio_lte_state_set_radio_off(bool off)
{
	k_mutex_lock(&m_lock, K_FOREVER);
	m_radio_off = off;
	k_mutex_unlock(&m_lock);
}

void hio_lte_state_forget_registration(void)
{
	k_mutex_lock(&m_lock, K_FOREVER);
	m_cereg_param.stat = HIO_LTE_CEREG_PARAM_STAT_NOT_REGISTERED;
	k_mutex_unlock(&m_lock);
}

#if defined(CONFIG_HIO_LTE_TEST_OUTAGE)
bool hio_lte_state_set_test_outage(bool on)
{
	k_mutex_lock(&m_lock, K_FOREVER);

	bool changed = atomic_set(&m_test_outage, on) != on;

	/* As a "+CEREG: 2" on the cell of the registration. Recursive lock. */
	if (changed && test_outage_hides(m_cereg_param.stat)) {
		m_cereg_param.stat = HIO_LTE_CEREG_PARAM_STAT_SEARCHING;
		hio_lte_state_add_cereg_event(&m_cereg_param);
	}

	k_mutex_unlock(&m_lock);

	return changed;
}

bool hio_lte_state_get_test_outage(void)
{
	return atomic_get(&m_test_outage);
}
#endif

int hio_lte_state_get_rai_param(struct hio_lte_rai_param *param)
{
	if (!param) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	memcpy(param, &m_rai_param, sizeof(m_rai_param));

	k_mutex_unlock(&m_lock);

	return 0;
}

void hio_lte_state_set_rai_param(const struct hio_lte_rai_param *param)
{
	if (!param) {
		return;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	memcpy(&m_rai_param, param, sizeof(m_rai_param));

	k_mutex_unlock(&m_lock);
}

int hio_lte_state_get_ncellmeas_param(struct hio_lte_ncellmeas_param *param)
{
	if (!param) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	memcpy(param, &m_ncellmeas_param, sizeof(m_ncellmeas_param));

	k_mutex_unlock(&m_lock);
	return 0;
}

static bool cereg_event_same(const struct hio_lte_cereg_event *a,
			     const struct hio_lte_cereg_event *b)
{
	return a->stat == b->stat && a->act == b->act && a->tac == b->tac && a->cid == b->cid &&
	       a->reject_cause == b->reject_cause;
}

void hio_lte_state_add_cereg_event(const struct hio_lte_cereg_param *param)
{
	if (!param) {
		return;
	}

	struct hio_lte_cereg_event event = {
		.uptime_s = k_uptime_seconds(),
		.cid = param->cid,
		.tac = strtoul(param->tac, NULL, 16),
		.stat = param->stat,
		.act = param->act,
		/* cause_type 1 is manufacturer specific, not an EMM cause. */
		.reject_cause = param->cause_type == 0 ? param->reject_cause : 0,
	};

	k_mutex_lock(&m_lock, K_FOREVER);

	if (test_outage_hides(event.stat)) {
		event.stat = HIO_LTE_CEREG_PARAM_STAT_SEARCHING;
	}

	if (m_rai_param.valid) {
		event.plmn = m_rai_param.plmn;
	}

	if (hio_lte_state_cereg_is_reject(param)) {
		m_last_reject = event;
		m_last_reject_valid = true;
	}

	/* Repeats (e.g. on every TAU) would push out the real changes. */
	size_t newest = (m_cereg_head + ARRAY_SIZE(m_cereg_history) - 1) %
			ARRAY_SIZE(m_cereg_history);
	if (!m_cereg_len || !cereg_event_same(&m_cereg_history[newest], &event)) {
		m_cereg_history[m_cereg_head] = event;
		m_cereg_head = (m_cereg_head + 1) % ARRAY_SIZE(m_cereg_history);
		m_cereg_len = MIN(m_cereg_len + 1, ARRAY_SIZE(m_cereg_history));
	}

	k_mutex_unlock(&m_lock);
}

int hio_lte_state_get_cereg_history(struct hio_lte_cereg_event *events, size_t max,
				    size_t *count)
{
	if (!events || !count) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	*count = MIN(max, m_cereg_len);
	for (size_t i = 0; i < *count; i++) {
		size_t idx = (m_cereg_head + ARRAY_SIZE(m_cereg_history) - 1 - i) %
			     ARRAY_SIZE(m_cereg_history);
		events[i] = m_cereg_history[idx];
	}

	k_mutex_unlock(&m_lock);

	return 0;
}

int hio_lte_state_get_last_reject(struct hio_lte_cereg_event *event)
{
	if (!event) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	*event = m_last_reject;
	bool valid = m_last_reject_valid;
	k_mutex_unlock(&m_lock);

	return valid ? 0 : -ENODATA;
}

int hio_lte_state_get_scan_result(struct hio_lte_scan_result *result)
{
	if (!result) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	memcpy(result, &m_scan_result, sizeof(m_scan_result));
	k_mutex_unlock(&m_lock);

	return 0;
}

void hio_lte_state_set_scan_result(const struct hio_lte_scan_result *result)
{
	if (!result) {
		return;
	}

	k_mutex_lock(&m_lock, K_FOREVER);
	memcpy(&m_scan_result, result, sizeof(m_scan_result));
	k_mutex_unlock(&m_lock);
}

void hio_lte_state_scan_start(void)
{
	k_mutex_lock(&m_lock, K_FOREVER);
	/* Not 0, that is none. */
	m_scan_running_ms = MAX(k_uptime_get(), 1);
	k_mutex_unlock(&m_lock);
}

void hio_lte_state_scan_end(void)
{
	k_mutex_lock(&m_lock, K_FOREVER);
	m_scan_last_ms = m_scan_running_ms;
	m_scan_running_ms = 0;
	k_mutex_unlock(&m_lock);
}

void hio_lte_state_get_scan_starts(int64_t *running, int64_t *last)
{
	k_mutex_lock(&m_lock, K_FOREVER);
	*running = m_scan_running_ms;
	*last = m_scan_last_ms;
	k_mutex_unlock(&m_lock);
}

uint32_t hio_lte_state_get_ncellmeas_count(void)
{
	k_mutex_lock(&m_lock, K_FOREVER);
	uint32_t count = m_ncellmeas_count;
	k_mutex_unlock(&m_lock);

	return count;
}

void hio_lte_state_set_ncellmeas_param(const struct hio_lte_ncellmeas_param *param)
{
	if (!param) {
		return;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	memcpy(&m_ncellmeas_param, param, sizeof(m_ncellmeas_param));

	m_ncellmeas_param.act = m_cereg_param.act;
	m_ncellmeas_param.uptime_s = k_uptime_seconds();
	m_ncellmeas_count++;

	k_mutex_unlock(&m_lock);
}

void hio_lte_state_set_dtls_ciphersuite_used(const int cipher)
{
	k_mutex_lock(&m_lock, K_FOREVER);

	m_dtls_ciphersuite_used = cipher;

	k_mutex_unlock(&m_lock);
}

int hio_lte_get_dtls_ciphersuite_used(int *cipher)
{
	if (!cipher) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	*cipher = m_dtls_ciphersuite_used;

	k_mutex_unlock(&m_lock);

	return 0;
}
