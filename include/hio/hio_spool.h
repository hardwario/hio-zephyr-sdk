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
 * number of stored messages is the `size` item of the `spool` config module:
 * 0 disables the spool, -1 stores as many messages as the storage holds.
 *
 * With -1, or a `size` above what the storage holds, the spool can fill the
 * whole file system: other files on it then get -ENOSPC. The cost of some
 * calls grows with the number of stored messages, as they read the spool
 * directory: hio_spool_read_after() and hio_spool_list_after() (so the export
 * of all messages one by one grows with their square) and the first call that
 * needs the state of the storage (see hio_spool_preload()). A call on the
 * message of an identifier looks it up, reading the directory up to it
 * (LittleFS on SPI NOR flash with 4 KiB blocks: about 40 ms plus 0.5 ms per
 * message before it); hio_spool_open_msg() looks it up once for any number of
 * reads. With the LittleFS backend, the build fails when
 * CONFIG_HIO_SPOOL_DEFAULT_SIZE messages of one block each do not fit the
 * partition (see the Kconfig help).
 *
 * With CONFIG_HIO_CLOUD_SPOOL, modify the spool only through hio_cloud_spool_*
 * (see hio_cloud.h): the cloud keeps the state of the messages it sends.
 *
 * The spool directory belongs to the library: it keeps the number of stored
 * messages and the oldest one in RAM, so a change made behind its back (e.g.
 * with the file system shell) shows only after a call fails on it, or a walk
 * finds what the state in RAM does not explain (such as a listing that reaches
 * a file with a higher identifier) - e.g. hio_spool_peek() gives a message
 * deleted that way until hio_spool_load() of it fails with -ENOENT. After any
 * storage error the next call reads the storage again; -ENOENT that the state
 * in RAM explains (no message counted, an identifier older than the oldest
 * message, e.g. one a save dropped, or one of the last 4 messages deleted out
 * of order through the library) and an error of a callback
 * (hio_spool_load_cb(), hio_spool_open_msg()) are none.
 *
 * Stack of the calling thread (static worst case of the call graph on an
 * nRF9151 build with LittleFS on SPI NOR flash, LittleFS compaction and the
 * driver paths included, logging on): about 3.6 KiB for hio_spool_save(),
 * 3.3 KiB for hio_spool_clear(), 2.9 KiB for hio_spool_load() and
 * hio_spool_open_msg() (2.2 KiB and the frames of the callback for
 * hio_spool_msg_read() in it), 2.7 KiB for hio_spool_delete() and 2.1 KiB for
 * hio_spool_peek() / hio_spool_count() /
 * hio_spool_preload() / hio_spool_list_after().
 */

/**
 * @brief Message identifier, opaque to the caller.
 *
 * Identifiers grow with every save, so the oldest message has the lowest one
 * (LittleFS backend: UTC time of the save in milliseconds, kept monotonic when
 * the clock steps back): a new message gets an identifier above every one
 * stored or listed (hio_spool_list_after()) since the boot, also after a
 * clear. Such an identifier does not come back; one from before the boot may,
 * when its message was gone before the spool read its state (deleted, or
 * cleared after the boot) and the clock is at or before the time of that save.
 */
typedef uint64_t hio_spool_id;

/**
 * @brief Callback receiving a message in chunks, see hio_spool_load_cb().
 *
 * @return 0 to continue, a negative error code to stop the reading (returned
 *         by hio_spool_load_cb() or hio_spool_msg_read()).
 */
typedef int (*hio_spool_chunk_cb)(const void *data, size_t len, void *user_data);

/**
 * @brief Store one message.
 *
 * The message is refused while the RTC is not set (before 2020-01-01), so
 * that every stored message carries a valid time (hio_spool_get_stored_at());
 * a refused save drops nothing.
 *
 * When the spool holds `size` messages, the `on-full` config item decides:
 * `drop-oldest` drops the oldest message(s) to make room, `drop-new` refuses
 * the new one; with `size` -1 only the storage limits the spool. When the
 * storage itself is full, `drop-oldest` drops the oldest message and retries,
 * up to 8 times; it stops early when the spool is empty or when the save fails
 * again after a drop that freed no storage (e.g. small messages LittleFS keeps
 * in the directory metadata, or the storage filled by other files), and
 * `drop-new` refuses the new message. A failed save leaves nothing behind,
 * unless the removal of the partial message fails too (-EIO).
 *
 * @param buf Message data.
 * @param len Message length (> 0).
 * @param id  Identifier of the stored message (may be NULL).
 *
 * @retval 0 on success.
 * @retval -EINVAL @p buf is NULL or @p len is 0.
 * @retval -EAGAIN the RTC is not set (time before 2020-01-01).
 * @retval -ENOSPC the spool is disabled (size 0), the spool is full and
 *                 `on-full` is `drop-new`, or the storage is full (also after
 *                 the drops).
 * @retval -EEXIST the new identifier is taken (internal inconsistency: the
 *                 storage changed behind the spool).
 * @retval -EIO storage error, also a partial message that could not be
 *              removed (it stays stored, see hio_spool_load()).
 * @retval <0 other error, e.g. from hio_rtc_get_ts().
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
 * @brief Get the identifier of the oldest message newer than @p after.
 *
 * @p after is only a bound: it does not need to name a stored message (0
 * gives the oldest one). Reads the storage from the oldest message up to the
 * result (LittleFS: the directory entries up to it), so the call costs more
 * the newer @p after is.
 *
 * When the cached state is valid, an @p after at or past the newest known
 * identifier (or an empty spool) answers -ENOENT from RAM without touching
 * the storage. A file with a higher identifier added behind the spool (e.g.
 * by the fs shell) shows only after an error invalidates the cache, or after a
 * call with a lower bound finds it (which invalidates the cache too).
 *
 * @retval 0 on success.
 * @retval -ENOENT no message newer than @p after.
 * @retval <0 other error.
 */
