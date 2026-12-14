/*
 * Copyright (c) 2025 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#include "hio_cloud_backend.h"
#include "hio_cloud_transfer.h"
#if defined(CONFIG_HIO_CLOUD_SPOOL)
#include "hio_cloud_spool.h"
#endif

/* HIO includes */
#include <hio/hio_cloud.h>
#include <hio/hio_config.h>
#if defined(CONFIG_HIO_CLOUD_SPOOL)
#include <hio/hio_spool.h>
#endif

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_dummy.h>
#include <zephyr/sys/util.h>

/* Standard includes */
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

LOG_MODULE_REGISTER(hio_cloud_shell, CONFIG_HIO_CLOUD_LOG_LEVEL);

static int cmd_state(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (argc > 1) {
		shell_error(shell, "command not found: %s", argv[1]);
		shell_help(shell);
		return -EINVAL;
	}

	bool initialized;
	ret = hio_cloud_is_initialized(&initialized);
	if (ret) {
		shell_error(shell, "hio_cloud_is_initialized failed: %d", ret);
		return ret;
	}

	shell_print(shell, "initialized: %s", initialized ? "yes" : "no");

	int64_t last_seen = 0;
	hio_cloud_get_last_seen_ts(&last_seen);
	shell_print(shell, "last seen ts: %lld", last_seen);

	struct hio_cloud_backend_failover_state failover;
	ret = hio_cloud_backend_get()->get_failover_state(&failover);
	if (ret == -ENOTSUP) {
		/* Active transport has no failover; skip those lines. */
	} else if (ret) {
		shell_error(shell, "get_failover_state failed: %d", ret);
		return ret;
	} else {
		shell_print(shell, "active addr: %s", failover.active_addr);
		shell_print(shell, "active idx: %d", failover.active_idx);
		shell_print(shell, "consecutive failures: %d", failover.consecutive_failures);
		shell_print(shell, "failover count: %u", failover.failover_count);
	}

	struct hio_cloud_dfu_status dfu;
	ret = hio_cloud_get_dfu_status(&dfu);
	if (ret) {
		shell_error(shell, "hio_cloud_get_dfu_status failed: %d", ret);
		return ret;
	}

	shell_print(shell, "firmware update active: %s", dfu.running ? "yes" : "no");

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

	struct hio_cloud_transfer_metrics metrics;
	ret = hio_cloud_backend_get()->get_metrics(&metrics);
	if (ret) {
		shell_error(shell, "hio_cloud_transfer_get_metrics failed: %d", ret);
		return ret;
	}

	shell_print(shell, "uplink messages: %u", metrics.uplink_count);
	shell_print(shell, "uplink fragments: %u", metrics.uplink_fragments);
	shell_print(shell, "uplink bytes: %u", metrics.uplink_bytes);
	shell_print(shell, "uplink errors: %u", metrics.uplink_errors);
	shell_print(shell, "uplink last ts: %lld", metrics.uplink_last_ts);
	shell_print(shell, "downlink messages: %u", metrics.downlink_count);
	shell_print(shell, "downlink fragments: %u", metrics.downlink_fragments);
	shell_print(shell, "downlink bytes: %u", metrics.downlink_bytes);
	shell_print(shell, "downlink errors: %u", metrics.downlink_errors);
	shell_print(shell, "downlink last ts: %lld", metrics.downlink_last_ts);
	shell_print(shell, "poll count: %u", metrics.poll_count);
	shell_print(shell, "poll last ts: %lld", metrics.poll_last_ts);

	shell_print(shell, "command succeeded");

	return 0;
}

static int cmd_firmware_download(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (argc == 1) {
		shell_error(shell, "missing firmware id");
		shell_help(shell);
		return -EINVAL;
	}

	ret = hio_cloud_firmware_update(argv[1]);
	if (ret) {
		shell_error(shell, "hio_cloud_firmware_update failed: %d", ret);
		return ret;
	}

	shell_print(shell, "command succeeded");

	return 0;
}

