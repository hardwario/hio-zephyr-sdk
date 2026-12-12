/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#ifndef TEST_HIO_CLOUD_FAKE_SPOOL_H_
#define TEST_HIO_CLOUD_FAKE_SPOOL_H_

/* RAM fake of the hio_spool library (include/hio/hio_spool.h), with the contract
 * of the real one: oldest first, identifiers from 1 that never come back (so a
 * new one is above every one listed, as hio_spool_list_after() promises), load
 * appends to the buffer, -ENOSPC at size 0, -EAGAIN from save without a valid
 * RTC, drop-oldest / drop-new when full, clear_keep. Calls are serialized by a
 * mutex, as in the library, except hio_spool_get_size(). Only with TEST_SPOOL. */

/* HIO includes */
#include <hio/hio_spool.h>

/* Standard includes */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Storage capacity in messages: a save into a full storage drops the oldest
 * message (drop-oldest) or fails with -ENOSPC (drop-new), as the library does
 * when the file system is full */
#define FAKE_SPOOL_SLOTS     8
/* Message bytes kept per slot; a longer message keeps only its length and CRC32
 * and its load fails with -EIO */
#define FAKE_SPOOL_SLOT_SIZE 4100
#define FAKE_SPOOL_LOG_MAX   64
/* stored_at of a save unless the test sets g_fake_spool.save_ts */
#define FAKE_SPOOL_TS        1763461760
/* What an injected error of list_after leaves in ids[0], as a walk that fails
 * halfway may: no message has it */
#define FAKE_SPOOL_ID_JUNK   0xdeadbeefULL

/* The functions of the library, for counters and error injection */
enum fake_spool_fn {
	FAKE_SPOOL_SAVE,
	FAKE_SPOOL_PEEK,
	FAKE_SPOOL_READ_AFTER,
	FAKE_SPOOL_LIST_AFTER,
	FAKE_SPOOL_LOAD,
	FAKE_SPOOL_OPEN,
	FAKE_SPOOL_MSG_READ,
	FAKE_SPOOL_POP,
	FAKE_SPOOL_DELETE,
	FAKE_SPOOL_COUNT,
	FAKE_SPOOL_CLEAR,
	FAKE_SPOOL_CLEAR_KEEP,
	FAKE_SPOOL_PRELOAD,
	FAKE_SPOOL_MARK_SET,
	FAKE_SPOOL_MARK_GET,
	FAKE_SPOOL_MARK_CLEAR,
	FAKE_SPOOL_GET_SIZE,
	FAKE_SPOOL_FN_COUNT,
};

struct fake_spool {
	/* Set by the tests (cleared by fake_spool_reset()) */
	int size;        /* hio_spool_get_size(); 0 disables the spool, -1 no count limit */
	bool drop_new;   /* `on-full` drop-new instead of drop-oldest */
	bool rtc_unset;  /* Every save fails with -EAGAIN, as before 2020-01-01 */
	int64_t save_ts; /* stored_at of the next saves [s] */
	/* Called at the end of each save, in the saving thread and outside the
	 * mutex of the fake (e.g. to sleep while the caller holds its locks) */
	void (*save_hook)(void);
	/* Called at the start of each load, open_msg and delete with its
	 * identifier, of each list_after with its bound (0 for none), of each
	 * mark_set with its first identifier and of each mark_clear with 0, in
	 * the calling thread and outside the mutex of the fake (it may sleep);
	 * a nonzero return fails the call with it, changing nothing (but
	 * ids[0] of list_after, see FAKE_SPOOL_ID_JUNK) */
	int (*id_hook)(enum fake_spool_fn fn, hio_spool_id id);
	/* The msg_read call (1-based, as counted in calls[]) that fails with
	 * late_err after its first chunk went to the callback, 0 for none */
	int late_read;
	int late_err;
	/* The next mark_set stores the record, then fails with this (an error
	 * after the commit of the file); 0 for none, cleared by that call */
	int mark_set_stored_err;

	/* Recorded: calls of each function, also the failed ones */
	int calls[FAKE_SPOOL_FN_COUNT];
	/* Order of the calls, one letter each (hio_spool_get_size() is not logged):
	 * S save, P peek, R read_after, A list_after, L load, U open_msg,
	 * M msg_read, O pop, D delete, N count, C clear, K clear_keep,
	 * I preload, W mark_set, G mark_get, X mark_clear */
	char log[FAKE_SPOOL_LOG_MAX + 1];
	/* `max` of the last list_after */
	size_t list_max;

	/* The commit record (hio_spool_mark_*()); a test may set it */
	struct {
		bool set;
		hio_spool_id from;
		hio_spool_id to;
		uint32_t count;
	} mark;
};

extern struct fake_spool g_fake_spool;

/* A stored message, see fake_spool_msg() */
struct fake_spool_msg {
	hio_spool_id id;
	size_t len;
	uint32_t crc; /* CRC32 (IEEE) of the whole message */
	int64_t stored_at;
};

/* Empties the spool and clears the settings, counters, log and injected errors.
 * Identifiers keep growing (an identifier never comes back). */
void fake_spool_reset(void);

/* The next call of @p fn fails with @p err (once); nothing is changed by it.
 * pop sets *id to the oldest message (0 when empty), as the library does;
 * list_after writes FAKE_SPOOL_ID_JUNK into ids[0]. */
void fake_spool_fail_next(enum fake_spool_fn fn, int err);

/* Stores a message behind the API (no counter, no log, no limits but the
 * slots); @p len 0 gives an empty message (-ENODATA on load) */
int fake_spool_add(const void *buf, size_t len, int64_t stored_at, hio_spool_id *id);

/* Number of stored messages */
int fake_spool_stored(void);

/* The @p index-th stored message, oldest first; NULL past the last one */
const struct fake_spool_msg *fake_spool_msg(int index);

/* Whether the message @p id is stored */
bool fake_spool_has(hio_spool_id id);

/* Calls of hio_spool_preload() by the init work of hio_cloud_init(), taken by
 * test_main() (src/main.c) */
extern int g_fake_spool_preload_at_init;

/* Calls of the library but hio_spool_msg_read() from the callback of
 * hio_spool_open_msg(), which the library forbids: each fails with -EBUSY
 * (changing nothing) and counts here. Not cleared by fake_spool_reset(). */
extern int g_fake_spool_in_open;

#endif /* TEST_HIO_CLOUD_FAKE_SPOOL_H_ */
