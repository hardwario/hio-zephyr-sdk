/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#ifndef HIO_SUBSYS_HIO_SPOOL_BACKEND_H_
#define HIO_SUBSYS_HIO_SPOOL_BACKEND_H_

/* HIO includes */
#include <hio/hio_buf.h>
#include <hio/hio_spool.h>

/* Standard includes */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Storage backend of the spool. Exactly one implementation is compiled in
 * (HIO_SPOOL_BACKEND choice). The front-end (hio_spool.c) checks the
 * arguments, applies the size limit and calls these with its mutex held.
 * Return values as the public API.
 */

/* Stored messages, found by one pass over the whole storage */
struct hio_spool_backend_scan {
	int count;
	/* Valid when count > 0 */
	hio_spool_id oldest;
	hio_spool_id newest;
};

int hio_spool_backend_scan(struct hio_spool_backend_scan *scan);

/* Up to `max` (> 0) oldest messages newer than `after` (any value, NULL:
 * from the oldest one), oldest first; -ENOENT when there is none. `*n` is set
 * only on success. Reads the storage only up to the last message listed, not
 * past it. */
int hio_spool_backend_list(const hio_spool_id *after, hio_spool_id *ids, size_t max, size_t *n);

/* Store a message under a new identifier chosen by the backend from the UTC
 * time `ts` [s] (valid), greater than `newest` (NULL: no bound). -ENOSPC
 * only when the failed save left nothing behind. */
int hio_spool_backend_save(const void *buf, size_t len, int64_t ts, const hio_spool_id *newest,
			   hio_spool_id *id);
int hio_spool_backend_load(hio_spool_id id, struct hio_buf *buf);
int hio_spool_backend_load_cb(hio_spool_id id, hio_spool_chunk_cb cb, void *user_data);
int hio_spool_backend_stored_at(hio_spool_id id, int64_t *stored_at);

/* The message open between hio_spool_backend_open() and _close(), one at a
 * time (the front-end mutex is held throughout). _read_cb() reads it from its
 * start each time; -ENODATA when it is empty. Nothing is open after a failed
 * _open(). */
int hio_spool_backend_open(hio_spool_id id, int64_t *stored_at);
int hio_spool_backend_read_cb(hio_spool_chunk_cb cb, void *user_data);
void hio_spool_backend_close(void);
int hio_spool_backend_delete(hio_spool_id id);

/* Delete everything in the storage of the spool except the message `keep`
 * (NULL = none); `kept` tells whether the message `keep` is stored */
int hio_spool_backend_clear(const hio_spool_id *keep, bool *kept);

/* Free storage in units of the backend (LittleFS: blocks); a drop that does
 * not raise it cannot make room for a message */
int hio_spool_backend_get_free(uint64_t *free_units);

/* The commit record (hio_spool_mark_*()), apart from the messages */
struct hio_spool_backend_mark {
	hio_spool_id from;
	hio_spool_id to;
	uint32_t count;
};

/* Read the record; -ENOENT when the storage holds none or one not valid. A
 * missing record is created (empty) on the way, so that the next write only
 * rewrites it; when that fails, its error (-ENODEV for no storage at all). */
int hio_spool_backend_mark_read(struct hio_spool_backend_mark *mark);

/* Write the record; 0 only once it is committed to the storage. On error the
 * storage holds the previous record or the new one. */
int hio_spool_backend_mark_write(const struct hio_spool_backend_mark *mark);

#ifdef __cplusplus
}
#endif

#endif /* HIO_SUBSYS_HIO_SPOOL_BACKEND_H_ */
