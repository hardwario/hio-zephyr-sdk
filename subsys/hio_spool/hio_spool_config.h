/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#ifndef HIO_SUBSYS_HIO_SPOOL_CONFIG_H_
#define HIO_SUBSYS_HIO_SPOOL_CONFIG_H_

#ifdef __cplusplus
extern "C" {
#endif

enum hio_spool_on_full {
	HIO_SPOOL_ON_FULL_DROP_OLDEST = 0,
	HIO_SPOOL_ON_FULL_DROP_NEW = 1,
};

struct hio_spool_config {
	/* Maximum number of stored messages, 0 = disabled, -1 = as many as the
	 * storage holds */
	int size;
	enum hio_spool_on_full on_full;
};

extern struct hio_spool_config g_hio_spool_config;

#ifdef __cplusplus
}
#endif

#endif /* HIO_SUBSYS_HIO_SPOOL_CONFIG_H_ */