static int cmd_firmware_status(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (argc > 1) {
		shell_error(shell, "command not found: %s", argv[1]);
		shell_help(shell);
		return -EINVAL;
	}

	struct hio_cloud_dfu_status status;
	ret = hio_cloud_get_dfu_status(&status);
	if (ret) {
		shell_error(shell, "hio_cloud_get_dfu_status failed: %d", ret);
		return ret;
	}

	shell_print(shell, "firmware update active: %s", status.running ? "yes" : "no");

	shell_print(shell, "firmware id: %s", status.running ? status.id : "not available");
	shell_print(shell, "target: %s", status.running ? status.target : "not available");
	shell_print(shell, "type: %s", status.running ? status.type : "not available");

	if (status.running) {
		unsigned int percent = status.size ? (status.offset * 100U) / status.size : 0U;
		shell_print(shell, "downloaded: %u/%u bytes (%u%%)", status.offset, status.size,
			    percent);
	} else {
		shell_print(shell, "downloaded: not available");
	}

	shell_print(shell, "command succeeded");

	return 0;
}

static int cmd_poll(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (argc > 1) {
		shell_error(shell, "command not found: %s", argv[1]);
		shell_help(shell);
		return -EINVAL;
	}

	ret = hio_cloud_poll_immediately();
	if (ret) {
		shell_error(shell, "hio_cloud_poll_immediately failed: %d", ret);
		return ret;
	}

	shell_print(shell, "command succeeded");

	return 0;
}

static int cmd_psk_set(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (argc != 2) {
		shell_error(shell, "missing psk_hex");
		shell_help(shell);
		return -EINVAL;
	}

	ret = hio_cloud_backend_get()->set_psk(argv[1]);
	if (ret) {
		shell_error(shell, "hio_cloud_transfer_set_psk failed: %d", ret);
		return ret;
	}

	shell_print(shell, "command succeeded");

	return 0;
}

#if defined(CONFIG_HIO_CLOUD_SPOOL)

/* The commands run in the thread of the shell backend, see
 * HIO_CLOUD_SPOOL_CMD_STACK_SIZE. The dummy backend runs them in the thread of
 * its caller instead, but gets only `count` (spool_refused()), so the check
 * applies to the backends with a thread of their own (UART, RTT). */
BUILD_ASSERT(!(IS_ENABLED(CONFIG_SHELL_BACKEND_SERIAL) || IS_ENABLED(CONFIG_SHELL_BACKEND_RTT)) ||
		     CONFIG_SHELL_STACK_SIZE >= HIO_CLOUD_SPOOL_CMD_STACK_SIZE,
	     "CONFIG_SHELL_STACK_SIZE too small for `cloud spool` (CONFIG_HIO_CLOUD_SPOOL)");

/* The dummy backend (AT$SHELL, the shell of the cloud) runs a command in the
 * thread of its caller, whose stack is not sized for the spool calls */
static bool spool_refused(const struct shell *shell)
{
	if (shell == shell_backend_dummy_get_ptr()) {
		shell_error(shell, "not available on this shell, use AT$SPOOL");
		return true;
	}

	return false;
}

/* Whether @p s is a decimal count from @p min to @p max, into @p count */
static bool parse_count(const char *s, long min, long max, long *count)
{
	char *end;

	*count = strtol(s, &end, 10);

	return !*end && *count >= min && *count <= max;
}

struct spool_line {
	const struct shell *shell;
	const hio_spool_id *id;
	bool open;
	/* Messages of a page, with a line or a warning */
	int done;
};

/* <id> <hex>; the identifier goes with the first piece (the export sets it
 * before) */
static int spool_line_cb(const char *hex, void *user_data)
{
	struct spool_line *line = user_data;

	if (!line->open) {
		line->open = true;
		shell_fprintf(line->shell, SHELL_NORMAL, "%llu ", (unsigned long long)*line->id);
	}

	shell_fprintf(line->shell, SHELL_NORMAL, "%s", hex);

	return 0;
}

