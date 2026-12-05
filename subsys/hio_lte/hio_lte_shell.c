#include "hio_lte_config.h"
#include "hio_lte_flow.h"
#include "hio_lte_parse.h"
#include "hio_lte_state.h"
#include "hio_lte_talk.h"

/* HIO includes */
#include <hio/hio_lte.h>
#include <hio/hio_config.h>
#include <hio/hio_util.h>

/* Nordic includes */
#include <ncs_version.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>

/* Standard includes */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

LOG_MODULE_REGISTER(hio_lte_shell, CONFIG_HIO_LTE_LOG_LEVEL);

static int cmd_imei(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (argc > 1) {
		shell_error(shell, "command not found: %s", argv[1]);
		shell_help(shell);
		return -EINVAL;
	}

	uint64_t imei;
	ret = hio_lte_get_imei(&imei);
	if (ret) {
		LOG_ERR("Call `hio_lte_get_imei` failed: %d", ret);
		shell_error(shell, "command failed");
		return ret;
	}

	shell_print(shell, "imei: %llu", imei);

	shell_print(shell, "command succeeded");

	return 0;
}

static int cmd_imsi(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (argc > 1) {
		shell_error(shell, "command not found: %s", argv[1]);
		shell_help(shell);
		return -EINVAL;
	}

	uint64_t imsi;
	ret = hio_lte_get_imsi(&imsi);
	if (ret) {
		LOG_ERR("Call `hio_lte_get_imsi` failed: %d", ret);
		shell_error(shell, "command failed");
		return ret;
	}

	shell_print(shell, "imsi: %llu", imsi);

	shell_print(shell, "command succeeded");

	return 0;
}

static int cmd_iccid(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (argc > 1) {
		shell_error(shell, "command not found: %s", argv[1]);
		shell_help(shell);
		return -EINVAL;
	}

	char *iccid;
	ret = hio_lte_get_iccid(&iccid);
	if (ret) {
		LOG_ERR("Call `hio_lte_get_iccid` failed: %d", ret);
		shell_error(shell, "command failed");
		return ret;
	}

	shell_print(shell, "iccid: %s", iccid);

	shell_print(shell, "command succeeded");

	return 0;
}

static int cmd_fw_version(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (argc > 1) {
		shell_error(shell, "command not found: %s", argv[1]);
		shell_help(shell);
		return -EINVAL;
	}

	char *version;
	ret = hio_lte_get_modem_fw_version(&version);
	if (ret) {
		LOG_ERR("Call `hio_lte_get_modem_fw_version` failed: %d", ret);
		shell_error(shell, "command failed");
		return ret;
	}

	shell_print(shell, "fw-version: %s", version);

	shell_print(shell, "command succeeded");

	return 0;
}

static void print_cereg_event(const struct shell *shell, const char *label,
			      const struct hio_lte_cereg_event *e)
{
	char ago[24];

	hio_util_fmt_duration(k_uptime_seconds() - e->uptime_s, ago, sizeof(ago));

	if (e->reject_cause) {
		shell_print(shell,
			    "%s%s ago, %s, act: %s, plmn: %u, tac: %04X, cell: %08X, emm: %u (%s)",
			    label, ago, hio_lte_str_cereg_stat(e->stat), hio_lte_str_act(e->act),
			    e->plmn, e->tac, e->cid, e->reject_cause,
			    hio_lte_str_emm_cause(e->reject_cause));
	} else {
		shell_print(shell, "%s%s ago, %s, act: %s, plmn: %u, tac: %04X, cell: %08X", label,
			    ago, hio_lte_str_cereg_stat(e->stat), hio_lte_str_act(e->act), e->plmn,
			    e->tac, e->cid);
	}
}

static void print_last_reject(const struct shell *shell)
{
	struct hio_lte_cereg_event e;

	if (hio_lte_get_last_reject(&e)) {
		return;
	}

	print_cereg_event(shell, "last-reject: ", &e);

	const char *hint = hio_lte_str_emm_cause_hint(e.reject_cause);
	if (hint) {
		shell_print(shell, "last-reject-hint: %s", hint);
	}
}

static int cmd_history(const struct shell *shell, size_t argc, char **argv)
{
	static struct hio_lte_cereg_event events[CONFIG_HIO_LTE_CEREG_HISTORY];
	size_t count;

	if (argc > 1) {
		shell_error(shell, "command not found: %s", argv[1]);
		shell_help(shell);
		return -EINVAL;
	}

	int ret = hio_lte_get_cereg_history(events, ARRAY_SIZE(events), &count);
	if (ret) {
		shell_error(shell, "command failed");
		return ret;
	}

	/* Oldest first, the newest ends up next to the prompt. */
	for (size_t i = count; i > 0; i--) {
		print_cereg_event(shell, "", &events[i - 1]);
	}

	print_last_reject(shell);

	return 0;
}

