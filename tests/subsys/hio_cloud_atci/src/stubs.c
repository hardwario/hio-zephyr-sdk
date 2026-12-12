/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#include "stubs.h"
#include "mock_backend.h"

#include "hio_cloud_backend.h"
#include "hio_cloud_spool.h"

/* HIO includes */
#include <hio/hio_atci.h>
#include <hio/hio_cloud.h>
#include <hio/hio_config.h>
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

/* Standard includes */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct stub_spool g_stub;

void stub_reset(void)
{
	memset(&g_stub, 0, sizeof(g_stub));
}

void stub_page_add(hio_spool_id id, const char *line, int err, bool fatal)
{
	zassert_true(g_stub.page_len < STUB_PAGE_MAX, "stubbed page full");

	g_stub.page[g_stub.page_len++] =
		(struct stub_page_msg){.id = id, .line = line, .err = err, .fatal = fatal};
}

/* Passes @p line to @p cb in pieces of at most 64 characters, only @p pieces
 * of them (0: all); the error of the callback stops it */
static int stub_line(const char *line, int pieces, hio_cloud_spool_line_cb cb, void *user_data)
{
	size_t len = strlen(line);
	int n = 0;

	for (size_t off = 0; off < len; off += 64, n++) {
		char piece[64 + 1];
		size_t piece_len = MIN(64, len - off);

		if (pieces && n == pieces) {
			return 0;
		}

		if (g_stub.hook) {
			g_stub.hook(n);
		}

		memcpy(piece, &line[off], piece_len);
		piece[piece_len] = '\0';

		int ret = cb(piece, user_data);
		if (ret) {
			g_stub.cb_ret = ret;
			return ret;
		}
	}

	return 0;
}

/* Mirrors the export functions: *id once a message is picked, then the line
 * in pieces of at most 64 characters, stopping at an error of the callback */
static int stub_export(hio_spool_id *id, hio_cloud_spool_line_cb cb, void *user_data)
{
	if (g_stub.set_id) {
		*id = g_stub.id;
	}

	if (g_stub.line) {
		int ret = stub_line(g_stub.line, g_stub.pieces, cb, user_data);
		if (ret) {
			return ret;
		}
	}

	return g_stub.ret;
}

/* Mirrors the page: for each message of g_stub.page *id unset, then set
 * before its line, and the end callback unless it ends the page */
int hio_cloud_spool_read_page(const hio_spool_id *after, int count, k_timeout_t lock_timeout,
			      k_timeout_t page_time, hio_spool_id *id, hio_cloud_spool_line_cb cb,
			      hio_cloud_spool_end_cb end_cb, void *user_data)
{
	g_stub.page_calls++;
	g_stub.after_set = after != NULL;
	if (after) {
		g_stub.after = *after;
	}
	g_stub.page_count = count;
	g_stub.timeout = lock_timeout;
	g_stub.page_time = page_time;

	for (int i = 0; i < g_stub.page_len; i++) {
		const struct stub_page_msg *msg = &g_stub.page[i];
		int ret;

		*id = HIO_CLOUD_SPOOL_ID_NONE;

		if (msg->line) {
			*id = msg->id;

			ret = stub_line(msg->line, msg->pieces, cb, user_data);
			if (ret) {
				return ret;
			}
		}

		if (msg->fatal) {
			return msg->err;
		}

		ret = end_cb(msg->id, msg->err, user_data);
		if (ret < 0) {
			return ret;
		}
	}

	return g_stub.ret;
}

int hio_cloud_spool_read(const hio_spool_id *after, hio_spool_id *id, hio_cloud_spool_line_cb cb,
			 void *user_data, k_timeout_t timeout)
{
	g_stub.read_calls++;
	g_stub.after_set = after != NULL;
	if (after) {
		g_stub.after = *after;
	}
	g_stub.timeout = timeout;

	return stub_export(id, cb, user_data);
}

int hio_cloud_spool_pop(hio_spool_id *id, hio_cloud_spool_line_cb cb, void *user_data,
			k_timeout_t timeout)
{
	g_stub.pop_calls++;
	g_stub.timeout = timeout;

	return stub_export(id, cb, user_data);
}

int hio_cloud_spool_delete(hio_spool_id id, k_timeout_t timeout)
{
	g_stub.delete_calls++;
	g_stub.delete_id = id;
	g_stub.timeout = timeout;

	return g_stub.ret;
}

int hio_cloud_spool_clear(k_timeout_t timeout)
{
	g_stub.clear_calls++;
	g_stub.timeout = timeout;

	return g_stub.ret;
}

