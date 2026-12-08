/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#ifndef HIO_SUBSYS_HIO_CLOUD_SPOOL_H_
#define HIO_SUBSYS_HIO_CLOUD_SPOOL_H_

/* Spool state of the cloud (CONFIG_HIO_CLOUD_SPOOL): the spool lock, the
 * identifiers of the messages the cloud is sending, and the export line */

/* HIO includes */
#include <hio/hio_cloud.h>
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/kernel.h>

/* Standard includes */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Longest wait of the AT$SPOOL and `cloud spool` commands for the spool lock:
 * a save of the cloud can hold it for seconds (LittleFS on SPI NOR flash:
 * 0.35 to 3 s, peaks of about 18 s when the lookahead is refilled). */
#define HIO_CLOUD_SPOOL_CMD_LOCK_TIMEOUT K_SECONDS(30)

/* Smallest stack [B] of a thread running the AT$SPOOL and `cloud spool`
 * commands (the ATCI thread, the thread of a shell backend), which make the
 * spool calls in that thread. The deepest one is hio_spool_save() of `fake`,
 * about 3.6 KiB (static worst case, see hio_spool.h); the export needs
 * hio_spool_load() (about 3.1 KiB) plus its line (hash, hex buffer, the line
 * callback and the output of the ATCI or the shell). The rest, about 0.4 KiB,
 * is for the frames of the command and of the ATCI or shell core. */
#define HIO_CLOUD_SPOOL_CMD_STACK_SIZE 4096

/* Largest number of test messages of hio_cloud_spool_fake() */
#define HIO_CLOUD_SPOOL_FAKE_MAX 100

/* An identifier no stored message has (LittleFS backend: UTC time of the save
 * in milliseconds). The commands start an export with it, to tell whether the
 * export set the identifier of a message (see hio_cloud_spool_read()). */
#define HIO_CLOUD_SPOOL_ID_NONE UINT64_MAX

/* Parses @p s, the whole of it a decimal identifier, into @p id. Returns false
 * for NULL, an empty string, another character and a value above UINT64_MAX. */
static inline bool hio_cloud_spool_parse_id(const char *s, hio_spool_id *id)
{
	uint64_t num = 0;

	if (!s || !*s) {
		return false;
	}

	for (; *s; s++) {
		if (*s < '0' || *s > '9') {
			return false;
		}

		unsigned int digit = *s - '0';

		if (num > (UINT64_MAX - digit) / 10) {
			return false;
		}

		num = num * 10 + digit;
	}

	*id = num;

	return true;
}

/* Whether @p err (negative) of an export concerns its message, which cannot
 * be exported now (e.g. -EBADMSG, a storage error, -EBUSY of pop), rather
 * than the device, where every message would get it. AT$SPOOL and
 * `cloud spool` name the message only for the former. */
static inline bool hio_cloud_spool_msg_err(int err)
{
	switch (err) {
	case -ENODEV: /* No serial number */
	case -EACCES: /* No claim token */
	case -EINVAL: /* The hash failed */
	case -ENOMEM:
	case -EAGAIN: /* The spool lock */
		return false;
	default:
		return true;
	}
}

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
 * succeeded): the next drain only retries its delete; the export never writes
 * it out (read skips it, pop and delete delete it). NULL clears. The spool
 * lock must be held. */
void hio_cloud_spool_set_sent(const hio_spool_id *id);

/* Whether a message is sent and not deleted; its identifier into @p id (may be
 * NULL), which is left untouched when none is. The spool lock must be held. */
bool hio_cloud_spool_get_sent(hio_spool_id *id);

/* Source of a stored frame (UL_UPLOAD_DATA, decoder hash, CBOR) for
 * hio_cloud_spool_render(): passes the whole frame to @p cb in chunks, in
 * order, and returns 0, or stops at the first negative value of @p cb and
 * returns it, or returns its own negative error. hio_spool_load_cb() fits. */
typedef int (*hio_cloud_spool_src)(void *ctx, hio_spool_chunk_cb cb, void *cb_data);

/* Renders the frame of @p src as an export line: version 0x01, @p sn and
 * @p stored_at (both big-endian), the frame without its first byte (decoder
 * hash and CBOR) and the tag, the XOR-folded SHA-256 over "hio-spool", the
 * claim token @p token (16 raw bytes) and the bytes of the line before the tag.
 * Passes the line to @p cb as lowercase hex in pieces of at most 64 characters.
 *
 * Reads @p src twice: first to check the frame and compute the tag, then for
 * the output, so nothing goes to @p cb for a rejected frame. Logs neither the
 * token nor the line.
 *
 * @retval 0        The whole line went to @p cb.
 * @retval -EINVAL  An argument is NULL, @p cb returned a positive value, or the
 *                  hash failed.
 * @retval -ENODEV  @p sn is 0.
 * @retval -ERANGE  @p stored_at is before 2000-01-01 (the RTC was not set).
 * @retval -EBADMSG The frame is not a data message (UL_UPLOAD_DATA), or has no
 *                  CBOR.
 * @retval -EFBIG   The CBOR is longer than 16375 bytes.
 * @retval -EIO     The frame was longer or shorter at the second read; part of
 *                  the line may have gone to @p cb.
 * @retval <0       The error of @p src or of @p cb; the output stops at an
 *                  error of @p cb. */
int hio_cloud_spool_render(uint32_t sn, const uint8_t token[16], int64_t stored_at,
			   hio_cloud_spool_src src, void *src_ctx, hio_cloud_spool_line_cb cb,
			   void *user_data);

/* Stores @p count (1 to 100) test messages, each a data message with the
 * decoder hash 0 and 16 bytes of its index (0 to count - 1) as the CBOR.
 * Takes the spool lock for each message, waiting at most @p timeout each
 * time, so that the sends and the export get it in between. With the spool
 * full and `on-full` drop-oldest, a save can drop the message in flight.
 *
 * The test messages are data messages like any other: a drain sends them to
 * the cloud.
 *
 * @retval 0       All stored.
 * @retval -EINVAL @p count is out of range.
 * @retval -EAGAIN The spool lock was not acquired within @p timeout, or the
 *                 RTC is not set (hio_spool_save()); the messages before are
 *                 stored.
 * @retval <0      The error of hio_spool_save(); the messages before are
 *                 stored. */
int hio_cloud_spool_fake(int count, k_timeout_t timeout);

#ifdef __cplusplus
}
#endif

#endif /* HIO_SUBSYS_HIO_CLOUD_SPOOL_H_ */