static int cmd_state(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (argc > 1) {
		shell_error(shell, "command not found: %s", argv[1]);
		shell_help(shell);
		return -EINVAL;
	}

	bool attached;
	ret = hio_lte_is_attached(&attached);
	if (ret) {
		LOG_ERR("Call `hio_lte_is_attached` failed: %d", ret);
		shell_error(shell, "command failed");
		return ret;
	}

	shell_print(shell, "attached: %s", attached ? "yes" : "no");

	const char *lte_cereg = "not available";
	const char *lte_mode = "not available";
	struct hio_lte_cereg_param cereg_param;
	hio_lte_get_cereg_param(&cereg_param);
	if (cereg_param.valid) {
		lte_cereg = hio_lte_str_cereg_stat(cereg_param.stat);
		lte_mode = hio_lte_str_act(cereg_param.act);
	}
	shell_print(shell, "cereg: %s", lte_cereg);
	shell_print(shell, "mode: %s", lte_mode);

	/* The PSM the network granted, reported with a registration only. */
	if (cereg_param.valid && cereg_param.active_time == GRPS_TIMER_DEACTIVATED) {
		shell_print(shell, "psm: not granted");
	} else if (cereg_param.valid && cereg_param.active_time >= 0 &&
		   cereg_param.periodic_tau_ext >= 0) {
		char active[24];
		char tau[24];

		hio_util_fmt_duration(cereg_param.active_time, active, sizeof(active));
		hio_util_fmt_duration(cereg_param.periodic_tau_ext, tau, sizeof(tau));
		shell_print(shell, "psm: active-time %s, periodic-tau %s", active, tau);
	}

	struct hio_lte_conn_param conn_param;
	hio_lte_get_conn_param(&conn_param);
	if (conn_param.valid) {
		shell_print(shell, "eest: %d", conn_param.eest);
		shell_print(shell, "ecl: %d", conn_param.ecl);
		shell_print(shell, "rsrp: %d", conn_param.rsrp);
		shell_print(shell, "rsrq: %d", conn_param.rsrq);
		shell_print(shell, "snr: %d", conn_param.snr);
		shell_print(shell, "plmn: %d", conn_param.plmn);
		shell_print(shell, "cid: %d", conn_param.cid);
		shell_print(shell, "band: %d", conn_param.band);
		shell_print(shell, "earfcn: %d", conn_param.earfcn);
	}

	char *ceer;
	if (!hio_lte_get_ceer(&ceer)) {
		shell_print(shell, "last-ceer: %s", ceer);
	}

	print_last_reject(shell);

	const char *fsm_state = "not available";
	hio_lte_get_fsm_state(&fsm_state);

	shell_print(shell, "fsm-state: %s", fsm_state);

	if (strcmp(fsm_state, "attach") == 0) {
		int attempt, attach_timeout_sec, remaining_sec;
		if (!hio_lte_get_curr_attach_info(&attempt, &attach_timeout_sec, NULL,
						  &remaining_sec)) {
			shell_print(shell, "attach-attempt: %d", attempt);
			shell_print(shell, "attach-timeout: %d:%02d", attach_timeout_sec / 60,
				    attach_timeout_sec % 60);
			shell_print(shell, "attach-remaining: %d:%02d", remaining_sec / 60,
				    remaining_sec % 60);
		}
	} else if (strcmp(fsm_state, "retry_delay") == 0) {
		int attempt, retry_delay_sec, remaining_sec;
		if (!hio_lte_get_curr_attach_info(&attempt, NULL, &retry_delay_sec,
						  &remaining_sec)) {
			shell_print(shell, "attach-attempt: %d", attempt);
			shell_print(shell, "retry-delay-timeout: %d:%02d", retry_delay_sec / 60,
				    retry_delay_sec % 60);
			shell_print(shell, "retry-delay-remaining: %d:%02d", remaining_sec / 60,
				    remaining_sec % 60);
		}
	}

	struct hio_lte_ncellmeas_param ncellmeas_param;
	hio_lte_get_ncellmeas_param(&ncellmeas_param);
	if (ncellmeas_param.valid) {
		if (ncellmeas_param.status != 0) {
			shell_print(shell, "ncellmeas-error: status %u", ncellmeas_param.status);
		}
		shell_print(shell, "ncellmeas-act: %s", hio_lte_str_act(ncellmeas_param.act));
		shell_print(shell, "ncellmeas-num-cells: %u", ncellmeas_param.num_cells);
		shell_print(shell, "ncellmeas-num-ncells: %u", ncellmeas_param.num_ncells);
	}

	shell_print(shell, "command succeeded");

	return 0;
}

static int cmd_metrics(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (argc > 1) {
		shell_error(shell, "command not found: %s", argv[1]);
		shell_help(shell);
		return -EINVAL;
	}

	struct hio_lte_metrics metrics;
	ret = hio_lte_get_metrics(&metrics);
	if (ret) {
		shell_error(shell, "hio_lte_get_metrics failed: %d", ret);
		return ret;
	}

	shell_print(shell, "attach attempts: %u", metrics.attach_count);
	shell_print(shell, "attach fails: %u", metrics.attach_fail_count);
	shell_print(shell, "attach last duration: %u ms", metrics.attach_last_duration_ms);
	shell_print(shell, "uplink messages: %u", metrics.uplink_count);
	shell_print(shell, "uplink bytes: %u", metrics.uplink_bytes);
	shell_print(shell, "uplink errors: %u", metrics.uplink_errors);
	shell_print(shell, "uplink last ts: %lld", metrics.uplink_last_ts);
	shell_print(shell, "downlink messages: %u", metrics.downlink_count);
	shell_print(shell, "downlink bytes: %u", metrics.downlink_bytes);
	shell_print(shell, "downlink errors: %u", metrics.downlink_errors);
	shell_print(shell, "downlink last ts: %lld", metrics.downlink_last_ts);

	shell_print(shell, "command succeeded");

	return 0;
}

static int cmd_test_modem(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (argc > 2) {
		shell_error(shell, "command not found: %s", argv[2]);
		shell_help(shell);
		return -EINVAL;
	}

	if (!g_hio_lte_config.test) {
		shell_error(shell, "test mode is not activated");
		return -ENOEXEC;
	}

	if (strlen(argv[1]) == 5 && strncmp(argv[1], "start", 5) == 0) {
		ret = hio_lte_flow_start();
		if (ret) {
			LOG_ERR("Call `hio_lte_flow_start` failed: %d", ret);
			shell_error(shell, "command failed");
			return ret;
		}

		shell_info(shell, "command succeeded");

		return 0;
	}

	if (strlen(argv[1]) == 4 && strncmp(argv[1], "stop", 4) == 0) {
		ret = hio_lte_flow_stop();
		if (ret) {
			LOG_ERR("Call `hio_lte_flow_stop` failed: %d", ret);
			shell_error(shell, "command failed");
			return ret;
		}

		shell_info(shell, "command succeeded");

		return 0;
	}

	shell_help(shell);
	return -EINVAL;
}

