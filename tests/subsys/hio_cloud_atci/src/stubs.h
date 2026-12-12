/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#ifndef TESTS_SUBSYS_HIO_CLOUD_ATCI_STUBS_H_
#define TESTS_SUBSYS_HIO_CLOUD_ATCI_STUBS_H_

#include "hio_cloud_spool.h"

/* HIO includes */
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/kernel.h>

/* Standard includes */
#include <stdbool.h>

/* Export line of the test vector (one piece of 64 characters) */
#define STUB_LINE_VECTOR "0180b0000100000000691c4a800102030405060708a101025c2d4ffbec07c65d"

/* Identifier of the message of the test vector (stored_at 1763461760) */
#define STUB_ID_VECTOR 1763461760000ULL

/* Messages of the stubbed hio_cloud_spool_read_page() */
#define STUB_PAGE_MAX 4

/* A call of the stubbed hio_cloud_spool_tx_exported() */
struct stub_tx_exported {
	const void *owner;
	bool after_set;
	hio_spool_id after;
	hio_spool_id id;
	int err;
	/* Calls of the page callbacks before it: the line closed before it */
	size_t tx_len;
};

/* One message of the stubbed page */
struct stub_page_msg {
	hio_spool_id id;
	/* Line in pieces of 64 characters, NULL for none (*id is set before it) */
	const char *line;
	/* Only this many pieces (0: the whole line) */
	int pieces;
	/* 0 for a line, else the error of its end callback (a marker), or with
	 * fatal the error ending the page */
	int err;
	bool fatal;
};

/* Behaviour and record of the stubbed export functions (hio_cloud_spool_*)
 * and of hio_spool_count() / hio_spool_get_size() */
struct stub_spool {
	/* Result of the export function called */
	int ret;
	/* Whether it sets *id (as the real one does once a message is picked),
	 * before the first piece of the line */
	bool set_id;
	hio_spool_id id;
	/* Line passed to the callback in pieces of 64 characters, NULL for none */
	const char *line;
	/* Only this many pieces, then ret (0: the whole line) */
	int pieces;
	/* Called before each piece with its index */
	void (*hook)(int piece);
	/* hio_cloud_spool_read_page(): these messages, then ret */
	struct stub_page_msg page[STUB_PAGE_MAX];
	int page_len;

	/* hio_spool_count() and hio_spool_get_size() */
	int count_ret;
	int count;
	int size;

	/* Record */
	int read_calls;
	int pop_calls;
	int delete_calls;
	int clear_calls;
	int fake_calls;
	int page_calls;
	bool after_set;
	hio_spool_id after;
	hio_spool_id delete_id;
	int fake_count;
	int page_count;
	/* The lock timeout */
	k_timeout_t timeout;
	k_timeout_t page_time;
	int cb_ret;

	/* The export transaction (hio_cloud_spool_tx_*()): the result of begin
	 * and rollback, and the state and result of hio_cloud_spool_tx_get() */
	int tx_ret;
	enum hio_cloud_spool_tx tx_state;
	int tx_result;
	/* Record: the calls and the owner of the last one */
	int tx_begin_calls;
	int tx_rollback_calls;
	int tx_touch_calls;
	/* page_calls at the last hio_cloud_spool_tx_touch() */
	int tx_touch_page_calls;
	int tx_disconnected_calls;
	/* hio_cloud_spool_tx_commit(): its result; hio_cloud_spool_tx_run():
	 * its calls, the thread and the output before it, and the progress it
	 * reports through hio_cloud_spool_tx_notify() (deleted of total, every
	 * step but the last one, which ends with run_err) */
	int tx_commit_ret;
	int tx_commit_calls;
	int tx_run_calls;
	k_tid_t tx_run_thread;
	size_t tx_run_tx_len;
	int tx_run_steps;
	uint32_t tx_run_total;
	int tx_run_err;
	/* hio_cloud_spool_tx_commit() takes the deferred function of the
	 * command first (so that the handler cannot); its runs */
	bool tx_commit_defer;
	int tx_commit_defer_runs;
	/* hio_cloud_spool_tx_failed(): its calls and the last error */
	int tx_failed_calls;
	int tx_failed_err;
	const void *tx_owner;
	struct stub_tx_exported tx_exported[STUB_PAGE_MAX];
	int tx_exported_calls;
};

extern struct stub_spool g_stub;

void stub_reset(void);

/* Appends a message to the stubbed page, see struct stub_page_msg */
void stub_page_add(hio_spool_id id, const char *line, int err, bool fatal);

#endif /* TESTS_SUBSYS_HIO_CLOUD_ATCI_STUBS_H_ */