static int spool_export(const struct shell *shell, const hio_spool_id *after, bool pop)
{
	hio_spool_id id = HIO_CLOUD_SPOOL_ID_NONE;
	struct spool_line line = {.shell = shell, .id = &id};
	int ret;

	if (pop) {
		ret = hio_cloud_spool_pop(&id, spool_line_cb, &line,
					  HIO_CLOUD_SPOOL_CMD_LOCK_TIMEOUT);
	} else {
		ret = hio_cloud_spool_read(after, &id, spool_line_cb, &line,
					   HIO_CLOUD_SPOOL_CMD_LOCK_TIMEOUT);
	}

	if (line.open) {
		shell_fprintf(shell, SHELL_NORMAL, "\n");
	}

	if (ret == -ENOENT && id == HIO_CLOUD_SPOOL_ID_NONE) {
		shell_print(shell, "no message");
	} else if (ret && id != HIO_CLOUD_SPOOL_ID_NONE && hio_cloud_spool_msg_err(ret)) {
		/* Also a line cut short by an error */
		shell_error(shell, "%s of message %llu failed: %d", pop ? "pop" : "read",
			    (unsigned long long)id, ret);
		return ret;
	} else if (ret) {
		shell_error(shell, "%s failed: %d", pop ? "pop" : "read", ret);
		return ret;
	}

	shell_print(shell, "command succeeded");

	return 0;
}

/* Ends the line of a page, or warns about a message that cannot be exported
 * now */
static int spool_page_end_cb(hio_spool_id id, int err, void *user_data)
{
	struct spool_line *line = user_data;

	line->done++;

	if (!err) {
		line->open = false;
		shell_fprintf(line->shell, SHELL_NORMAL, "\n");
	} else {
		shell_warn(line->shell, "message %llu not exported: %d", (unsigned long long)id,
			   err);
	}

	return 0;
}

static int spool_page(const struct shell *shell, const hio_spool_id *after, int count)
{
	hio_spool_id id = HIO_CLOUD_SPOOL_ID_NONE;
	struct spool_line line = {.shell = shell, .id = &id};
	int ret;

	ret = hio_cloud_spool_read_page(after, count, HIO_CLOUD_SPOOL_CMD_LOCK_TIMEOUT,
					HIO_CLOUD_SPOOL_EXPORT_PAGE_TIME, &id, spool_line_cb,
					spool_page_end_cb, &line);

	if (line.open) {
		shell_fprintf(shell, SHELL_NORMAL, "\n");
	}

	if (ret) {
		shell_error(shell, "export failed: %d", ret);
		return ret;
	}

	if (!line.done) {
		shell_print(shell, "no message");
	}

	shell_print(shell, "command succeeded");

	return 0;
}

static int cmd_spool_count(const struct shell *shell, size_t argc, char **argv)
{
	int count;
	int ret;

	ret = hio_spool_count(&count);
	if (ret) {
		shell_error(shell, "hio_spool_count failed: %d", ret);
		return ret;
	}

	shell_print(shell, "count: %d", count);
	shell_print(shell, "size: %d", hio_spool_get_size());

	shell_print(shell, "command succeeded");

	return 0;
}

static int cmd_spool_state(const struct shell *shell, size_t argc, char **argv)
{
	struct hio_cloud_spool_tx_info tx;
	int count;
	int size = hio_spool_get_size();
	int ret = hio_spool_count(&count);

	hio_cloud_spool_tx_info_get(&tx);

	shell_print(shell, "state: %s", hio_cloud_spool_state_name(size, tx.state));

	if (ret) {
		LOG_ERR("Call `hio_spool_count` failed: %d", ret);
		shell_print(shell, "count: ");
	} else {
		shell_print(shell, "count: %d", count);
	}

	shell_print(shell, "size: %d", size);
	shell_print(shell, "export: %s", hio_cloud_spool_tx_name(tx.state));
	shell_print(shell, "export-count: %u", tx.count);
	shell_print(shell, "export-first: %llu", (unsigned long long)tx.first);
	shell_print(shell, "export-last: %llu", (unsigned long long)tx.last);
	shell_print(shell, "export-frozen: %s", tx.frozen ? "true" : "false");
	shell_print(shell, "export-deleted: %u", tx.deleted);
	shell_print(shell, "export-error: %d", tx.err);

	shell_print(shell, "command succeeded");

	return 0;
}