static int cmd_test_cmd(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (argc > 2) {
		shell_error(shell, "only one argument is accepted (use quotes?)");
		shell_help(shell);
		return -EINVAL;
	}

	if (!g_hio_lte_config.test) {
		shell_error(shell, "test mode is not activated");
		return -ENOEXEC;
	}

	ret = hio_lte_flow_cmd(argv[1]);
	if (ret) {
		if (ret == -ENOTCONN) {
			shell_warn(shell, "modem is not connected");
			return 0;
		}
		LOG_ERR("Call `hio_lte_flow_cmd` failed: %d", ret);
		shell_error(shell, "command failed");
		return ret;
	}

	return 0;
}

static const char *cops_stat_str(int stat)
{
	switch (stat) {
	case 1:
		return "available";
	case 2:
		return "current";
	case 3:
		return "forbidden";
	default:
		return "unknown";
	}
}

static const char *cops_act_str(int act)
{
	switch (act) {
	case 7:
		return "lte-m";
	case 9:
		return "nb-iot";
	default:
		return "unknown";
	}
}

static const char *scan_status_str(int status)
{
	switch (status) {
	case 0:
		return "ok";
	case -ENODATA:
		return "not run";
	case -EINTR:
		return "partial";
	case -EBUSY:
		return "radio busy";
	case -ECANCELED:
		return "cancelled";
	default:
		return "error";
	}
}

/* As the modem writes it: a three-digit MNC keeps its leading zeros. */
static void fmt_plmn(char *buf, size_t size, uint16_t mcc, uint16_t mnc, uint8_t mnc_digits)
{
	snprintf(buf, size, "%03u%0*u", mcc, mnc_digits == 3 ? 3 : 2, mnc);
}

struct scan_plmn {
	uint16_t mcc;
	uint16_t mnc;
	uint8_t mnc_digits;
	const char *str; /* From the network list, NULL if only cells have it. */
};

static void scan_plmn_add(struct scan_plmn *list, size_t *n, size_t max, uint16_t mcc, uint16_t mnc,
			  uint8_t mnc_digits, const char *str)
{
	for (size_t i = 0; i < *n; i++) {
		if (list[i].mcc == mcc && list[i].mnc == mnc) {
			if (!list[i].str) {
				list[i].str = str;
			}
			return;
		}
	}

	if (*n < max) {
		list[(*n)++] = (struct scan_plmn){
			.mcc = mcc, .mnc = mnc, .mnc_digits = mnc_digits, .str = str};
	}
}

static bool scan_entry_plmn(const struct hio_lte_scan_entry *e, uint16_t *mcc, uint16_t *mnc)
{
	int16_t c, n;

	if (hio_lte_parse_plmn(e->plmn, NULL, &c, &n)) {
		return false;
	}
	*mcc = c;
	*mnc = n;
	return true;
}

/* Stronger first within a RAT; LTE-M before NB-IoT. */
static bool scan_cell_before(const struct hio_lte_scan_cell *a, const struct hio_lte_scan_cell *b)
{
	return a->act != b->act ? a->act < b->act : a->rsrp > b->rsrp;
}

static void print_scan_plmn(const struct shell *shell, const struct hio_lte_scan_result *r,
			    size_t entries, const struct scan_plmn *p)
{
	int stat_ltem = -1;
	int stat_nbiot = -1;
	bool ltem = false;
	bool nbiot = false;
	uint16_t mcc, mnc;

	for (size_t i = 0; i < entries; i++) {
		const struct hio_lte_scan_entry *e = &r->entries[i];

		if (!scan_entry_plmn(e, &mcc, &mnc) || mcc != p->mcc || mnc != p->mnc) {
			continue;
		}
		if (e->act == HIO_LTE_CEREG_PARAM_ACT_NBIOT) {
			stat_nbiot = e->stat;
			nbiot = true;
		} else {
			stat_ltem = e->stat;
			ltem = true;
		}
	}

	uint8_t cells[ARRAY_SIZE(r->cells)];
	size_t n = 0;

	for (size_t i = 0; i < r->cell_count; i++) {
		const struct hio_lte_scan_cell *c = &r->cells[i];

		if (c->mcc != p->mcc || c->mnc != p->mnc) {
			continue;
		}
		if (c->act == HIO_LTE_CEREG_PARAM_ACT_NBIOT) {
			nbiot = true;
		} else {
			ltem = true;
		}

		size_t j = n++;
		for (; j > 0 && scan_cell_before(c, &r->cells[cells[j - 1]]); j--) {
			cells[j] = cells[j - 1];
		}
		cells[j] = i;
	}

	char plmn[12];
	char stat[48];

	if (p->str) {
		snprintf(plmn, sizeof(plmn), "%s", p->str);
	} else {
		fmt_plmn(plmn, sizeof(plmn), p->mcc, p->mnc, p->mnc_digits);
	}

	if (stat_ltem < 0 && stat_nbiot < 0) {
		snprintf(stat, sizeof(stat), "not in network list");
	} else if (stat_ltem < 0 || stat_nbiot < 0 || stat_ltem == stat_nbiot) {
		snprintf(stat, sizeof(stat), "%s",
			 cops_stat_str(stat_ltem >= 0 ? stat_ltem : stat_nbiot));
	} else {
		snprintf(stat, sizeof(stat), "%s (lte-m), %s (nb-iot)", cops_stat_str(stat_ltem),
			 cops_stat_str(stat_nbiot));
	}

	shell_print(shell, "plmn: %s, act: %s%s%s, stat: %s", plmn, ltem ? "lte-m" : "",
		    ltem && nbiot ? "," : "", nbiot ? "nb-iot" : "", stat);

	for (size_t i = 0; i < n; i++) {
		const struct hio_lte_scan_cell *c = &r->cells[cells[i]];

		shell_print(shell,
			    "  cell: %08X, act: %s, tac: %04X, earfcn: %u, pci: %u, rsrp: %d dBm",
			    c->eci, cops_act_str(c->act), c->tac, c->earfcn, c->pci,
			    hio_lte_rsrp_idx_to_dbm(c->rsrp));
	}
}

