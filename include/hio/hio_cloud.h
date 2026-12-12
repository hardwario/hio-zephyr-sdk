#ifndef HIO_INCLUDE_CLOUD_H_
#define HIO_INCLUDE_CLOUD_H_

/* HIO includes */
#include <hio/hio_lte.h>
#if defined(CONFIG_HIO_CLOUD_SPOOL)
#include <hio/hio_spool.h>
#endif

/* Zephyr includes */
#include <zephyr/kernel.h>

/* Standard includes */
#include <stddef.h>
#include <stdint.h>

#include <zcbor_common.h>
#include <zcbor_encode.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Size of the cloud transfer buffer, set by CONFIG_HIO_CLOUD_TRANSFER_BUF_SIZE. */
#define HIO_CLOUD_TRANSFER_BUF_SIZE CONFIG_HIO_CLOUD_TRANSFER_BUF_SIZE

/**
 * Result of a send function: the message was not sent, but it is stored in
 * the spool (CONFIG_HIO_CLOUD_SPOOL) and goes out with a later send. A
 * positive value, so that a test with ret != 0 still sees a failed send.
 */
#define HIO_CLOUD_SEND_SPOOLED 1

/*
 * Spool (CONFIG_HIO_CLOUD_SPOOL)
 *
 * While the `size` item of the `spool` config module is not 0 (-1: as many
 * messages as the storage holds), the data messages of hio_cloud_send_data(),
 * hio_cloud_send(), hio_cloud_send_data_cb() and
 * hio_cloud_send_data_cb_spool_cb() go through the spool (hio_spool), as the
 * `spool-mode` item of the `cloud` config module says:
 *
 * - write-ahead: a message is stored before its transfer and deleted once
 *   sent. A message that cannot be stored (also when the RTC is not set) is
 *   sent without the spool. The wait for the spool lock before the store
 *   counts against the timeout of the send and lasts at most 30 s; when it
 *   gives up, the message is sent without the spool in the time left, or,
 *   with no time left, stored as below. With the spool full and `on-full`
 *   drop-oldest, the store drops the oldest stored message also when the send
 *   then succeeds.
 * - on-failure: a message is stored only after its transfer failed.
 *
 * In both modes, a message with no time left for its transfer (K_NO_WAIT, or
 * the deadline expired while encoding or storing) is stored without a
 * transfer; the wait for the spool lock then lasts at most 30 s. A send
 * returns HIO_CLOUD_SEND_SPOOLED when its message is not sent but stored, a
 * negative error when it is neither.
 *
 * After a send whose message went out, the stored messages go out too, oldest
 * first, in the rest of the timeout of the send but for at most
 * CONFIG_HIO_CLOUD_SPOOL_DRAIN_MAX (60 s by default), each only with at least
 * 5 s left per fragment. They do not change the result of the send. The send
 * holds the cloud lock meanwhile, that is for the transfer of its message plus
 * up to CONFIG_HIO_CLOUD_SPOOL_DRAIN_MAX: a concurrent hio_cloud_send_data_cb()
 * with a shorter timeout can end in -EAGAIN, its message neither sent nor
 * stored, and a poll can time out. A stored message that is empty, or corrupt
 * at two loads, is deleted; one that does not fit the transfer buffer or
 * cannot be read for another reason stays stored for a later send or an
 * export. A stored message sent but not deleted is not sent again: each send
 * retries its delete first, and while it fails, write-ahead sends the message
 * without the spool, as when its save fails.
 *
 * The spool refuses messages while the RTC is not set (before 2020-01-01), so
 * the RTC must be set for anything to be stored. A stored message keeps the
 * time of its save, which goes to its export line: a device that measures
 * without a signal before its first session must get the time from the
 * application.
 *
 * A stored message keeps the hash of the decoder it was encoded with and goes
 * out (sent or exported) with it, also after a firmware update. The cloud
 * keeps the older decoders of a device, but not one it never got: a message
 * stored by firmware whose decoder never reached the cloud (e.g. flashed over
 * USB or SWD, and no session before the next update) cannot be decoded there
 * (accepted).
 *
 * A message can reach the cloud twice (accepted):
 * 1. write-ahead, the message of the send: a reset or power loss between its
 *    successful transfer and its delete leaves it stored; after the restart a
 *    drain sends it again, or an export writes it out.
 * 2. A drain (both modes): a reset or power loss between the successful
 *    transfer of a stored message and its delete, the same.
 * 3. A lost response (both modes, the message of the send and a drain): the
 *    cloud takes a message when its last fragment arrives, before it answers.
 *    When the answer does not come in time, the send fails: write-ahead and
 *    the drain keep the message stored, on-failure stores it
 *    (HIO_CLOUD_SEND_SPOOLED). The next attempt has a new sequence number, so
 *    the cloud takes the message again, and so does an export of it.
 * The same as 1. and 2. when the delete after a transfer does not get the
 * spool lock within 30 s (held, e.g., by an export writing a line out): the
 * sent message stays stored.
 *
 * Export (AT$SPOOL, the `cloud spool` shell commands or the functions of the
 * export below): the integrator reads a line (AT$SPOOL="read"), deletes its
 * message (AT$SPOOL="delete",<id>) and uploads the line only when the delete
 * succeeded. The delete of a message being sent at that moment fails with
 * -EBUSY, the one of a message the cloud has already with -ENOENT, and the
 * line of neither is uploaded; the windows above remain (e.g. after the lost
 * response of 3., the line of the message stored goes to the cloud too). The
 * cloud deduplicates repeated uploads of the same line, but not a line and a
 * message the device sent.
 */