int hio_spool_read_after(hio_spool_id after, hio_spool_id *id);

/**
 * @brief Get the identifiers of up to @p max oldest messages newer than
 *        @p after.
 *
 * As hio_spool_read_after() (the same bound, the same -ENOENT from RAM), but
 * up to @p max identifiers, oldest first, for one read of the storage up to
 * the last one listed; NULL @p after lists from the oldest one. Fewer than
 * @p max: no newer message at the time of the call.
 *
 * A message listed may be gone before the caller gets to it (e.g. sent and
 * deleted): its hio_spool_load() gives -ENOENT.
 *
 * Listed identifiers bound the new ones (see hio_spool_id), so the caller may
 * go on with them later: the messages after @p after up to the last one
 * listed are those listed, less the ones deleted since (a file added behind
 * the spool aside).
 *
 * @param after Bound, NULL for none; may point into @p ids (e.g. the last
 *              identifier of the previous call).
 * @param ids   Identifiers, oldest first.
 * @param max   Size of @p ids (> 0).
 * @param n     Number of identifiers in @p ids (1 to @p max), 0 on error.
 *
 * @retval 0 on success.
 * @retval -EINVAL @p ids or @p n is NULL, or @p max is 0.
 * @retval -ENOENT no message newer than @p after.
 * @retval <0 other error.
 */
int hio_spool_list_after(const hio_spool_id *after, hio_spool_id *ids, size_t max, size_t *n);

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
 * @brief Read the message @p id in chunks of at most 128 bytes.
 *
 * The callback runs with the library mutex held and must not call any
 * hio_spool function. A negative value from the callback stops the reading.
 *
 * @retval 0 on success.
 * @retval -ENOENT no message @p id.
 * @retval -ENODATA the message is empty.
 * @retval <0 the error of the callback or other error.
 */
int hio_spool_load_cb(hio_spool_id id, hio_spool_chunk_cb cb, void *user_data);

/**
 * @brief A message open in the callback of hio_spool_open_msg(), valid only
 *        there.
 */
struct hio_spool_msg;

/**
 * @brief Callback of hio_spool_open_msg() with the message open.
 *
 * @param msg       The message, for hio_spool_msg_read() in this call.
 * @param stored_at UTC time of the save [s], as hio_spool_get_stored_at().
 *
 * @return 0 or a negative error code, returned by hio_spool_open_msg().
 */
typedef int (*hio_spool_open_msg_cb)(struct hio_spool_msg *msg, int64_t stored_at,
				     void *user_data);

/**
 * @brief Open the message @p id and call @p cb with it.
 *
 * Looks the message up once (see the cost of a lookup above) for any number
 * of reads with hio_spool_msg_read() in @p cb. @p cb runs with the library
 * mutex held and must not call any other hio_spool function: an open from it
 * fails with -EBUSY (and an __ASSERT()).
 *
 * @retval 0       or the value of @p cb.
 * @retval -EINVAL @p cb is NULL.
 * @retval -ENOENT no message @p id (@p cb not called).
 * @retval -EBUSY  called from the callback of another open (@p cb not
 *                 called).
 * @retval <0      other error (@p cb not called when the open failed).
 */
int hio_spool_open_msg(hio_spool_id id, hio_spool_open_msg_cb cb, void *user_data);

/**
 * @brief Read the open message @p msg from its start, as hio_spool_load_cb().
 *
 * Call it from the callback of hio_spool_open_msg() itself: another thread
 * waits for the end of the callback (which must not wait for it) and then
 * gets -EINVAL.
 *
 * @retval 0        on success.
 * @retval -EINVAL  @p cb is NULL, or @p msg is not the message open in a
 *                  running callback (an __ASSERT() unless it is NULL).
 * @retval -ENODATA the message is empty (@p cb not called).
 * @retval <0       the error of @p cb or other error.
 */
int hio_spool_msg_read(struct hio_spool_msg *msg, hio_spool_chunk_cb cb, void *user_data);