/* One group per PLMN with all its RATs and cells, sorted by PLMN. */
static void print_scan_groups(const struct shell *shell, const struct hio_lte_scan_result *r)
{
	size_t entries = MIN(r->count, ARRAY_SIZE(r->entries));
	struct scan_plmn plmns[ARRAY_SIZE(r->entries) + ARRAY_SIZE(r->cells)];
	size_t n = 0;
	size_t listed = 0;
	uint16_t mcc, mnc;

	for (size_t i = 0; i < entries; i++) {
		if (scan_entry_plmn(&r->entries[i], &mcc, &mnc)) {
			scan_plmn_add(plmns, &n, ARRAY_SIZE(plmns), mcc, mnc, 0,
				      r->entries[i].plmn);
		}
	}
	listed = n;

	for (size_t i = 0; i < r->cell_count; i++) {
		scan_plmn_add(plmns, &n, ARRAY_SIZE(plmns), r->cells[i].mcc, r->cells[i].mnc,
			      r->cells[i].mnc_digits, NULL);
	}

	for (size_t i = 1; i < n; i++) {
		struct scan_plmn p = plmns[i];
		size_t j = i;

		for (; j > 0 && (plmns[j - 1].mcc > p.mcc ||
				 (plmns[j - 1].mcc == p.mcc && plmns[j - 1].mnc > p.mnc));
		     j--) {
			plmns[j] = plmns[j - 1];
		}
		plmns[j] = p;
	}

	for (size_t i = 0; i < n; i++) {
		print_scan_plmn(shell, r, entries, &plmns[i]);
	}

	if (entries < r->count) {
		shell_print(shell, "networks: %zu (%u with act, %zu stored), cells: %u", listed,
			    r->count, entries, r->cell_count);
	} else {
		shell_print(shell, "networks: %zu (%u with act), cells: %u", listed, r->count,
			    r->cell_count);
	}
}

static int print_scan_result(const struct shell *shell)
{
	struct hio_lte_scan_result result;

	int ret = hio_lte_get_scan_result(&result);
	if (ret) {
		shell_error(shell, "command failed");
		return ret;
	}

	if (!result.valid) {
		shell_print(shell, "no scan yet");
		return 0;
	}

	print_last_reject(shell);

	char ago[24];

	hio_util_fmt_duration((k_uptime_get() - result.uptime_ms) / MSEC_PER_SEC, ago, sizeof(ago));
	shell_print(shell, "last scan: %s ago (%s)", ago,
		    result.auto_triggered ? "auto" : "request");
	shell_print(shell, "search: lte-m cells %s, nb-iot cells %s, networks %s",
		    scan_status_str(result.cells_ltem_status),
		    scan_status_str(result.cells_nbiot_status), scan_status_str(result.plmn_status));

	print_scan_groups(shell, &result);

	return 0;
}

/* A state that does not take a request soon: the reason, or NULL. The request
 * is dropped there (disabled) or waits (reset loop, error). */
static const char *request_blocked(const char *state)
{
	if (!strcmp(state, "disabled")) {
		return "LTE is disabled";
	} else if (!strcmp(state, "reset_loop")) {
		return "modem reset loop, attach blocked";
	} else if (!strcmp(state, "error")) {
		return "LTE error, retrying";
	}

	return NULL;
}

/* Until the next line, each 30 s from the start of the scan. */
static int64_t scan_tick_ms(int64_t start)
{
	return 30000 - (k_uptime_get() - start) % 30000;
}

/* Beyond the bounds of the steps something is wrong. */
static int scan_tick(const struct shell *shell, int64_t start)
{
	int64_t elapsed = (k_uptime_get() - start) / MSEC_PER_SEC;

	if (elapsed > 35 * 60) {
		shell_error(shell, "scan did not finish");
		return -ETIMEDOUT;
	}

	char took[24];

	hio_util_fmt_duration(elapsed, took, sizeof(took));
	shell_print(shell, "still scanning (%s)", took);

	return 0;
}

/* Test mode: wait for a search (wait gives 0 when it ended) or, without one,
 * until end. */
static int scan_test_wait(const struct shell *shell, int64_t start, int (*wait)(k_timeout_t),
			  int64_t end)
{
	for (;;) {
		int64_t tick = scan_tick_ms(start);
		int64_t left = end - k_uptime_get();

		if (wait) {
			if (!wait(K_MSEC(tick))) {
				return 0;
			}
		} else if (left <= tick) {
			k_sleep(K_MSEC(MAX(left, 0)));
			return 0;
		} else {
			k_sleep(K_MSEC(tick));
		}

		int ret = scan_tick(shell, start);
		if (ret) {
			return ret;
		}
	}
}

/* Test mode: no FSM, the same steps run directly. Without its CSCON and
 * CEREG events, a fixed wait after the switch to CFUN=1 lets the attach
 * register and release its RRC connection (~8 s on the bench). */