struct hio_cloud_options {
	uint64_t decoder_hash;
	uint64_t encoder_hash;
	const uint8_t *decoder_buf;
	size_t decoder_len;
	const uint8_t *encoder_buf;
	size_t encoder_len;
};

struct hio_cloud_session {
	uint32_t id;
	uint64_t decoder_hash;
	uint64_t encoder_hash;
	uint64_t config_hash;
	int64_t timestamp;
	char device_id[36 + 1];
	char device_name[32 + 1];
};

enum hio_cloud_event {
	HIO_CLOUD_EVENT_CONNECTED,
	HIO_CLOUD_EVENT_RECV,
};

struct hio_cloud_event_data_recv {
	void *buf;
	size_t len;
};

union hio_cloud_event_data {
	struct hio_cloud_event_data_recv recv;
};

typedef void (*hio_cloud_cb)(enum hio_cloud_event event, union hio_cloud_event_data *data,
			     void *param);

/**
 * @brief Start the cloud subsystem.
 *
 * Initializes the transport and starts the cloud work queue, which sets up the
 * session in the background (create session, upload of the decoder, the encoder
 * and the config); see hio_cloud_wait_initialized(). The send, receive and
 * poll functions return -EPERM until this function has succeeded. From this
 * function to the end of the preload of the spool, a send with the spool
 * active is stored, not transferred; the next successful send drains it.
 *
 * @param options Options; referenced, not copied, so they must stay valid.
 *
 * @retval 0         Success.
 * @retval -EINVAL   @p options is NULL or the claim token is not 16 bytes in hex.
 * @retval -EALREADY Already started.
 * @retval -EPERM    The claim token is not set.
 * @retval <0        Error reading the device info or initializing the transport.
 */
int hio_cloud_init(struct hio_cloud_options *options);

/**
 * @brief Wait until the session is set up.
 *
 * The session is set up once it has been created and the decoder, the encoder
 * and the config have been uploaded. Polling (hio_cloud_set_poll_interval())
 * starts at the same moment.
 *
 * @param timeout How long to wait.
 *
 * @retval 0          The session is set up.
 * @retval -ETIMEDOUT It was not set up within @p timeout.
 */
int hio_cloud_wait_initialized(k_timeout_t timeout);

/**
 * @brief Check without waiting whether the session is set up.
 *
 * @param initialized Output, see hio_cloud_wait_initialized().
 *
 * @retval 0       Success.
 * @retval -EINVAL @p initialized is NULL.
 */
int hio_cloud_is_initialized(bool *initialized);

/**
 * @brief Set the callback for data received from the cloud.
 *
 * The callback gets HIO_CLOUD_EVENT_RECV with the payload of each data downlink.
 * It runs in the thread that processes the downlink (the cloud work queue, or
 * the caller of hio_cloud_recv() or hio_cloud_firmware_update()) with the cloud
 * lock held; the data are valid only during the call.
 *
 * @param user_cb   Callback, NULL for none.
 * @param user_data Passed to the callback.
 *
 * @retval 0 Always.
 */
int hio_cloud_set_callback(hio_cloud_cb user_cb, void *user_data);

/**
 * @brief Set the interval of polling the cloud for downlinks.
 *
 * Each poll runs hio_cloud_recv() on the cloud work queue. The interval applies
 * immediately once the session is set up, or from then on.
 *
 * @param interval Polling interval; K_NO_WAIT stops polling (the default).
 *
 * @retval 0 Always.
 */
int hio_cloud_set_poll_interval(k_timeout_t interval);

