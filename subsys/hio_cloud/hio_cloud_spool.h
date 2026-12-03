/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#ifndef HIO_SUBSYS_HIO_CLOUD_SPOOL_H_
#define HIO_SUBSYS_HIO_CLOUD_SPOOL_H_

/* Spool state of the cloud (CONFIG_HIO_CLOUD_SPOOL): the spool lock and the
 * identifiers of the messages the cloud is sending */

/* HIO includes */
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/kernel.h>

/* Standard includes */
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Takes the spool lock, which serializes the spool operations of the cloud
 * and the state below. Held only briefly (a save, the pick and the load of a
 * message, a delete), never across a transfer. Lock order: the cloud lock
 * (m_lock), the spool lock, the mutex of the hio_spool library.
 *
 * @retval 0       The lock is held.
 * @retval -EAGAIN Not acquired within @p timeout. */
int hio_cloud_spool_lock(k_timeout_t timeout);

void hio_cloud_spool_unlock(void);

/* The message whose transfer runs now: set before the transfer, cleared after
 * its delete or its failure. NULL clears. The spool lock must be held. */
void hio_cloud_spool_set_inflight(const hio_spool_id *id);

/* Whether a message is in flight; its identifier into @p id (may be NULL),
 * which is left untouched when none is. The spool lock must be held. */
bool hio_cloud_spool_get_inflight(hio_spool_id *id);

/* The message sent but not deleted (its delete failed after the transfer
 * succeeded): the next drain only retries its delete and the export treats it
 * as in flight. NULL clears. The spool lock must be held. */
void hio_cloud_spool_set_sent(const hio_spool_id *id);

/* Whether a message is sent and not deleted; its identifier into @p id (may be
 * NULL), which is left untouched when none is. The spool lock must be held. */
bool hio_cloud_spool_get_sent(hio_spool_id *id);

#ifdef __cplusplus
}
#endif

#endif /* HIO_SUBSYS_HIO_CLOUD_SPOOL_H_ */