static int scan_test_mode(const struct shell *shell, enum hio_lte_scan_mode mode)
{
	const int64_t attach_wait_ms = 20 * MSEC_PER_SEC;
	int64_t start = k_uptime_get();
	int ret = 0;

	shell_print(shell, "scanning, this takes minutes...");

	hio_lte_flow_scan_begin(mode, false);

	for (int i = 0; i < 2 && !ret; i++) {
		bool nbiot = i == 1;
		uint8_t act = nbiot ? HIO_LTE_CEREG_PARAM_ACT_NBIOT : HIO_LTE_CEREG_PARAM_ACT_LTE;

		if (!strstr(g_hio_lte_config.mode, nbiot ? "nb-iot" : "lte-m")) {
			continue;
		}

		hio_lte_flow_scan_rat(!nbiot, nbiot);
		ret = scan_test_wait(shell, start, NULL, k_uptime_get() + attach_wait_ms);

		if (!ret && mode != HIO_LTE_SCAN_PLMN && !hio_lte_flow_scan_cells_start(act)) {
			ret = scan_test_wait(shell, start, hio_lte_flow_scan_cells_wait, 0);
		}

		/* In the same attach: %COPS=? lists the networks of its RAT. */
		if (!ret && mode != HIO_LTE_SCAN_CELLS && !hio_lte_flow_scan_plmn_start(act)) {
			ret = scan_test_wait(shell, start, hio_lte_flow_scan_plmn_wait, 0);
		}
	}

	if (ret) {
		hio_lte_flow_scan_abort();
		return ret;
	}

	hio_lte_flow_scan_end();

	/* The last switch was to one RAT: back to both configured. */
	bool lte_m = strstr(g_hio_lte_config.mode, "lte-m");
	bool nb_iot = strstr(g_hio_lte_config.mode, "nb-iot");

	if (lte_m && nb_iot) {
		hio_lte_flow_scan_rat(true, true);
	}

	return 0;
}

static int scan_mode_parse(const struct shell *shell, size_t argc, char **argv,
			   enum hio_lte_scan_mode *mode)
{
	*mode = HIO_LTE_SCAN_ALL;

	if (argc > 2) {
		shell_error(shell, "only one argument is accepted");
		shell_help(shell);
		return -EINVAL;
	}

	if (argc == 2) {
		if (!strcmp(argv[1], "all")) {
			*mode = HIO_LTE_SCAN_ALL;
		} else if (!strcmp(argv[1], "plmn")) {
			*mode = HIO_LTE_SCAN_PLMN;
		} else if (!strcmp(argv[1], "cells")) {
			*mode = HIO_LTE_SCAN_CELLS;
		} else {
			shell_error(shell, "unknown mode: %s", argv[1]);
			shell_help(shell);
			return -EINVAL;
		}
	}

	return 0;
}

/* Request the scan and wait for it. */
static int scan_fsm(const struct shell *shell, enum hio_lte_scan_mode mode)
{
	const char *state;
	const char *reason;
	int64_t start;
	int64_t last;
	int64_t prev;

	hio_lte_get_fsm_state(&state);
	reason = request_blocked(state);
	if (reason) {
		shell_error(shell, "scan not possible: %s (fsm-state: %s)", reason, state);
		return -EBUSY;
	}

	/* The result of this request has another start than prev. Joined to a
	 * scan, the last before it: that scan may end before a read after. */
	hio_lte_state_get_scan_starts(&start, &prev);

	int ret = hio_lte_scan(mode);
	if (ret == -EALREADY) {
		shell_print(shell, "scan already in progress, waiting for it");
	} else if (ret) {
		shell_error(shell, "command failed: %d", ret);
		return ret;
	} else {
		/* None was running: one that ended since is not this one. */
		hio_lte_state_get_scan_starts(&start, &prev);
	}

	/* Cannot be interrupted anyway, so hold the shell until it is done. The
	 * connection is re-established after the scan. */
	shell_print(shell, "scanning, this takes minutes...");

	int64_t command = k_uptime_get();

	start = 0;
	for (;;) {
		k_timeout_t wait;

		if (!start) {
			hio_lte_state_get_scan_starts(&start, &last);
		}

		if (start) {
			wait = K_MSEC(scan_tick_ms(start));
		} else {
			/* Not started: a state that blocks it ends the wait, the
			 * request stays. A disable (also of a reconnect) drops
			 * it once the modem is off: the done bit ends the wait. */
			hio_lte_get_fsm_state(&state);
			reason = request_blocked(state);
			if (reason && strcmp(state, "disabled")) {
				shell_error(shell, "scan not possible: %s (fsm-state: %s)", reason,
					    state);
				return -EBUSY;
			}

			wait = K_SECONDS(1);
		}

		if (!hio_lte_wait_for_scan(wait)) {
			break;
		}

		if (start) {
			ret = scan_tick(shell, start);
			if (ret) {
				return ret;
			}
		} else if (k_uptime_get() - command > 35 * 60 * MSEC_PER_SEC) {
			shell_error(shell, "scan did not finish");
			return -ETIMEDOUT;
		}
	}

	/* Dropped (a reconnect, LTE disabled): no result of its own. */
	hio_lte_state_get_scan_starts(&start, &last);
	if (last == prev) {
		shell_error(shell, "scan dropped");
		return -ECANCELED;
	}

	return 0;
}

static int cmd_scan_now(const struct shell *shell, size_t argc, char **argv)
{
	enum hio_lte_scan_mode mode;

	int ret = scan_mode_parse(shell, argc, argv, &mode);
	if (ret) {
		return ret;
	}

	ret = g_hio_lte_config.test ? scan_test_mode(shell, mode) : scan_fsm(shell, mode);
	if (ret) {
		return ret;
	}

	ret = print_scan_result(shell);
	if (!ret) {
		shell_info(shell, "command succeeded");
	}

	return ret;
}