/**
 * @brief Poll the cloud for downlinks now, on the cloud work queue.
 *
 * Returns once the poll is queued, not when it is done.
 *
 * @retval 0      The poll is queued (or already was).
 * @retval -EPERM hio_cloud_init() has not completed.
 * @retval <0     The work queue rejected the poll.
 */
int hio_cloud_poll_immediately(void);

/**
 * @brief Send data to the cloud, giving up after @p timeout.
 *
 * Waits for the cloud lock without a limit; @p timeout applies to the transfer
 * only. A downlink announced by the cloud is fetched later by the cloud work
 * queue, not by this call.
 *
 * With CONFIG_HIO_CLOUD_SPOOL and the spool active (the `size` item of the
 * `spool` config module not 0), the send makes the spool calls in the
 * calling thread: its stack must hold hio_spool_save() (about 3.6 KiB on an
 * nRF9151 build, see hio_spool.h) on top of the frames of the caller and of
 * this function. A send from the callback of hio_cloud_set_callback() runs on
 * the cloud work queue, whose 4 KiB stack would then have to hold it as well.
 * The message is stored as described in the Spool section above; K_NO_WAIT
 * stores it without a transfer.
 *
 * @param buf     Payload of the data message.
 * @param len     Length of the payload, at most HIO_CLOUD_TRANSFER_BUF_SIZE
 *                minus the 9 byte packet header.
 * @param timeout Deadline for the transfer; K_FOREVER never gives up and is
 *                refused while the spool is active.
 *
 * @retval 0        Sent.
 * @retval HIO_CLOUD_SEND_SPOOLED Not sent, stored in the spool.
 * @retval -EINVAL  @p buf is NULL or @p len is zero, or @p timeout is
 *                  K_FOREVER while the spool is active (nothing is done, the
 *                  cloud lock is not taken).
 * @retval -EPERM   hio_cloud_init() has not completed.
 * @retval -EDEADLK Called from inside an encoder callback.
 * @retval -ENOSPC  The payload does not fit the transfer buffer.
 * @retval <0       Transfer error; with the spool active, the message is not
 *                  stored either (-ETIMEDOUT: no time was left for the
 *                  transfer).
 */
int hio_cloud_send_data(const void *buf, size_t len, k_timeout_t timeout);

/**
 * @brief Send data to the cloud. Equivalent to @ref hio_cloud_send_data with
 *        K_FOREVER.
 *
 * While the spool is active (CONFIG_HIO_CLOUD_SPOOL and the `size` item of
 * the `spool` config module not 0), the timeout is the `spool-send-timeout`
 * item of the `cloud` config module instead (default
 * CONFIG_HIO_CLOUD_SPOOL_SEND_TIMEOUT, 300 s), as K_FOREVER is refused then.
 *
 * @deprecated Use @ref hio_cloud_send_data with an explicit timeout.
 *
 * @param buf Payload of the data message.
 * @param len Length of the payload.
 *
 * @return See hio_cloud_send_data().
 */
__deprecated int hio_cloud_send(const void *buf, size_t len);

/**
 * @brief Get the time of the last successful exchange with the cloud.
 *
 * @param ts Output, RTC timestamp (see hio_rtc_get_ts()) of the last uplink or
 *           downlink.
 *
 * @retval 0       Success.
 * @retval -EINVAL @p ts is NULL.
 * @retval -EPERM  There is no session yet.
 */
int hio_cloud_get_last_seen_ts(int64_t *ts);

/**
 * @brief Get the hash of the config the cloud gets on the next upload.
 *
 * Only the saved config (what applies after a reboot) is uploaded, never
 * unsaved changes. The result is cached until the config changes (see
 * hio_config_get_gen()), gets saved or a new config module gets registered.
 *
 * @param hash Output hash.
 *
 * @return 0 on success, negative error code on failure.
 */
int hio_cloud_get_config_hash(uint64_t *hash);

/**
 * @brief Get the config hash the cloud knows from the session.
 *
 * Updated when a session starts and after each config upload.
 *
 * @param hash Output hash.
 *
 * @retval 0        Success.
 * @retval -EINVAL  @p hash is NULL.
 * @retval -ENODATA There is no session yet.
 */
int hio_cloud_get_session_config_hash(uint64_t *hash);