static int cmd_spool_read(const struct shell *shell, size_t argc, char **argv)
{
	hio_spool_id after;

	if (spool_refused(shell)) {
		return -ENOTSUP;
	}

	if (argc > 1 && !hio_cloud_spool_parse_id(argv[1], &after)) {
		shell_error(shell, "invalid id: %s", argv[1]);
		return -EINVAL;
	}

	return spool_export(shell, argc > 1 ? &after : NULL, false);
}

static int cmd_spool_export(const struct shell *shell, size_t argc, char **argv)
{
	hio_spool_id after;
	long count = INT_MAX;

	if (spool_refused(shell)) {
		return -ENOTSUP;
	}

	if (argc > 1 && !parse_count(argv[1], 1, LONG_MAX, &count)) {
		shell_error(shell, "invalid count: %s (at least 1)", argv[1]);
		return -EINVAL;
	}

	if (argc > 2 && !hio_cloud_spool_parse_id(argv[2], &after)) {
		shell_error(shell, "invalid id: %s", argv[2]);
		return -EINVAL;
	}

	return spool_page(shell, argc > 2 ? &after : NULL, (int)MIN(count, INT_MAX));
}

static int cmd_spool_pop(const struct shell *shell, size_t argc, char **argv)
{
	if (spool_refused(shell)) {
		return -ENOTSUP;
	}

	return spool_export(shell, NULL, true);
}

static int cmd_spool_delete(const struct shell *shell, size_t argc, char **argv)
{
	hio_spool_id id;
	int ret;

	if (spool_refused(shell)) {
		return -ENOTSUP;
	}

	if (!hio_cloud_spool_parse_id(argv[1], &id)) {
		shell_error(shell, "invalid id: %s", argv[1]);
		return -EINVAL;
	}

	ret = hio_cloud_spool_delete(id, HIO_CLOUD_SPOOL_CMD_LOCK_TIMEOUT);
	if (ret) {
		shell_error(shell, "hio_cloud_spool_delete failed: %d", ret);
		return ret;
	}

	shell_print(shell, "command succeeded");

	return 0;
}

static int cmd_spool_clear(const struct shell *shell, size_t argc, char **argv)
{
	int ret;

	if (spool_refused(shell)) {
		return -ENOTSUP;
	}

	ret = hio_cloud_spool_clear(HIO_CLOUD_SPOOL_CMD_LOCK_TIMEOUT);
	if (ret) {
		shell_error(shell, "hio_cloud_spool_clear failed: %d", ret);
		return ret;
	}

	shell_print(shell, "command succeeded");

	return 0;
}

static int cmd_spool_fake(const struct shell *shell, size_t argc, char **argv)
{
	long count = 1;
	int ret;

	if (spool_refused(shell)) {
		return -ENOTSUP;
	}

	if (argc > 1 && !parse_count(argv[1], 1, HIO_CLOUD_SPOOL_FAKE_MAX, &count)) {
		shell_error(shell, "invalid count: %s (1 to %d)", argv[1], HIO_CLOUD_SPOOL_FAKE_MAX);
		return -EINVAL;
	}

	ret = hio_cloud_spool_fake(count, HIO_CLOUD_SPOOL_CMD_LOCK_TIMEOUT);
	if (ret) {
		shell_error(shell, "hio_cloud_spool_fake failed: %d", ret);
		return ret;
	}

	shell_print(shell, "command succeeded");

	return 0;
}

#endif /* CONFIG_HIO_CLOUD_SPOOL */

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

