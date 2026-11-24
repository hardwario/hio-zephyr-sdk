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
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Storage backend of the spool. Exactly one implementation is compiled in
 * (HIO_SPOOL_BACKEND choice). The front-end (hio_spool.c) checks the
 * arguments, applies the size limit and calls these with its mutex held.
 * Return values as the public API.
 */

/* Stored messages, found by one pass over the storage */
struct hio_spool_backend_scan {
	int count;
	/* Valid when count > 0 */
	hio_spool_id oldest;
	hio_spool_id newest;
};

int hio_spool_backend_scan(struct hio_spool_backend_scan *scan);

/* Store a message under a new identifier chosen by the backend, greater than
 * `newest` (NULL when the spool is empty) */
int hio_spool_backend_save(const void *buf, size_t len, const hio_spool_id *newest,
			   hio_spool_id *id);
int hio_spool_backend_load(hio_spool_id id, struct hio_buf *buf);
int hio_spool_backend_delete(hio_spool_id id);
int hio_spool_backend_clear(void);

#ifdef __cplusplus
}
#endif

#endif /* HIO_SUBSYS_HIO_SPOOL_BACKEND_H_ */