/**
 * @brief Ask the cloud for a firmware update.
 *
 * Sends the request and processes the downlink the cloud answers with in the
 * calling thread; the download itself is driven by the cloud with further
 * downlinks (see hio_cloud_get_dfu_status()). Waits for the cloud lock and the
 * transfer without a limit.
 *
 * @param firmwareId Firmware to download, 1 to 200 characters.
 *
 * @retval 0        The request was sent.
 * @retval -EINVAL  @p firmwareId is empty or longer than 200 characters.
 * @retval -EPERM   hio_cloud_init() has not completed.
 * @retval -EDEADLK Called from inside an encoder callback.
 * @retval <0       Packing or transfer error.
 */
int hio_cloud_firmware_update(const char *firmwareId);

/**
 * @brief Firmware download progress status.
 *
 * All fields except @ref running are meaningful only while @ref running is true.
 */
struct hio_cloud_dfu_status {
	bool running;    /**< True while a firmware download is in progress. */
	uint32_t offset; /**< Bytes written so far. */
	uint32_t size;   /**< Total image size in bytes. */
	char id[37];     /**< Firmware UUID as string (36 chars + NUL). */
	char target[8];  /**< Firmware target (e.g. "app"). */
	char type[10];   /**< Firmware chunk type (e.g. "chunk", "swap"). */
};

/**
 * @brief Get the firmware download (DFU) status.
 *
 * @p running is true between the first accepted firmware chunk and the reboot
 * that applies the update; false when no update is running or after an aborted
 * one. @p offset and @p size are raw byte counts — the caller computes progress
 * as @c offset*100/size (guarding @c size>0). Lock-free.
 *
 * @param status Output structure.
 * @retval 0       Success.
 * @retval -EINVAL @p status is NULL.
 */
int hio_cloud_get_dfu_status(struct hio_cloud_dfu_status *status);

/**
 * @brief Fetch a downlink waiting in the cloud and process it.
 *
 * Runs in the calling thread: a received config, shell commands or firmware are
 * processed here and data are passed to the callback (hio_cloud_set_callback()).
 * Further waiting downlinks are fetched by the cloud work queue.
 *
 * Bounded by one minute: the wait for the cloud lock, the downlink and the
 * uplink of its response share one deadline. The processing of the downlink
 * is not limited.
 *
 * @retval 0          Success, also when nothing was waiting.
 * @retval -EPERM     hio_cloud_init() has not completed.
 * @retval -EAGAIN    The cloud lock was not free within the minute.
 * @retval -EDEADLK   Called from inside an encoder callback.
 * @retval -ETIMEDOUT The minute expired in the transfer.
 * @retval <0         Another transfer or processing error.
 */
int hio_cloud_recv(void);

/**
 * @brief Encode the result of a neighbor cell measurement.
 *
 * Encodes a list (version, access technology, cells with their neighbors) or
 * null when @p param is not valid. Encoding errors are reported in the zcbor
 * state.
 *
 * @param zs    Encoding state.
 * @param param Measurement result.
 *
 * @retval 0       Success.
 * @retval -EINVAL @p zs or @p param is NULL.
 */
int hio_cloud_cbor_ncellmeas_put(zcbor_state_t *zs, const struct hio_lte_ncellmeas_param *param);

/**
 * @brief Callback encoding the CBOR payload of a data message.
 *
 * Encodes the payload of a data packet (UL_UPLOAD_DATA) with the zcbor encoding
 * state @p zs, which writes directly into the transfer buffer of the cloud subsystem.
 * The packet header is already in place and cannot be overwritten, and the callback
 * cannot write behind the end of the buffer: when the message does not fit, zcbor
 * reports ZCBOR_ERR_NO_PAYLOAD and the message is not sent.
 *
 * The callback must close every container (map, list) it opens.
 *
 * The state has stop_on_error enabled, so the callback does not need to check the
 * result of every put call. The first error is kept and nothing is written after it.
 *
 * The callback runs in the caller's thread with the cloud lock held. Calling
 * hio_cloud_send_data(), hio_cloud_send(), hio_cloud_send_data_cb(),
 * hio_cloud_send_data_cb_spool_cb(), hio_cloud_recv() or
 * hio_cloud_firmware_update() from it fails with -EDEADLK;
 * other blocking cloud calls (e.g. hio_cloud_wait_initialized()) may deadlock.
 * Do not take a lock whose holder may call the cloud API.
 *
 * It may be called at most once per send, but a send is not guaranteed to call it
 * exactly once, so side effects (for example sequence numbers) should be kept outside
 * of the callback or be idempotent. The message must fit into the transfer buffer
 * minus the 9 byte packet header. The helpers hio_cloud_cbor_free(),
 * hio_cloud_cbor_len(), hio_cloud_cbor_put_raw() and hio_cloud_cbor_put_key_ts() are
 * meant to be used from the callback.
 *
 * Return 0 on success or a negative errno. Avoid -EAGAIN, -ETIMEDOUT, -EDEADLK
 * and -EPERM: the value is passed through unchanged and cannot be told apart
 * from the errors of hio_cloud_send_data_cb() itself.
 *
 * @param zs        Encoding state positioned behind the packet header.
 * @param user_data User data passed by the caller of the send function.
 *
 * @retval 0        Success, the message is complete.
 * @retval negative Error (negative errno) which aborts the send and is returned to the
 *                  caller of the send function unchanged. Nothing is sent.
 * @retval positive Not allowed, reserved for the cloud subsystem; treated as -EINVAL.
 */