SHELL_STATIC_SUBCMD_SET_CREATE(

	sub_cloud_firmware,

	SHELL_CMD_ARG(download, NULL, "Download firmware. (format: <fw-id>).",
		      cmd_firmware_download, 2, 0),

	SHELL_CMD_ARG(status, NULL, "Get firmware download (DFU) status.", cmd_firmware_status, 1,
		      0),

	SHELL_SUBCMD_SET_END

);

SHELL_STATIC_SUBCMD_SET_CREATE(

	psk,

	SHELL_CMD_ARG(set, NULL, "Set DTLS PSK. (format: <psk_hex>).", cmd_psk_set, 2, 0),

	SHELL_SUBCMD_SET_END

);

#if defined(CONFIG_HIO_CLOUD_SPOOL)

SHELL_STATIC_SUBCMD_SET_CREATE(

	sub_cloud_spool,

	SHELL_CMD_ARG(count, NULL, "Get the number of stored messages and the spool size.",
		      cmd_spool_count, 1, 0),

	SHELL_CMD_ARG(state, NULL,
		      "Get the spool state as AT$SPOOL? does: state, count, size, export, "
		      "export-count, export-first, export-last, export-frozen, "
		      "export-deleted, export-error.",
		      cmd_spool_state, 1, 0),

	SHELL_CMD_ARG(read, NULL,
		      "Write out the line of the oldest message, or of the oldest one newer "
		      "than <id>, as <id> <hex>. (format: [<id>]).",
		      cmd_spool_read, 1, 1),

	SHELL_CMD_ARG(export, NULL,
		      "Write out the lines of up to <count> (at most "
		      STRINGIFY(HIO_CLOUD_SPOOL_PAGE_BATCH) ") oldest messages, or of the oldest "
		      "ones newer than <id>, as <id> <hex>; go on after the last <id>. "
		      "(format: [<count> [<id>]]).",
		      cmd_spool_export, 1, 2),

	SHELL_CMD_ARG(pop, NULL, "Write out the line of the oldest message and delete it.",
		      cmd_spool_pop, 1, 0),

	SHELL_CMD_ARG(delete, NULL,
		      "Delete a message; a line uploaded only after this succeeded is no "
		      "duplicate. (format: <id>).",
		      cmd_spool_delete, 2, 0),

	SHELL_CMD_ARG(clear, NULL, "Delete all messages but the one being sent.", cmd_spool_clear,
		      1, 0),

	SHELL_CMD_ARG(fake, NULL, "Store test messages. (format: [<count>], 1 to 100).",
		      cmd_spool_fake, 1, 1),

	SHELL_SUBCMD_SET_END

);

#define SUB_CLOUD_SPOOL (&sub_cloud_spool)

#else

#define SUB_CLOUD_SPOOL NULL

#endif

SHELL_STATIC_SUBCMD_SET_CREATE(

	sub_cloud,

	HIO_CONFIG_SHELL_CMD_ARG,

	SHELL_CMD_ARG(state, NULL, "Get CLOUD state.", cmd_state, 1, 0),

	SHELL_CMD_ARG(metrics, NULL, "Get CLOUD metrics.", cmd_metrics, 1, 0),

	SHELL_CMD_ARG(poll, NULL, "Poll CLOUD.", cmd_poll, 1, 0),

	SHELL_CMD_ARG(psk, &psk, "DTLS PSK commands.", print_help, 1, 0),

	SHELL_CMD_ARG(firmware, &sub_cloud_firmware, "Firmware commands.", print_help, 1, 0),

	SHELL_COND_CMD_ARG(CONFIG_HIO_CLOUD_SPOOL, spool, SUB_CLOUD_SPOOL,
			   "Spool commands (upload a line without a duplicate only after the "
			   "delete of its message succeeded).",
			   print_help, 1, 0),

	SHELL_SUBCMD_SET_END

);

SHELL_CMD_REGISTER(cloud, &sub_cloud, "CLOUD commands.", print_help);