static int cmd_scan_schedule(const struct shell *shell, size_t argc, char **argv)
{
	enum hio_lte_scan_mode mode;

	int ret = scan_mode_parse(shell, argc, argv, &mode);
	if (ret) {
		return ret;
	}

	if (g_hio_lte_config.test) {
		shell_error(shell, "not supported in test mode");
		return -ENOEXEC;
	}

	ret = hio_lte_scan(mode);
	if (ret && ret != -EALREADY) {
		LOG_ERR("Call `hio_lte_scan` failed: %d", ret);
		shell_error(shell, "command failed");
		return ret;
	}

	shell_info(shell, "command succeeded");

	return 0;
}

static int cmd_scan_show(const struct shell *shell, size_t argc, char **argv)
{
	if (argc > 1) {
		shell_error(shell, "command not found: %s", argv[1]);
		shell_help(shell);
		return -EINVAL;
	}

	int ret = print_scan_result(shell);
	if (!ret) {
		shell_info(shell, "command succeeded");
	}

	return ret;
}

static int cmd_test_prepare(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (argc > 1) {
		shell_error(shell, "command not found: %s", argv[1]);
		shell_help(shell);
		return -EINVAL;
	}

	if (!g_hio_lte_config.test) {
		shell_error(shell, "test mode is not activated");
		return -ENOEXEC;
	}

	ret = hio_lte_flow_prepare();
	if (ret) {
		LOG_ERR("Call `hio_lte_flow_prepare` failed: %d", ret);
		shell_error(shell, "command failed");
		return ret;
	}

	shell_info(shell, "command succeeded");

	return 0;
}

static void flow_bypass_cb(void *user_data, const uint8_t *data, size_t len)
{
	// shell_print((const struct shell *)user_data, "%s", (const char *)data);
	const struct shell_fprintf *fprintf_ctx = (struct shell_fprintf *)user_data;
	fprintf_ctx->fwrite(fprintf_ctx->user_ctx, data, len);
}

#if NCS_VERSION_NUMBER >= 0x30400
/* The shell bypass API gained a user_data parameter in NCS 3.4 (Zephyr 4.3) */
static void shell_bypass_cb(const struct shell *shell, uint8_t *data, size_t len,
			    void *user_data)
#else
static void shell_bypass_cb(const struct shell *shell, uint8_t *data, size_t len)
#endif
{
	static char line[256];
	static size_t line_len = 0;

	if (len == 0) {
		return;
	}

	if (strncmp((const char *)data, "+++", 3) == 0) {
		shell_print(shell, "exiting bypass mode");
		hio_lte_talk_bypass_set_cb(NULL, NULL);
#if NCS_VERSION_NUMBER >= 0x30400
		shell_set_bypass(shell, NULL, NULL);
#else
		shell_set_bypass(shell, NULL);
#endif
		return;
	}

	for (size_t i = 0; i < len; i++) {
		if (data[i] == '\r' || data[i] == '\n') {
			if (line_len == 0) {
				continue; // skip empty lines
			}
			line[line_len] = '\0';
			hio_lte_talk_at_cmd(line);
			line_len = 0;
			continue;
		}

		line[line_len++] = data[i];
		if (line_len >= sizeof(line)) {
			line_len = 0;
		}
	}
}

static int cmd_test_bypass(const struct shell *shell, size_t argc, char **argv)
{

	if (argc > 1) {
		shell_error(shell, "command not found: %s", argv[1]);
		shell_help(shell);
		return -EINVAL;
	}

	if (!g_hio_lte_config.test) {
		shell_error(shell, "test mode is not activated");
		return -ENOEXEC;
	}

	hio_lte_talk_bypass_set_cb(flow_bypass_cb, (void *)shell->fprintf_ctx);
#if NCS_VERSION_NUMBER >= 0x30400
	shell_set_bypass(shell, shell_bypass_cb, NULL);
#else
	shell_set_bypass(shell, shell_bypass_cb);
#endif

	shell_print(shell, "bypass mode enabled, for exit type +++");

	return 0;
}

int cmd_test_modemtrace(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	int lvl = 0;
	if (argc != 2) {
		shell_error(shell, "only one argument is accepted (use quotes?)");
		shell_help(shell);
		return -EINVAL;
	} else if (argc == 2) {
		lvl = atoi(argv[1]);
		if (lvl < 0 || lvl > 5) {
			shell_error(shell, "invalid trace level: %d", lvl);
			return -EINVAL;
		}
	}

	ret = hio_lte_flow_xmodemtrace(lvl);
	if (ret) {
		LOG_ERR("Call `hio_lte_flow_xmodemtrace` failed: %d", ret);
		return ret;
	}

	return 0;
}

#if defined(CONFIG_HIO_LTE_TEST_OUTAGE)
static int cmd_test_outage(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (argc == 1) {
		shell_print(shell, "%s", hio_lte_test_outage_is_on() ? "on" : "off");
		return 0;
	}

	bool on;

	if (!strcmp(argv[1], "on")) {
		on = true;
	} else if (!strcmp(argv[1], "off")) {
		on = false;
	} else {
		shell_error(shell, "invalid argument: %s", argv[1]);
		shell_help(shell);
		return -EINVAL;
	}

	if (on && g_hio_lte_config.test) {
		shell_error(shell, "not supported in test mode");
		return -ENOEXEC;
	}

	ret = hio_lte_test_outage(on);
	if (ret == -ENODEV) {
		shell_error(shell, "LTE is disabled");
		return ret;
	} else if (ret) {
		LOG_ERR("Call `hio_lte_test_outage` failed: %d", ret);
		shell_error(shell, "command failed");
		return ret;
	}

	shell_info(shell, "command succeeded");

	return 0;
}
#else
/* An empty entry for SHELL_COND_CMD_ARG, ignored by the shell. */
#define cmd_test_outage NULL
#endif