typedef int (*hio_cloud_data_encode_cb)(zcbor_state_t *zs, void *user_data);

/**
 * @brief Encode a data message with a callback and send it to the cloud.
 *
 * Waits for the cloud lock, then lets @p cb encode the CBOR payload directly
 * into the cloud transfer buffer behind the data packet header, so the caller
 * needs no message buffer of its own. The callback is called only once the
 * transfer buffer is free, so the data reflect the moment of sending.
 *
 * @p timeout is one deadline for waiting for the cloud lock and for the
 * transfer: the time left after the lock is acquired and the payload is
 * encoded is passed to the transfer layer, which applies it to each packet
 * exchange, so a fragmented message can take longer than @p timeout. If the
 * deadline expires while waiting for the lock, the callback is not called
 * (-EAGAIN); if it has expired before the transfer can start, nothing is sent
 * (-ETIMEDOUT); K_NO_WAIT therefore never sends.
 *
 * A poll (hio_cloud_recv(), also the one of the cloud work queue) holds the
 * cloud lock for up to a minute plus the processing of its downlink, so a
 * @p timeout of a minute or less can end in -EAGAIN while a poll runs, with
 * nothing sent. With the spool active, another send holds it for the transfer
 * of its message plus up to CONFIG_HIO_CLOUD_SPOOL_DRAIN_MAX of drain (see the
 * Spool section), so a shorter @p timeout can end in -EAGAIN the same way,
 * with nothing sent or stored.
 *
 * If encoding fails, nothing is sent. Test the result with ret != 0;
 * positive values are reserved.
 *
 * With CONFIG_HIO_CLOUD_SPOOL and the spool active (the `size` item of the
 * `spool` config module not 0), K_FOREVER is refused and the send makes the
 * spool calls in the calling thread after @p cb returned: on top of the frames
 * of the caller and of this function, its stack must hold hio_spool_save()
 * (about 3.6 KiB on an nRF9151 build, see hio_spool.h) as well as the
 * encoding done by @p cb. A send from the callback of hio_cloud_set_callback()
 * runs on the cloud work queue, whose 4 KiB stack would then have to hold it
 * as well. The message is stored as described in the Spool
 * section above: once the cloud lock is acquired, the callback is called also
 * with no time left for the transfer (K_NO_WAIT), and the message is stored
 * instead of -ETIMEDOUT.
 *
 * @param cb        Encoder callback, see hio_cloud_data_encode_cb.
 * @param user_data Passed to @p cb.
 * @param timeout   Deadline for the lock wait; the rest is the transfer timeout.
 *
 * @retval 0          Sent.
 * @retval HIO_CLOUD_SEND_SPOOLED Not sent, stored in the spool.
 * @retval -EINVAL    @p cb is NULL, the callback returned a positive value or
 *                    encoded an empty payload, or @p timeout is K_FOREVER
 *                    while the spool is active (the callback is not called,
 *                    the cloud lock is not taken).
 * @retval -EPERM     hio_cloud_init() has not completed.
 * @retval -EAGAIN    The deadline expired while waiting for the cloud lock;
 *                    the callback was not called, nothing is stored.
 * @retval -ETIMEDOUT The deadline expired before the transfer could start, or
 *                    the transfer timed out; with the spool active, the
 *                    message could not be stored either.
 * @retval -EDEADLK   Called from inside an encoder callback.
 * @retval -ENOSPC    The payload does not fit the transfer buffer.
 * @retval -ENOMEM    Not enough zcbor backup states (raise
 *                    CONFIG_HIO_CLOUD_ENCODE_ZCBOR_STATES).
 * @retval -EBADMSG   The payload is not valid CBOR.
 * @retval <0         A negative error returned by @p cb, or another transfer
 *                    error.
 */
int hio_cloud_send_data_cb(hio_cloud_data_encode_cb cb, void *user_data, k_timeout_t timeout);

