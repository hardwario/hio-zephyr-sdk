/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#include "stubs.h"

#include "hio_cloud_backend.h"
#include "hio_cloud_spool.h"

/* HIO includes */
#include <hio/hio_cloud.h>
#include <hio/hio_config.h>
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/util.h>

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

/* Mirrors the export functions: *id once a message is picked, then the line
 * in pieces of at most 64 characters, stopping at an error of the callback */
static int stub_export(hio_spool_id *id, hio_cloud_spool_line_cb cb, void *user_data)
{
	if (g_stub.set_id) {
		*id = g_stub.id;
	}

	if (g_stub.line) {
		size_t len = strlen(g_stub.line);
		int n = 0;

		for (size_t off = 0; off < len; off += 64, n++) {
			char piece[64 + 1];
			size_t piece_len = MIN(64, len - off);

			if (g_stub.pieces && n == g_stub.pieces) {
				return g_stub.ret;
			}

			if (g_stub.hook) {
				g_stub.hook(n);
			}

			memcpy(piece, &g_stub.line[off], piece_len);
			piece[piece_len] = '\0';

			int ret = cb(piece, user_data);
			if (ret) {
				g_stub.cb_ret = ret;
				return ret;
			}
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