static int cmd_reconnect(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (g_hio_lte_config.test) {
		shell_error(shell, "not supported in test mode");
		return -ENOEXEC;
	}

	ret = hio_lte_reconnect();
	if (ret) {
		LOG_ERR("Call `hio_lte_reconnect` failed: %d", ret);
		shell_error(shell, "command failed");
		return ret;
	}

	shell_info(shell, "command succeeded");

	return 0;
}

static int cmd_ncellmeas_schedule(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (g_hio_lte_config.test) {
		shell_error(shell, "not supported in test mode");
		return -ENOEXEC;
	}

	ret = hio_lte_schedule_ncellmeas();
	if (ret == -EBUSY) {
		shell_error(shell, "scan in progress");
		return ret;
	} else if (ret && ret != -EALREADY) {
		LOG_ERR("Call `hio_lte_schedule_ncellmeas` failed: %d", ret);
		shell_error(shell, "command failed");
		return ret;
	}

	shell_info(shell, "command succeeded");

	return 0;
}

static int print_ncellmeas(const struct shell *shell)
{
	/* Until it is done, the cells are those of the previous one. */
	if (hio_lte_wait_for_ncellmeas(K_NO_WAIT)) {
		shell_print(shell, "ncellmeas: in progress");
		shell_print(shell, "command succeeded");
		return 0;
	}

	struct hio_lte_ncellmeas_param param;

	hio_lte_get_ncellmeas_param(&param);

	if (!param.valid) {
		shell_print(shell, "no measurement yet");
		shell_print(shell, "command succeeded");
		return 0;
	}

	char ago[24];
	char result[16] = "ok";

	if (param.status == 1) {
		strcpy(result, "failed");
	} else if (param.status) {
		snprintf(result, sizeof(result), "status %u", param.status);
	}

	hio_util_fmt_duration(k_uptime_seconds() - param.uptime_s, ago, sizeof(ago));
	shell_print(shell, "ncellmeas: %s ago, %s", ago, result);

	for (size_t i = 0; i < param.num_cells; i++) {
		const struct hio_lte_ncellmeas_cell_param *c = &param.cells[i];
		char plmn[12];

		fmt_plmn(plmn, sizeof(plmn), c->mcc, c->mnc, c->mnc_digits);
		shell_print(shell,
			    "cell: %08X, plmn: %s, tac: %04X, "
			    "earfcn: %u, pci: %u, rsrp: %d dBm%s",
			    c->eci, plmn, c->tac, c->earfcn, c->pci,
			    hio_lte_rsrp_idx_to_dbm(c->rsrp), c->serving ? ", serving" : "");

		for (size_t j = 0; j < c->neighbor_count && c->ncell_first + j < param.num_ncells;
		     j++) {
			const struct hio_lte_ncellmeas_ncell_param *n =
				&param.ncells[c->ncell_first + j];

			shell_print(shell, "  neighbour: earfcn: %u, pci: %u, rsrp: %d dBm",
				    n->earfcn, n->pci, hio_lte_rsrp_idx_to_dbm(n->rsrp));
		}
	}

	shell_print(shell, "command succeeded");

	return 0;
}

static int ncellmeas_tick(const struct shell *shell, int64_t start)
{
	int64_t elapsed = (k_uptime_get() - start) / MSEC_PER_SEC;

	/* Beyond an attach from the radio off (5 min), the release of its
	 * connection and the measurement watchdog (1 min): it waits for the
	 * next connection. */
	if (elapsed >= 10 * 60) {
		shell_error(shell, "measurement did not finish");
		return -ETIMEDOUT;
	}

	char took[24];

	hio_util_fmt_duration(elapsed, took, sizeof(took));
	shell_print(shell, "still measuring (%s)", took);

	return 0;
}

/* Test mode: no FSM, the measurement runs directly. */
static int ncellmeas_test_mode(const struct shell *shell)
{
	char error[32];
	uint32_t count = hio_lte_state_get_ncellmeas_count();

	int ret = hio_lte_flow_ncellmeas_start();
	if (ret) {
		shell_error(shell, "command failed: %d", ret);
		return ret;
	}

	shell_print(shell, "measuring, this takes minutes...");

	int64_t start = k_uptime_get();
	while ((ret = hio_lte_flow_ncellmeas_wait(K_SECONDS(30), error, sizeof(error))) ==
	       -EAGAIN) {
		if (ncellmeas_tick(shell, start)) {
			hio_lte_flow_cmd("AT%NCELLMEASSTOP");
			return -ETIMEDOUT;
		}
	}

	if (ret) {
		shell_error(shell, "measurement not possible: %s", error);
		return ret;
	}

	/* A URC that does not parse is not stored. */
	if (hio_lte_state_get_ncellmeas_count() == count) {
		shell_error(shell, "measurement not possible: unreadable result");
		return -EBADMSG;
	}

	return 0;
}