/**
 * @brief Send a data message like hio_cloud_send_data_cb(), storing a
 *        variant of it encoded by another callback.
 *
 * For a message whose stored copy should differ from the one sent, usually
 * to be smaller (e.g. without the data that is stale by the time a stored
 * message goes out). With the spool active, @p spool_cb encodes the message
 * that is stored, @p data_cb the message that is sent now; a stored message
 * goes out later as stored. Each callback is called at most once, in the
 * caller's thread with the cloud lock held, with the same @p user_data and
 * the same rules (see hio_cloud_data_encode_cb):
 *
 * - write-ahead: @p spool_cb, its message is stored, then @p data_cb, its
 *   message is sent; the stored one is deleted once sent. When @p data_cb
 *   fails after the store, the stored message stays and the result is
 *   HIO_CLOUD_SEND_SPOOLED.
 * - on-failure: @p data_cb, its message is sent; only when the transfer
 *   fails (or the deadline expired while @p data_cb encoded), @p spool_cb,
 *   its message is stored.
 * - With no time left for the transfer (K_NO_WAIT), only @p spool_cb, its
 *   message is stored.
 *
 * An error of @p spool_cb is not returned: the message is handled as one
 * that cannot be stored (write-ahead sends it without the spool, on-failure
 * returns the transfer error, -ETIMEDOUT with no time left).
 *
 * @p spool_cb is never called while the spool is inactive (without
 * CONFIG_HIO_CLOUD_SPOOL, or with the `size` item of the `spool` config
 * module 0); with @p spool_cb NULL or the spool inactive, this is
 * hio_cloud_send_data_cb() with @p data_cb.
 *
 * @param data_cb   Encoder callback of the message sent now.
 * @param spool_cb  Encoder callback of the message stored, NULL for the
 *                  message of @p data_cb.
 * @param user_data Passed to both callbacks.
 * @param timeout   As for hio_cloud_send_data_cb().
 *
 * @retval 0          Sent.
 * @retval HIO_CLOUD_SEND_SPOOLED Not sent, stored in the spool.
 * @retval -EINVAL    @p data_cb is NULL; otherwise as for
 *                    hio_cloud_send_data_cb().
 * @retval <0         As for hio_cloud_send_data_cb(), about @p data_cb.
 */
int hio_cloud_send_data_cb_spool_cb(hio_cloud_data_encode_cb data_cb,
				    hio_cloud_data_encode_cb spool_cb, void *user_data,
				    k_timeout_t timeout);

/**
 * @brief Get the number of free bytes left for the payload.
 *
 * Valid only for the state passed to the encode callback.
 *
 * @param zs Encoding state passed to the callback.
 *
 * @return Number of bytes that can still be written.
 */
size_t hio_cloud_cbor_free(const zcbor_state_t *zs);

/**
 * @brief Get the number of payload bytes encoded so far.
 *
 * Valid only for the state passed to the encode callback; the packet header
 * is not counted. Returns 0 outside of an encode callback or for a foreign state.
 *
 * @param zs Encoding state passed to the callback.
 *
 * @return Number of payload bytes written so far.
 */
size_t hio_cloud_cbor_len(const zcbor_state_t *zs);

/**
 * @brief Insert an already encoded CBOR value into the payload.
 *
 * Writes no key. @p cbor must be exactly one complete CBOR data item (a whole map,
 * list, ...); this is not validated. The item is counted in the element count of
 * @p zs like any other encoded element.
 *
 * On lack of space the zcbor state is put into the ZCBOR_ERR_NO_PAYLOAD error,
 * so the failure cannot be missed even if the return value is ignored (the send then
 * fails with -ENOSPC).
 *
 * @param zs   Encoding state passed to the callback.
 * @param cbor Encoded CBOR value.
 * @param len  Length of the encoded value in bytes.
 *
 * @retval 0       Success.
 * @retval -EINVAL  @p zs is NULL, or @p cbor is NULL or @p len is zero. In the latter
 *                  case nothing is written, but the state is put into the
 *                  ZCBOR_ERR_WRONG_VALUE error, so the failure cannot be missed.
 * @retval -ENOSPC  Not enough space (the state is put into the ZCBOR_ERR_NO_PAYLOAD
 *                  error), or the state already holds that error. Nothing is written.
 * @retval -EBADMSG The state already holds any other error. Nothing is written.
 */
int hio_cloud_cbor_put_raw(zcbor_state_t *zs, const void *cbor, size_t len);