/**
 * @brief Append the oldest message to @p buf and delete it, atomically.
 *
 * @p buf as with hio_spool_load(). On any error but -ENOENT, @p id holds the
 * oldest message, which stays stored (0 when the storage could not be read),
 * and @p buf is as before the call (also when the delete fails after a
 * successful load).
 *
 * @retval 0 on success.
 * @retval -ENOENT the spool is empty.
 * @retval -ENODATA the oldest message is empty.
 * @retval -EFBIG the oldest message does not fit the buffer.
 * @retval <0 other error.
 */
int hio_spool_pop(struct hio_buf *buf, hio_spool_id *id);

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
 *
 * Same as hio_spool_clear_keep(NULL).
 */
int hio_spool_clear(void);

/**
 * @brief Delete all stored messages except @p keep.
 *
 * One pass over the storage; foreign files in the spool directory are
 * deleted as well.
 *
 * @param keep Identifier of the message to keep (NULL = none; a missing
 *             message keeps nothing).
 */
int hio_spool_clear_keep(const hio_spool_id *keep);

/**
 * @brief Get the time of the save of the message @p id.
 *
 * @param stored_at UTC time of the save [s]; later than the real one when the
 *                  clock stepped back after an earlier save (identifiers keep
 *                  growing).
 *
 * @retval 0 on success.
 * @retval -ENOENT no message @p id.
 * @retval <0 other error.
 */
int hio_spool_get_stored_at(hio_spool_id id, int64_t *stored_at);

/**
 * @brief Read the state of the spool into RAM ahead of its first use.
 *
 * The first call that needs the number of messages, the oldest or the newest
 * one reads the whole spool directory (LittleFS on SPI NOR flash: about 20 ms
 * per message with 4 KiB blocks). Call this once at startup from a thread that
 * has the stack of the spool calls (see the stack note above), e.g. at the
 * start of the cloud thread, so that the first save does not pay it; not from
 * the system workqueue, which it would block. Does nothing when the state is
 * in RAM already.
 *
 * @retval 0 on success.
 * @retval <0 storage error.
 */
int hio_spool_preload(void);

/*
 * Commit record: one persistent record of a range of messages to delete, for
 * a delete that must finish after a reset (the export transaction of the
 * cloud). The record does not touch the messages, their state in RAM or the
 * `size` item: it works also with the spool disabled, and hio_spool_clear()
 * leaves it.
 *
 * LittleFS backend: the file CONFIG_HIO_SPOOL_LITTLEFS_DIR ".mark", next to the
 * spool directory. The first call of any hio_spool_mark_*() creates it, then
 * it is only rewritten in place at the same size (32 B with a CRC, inline in
 * the directory metadata while the inline limit of LittleFS, by default its
 * cache size, is at least that), so a rewrite needs no free block: call
 * hio_spool_mark_get() at startup and hio_spool_mark_set() works also on a
 * full file system.
 *
 * A set or a clear that fails, or is cut by a reset, leaves the previous
 * record or the new one, never a mix of them: LittleFS commits the new content
 * atomically when the file is closed (and a mix would fail the CRC and read as
 * no record). After an error, read the record again with hio_spool_mark_get()
 * to know which.
 */

/**
 * @brief Store the commit record (@p from, @p to, @p count).
 *
 * Replaces any record. Returns only after the record is committed to the
 * storage.
 *
 * @param from  First identifier of the range.
 * @param to    Last identifier of the range (>= @p from, not 0).
 * @param count Number of messages in the range, as the caller counts them.
 *
 * @retval 0 on success: the record is in the storage.
 * @retval -EINVAL @p from > @p to, or both 0 (the empty record).
 * @retval <0 storage error: the previous record or the new one (see above).
 */
int hio_spool_mark_set(hio_spool_id from, hio_spool_id to, uint32_t count);

/**
 * @brief Get the commit record.
 *
 * Creates the empty record when there is none in the storage (see above).
 *
 * @retval 0 on success.
 * @retval -EINVAL an argument is NULL.
 * @retval -ENOENT no record: empty (hio_spool_mark_clear()), missing (and
 *                 created now), or not valid (short, of another format or
 *                 version, CRC mismatch).
 * @retval -ENODEV no file system at the path (e.g. not mounted).
 * @retval <0 other storage error, also of the create of a missing record:
 *            nothing known about the record.
 */
int hio_spool_mark_get(hio_spool_id *from, hio_spool_id *to, uint32_t *count);

/**
 * @brief Clear the commit record: rewrite it as empty (0, 0).
 *
 * Writes (a commit of the file system metadata) also when the record is empty
 * already: clear only a record known to be set.
 *
 * @retval 0 on success.
 * @retval <0 storage error: the previous record or the empty one (see above).
 */
int hio_spool_mark_clear(void);

/**
 * @brief Get the configured maximum number of stored messages.
 *
 * Does not take the library mutex.
 *
 * @return The `size` config item: 0 means the spool is disabled, -1 as many
 *         messages as the storage holds.
 */
int hio_spool_get_size(void);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* HIO_INCLUDE_HIO_SPOOL_H_ */