/* Request the measurement and wait for it. */
static int ncellmeas_fsm(const struct shell *shell)
{
	const char *state;

	hio_lte_get_fsm_state(&state);
	const char *reason = request_blocked(state);

	/* The retry delay takes a scan, a measurement waits there for the next
	 * attach (up to hours). */
	if (!reason && !strcmp(state, "retry_delay")) {
		reason = "not registered, retrying attach";
	}

	if (reason) {
		shell_error(shell, "measurement not possible: %s (fsm-state: %s)", reason, state);
		return -EBUSY;
	}

	uint32_t count = hio_lte_state_get_ncellmeas_count();

	int ret = hio_lte_schedule_ncellmeas();
	if (ret == -EALREADY) {
		shell_print(shell, "measurement already in progress, waiting for it");
	} else if (ret == -EBUSY) {
		hio_lte_get_fsm_state(&state);
		shell_error(shell, "measurement not possible: scan in progress (fsm-state: %s)",
			    state);
		return ret;
	} else if (ret) {
		shell_error(shell, "command failed: %d", ret);
		return ret;
	}

	shell_print(shell, "measuring, this takes minutes...");

	int64_t start = k_uptime_get();
	while (hio_lte_wait_for_ncellmeas(K_SECONDS(30))) {
		ret = ncellmeas_tick(shell, start);
		if (ret) {
			return ret;
		}
	}

	/* Dropped (LTE disabled): no result of its own. */
	if (hio_lte_state_get_ncellmeas_count() == count) {
		shell_error(shell, "measurement dropped");
		return -ECANCELED;
	}

	return 0;
}

static int cmd_ncellmeas_now(const struct shell *shell, size_t argc, char **argv)
{
	int ret = g_hio_lte_config.test ? ncellmeas_test_mode(shell) : ncellmeas_fsm(shell);
	if (ret) {
		return ret;
	}

	return print_ncellmeas(shell);
}

static int cmd_ncellmeas_show(const struct shell *shell, size_t argc, char **argv)
{
	return print_ncellmeas(shell);
}

static int print_help(const struct shell *shell, size_t argc, char **argv)
{
	if (argc > 1) {
		shell_error(shell, "command not found: %s", argv[1]);
		shell_help(shell);
		return -EINVAL;
	}

	shell_help(shell);

	return 0;
}

/* clang-format off */

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_lte_test,

	SHELL_CMD_ARG(modem, NULL,
	              "Start/stop modem library (format: <start|stop>).",
	              cmd_test_modem, 2, 0),

	SHELL_CMD_ARG(cmd, NULL,
	              "Send command to modem. (format: <command>)",
	              cmd_test_cmd, 2, 0),

	SHELL_CMD_ARG(prepare, NULL,
	              "Run prepare modem sequence.",
		      cmd_test_prepare, 1, 0),

	SHELL_CMD_ARG(bypass, NULL, "Switch to bypass mode.", cmd_test_bypass, 1, 1),

	SHELL_CMD_ARG(modemtrace, NULL,
	              "Set modem trace level (format: <0-5>).",
	              cmd_test_modemtrace, 2, 0),

	SHELL_COND_CMD_ARG(CONFIG_HIO_LTE_TEST_OUTAGE, outage, NULL,
	                   "Simulate a loss of the network, not in test mode "
	                   "(format: [on|off]). Off reconnects.",
	                   cmd_test_outage, 1, 1),

	SHELL_SUBCMD_SET_END
);

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_lte_scan,

	SHELL_CMD_ARG(now, NULL,
	              "Scan and wait for the result (format: [all|plmn|cells]).",
	              cmd_scan_now, 1, 1),

	SHELL_CMD_ARG(schedule, NULL,
	              "Request a scan, see 'show' (format: [all|plmn|cells]).",
	              cmd_scan_schedule, 1, 1),

	SHELL_CMD_ARG(show, NULL,
	              "Show the last scan result.",
	              cmd_scan_show, 1, 0),

	SHELL_SUBCMD_SET_END
);

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_lte_ncellmeas,

	SHELL_CMD_ARG(now, NULL,
	              "Measure and wait for the result.",
	              cmd_ncellmeas_now, 1, 0),

	SHELL_CMD_ARG(schedule, NULL,
	              "Request a measurement, see 'show'.",
	              cmd_ncellmeas_schedule, 1, 0),

	SHELL_CMD_ARG(show, NULL,
	              "Show the last measurement.",
	              cmd_ncellmeas_show, 1, 0),

	SHELL_SUBCMD_SET_END
);

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_lte,

	HIO_CONFIG_SHELL_CMD_ARG,

	SHELL_CMD_ARG(imei, NULL,
	              "Get modem IMEI.",
	              cmd_imei, 1, 0),

	SHELL_CMD_ARG(imsi, NULL,
	              "Get SIM card IMSI.",
	              cmd_imsi, 1, 0),

	SHELL_CMD_ARG(iccid, NULL,
		      "Get SIM card ICCID.",
	              cmd_iccid, 1, 0),

	SHELL_CMD_ARG(fw-version, NULL,
	              "Get modem firmware version.",
	              cmd_fw_version, 1, 0),

	SHELL_CMD_ARG(state, NULL,
	              "Get LTE state.",
	              cmd_state, 1, 0),

	SHELL_CMD_ARG(metrics, NULL,
		     "Get LTE metrics.",
	              cmd_metrics, 1, 0),

	SHELL_CMD_ARG(test, &sub_lte_test,
	              "Test commands.",
	              print_help, 1, 0),

	SHELL_CMD_ARG(reconnect, NULL,
	              "Reconnect LTE modem.",
	              cmd_reconnect, 1, 0),

	SHELL_CMD_ARG(history, NULL,
	              "Show recent registration changes (CEREG, oldest first) and the "
	              "last reject.",
	              cmd_history, 1, 0),

	SHELL_CMD_ARG(scan, &sub_lte_scan,
	              "Scan cells and networks of the configured RATs; interrupts "
	              "attach and reconnects. Leaves the modem in CFUN=1 in test mode.",
	              print_help, 1, 1),

	SHELL_CMD_ARG(ncellmeas, &sub_lte_ncellmeas,
	              "Measure the neighbour cells.",
	              print_help, 1, 1),


	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(lte, &sub_lte, "LTE commands.", print_help);