/**
 * @brief Encode a key and a timestamp.
 *
 * Writes @p key followed by @p ts as an integer, or by null when @p ts is zero
 * (RTC not set). Errors are reported in the zcbor state.
 *
 * @param zs  Encoding state passed to the callback.
 * @param key Map key.
 * @param ts  Unix timestamp in seconds, 0 for none.
 */
void hio_cloud_cbor_put_key_ts(zcbor_state_t *zs, uint32_t key, int64_t ts);

#if defined(CONFIG_HIO_CLOUD_SPOOL)
/*
 * Export of the spool (CONFIG_HIO_CLOUD_SPOOL)
 *
 * The functions below read the stored messages as export lines and delete
 * them, for an upload by another way than the cloud (e.g. a gateway reading
 * the AT$SPOOL command). With CONFIG_HIO_CLOUD_SPOOL, the spool is modified
 * only through them and the send functions, never with hio_spool_* directly.
 *
 * Export line, version 0x01, as lowercase hex: version (1 B), serial number
 * (u32 BE), stored_at (u64 BE, UTC time of the save [s]), decoder hash (8 B),
 * CBOR (1 to 16375 B), tag (8 B). The tag is SHA-256 over "hio-spool", the
 * claim token (16 raw bytes) and the bytes of the line before the tag, folded
 * to 8 bytes by XOR (out[i] = d[i] ^ d[i + 8] ^ d[i + 16] ^ d[i + 24]).
 *
 * Each function waits at most @p timeout for the spool lock, which the cloud
 * holds only for its spool operations, never across a transfer, and does not
 * take the cloud lock: an export works while a send waits for its transfer,
 * during a poll and before the init. The serial number and the claim token
 * are read at each call (hio_info).
 *
 * The spool calls run in the calling thread: hio_cloud_spool_read() and
 * hio_cloud_spool_pop() read the message with hio_spool_open_msg(), which needs
 * about the stack of hio_spool_load() (see hio_spool.h), plus a few hundred
 * bytes for the line (its hash and hex buffer) and the frame of the line
 * callback; hio_cloud_spool_delete() and hio_cloud_spool_clear() need the
 * stack of hio_spool_delete() and hio_spool_clear().
 *
 * The message being sent (in flight) is skipped by hio_cloud_spool_read() and
 * hio_cloud_spool_clear(); hio_cloud_spool_pop() and hio_cloud_spool_delete()
 * refuse it with -EBUSY. A message sent but not deleted (see the Spool block
 * above) reached the cloud already: hio_cloud_spool_read() skips it,
 * hio_cloud_spool_pop() deletes it and goes on with the next one,
 * hio_cloud_spool_delete() deletes it and returns -ENOENT, and
 * hio_cloud_spool_clear() deletes it. A message stays marked in flight when
 * the delete after its transfer did not get the spool lock within 30 s (see
 * the Spool block above); until the next send clears the mark, pop and delete
 * refuse it with -EBUSY and clear keeps it. A save of test messages with
 * `on-full` drop-oldest (the `fake` command of the shell and of AT$SPOOL) can
 * drop the message in flight (accepted): its send takes it as deleted, and
 * when the send fails, the message is lost although the send reports it
 * stored.
 *
 * The integrator (see the Spool block above) reads a line with
 * hio_cloud_spool_read(), deletes its message with hio_cloud_spool_delete()
 * and uploads the line only when the delete returned 0: -EBUSY means the
 * cloud is sending the message, -ENOENT that the cloud has it already or that
 * it is gone. hio_cloud_spool_pop() reads and deletes in one call: a line lost
 * after it returned is lost for good.
 */

/**
 * @brief Callback receiving one piece of the export line of a stored message.
 *
 * The pieces of one line, concatenated in the order of the calls, are the
 * line. The callback runs with the spool lock and the mutex of the hio_spool
 * library held, which stay held for the whole line (up to about 32 800 hex
 * characters): the whole line must go out well within 30 s, the longest wait
 * of a send for the spool lock (a send that waits longer goes without the
 * spool, or leaves a sent message stored). The callback must not call any
 * hio_cloud_send function, nor any hio_spool or hio_cloud_spool function.
 *
 * @param hex       NUL-terminated lowercase hex, 1 to 64 characters.
 * @param user_data User data passed by the caller of the export function.
 *
 * @retval 0        Continue.
 * @retval negative Error (negative errno) which stops the export and is
 *                  returned to the caller of the export function unchanged.
 * @retval positive Not allowed; treated as -EINVAL.
 */
typedef int (*hio_cloud_spool_line_cb)(const char *hex, void *user_data);

