#ifndef SUBSYS_HIO_LTE_STATE_H_
#define SUBSYS_HIO_LTE_STATE_H_

/* HIO includes */
#include <hio/hio_lte.h>

/* Zephyr includes */
#include <zephyr/kernel.h>

/* Standard includes */
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

int hio_lte_state_get_imei(uint64_t *imei);
void hio_lte_state_set_imei(uint64_t imei);

int hio_lte_state_get_imsi(uint64_t *imsi);
void hio_lte_state_set_imsi(uint64_t imsi);

int hio_lte_state_get_iccid(char **iccid);
void hio_lte_state_set_iccid(const char *iccid);

int hio_lte_state_get_modem_fw_version(char **version);
void hio_lte_state_set_modem_fw_version(const char *version);

int hio_lte_state_get_ceer(char **ceer);
void hio_lte_state_set_ceer(const char *ceer);

int hio_lte_state_get_conn_param(struct hio_lte_conn_param *param);
void hio_lte_state_set_conn_param(const struct hio_lte_conn_param *param);

/* An EMM cause (cause_type 0) while not registered: a registration can be
 * accepted with a cause too, e.g. 18 for an EPS-only attach. */
static inline bool hio_lte_state_cereg_is_reject(const struct hio_lte_cereg_param *param)
{
	return param->cause_type == 0 && param->reject_cause &&
	       param->stat != HIO_LTE_CEREG_PARAM_STAT_REGISTERED_HOME &&
	       param->stat != HIO_LTE_CEREG_PARAM_STAT_REGISTERED_ROAMING;
}

int hio_lte_state_get_cereg_param(struct hio_lte_cereg_param *param);
/* While the radio is off on purpose, keeps the last registration. */
void hio_lte_state_set_cereg_param(const struct hio_lte_cereg_param *param);
/* Set around the CFUN=4 of the ready state where the network grants no PSM. */
void hio_lte_state_set_radio_off(bool off);
/* The registration kept while the radio was off ends as not registered. */
void hio_lte_state_forget_registration(void);

#if defined(CONFIG_HIO_LTE_TEST_OUTAGE)
/* 'lte test outage': while on, a registration stored or added to the history
 * is kept as searching, and on turns the one stored into a search, as a
 * "+CEREG: 2". Returns false if it was so already. */
bool hio_lte_state_set_test_outage(bool on);
bool hio_lte_state_get_test_outage(void);
#endif

int hio_lte_state_get_rai_param(struct hio_lte_rai_param *param);
void hio_lte_state_set_rai_param(const struct hio_lte_rai_param *param);

int hio_lte_state_get_ncellmeas_param(struct hio_lte_ncellmeas_param *param);
void hio_lte_state_set_ncellmeas_param(const struct hio_lte_ncellmeas_param *param);

void hio_lte_state_add_cereg_event(const struct hio_lte_cereg_param *param);
int hio_lte_state_get_cereg_history(struct hio_lte_cereg_event *events, size_t max,
				    size_t *count);
int hio_lte_state_get_last_reject(struct hio_lte_cereg_event *event);

int hio_lte_state_get_scan_result(struct hio_lte_scan_result *result);
void hio_lte_state_set_scan_result(const struct hio_lte_scan_result *result);
/* Uptimes of the start of the running scan (0: none) and of the last ended. */
void hio_lte_state_scan_start(void);
void hio_lte_state_scan_end(void);
void hio_lte_state_get_scan_starts(int64_t *running, int64_t *last);
/* Measurements stored since boot. */
uint32_t hio_lte_state_get_ncellmeas_count(void);

void hio_lte_state_set_dtls_ciphersuite_used(const int cipher);

#ifdef __cplusplus
}
#endif

#endif /* SUBSYS_HIO_LTE_STATE_H_ */