/* Without the range check of the real one, so that the commands check it */
int hio_cloud_spool_fake(int count, k_timeout_t timeout)
{
	g_stub.fake_calls++;
	g_stub.fake_count = count;
	g_stub.timeout = timeout;

	return g_stub.ret;
}

enum hio_cloud_spool_tx hio_cloud_spool_tx_get(int *result)
{
	if (result) {
		*result = g_stub.tx_result;
	}

	return g_stub.tx_state;
}

int hio_cloud_spool_tx_begin(const void *owner)
{
	g_stub.tx_begin_calls++;
	g_stub.tx_owner = owner;

	return g_stub.tx_ret;
}

int hio_cloud_spool_tx_rollback(const void *owner)
{
	g_stub.tx_rollback_calls++;
	g_stub.tx_owner = owner;

	return g_stub.tx_ret;
}

static void stub_commit_defer(const struct hio_atci *atci, void *user_data)
{
	ARG_UNUSED(atci);
	ARG_UNUSED(user_data);

	g_stub.tx_commit_defer_runs++;
}

int hio_cloud_spool_tx_commit(const void *owner)
{
	g_stub.tx_commit_calls++;
	g_stub.tx_owner = owner;

	if (g_stub.tx_commit_defer) {
		zassert_ok(hio_atci_defer(owner, stub_commit_defer, NULL));
	}

	return g_stub.tx_commit_ret;
}

void hio_cloud_spool_tx_failed(int err)
{
	g_stub.tx_failed_calls++;
	g_stub.tx_failed_err = err;
}

void hio_cloud_spool_tx_run(void)
{
	g_stub.tx_run_calls++;
	g_stub.tx_run_thread = k_current_get();
	g_stub.tx_run_tx_len = m_mock.tx_len;

	if (!g_stub.tx_run_steps) {
		return;
	}

	for (int i = 0; i < g_stub.tx_run_steps - 1; i++) {
		hio_cloud_spool_tx_notify(false, i, g_stub.tx_run_total, 0);
	}

	hio_cloud_spool_tx_notify(true, g_stub.tx_run_steps - 1, g_stub.tx_run_total,
				  g_stub.tx_run_err);
}

void hio_cloud_spool_tx_touch(const void *owner)
{
	g_stub.tx_touch_calls++;
	g_stub.tx_touch_page_calls = g_stub.page_calls;
	g_stub.tx_owner = owner;
}

void hio_cloud_spool_tx_exported(const void *owner, const hio_spool_id *after, hio_spool_id id,
				 int err)
{
	zassert_true(g_stub.tx_exported_calls < STUB_PAGE_MAX, "too many exported calls");

	g_stub.tx_exported[g_stub.tx_exported_calls++] = (struct stub_tx_exported){
		.owner = owner,
		.after_set = after != NULL,
		.after = after ? *after : 0,
		.id = id,
		.err = err,
		.tx_len = m_mock.tx_len,
	};
}

void hio_cloud_spool_tx_disconnected(const void *owner)
{
	g_stub.tx_disconnected_calls++;
	g_stub.tx_owner = owner;
}

int hio_spool_count(int *count)
{
	*count = g_stub.count;

	return g_stub.count_ret;
}

int hio_spool_get_size(void)
{
	return g_stub.size;
}

/* The other dependencies of hio_cloud_atci.c and hio_cloud_shell.c */

int hio_cloud_get_config_hash(uint64_t *hash)
{
	*hash = 0;

	return 0;
}

int hio_cloud_get_session_config_hash(uint64_t *hash)
{
	ARG_UNUSED(hash);

	return -ENODATA;
}

int hio_cloud_is_initialized(bool *initialized)
{
	*initialized = false;

	return 0;
}

int hio_cloud_get_last_seen_ts(int64_t *ts)
{
	*ts = 0;

	return 0;
}

int hio_cloud_get_dfu_status(struct hio_cloud_dfu_status *status)
{
	memset(status, 0, sizeof(*status));

	return 0;
}

int hio_cloud_firmware_update(const char *firmwareId)
{
	ARG_UNUSED(firmwareId);

	return -ENOTSUP;
}

int hio_cloud_poll_immediately(void)
{
	return -ENOTSUP;
}

static const struct hio_cloud_backend m_backend;

const struct hio_cloud_backend *hio_cloud_backend_get(void)
{
	return &m_backend;
}

int hio_config_shell_cmd(const struct shell *shell, size_t argc, char **argv)
{
	ARG_UNUSED(shell);
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return -ENOTSUP;
}