/**
 * @brief Write out the export line of the oldest stored message newer than
 *        @p after.
 *
 * Skips the message in flight and the one sent but not deleted. Deletes an
 * empty message on the way (one the spool cannot export or send) and goes on
 * with the next one; a message whose delete fails is skipped. The message
 * stays stored.
 *
 * @param after     Bound (it need not name a stored message), NULL for the
 *                  oldest message.
 * @param id        Identifier of the message: set before the first call of
 *                  @p cb and on every error after the message was picked, so
 *                  that a message that cannot be exported can be skipped (as
 *                  @p after): after an error of its content (-EBADMSG,
 *                  -EFBIG, -ERANGE) it may be deleted, after a storage error
 *                  it is tried again later. Errors of the device (-ENODEV,
 *                  -EACCES, -EINVAL of the hash, -ENOMEM) do not concern the
 *                  message: every message would get them. Untouched when no
 *                  message was picked (-ENOENT, -EAGAIN of the lock, an error
 *                  of the walk of the spool, a NULL argument).
 * @param cb        Callback receiving the line.
 * @param user_data User data of @p cb.
 * @param timeout   Longest wait for the spool lock.
 *
 * @retval 0        The whole line went to @p cb.
 * @retval -EINVAL  @p id or @p cb is NULL, or the hash failed (nothing went
 *                  to @p cb).
 * @retval -EAGAIN  The spool lock was not acquired within @p timeout.
 * @retval -ENOENT  No message newer than @p after (but the skipped ones).
 * @retval -ENODEV  The serial number is not available (0, or the PIB not
 *                  loaded); nothing went to @p cb.
 * @retval -EACCES  The claim token is not available (not 32 hex characters,
 *                  or the PIB not loaded); nothing went to @p cb.
 * @retval -EBADMSG The message is not a data message, or has no CBOR; nothing
 *                  went to @p cb.
 * @retval -EFBIG   The CBOR of the message is longer than 16375 bytes;
 *                  nothing went to @p cb.
 * @retval -ERANGE  The message was stored before 2000-01-01 (the RTC was not
 *                  set); nothing went to @p cb.
 * @retval <0       The error of @p cb (the line is incomplete), or another
 *                  error of the spool.
 */
int hio_cloud_spool_read(const hio_spool_id *after, hio_spool_id *id, hio_cloud_spool_line_cb cb,
			 void *user_data, k_timeout_t timeout);

/**
 * @brief Write out the export line of the oldest stored message and delete
 *        it.
 *
 * The message is deleted only after every call of @p cb returned 0. When the
 * oldest message is sent but not deleted, its delete is retried first and the
 * next message follows. Deletes an empty message on the way and goes on with
 * the next one.
 *
 * @param id        Identifier of the message: as with hio_cloud_spool_read(),
 *                  and also on -EBUSY and on an error of a delete.
 * @param cb        Callback receiving the line.
 * @param user_data User data of @p cb.
 * @param timeout   Longest wait for the spool lock.
 *
 * @retval 0       The whole line went to @p cb, and the message is deleted.
 * @retval -EBUSY  The oldest message is in flight, or it is sent and its
 *                 delete failed again; it stays stored.
 * @retval <0      As with hio_cloud_spool_read() (the message stays stored),
 *                 or the error of the delete of the message after its line, or
 *                 of an empty message.
 */
int hio_cloud_spool_pop(hio_spool_id *id, hio_cloud_spool_line_cb cb, void *user_data,
			k_timeout_t timeout);

/**
 * @brief Delete the stored message @p id.
 *
 * @param id      Identifier of the message.
 * @param timeout Longest wait for the spool lock.
 *
 * @retval 0       Deleted.
 * @retval -EBUSY  The message is in flight; it stays stored.
 * @retval -EAGAIN The spool lock was not acquired within @p timeout.
 * @retval -ENOENT No message @p id, or it was sent but not deleted: it is
 *                 deleted now, and its line must not be uploaded, as the
 *                 cloud has it.
 * @retval <0      Other error of the spool.
 */
int hio_cloud_spool_delete(hio_spool_id id, k_timeout_t timeout);

/**
 * @brief Delete all stored messages but the one in flight.
 *
 * @param timeout Longest wait for the spool lock.
 *
 * @retval 0       Deleted (a message in flight stays).
 * @retval -EAGAIN The spool lock was not acquired within @p timeout.
 * @retval <0      Other error of the spool, also of the record of a failed
 *                 commit of an export (AT$SPOOL="commit") after the delete.
 */
int hio_cloud_spool_clear(k_timeout_t timeout);
#endif

#ifdef __cplusplus
}
#endif

#endif /* HIO_INCLUDE_CLOUD_H_ */
