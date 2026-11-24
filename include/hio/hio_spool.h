/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#ifndef HIO_INCLUDE_HIO_SPOOL_H_
#define HIO_INCLUDE_HIO_SPOOL_H_

/* HIO includes */
#include <hio/hio_buf.h>

/* Standard includes */
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @addtogroup hio_spool hio_spool
 * @{
 */

/*
 * Persistent queue of outgoing messages. One global instance; every function
 * except hio_spool_get_size() is serialized by the library mutex. The maximum
 * number of stored messages is the `size` item of the `spool` config module.
 *
 * Stack of the calling thread (static worst case of the call graph on an
 * nRF9151 build with LittleFS on SPI NOR flash, LittleFS compaction and the
 * driver paths included, logging on): about 3.6 KiB for hio_spool_save(),
 * 3.3 KiB for hio_spool_clear(), 3.1 KiB for hio_spool_load(), 2.7 KiB for
 * hio_spool_delete() and 2.1 KiB for hio_spool_peek() / hio_spool_count().
 */

/**
 * @brief Message identifier, opaque to the caller.
 *
 * Identifiers grow with every save, so the oldest message has the lowest one
 * (LittleFS backend: UTC time of the save in milliseconds, kept monotonic when
 * the clock steps back).
 */
typedef uint64_t hio_spool_id;

/**
 * @brief Store one message.
 *
 * When the spool is full, the oldest message(s) are dropped to make room. A
 * failed save leaves nothing behind, unless the removal of the partial message
 * fails too (-EIO).
 *
 * @param buf Message data.
 * @param len Message length (> 0).
 * @param id  Identifier of the stored message (may be NULL).
 *
 * @retval 0 on success.
 * @retval -EINVAL @p buf is NULL or @p len is 0.
 * @retval -ENOSPC the spool is disabled (size 0) or the storage is full.
 * @retval -EEXIST the new identifier is taken (internal inconsistency: the
 *                 storage changed behind the spool).
 * @retval -EIO storage error, also a partial message that could not be
 *              removed (it stays stored, see hio_spool_load()).
 * @retval <0 other error.
 */
int hio_spool_save(const void *buf, size_t len, hio_spool_id *id);

/**
 * @brief Get the identifier of the oldest message.
 *
 * @retval 0 on success.
 * @retval -ENOENT the spool is empty.
 * @retval <0 other error.
 */
int hio_spool_peek(hio_spool_id *id);

/**
 * @brief Append the message @p id at the current position of @p buf.
 *
 * The buffer is not reset (the caller may pre-fill it) and it is left
 * untouched on error.
 *
 * @retval 0 on success.
 * @retval -ENOENT no message @p id (also for an identifier the spool never
 *                 gives out).
 * @retval -ENODATA the message is empty.
 * @retval -EFBIG the message does not fit the buffer.
 * @retval <0 other error.
 */
int hio_spool_load(hio_spool_id id, struct hio_buf *buf);

/**
 * @brief Delete the message @p id.
 *
 * @retval 0 on success.
 * @retval -ENOENT no message @p id.
 * @retval <0 other error.
 */
int hio_spool_delete(hio_spool_id id);

/**
 * @brief Get the number of stored messages.
 */
int hio_spool_count(int *count);

/**
 * @brief Delete all stored messages.
 */
int hio_spool_clear(void);

/**
 * @brief Get the configured maximum number of stored messages.
 *
 * Does not take the library mutex.
 *
 * @return The `size` config item; 0 means the spool is disabled.
 */
int hio_spool_get_size(void);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* HIO_INCLUDE_HIO_SPOOL_H_ */
