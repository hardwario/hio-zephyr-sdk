/*
 * Copyright (c) 2025 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#include "hio_cloud_backend.h"
#include "hio_cloud_msg.h"
#include "hio_cloud_transfer.h"
#include "hio_cloud_process.h"
#include "hio_cloud_util.h"
#include "hio_cloud_config.h"
#if defined(CONFIG_HIO_CLOUD_SPOOL)
#include "hio_cloud_spool.h"
#endif

/* HIO includes */
#include <hio/hio_buf.h>
#include <hio/hio_cloud.h>
#include <hio/hio_config.h>
#include <hio/hio_info.h>
#include <hio/hio_rtc.h>
#if defined(CONFIG_HIO_CLOUD_SPOOL)
#include <hio/hio_spool.h>
#endif

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/dfu/mcuboot.h>


/* Standard includes */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define EVENT_STARTED_SET     BIT(0)
#define EVENT_INITIALIZED_SET BIT(1)
/* A transfer of a send call deferred a downlink, see send_finish(); set and
 * cleared with m_lock held. A bit here instead of a flag adds no RAM. */
#define EVENT_POLL_DEFERRED   BIT(2)
#define WORK_Q_STACK_SIZE     4096
#define WORK_Q_PRIORITY       K_LOWEST_APPLICATION_THREAD_PRIO
/* Between the failed attempts of an init step, so a lasting error does not spin. */
#define INIT_STEP_RETRY_DELAY K_SECONDS(10)
/* One deadline of a poll for the lock wait and the whole transfer. */
#define POLL_TIMEOUT          K_MINUTES(1)

LOG_MODULE_REGISTER(hio_cloud, CONFIG_HIO_CLOUD_LOG_LEVEL);

/* Serializes the users of m_transfer_buf. Every public function that rewrites
 * m_transfer_buf under m_lock must take it via lock_transfer_buf() (the
 * reentrancy guard against calls from an encode callback). */
static K_MUTEX_DEFINE(m_lock);
HIO_BUF_DEFINE_STATIC(m_transfer_buf, HIO_CLOUD_TRANSFER_BUF_SIZE);

/* Set while an encode callback of hio_cloud_send_data_cb() runs. Only accessed
 * with m_lock held; m_lock is recursive, so a set flag seen after taking it
 * means a call from that callback. */
static bool m_encoding;

/* The transport backend. Only one implementation exists today (UDP over LTE);
 * a future transport would be a different ops table selected here. */
static const struct hio_cloud_backend *const m_backend = &hio_cloud_backend_udp_lte;

const struct hio_cloud_backend *hio_cloud_backend_get(void)
{
	return m_backend;
}

static K_THREAD_STACK_DEFINE(m_work_q_stack, WORK_Q_STACK_SIZE);
static struct k_work_q m_work_q;

static K_EVENT_DEFINE(m_cloud_events);

static hio_cloud_cb m_user_cb;
static void *m_user_data;
static struct hio_cloud_options *m_options = NULL;
static struct hio_cloud_session m_session;
static k_timeout_t m_poll_period = K_NO_WAIT;

static K_MUTEX_DEFINE(m_lock_state);
static int64_t m_state_last_seen_ts = 0;

/* True once hio_cloud_init() completed: m_options, the transfer layer and
 * m_work_q are only valid afterwards. */
static bool is_started(void)
{
	return k_event_test(&m_cloud_events, EVENT_STARTED_SET) != 0;
}

/* Takes m_lock for a public function that rewrites m_transfer_buf: -EAGAIN when
 * the lock is not acquired within @p timeout, -EDEADLK (lock released again) when
 * called from an encode callback, whose message is in m_transfer_buf. */
static int lock_transfer_buf(k_timeout_t timeout)
{
	if (k_mutex_lock(&m_lock, timeout)) {
		return -EAGAIN;
	}

	if (m_encoding) {
		k_mutex_unlock(&m_lock);
		LOG_ERR("Cloud API called from an encode callback");
		return -EDEADLK;
	}

	return 0;
}

/* The spool takes the data messages: CONFIG_HIO_CLOUD_SPOOL and its `size`
 * config item not 0 (-1 = as many as fit). A send decides it once, before the
 * cloud lock, so that a change of `size` while it waits does not change its
 * path. */
static bool spool_active(void)
{
#if defined(CONFIG_HIO_CLOUD_SPOOL)
	return hio_spool_get_size() != 0;
#else
	return false;
#endif
}

/* K_FOREVER is refused while the spool is active (@p spool): a send would
 * block for the whole outage instead of leaving its message to the spool.
 * Checked before the cloud lock and the encode callback. */
static bool forever_refused(k_timeout_t timeout, bool spool)
{
#if defined(CONFIG_HIO_CLOUD_SPOOL)
	if (spool && K_TIMEOUT_EQ(timeout, K_FOREVER)) {
		LOG_ERR("K_FOREVER is not allowed with the spool active");
		return true;
	}
#else
	ARG_UNUSED(timeout);
	ARG_UNUSED(spool);
#endif

	return false;
}

static int process_downlink(struct hio_buf *buf, struct hio_buf *upbuf)
{
	int ret;

	size_t len = hio_buf_get_used(buf);
	if (!len) {
		return 0; // No data to process
	}

	uint8_t *p = hio_buf_get_mem(buf);

	// LOG_HEXDUMP_INF(p, len, "process_downlink:");

	uint8_t type = p[0];

	switch (type) {
	case DL_SET_SESSION:
		LOG_DBG("Received session");

		k_mutex_lock(&m_lock_state, K_FOREVER);

		ret = hio_cloud_msg_unpack_set_session(buf, &m_session);
		if (ret) {
			LOG_ERR("Call `hio_cloud_msg_unpack_set_session` failed: %d", ret);
			k_mutex_unlock(&m_lock_state);
			return ret;
		}

		k_mutex_unlock(&m_lock_state);

		LOG_INF("Session id %d", m_session.id);
		LOG_INF("Session decoder_hash %08llx", m_session.decoder_hash);
		LOG_INF("Session encoder_hash %08llx", m_session.encoder_hash);
		LOG_INF("Session config_hash %08llx", m_session.config_hash);
		LOG_INF("Session timestamp %lld", m_session.timestamp);
		LOG_INF("Session device_id: %s", m_session.device_id);
		LOG_INF("Session device_name: %s", m_session.device_name);

		ret = hio_rtc_set_ts(m_session.timestamp);
		if (ret) {
			LOG_ERR("Call `hio_rtc_set_ts` failed: %d", ret);
			return ret;
		}

		k_mutex_lock(&m_lock_state, K_FOREVER);

		m_state_last_seen_ts = k_uptime_get();
		ret = hio_rtc_get_ts(&m_state_last_seen_ts);

		if (ret) {
			LOG_WRN("Call `hio_rtc_get_ts` failed: %d", ret);
		}

		k_mutex_unlock(&m_lock_state);

		break;
	case DL_SET_TIMESTAMP:
		LOG_DBG("Received timestamp");
		uint64_t ts;
		ret = hio_cloud_msg_unpack_set_timestamp(buf, &ts);
		if (ret) {
			LOG_ERR("Call `hio_cloud_msg_unpack_set_timestamp` failed: %d", ret);
			return ret;
		}
		ret = hio_rtc_set_ts(ts);
		if (ret) {
			LOG_ERR("Call `hio_rtc_set_ts` failed: %d", ret);
			return ret;
		}
		break;
	case DL_DOWNLOAD_CONFIG:
		LOG_DBG("Received config");

		struct hio_cloud_msg_dlconfig config;
		ret = hio_cloud_msg_unpack_config(buf, &config);
		if (ret) {
			LOG_ERR("Call `hio_cloud_msg_unpack_config` failed: %d", ret);
			return ret;
		}
		ret = hio_cloud_process_dlconfig(&config);
		if (ret) {
			LOG_ERR("Call `hio_cloud_process_dlconfig` failed: %d", ret);
			return ret;
		}
		break;
	case DL_DOWNLOAD_DATA:
		LOG_DBG("Received data");
		if (m_user_cb) {
			union hio_cloud_event_data data = {
				.recv.buf = &p[1],
				.recv.len = len - 1,
			};

			m_user_cb(HIO_CLOUD_EVENT_RECV, &data, m_user_data);
		} else {
			LOG_WRN("No user callback set");
		}
		break;
	case DL_DOWNLOAD_SHELL:
		LOG_DBG("Received shell");
		struct hio_cloud_msg_dlshell msg;
		ret = hio_cloud_msg_unpack_dlshell(buf, &msg);
		if (ret) {
			LOG_ERR("Call `hio_cloud_msg_unpack_dlshell` failed: %d", ret);
			return ret;
		}
		ret = hio_cloud_process_dlshell(&msg, upbuf);
		if (ret) {
			LOG_ERR("Call `hio_cloud_process_dlshell` failed: %d", ret);
			return ret;
		}
		break;
	case DL_DOWNLOAD_FIRMWARE:
		LOG_DBG("Received firmware");
		struct hio_cloud_msg_dlfirmware firmware;
		ret = hio_cloud_msg_unpack_dlfirmware(buf, &firmware);
		if (ret) {
			LOG_ERR("Call `hio_cloud_msg_unpack_dlfirmware` failed: %d", ret);
			return ret;
		}
		ret = hio_cloud_process_dlfirmware(&firmware, upbuf);
		if (ret) {
			LOG_ERR("Call `hio_cloud_process_dlfirmware` failed: %d", ret);
			return ret;
		}
		break;
	default:
		LOG_ERR("Unknown downlink type: %d", type);
		break;
	}

	return 0;
}

static void poll_work_handler(struct k_work *work)
{
	int ret = hio_cloud_recv();
	if (ret) {
		LOG_ERR("Call `hio_cloud_recv` failed: %d", ret);
		return;
	}
}

static K_WORK_DEFINE(m_poll_work, poll_work_handler);

static void poll_timer_handler(struct k_timer *timer)
{
	k_work_submit_to_queue(&m_work_q, &m_poll_work);
}

static K_TIMER_DEFINE(m_poll_timer, poll_timer_handler, NULL);

/*
 * @param end             Deadline of the whole transfer: the uplink, the
 *                        downlink and the uplink of its response all get the
 *                        time left until it.
 * @param defer_downlink  When true, an appended downlink is NOT fetched or
 *                        processed here; instead EVENT_POLL_DEFERRED is set and
 *                        send_finish() schedules the poll worker to pull and
 *                        process it on the work queue, once per send call. Used
 *                        by the send functions, which run on the application
 *                        stack (hio_cloud_send_data), so heavy downlink work
 *                        (config/shell/firmware DFU write, reboot) never runs on
 *                        the app stack. The FLAP server holds an unprocessed
 *                        downlink for the next poll, so the re-fetch on the
 *                        worker is safe.
 */
static int transfer(struct hio_buf *buf, k_timepoint_t end, bool defer_downlink)
{
	int ret;

	bool has_downlink = hio_buf_get_used(buf) == 0;
	LOG_INF("HAS_DOWNLINK: %d", has_downlink);

	if (hio_buf_get_used(buf) > 0) {
		ret = m_backend->uplink(buf, &has_downlink, sys_timepoint_timeout(end));
		if (ret) {
			LOG_ERR("Call `transfer_uplink` for buf failed: %d", ret);
			return ret;
		}
		hio_buf_reset(buf);

		m_state_last_seen_ts = k_uptime_get();

		k_mutex_lock(&m_lock_state, K_FOREVER);

		ret = hio_rtc_get_ts(&m_state_last_seen_ts);

		if (ret) {
			LOG_WRN("Call `hio_rtc_get_ts` failed: %d", ret);
		}

		k_mutex_unlock(&m_lock_state);
	}

	if (has_downlink) {
		if (defer_downlink) {
			/* Do not fetch/process the downlink on the caller's stack;
			 * let the poll worker pull it (server holds it). */
			k_event_post(&m_cloud_events, EVENT_POLL_DEFERRED);
			return 0;
		}

		has_downlink = false;

		ret = m_backend->downlink(buf, &has_downlink, sys_timepoint_timeout(end));
		if (ret) {
			LOG_ERR("Call `hio_cloud_transfer_downlink` failed: %d", ret);
			return ret;
		}

		k_mutex_lock(&m_lock_state, K_FOREVER);

		ret = hio_rtc_get_ts(&m_state_last_seen_ts);

		if (ret) {
			LOG_WRN("Call `hio_rtc_get_ts` failed: %d", ret);
		}

		k_mutex_unlock(&m_lock_state);

		struct hio_buf upbuf = {
			.mem = hio_buf_get_mem(buf) + hio_buf_get_used(buf),
			.size = hio_buf_get_free(buf),
			.len = 0,
		};

		ret = process_downlink(buf, &upbuf);
		if (ret) {
			LOG_ERR("Call `process_downlink` failed: %d", ret);
			return ret;
		}

		if (hio_buf_get_used(&upbuf) > 0) {
			ret = m_backend->uplink(&upbuf, &has_downlink, sys_timepoint_timeout(end));
			if (ret) {
				LOG_ERR("Call `hio_cloud_transfer_uplink` for upbuf failed: %d",
					ret);
				return ret;
			}
		}
	}

	if (has_downlink) {
		k_work_submit_to_queue(&m_work_q, &m_poll_work);
	}

	return 0;
}

#define ASERT_SESSION_AND_OPTIONS(pmutex)                                                          \
	if (m_session.id == 0) {                                                                   \
		LOG_WRN("Session ID is not set");                                                  \
		k_mutex_unlock(pmutex);                                                            \
		return -EPERM;                                                                     \
	}                                                                                          \
	if (m_options == NULL) {                                                                   \
		LOG_WRN("Options is not set");                                                     \
		k_mutex_unlock(pmutex);                                                            \
		return -EPERM;                                                                     \
	}

static int create_session(void)
{
	int ret;

	k_mutex_lock(&m_lock, K_FOREVER);

	hio_buf_reset(&m_transfer_buf);

	ret = hio_cloud_msg_pack_create_session(&m_transfer_buf);
	if (ret) {
		LOG_ERR("Call `hio_cloud_msg_pack_create_session` failed: %d", ret);
		k_mutex_unlock(&m_lock);
		return ret;
	}

	LOG_INF("m_transfer_buf.used: %d", hio_buf_get_used(&m_transfer_buf));
	LOG_INF("m_transfer_buf.free: %d", hio_buf_get_free(&m_transfer_buf));

	ret = transfer(&m_transfer_buf, sys_timepoint_calc(K_FOREVER), false);
	if (ret) {
		LOG_ERR("Call `transfer` failed: %d", ret);
		k_mutex_unlock(&m_lock);
		return ret;
	}

	k_mutex_unlock(&m_lock);

	LOG_INF("Session created");

	return 0;
}

static int upload_decoder(void)
{
	int ret;

	k_mutex_lock(&m_lock_state, K_FOREVER);
	if (m_session.id == 0) {
		LOG_ERR("Session ID is not set");
		k_mutex_unlock(&m_lock_state);
		return -EPERM;
	}
	k_mutex_unlock(&m_lock_state);

	k_mutex_lock(&m_lock, K_FOREVER);

	if (m_options->decoder_buf == NULL || m_options->decoder_len == 0) {
		LOG_WRN("Decoder is not set");
		k_mutex_unlock(&m_lock);
		return 0;
	}

	if (m_session.decoder_hash != m_options->decoder_hash) {
		LOG_INF("Uploading decoder hash: %08llx", m_options->decoder_hash);

		hio_buf_reset(&m_transfer_buf);

		ret = hio_cloud_msg_pack_decoder(&m_transfer_buf, m_options->decoder_hash,
						 m_options->decoder_buf, m_options->decoder_len);
		if (ret) {
			LOG_ERR("Call `hio_cloud_msg_pack_decoder` failed: %d", ret);
			k_mutex_unlock(&m_lock);
			return ret;
		}

		ret = transfer(&m_transfer_buf, sys_timepoint_calc(K_FOREVER), false);
		if (ret) {
			LOG_ERR("Call `transfer` failed: %d", ret);
			k_mutex_unlock(&m_lock);
			return ret;
		}

		m_session.decoder_hash = m_options->decoder_hash;

		LOG_INF("Uploading decoder finished");
	}

	k_mutex_unlock(&m_lock);

	return 0;
}

static int upload_encoder(void)
{
	int ret;

	k_mutex_lock(&m_lock_state, K_FOREVER);
	if (m_session.id == 0) {
		LOG_ERR("Session ID is not set");
		k_mutex_unlock(&m_lock_state);
		return -EPERM;
	}
	k_mutex_unlock(&m_lock_state);

	k_mutex_lock(&m_lock, K_FOREVER);

	if (m_options->encoder_buf == NULL || m_options->encoder_len == 0) {
		LOG_INF("Encoder is not set");
		k_mutex_unlock(&m_lock);
		return 0;
	}

	if (m_session.encoder_hash != m_options->encoder_hash) {
		LOG_INF("Uploading encoder hash: %08llx", m_options->encoder_hash);

		hio_buf_reset(&m_transfer_buf);

		ret = hio_cloud_msg_pack_encoder(&m_transfer_buf, m_options->encoder_hash,
						 m_options->encoder_buf, m_options->encoder_len);
		if (ret) {
			LOG_ERR("Call `hio_cloud_msg_pack_encoder` failed: %d", ret);
			k_mutex_unlock(&m_lock);
			return ret;
		}

		ret = transfer(&m_transfer_buf, sys_timepoint_calc(K_FOREVER), false);
		if (ret) {
			LOG_ERR("Call `transfer` failed: %d", ret);
			k_mutex_unlock(&m_lock);
			return ret;
		}

		m_session.encoder_hash = m_options->encoder_hash;

		LOG_INF("Uploading encoder finished");
	}

	k_mutex_unlock(&m_lock);

	return 0;
}

static int upload_config(void)
{
	int ret;

	k_mutex_lock(&m_lock_state, K_FOREVER);
	if (m_session.id == 0) {
		LOG_ERR("Session ID is not set");
		k_mutex_unlock(&m_lock_state);
		return -EPERM;
	}
	k_mutex_unlock(&m_lock_state);

	k_mutex_lock(&m_lock, K_FOREVER);

	/* The config is not locked while packed: repack when it changed or got
	 * saved meanwhile, so that no unsaved value or a mix of old and new
	 * saved values is uploaded */
	for (int i = 0;; i++) {
		uint32_t gen = hio_config_get_gen();
		bool dirty = hio_config_is_dirty();

		hio_buf_reset(&m_transfer_buf);

		/* A local error comes again on every attempt: the init goes on
		 * without the config. */
		ret = hio_cloud_msg_pack_config(&m_transfer_buf);
		if (ret) {
			LOG_WRN("Call `hio_cloud_msg_pack_config` failed: %d, config not uploaded",
				ret);
			k_mutex_unlock(&m_lock);
			return 0;
		}

		if (hio_config_get_gen() == gen && hio_config_is_dirty() == dirty) {
			break;
		}

		if (i == 2) {
			LOG_ERR("Config keeps changing");
			k_mutex_unlock(&m_lock);
			return -EAGAIN;
		}
	}

	uint64_t hash;

	ret = hio_cloud_msg_get_hash(&m_transfer_buf, &hash);
	if (ret) {
		LOG_WRN("Call `hio_cloud_msg_get_hash` failed: %d, config not uploaded", ret);
		k_mutex_unlock(&m_lock);
		return 0;
	}

	if (m_session.config_hash != hash) {
		LOG_INF("Uploading config hash: %08llx", hash);

		ret = transfer(&m_transfer_buf, sys_timepoint_calc(K_FOREVER), false);
		if (ret) {
			LOG_ERR("Call `transfer` failed: %d", ret);
			k_mutex_unlock(&m_lock);
			return ret;
		}

		/* Read by hio_cloud_get_session_config_hash() under m_lock_state */
		k_mutex_lock(&m_lock_state, K_FOREVER);
		m_session.config_hash = hash;
		k_mutex_unlock(&m_lock_state);

		LOG_INF("Uploading config finished");
	}

	k_mutex_unlock(&m_lock);

	return 0;
}

#if defined(CONFIG_MCUBOOT_IMG_MANAGER)
/* The image state at boot: the first call of firmware_confirmed() confirms the
 * image, so boot_is_img_confirmed() tells nothing about the update after it. */
static bool m_img_state_read;
static bool m_img_confirmed_at_boot;

/* Fails only when the ack is to be sent again; the update id is kept until then. */
static int firmware_confirmed(void)
{
	int ret;

	hio_cloud_uuid_t fuid;

	if (!m_img_state_read) {
		m_img_confirmed_at_boot = boot_is_img_confirmed();
		m_img_state_read = true;
	}

	/* The session proves that the running image works: keep it, also when the update
	 * did not come from the cloud (e.g. AT$FW) or its id was not stored */
	if (!boot_is_img_confirmed()) {
		if (boot_write_img_confirmed()) {
			/* MCUboot reverts the image at the next reset, so there is no update
			 * to ack; the old image drops the id after that reset. */
			LOG_ERR("Failed to confirm image");
			return 0;
		}

		LOG_INF("Marked image as OK");
	}

	ret = hio_cloud_util_get_firmware_update_id(fuid);
	if (ret) {
		return 0; // No firmware update ID
	}

	if (m_img_confirmed_at_boot) {
		/* The image of the update did not take (MCUboot reverted it), or the update
		 * was handled before: there is nothing to ack */
		LOG_WRN("Image confirmed before, dropping the firmware update id");
		hio_cloud_util_delete_firmware_update_id();
		return 0;
	}

	struct hio_cloud_upfirmware upfirmware = {
		.target = "app",
		.type = "ack",
		.id = fuid,
	};

	k_mutex_lock(&m_lock, K_FOREVER);

	hio_buf_reset(&m_transfer_buf);

	ret = hio_cloud_msg_pack_firmware(&m_transfer_buf, &upfirmware);
	if (ret) {
		LOG_ERR("hio_cloud_msg_pack_firmware failed: %d", ret);
		k_mutex_unlock(&m_lock);
		return ret;
	}

	ret = transfer(&m_transfer_buf, sys_timepoint_calc(K_FOREVER), false);
	if (ret) {
		LOG_ERR("Call `transfer` failed: %d", ret);
		k_mutex_unlock(&m_lock);
		return ret;
	}

	k_mutex_unlock(&m_lock);

	/* Dropped only once the cloud has received the ack */
	hio_cloud_util_delete_firmware_update_id();

	return 0;
}
#endif

/* Retries the step until it succeeds, with a pause between the attempts.
 * Returns -EPERM without retrying when the step requires a session that is not
 * set, so the caller can restart from CREATE SESSION. */
static int init_step(const char *name, int (*step)(void))
{
	int ret;

	for (;;) {
		m_backend->wait_ready(K_FOREVER);

		LOG_INF("Running %s", name);

		ret = step();
		if (ret == -EPERM) {
			LOG_WRN("%s requires a session", name);
			return ret;
		}
		if (ret) {
			LOG_ERR("%s failed: %d", name, ret);
			k_sleep(INIT_STEP_RETRY_DELAY);
			continue;
		}

		return 0;
	}
}

#if defined(CONFIG_HIO_CLOUD_SPOOL)
/* Reads the spool state into RAM on the cloud thread, so that the first save
 * does not walk the spool directory inside the deadline of a send. Before
 * m_lock, which the init then holds until the session is set up. Ends the hold
 * of the sends from hio_cloud_init() on (see hio_cloud_spool_tx_boot()), also
 * with the spool inactive. */
static void spool_preload(void)
{
	hio_cloud_spool_tx_boot_done();

	if (!spool_active()) {
		return;
	}

	int ret = hio_spool_preload();
	if (ret) {
		LOG_ERR("Call `hio_spool_preload` failed: %d", ret);
	}
}
#endif

static void init_work_handler(struct k_work *work)
{
	LOG_INF("Initializing Start");

#if defined(CONFIG_HIO_CLOUD_SPOOL)
	spool_preload();
#endif

	k_mutex_lock(&m_lock, K_FOREVER);

	hio_buf_reset(&m_transfer_buf);

	for (;;) {
		init_step("CREATE SESSION", create_session);

		/* The session proves the new image can reach the cloud: confirm
		 * it and ack the update before the long uploads below, so a
		 * reboot during them cannot revert a working image. A failed ack
		 * is sent again, as any failed step. */
#if defined(CONFIG_MCUBOOT_IMG_MANAGER)
		if (init_step("CONFIRM FIRMWARE", firmware_confirmed)) {
			continue;
		}
#endif

		if (init_step("UPLOAD DECODER", upload_decoder)) {
			continue;
		}

		if (init_step("UPLOAD ENCODER", upload_encoder)) {
			continue;
		}

		if (init_step("UPLOAD CONFIG", upload_config)) {
			continue;
		}

		break;
	}

	k_mutex_unlock(&m_lock);

	k_event_post(&m_cloud_events, EVENT_INITIALIZED_SET);

	if (!K_TIMEOUT_EQ(m_poll_period, K_NO_WAIT)) {
		k_timer_start(&m_poll_timer, m_poll_period, m_poll_period);
	}
}

static K_WORK_DEFINE(m_init_work, init_work_handler);

int hio_cloud_init(struct hio_cloud_options *options)
{
	int ret;

	if (!options) {
		LOG_ERR("Invalid argument");
		return -EINVAL;
	}

	if (is_started()) {
		LOG_ERR("Already initialized");
		return -EALREADY;
	}

	k_work_queue_init(&m_work_q);

	hio_cloud_config_init();

	uint32_t serial_number;

	ret = hio_info_get_serial_number_uint32(&serial_number);
	if (ret) {
		LOG_ERR("Call `hio_info_get_serial_number_uint32` failed: %d", ret);
		return ret;
	}

	const char *claim_token_str;
	ret = hio_info_get_claim_token(&claim_token_str);
	if (ret) {
		LOG_ERR("Call `hio_info_get_claim_token` failed: %d", ret);
		return ret;
	}

	if (!strcmp(claim_token_str, "(unset)")) {
		LOG_ERR("Claim token is not set");
		return -EPERM;
	}

	uint8_t token[16];

	size_t size = hex2bin(claim_token_str, strlen(claim_token_str), token, sizeof(token));
	if (size != sizeof(token)) {
		LOG_ERR("Call `hex2bin` failed");
		return -EINVAL;
	}

	ret = m_backend->init(serial_number, token);
	if (ret) {
		LOG_ERR("Call `hio_cloud_transfer_init` failed: %d", ret);
		return ret;
	}

	/* Publish the options and start the work queue only after all the
	 * validations above passed, so a failed init leaves the module inert. */
	m_options = options;

	k_work_queue_start(&m_work_q, m_work_q_stack, K_THREAD_STACK_SIZEOF(m_work_q_stack),
			   WORK_Q_PRIORITY, NULL);
	k_thread_name_set(&m_work_q.thread, "hio_cloud");

#if defined(CONFIG_HIO_CLOUD_SPOOL)
	/* The sends store their messages until the init work is past the
	 * spool: transfer() does not wait for the session */
	hio_cloud_spool_tx_boot();
#endif

	k_event_post(&m_cloud_events, EVENT_STARTED_SET);

	k_work_submit_to_queue(&m_work_q, &m_init_work);

	return 0;
}

int hio_cloud_wait_initialized(k_timeout_t timeout)
{
	if (k_event_wait(&m_cloud_events, EVENT_INITIALIZED_SET, false, K_NO_WAIT)) {
		return 0;
	}

	LOG_DBG("Waiting for initialized to be set");

	if (k_event_wait(&m_cloud_events, EVENT_INITIALIZED_SET, false, timeout)) {
		LOG_DBG("Initialized has been set - continuing");
		return 0;
	}

	return -ETIMEDOUT;
}

int hio_cloud_is_initialized(bool *initialized)
{
	if (!initialized) {
		return -EINVAL;
	}
	*initialized = k_event_test(&m_cloud_events, EVENT_INITIALIZED_SET) != 0;
	return 0;
}

int hio_cloud_set_callback(hio_cloud_cb user_cb, void *user_data)
{
	k_mutex_lock(&m_lock, K_FOREVER);

	m_user_cb = user_cb;
	m_user_data = user_data;

	k_mutex_unlock(&m_lock);

	return 0;
}

int hio_cloud_set_poll_interval(k_timeout_t interval)
{
	m_poll_period = interval;

	if ((m_cloud_events.events & EVENT_INITIALIZED_SET) == 0) {
		return 0;
	}

	if (K_TIMEOUT_EQ(m_poll_period, K_NO_WAIT)) {
		k_timer_stop(&m_poll_timer);
	} else {
		k_timer_start(&m_poll_timer, m_poll_period, m_poll_period);
	}

	return 0;
}

int hio_cloud_poll_immediately(void)
{
	int ret;

	if (!is_started()) {
		LOG_WRN("Cloud is not initialized");
		return -EPERM;
	}

	ret = k_work_submit_to_queue(&m_work_q, &m_poll_work);
	if (ret < 0) {
		LOG_ERR("Call `k_work_submit_to_queue` failed: %d", ret);
		return ret;
	}

	return 0;
}

static int send_data(const void *buf, size_t len, k_timeout_t timeout, bool spool);

int hio_cloud_send(const void *buf, size_t len)
{
	bool spool = spool_active();
	k_timeout_t timeout = K_FOREVER;

#if defined(CONFIG_HIO_CLOUD_SPOOL)
	/* K_FOREVER is refused with the spool active */
	if (spool) {
		timeout = K_SECONDS(g_hio_cloud_config.spool_send_timeout);
	}
#endif

	return send_data(buf, len, timeout, spool);
}

/* Common exit of the send functions: releases m_lock (taken by the caller),
 * schedules the poll worker when a transfer of the call deferred a downlink
 * (also of a drained message), and logs success. Passes @p ret through. */
static int send_finish(int ret)
{
	bool poll = k_event_clear(&m_cloud_events, EVENT_POLL_DEFERRED) != 0;

	k_mutex_unlock(&m_lock);

	/* Once the lock is free, so that the poll does not wait for it */
	if (poll) {
		k_work_submit_to_queue(&m_work_q, &m_poll_work);
	}

	if (!ret) {
		LOG_INF("Request SEND finished");
	}

	return ret;
}

/* Transfers m_transfer_buf; m_lock must be held */
static int send_transfer(k_timepoint_t end)
{
	int ret = transfer(&m_transfer_buf, end, true);

	if (ret) {
		LOG_ERR("Call `transfer` failed: %d", ret);
	}

	return ret;
}

/* Encodes the data message of @p cb with @p user_data into m_transfer_buf,
 * replacing what it held; m_lock must be held. The callback runs with
 * m_encoding set, so that a cloud call from it fails with -EDEADLK. */
static int encode_cb(hio_cloud_data_encode_cb cb, void *user_data)
{
	int ret;

	hio_buf_reset(&m_transfer_buf);

	m_encoding = true;
	ret = hio_cloud_msg_pack_data_cb(&m_transfer_buf, m_options->decoder_hash, cb, user_data);
	m_encoding = false;

	if (ret) {
		LOG_ERR("Call `hio_cloud_msg_pack_data_cb` failed: %d", ret);
	}

	return ret;
}

#if defined(CONFIG_HIO_CLOUD_SPOOL)
/* Longest wait for the spool lock after a transfer: the delete of the sent
 * message and the save after a failure. An export holds the lock while its
 * callback writes a line out, which must not stop the send for ever. */
#define SPOOL_LOCK_TIMEOUT K_SECONDS(30)

/* The drain sends a message only with this much of the deadline left for
 * each of its fragments, as the transport needs it before the attempt of each
 * fragment (TRANSFER_ATTEMPT_MIN of hio_cloud_transfer.c) [s] */
#define SPOOL_DRAIN_FRAGMENT_MIN_S 5

/* Longest drain of a send call, which holds the cloud lock meanwhile */
#define SPOOL_DRAIN_MAX K_SECONDS(CONFIG_HIO_CLOUD_SPOOL_DRAIN_MAX)

/* Wait for the spool lock before a step that needs the deadline @p end: at
 * most SPOOL_LOCK_TIMEOUT and at most until @p end */
static k_timeout_t spool_lock_timeout(k_timepoint_t end)
{
	k_timepoint_t lock_end = sys_timepoint_calc(SPOOL_LOCK_TIMEOUT);

	if (sys_timepoint_cmp(end, lock_end) < 0) {
		lock_end = end;
	}

	return sys_timepoint_timeout(lock_end);
}

/* Retries the delete of the message marked sent; the spool lock must be held.
 * Clears the mark once the message is gone.
 *
 * @retval 0  No message is marked sent (any more).
 * @retval <0 The delete failed again; the message stays marked sent. */
static int spool_delete_sent_locked(void)
{
	hio_spool_id id;

	if (!hio_cloud_spool_get_sent(&id)) {
		return 0;
	}

	int ret = hio_spool_delete(id);

	if (ret && ret != -ENOENT) {
		LOG_ERR("Call `hio_spool_delete` of sent message %llu failed: %d",
			(unsigned long long)id, ret);
		return ret;
	}

	hio_cloud_spool_set_sent(NULL);

	return 0;
}

/* Stores the message in m_transfer_buf; waits at most @p timeout for the spool
 * lock. With @p inflight (write-ahead, before the transfer), the stored message
 * is marked in flight in the same hold of the lock, so that no export takes it
 * before its transfer; a message marked sent is deleted before, and while its
 * delete fails nothing is stored, so that a failed delete after the transfer
 * cannot take its mark (and let it go out again). m_lock must be held: no
 * transfer runs then, so any earlier in-flight mark is stale (left by a cleanup
 * that timed out) and is replaced.
 *
 * @retval 0         Stored as @p id.
 * @retval -EBUSY    The spool lock was not acquired.
 * @retval -EAGAIN   The RTC is not set.
 * @retval -EALREADY With @p inflight: a message marked sent cannot be deleted.
 * @retval <0        Another save error. */
static int spool_store_current(k_timeout_t timeout, bool inflight, hio_spool_id *id)
{
	if (hio_cloud_spool_lock(timeout)) {
		LOG_WRN("Spool lock not acquired, message not stored");
		return -EBUSY;
	}

	int ret = inflight ? spool_delete_sent_locked() : 0;

	if (ret) {
		ret = -EALREADY;
	} else {
		ret = hio_spool_save(hio_buf_get_mem(&m_transfer_buf),
				     hio_buf_get_used(&m_transfer_buf), id);
	}

	hio_cloud_spool_set_inflight(!ret && inflight ? id : NULL);

	hio_cloud_spool_unlock();

	if (ret == -EALREADY) {
		LOG_WRN("Message not stored: a sent message is not deleted");
	} else if (ret) {
		LOG_ERR("Call `hio_spool_save` failed: %d", ret);
	}

	return ret;
}

/* After the transfer of the stored message @p id (the current one or a
 * drained one), marked in flight: deletes it when @p transfer_ret is 0 and
 * clears its in-flight mark. A sent message whose delete fails is marked sent
 * instead: the drain only deletes it, the export skips it. Waits at most
 * SPOOL_LOCK_TIMEOUT for the spool lock; then the message stays stored with
 * its in-flight mark (until the next save or drain replaces or clears it), and
 * a sent one goes out again later (an accepted duplicate).
 *
 * @return Whether the message is sent and deleted, so that the drain may
 *         start or go on. */
static bool spool_finish_transfer(hio_spool_id id, int transfer_ret)
{
	int ret = hio_cloud_spool_lock(SPOOL_LOCK_TIMEOUT);

	if (ret) {
		LOG_ERR("Spool lock not acquired, message %llu stays stored",
			(unsigned long long)id);
		return false;
	}

	if (!transfer_ret) {
		ret = hio_spool_delete(id);

		/* Dropped by a save in the meantime (drop-oldest): gone already */
		if (ret == -ENOENT) {
			ret = 0;
		}

		if (ret) {
			/* Never overwritten: the write-ahead save and the drain
			 * delete a message marked sent first, or stop */
			__ASSERT(!hio_cloud_spool_get_sent(NULL), "sent message overwritten");
			hio_cloud_spool_set_sent(&id);
		}
	}

	hio_cloud_spool_set_inflight(NULL);

	hio_cloud_spool_unlock();

	if (ret) {
		LOG_ERR("Call `hio_spool_delete` failed: %d", ret);
	}

	return !transfer_ret && !ret;
}

#if defined(CONFIG_ZTEST)
/* Calls of spool_drain(), for the tests */
int hio_cloud_test_drain_calls;
#endif

/* Whether the time left until @p end is enough for a drained message of
 * @p fragments fragments */
static bool drain_time_left(k_timepoint_t end, int fragments)
{
	k_timepoint_t need = sys_timepoint_calc(K_SECONDS(SPOOL_DRAIN_FRAGMENT_MIN_S * fragments));

	return sys_timepoint_cmp(end, need) >= 0;
}

/* Fragments of the uplink of the message in m_transfer_buf, at least 1 */
static int drain_fragments(void)
{
	int fragments = 0;

	if (m_backend->uplink_fragments) {
		fragments = m_backend->uplink_fragments(hio_buf_get_used(&m_transfer_buf));
	}

	return MAX(fragments, 1);
}

/* First step of a drain, under the spool lock: clears a stale in-flight mark
 * and retries the delete of the message marked sent (it must not go out
 * again).
 *
 * @retval 0  Done; nothing is marked sent.
 * @retval <0 The delete failed again: the drain stops. */
static int drain_start_locked(void)
{
	/* No transfer runs while m_lock is held: a mark left by a cleanup that
	 * timed out would hide its message from the export */
	hio_cloud_spool_set_inflight(NULL);

	return spool_delete_sent_locked();
}

/* Next step of a drain, under the spool lock: picks the message after
 * @p *id (with @p first the oldest one), loads it into m_transfer_buf and
 * marks it in flight. The drain visits each message at most once, so a
 * message it cannot load does not stop it.
 *
 * @retval 0  Loaded as @p *id and marked in flight.
 * @retval 1  Skipped (@p *id is the one picked); the drain goes on.
 * @retval <0 The drain stops: -ENOENT no message left, -ETIMEDOUT the load
 *            took the time left for the transfer, -EBUSY an export
 *            transaction holds the spool now, -EAGAIN or other error. */
static int drain_load_locked(k_timepoint_t end, bool first, hio_spool_id *id)
{
	int ret = first ? hio_spool_peek(id) : hio_spool_read_after(*id, id);

	if (ret) {
		if (ret != -ENOENT) {
			LOG_ERR("Call `hio_spool_%s` failed: %d", first ? "peek" : "read_after",
				ret);
		}

		return ret;
	}

	hio_buf_reset(&m_transfer_buf);

	ret = hio_spool_load(*id, &m_transfer_buf);

	/* LittleFS reports corrupt metadata also when one read of the flash went
	 * wrong: the message is given up only when the next load fails too */
	if (ret == -EFAULT) {
		LOG_WRN("Call `hio_spool_load` failed: %d, retrying", ret);
		ret = hio_spool_load(*id, &m_transfer_buf);
	}

	switch (ret) {
	case 0:
		break;

	case -ENODATA: /* Empty */
	case -EFAULT:  /* Corrupt (LFS_ERR_CORRUPT) */
		LOG_ERR("Message %llu unreadable (%d), deleted", (unsigned long long)*id, ret);

		ret = hio_spool_delete(*id);
		if (ret && ret != -ENOENT) {
			LOG_ERR("Call `hio_spool_delete` failed: %d", ret);
		}

		return 1;

	case -EAGAIN:
		LOG_WRN("Call `hio_spool_load` failed: %d", ret);
		return ret;

	default:
		/* -EFBIG: bigger than the transfer buffer, left to the export,
		 * which streams it; any other error may pass */
		LOG_WRN("Message %llu skipped: %d", (unsigned long long)*id, ret);
		return 1;
	}

	if (!drain_time_left(end, drain_fragments())) {
		return -ETIMEDOUT;
	}

	/* A begin since the check of the drain loop. The begin moves without
	 * the spool lock, so one right after this check still finds this
	 * message in transfer: the accepted duplicate of the message in
	 * transfer at the begin. */
	if (hio_cloud_spool_tx_held()) {
		return -EBUSY;
	}

	hio_cloud_spool_set_inflight(id);

	return 0;
}

/* Sends the stored messages, oldest first, in the time left until @p end but
 * for at most SPOOL_DRAIN_MAX; m_lock must be held. Starts with the cleanup of
 * drain_start_locked(), also with no time left. Each message is picked, loaded
 * and marked in flight in one hold of the spool lock, sent without it, then
 * deleted. The drain stops when the time left is under SPOOL_DRAIN_FRAGMENT_MIN_S
 * per fragment of the next message, at a transfer error, at a delete error (the
 * message is marked sent), when the spool lock stays busy, and before each
 * message while an export transaction holds the spool. */
static void spool_drain(k_timepoint_t end)
{
	k_timepoint_t drain_end = sys_timepoint_calc(SPOOL_DRAIN_MAX);
	hio_spool_id id = 0;
	int sent = 0;
	int ret;

#if defined(CONFIG_ZTEST)
	hio_cloud_test_drain_calls++;
#endif

	/* The cloud lock is held for at most SPOOL_DRAIN_MAX of the deadline */
	if (sys_timepoint_cmp(end, drain_end) < 0) {
		drain_end = end;
	}

	if (hio_cloud_spool_lock(spool_lock_timeout(drain_end))) {
		LOG_WRN("Spool lock not acquired, drain stopped");
		return;
	}

	ret = drain_start_locked();

	hio_cloud_spool_unlock();

	/* Nothing is loaded without the time for one fragment */
	for (bool first = true; !ret && !hio_cloud_spool_tx_held() && drain_time_left(drain_end, 1);
	     first = false) {
		if (hio_cloud_spool_lock(spool_lock_timeout(drain_end))) {
			LOG_WRN("Spool lock not acquired, drain stopped");
			break;
		}

		ret = drain_load_locked(drain_end, first, &id);

		hio_cloud_spool_unlock();

		if (ret > 0) {
			ret = 0;
			continue;
		}

		if (ret || !spool_finish_transfer(id, send_transfer(drain_end))) {
			break;
		}

		sent++;
	}

	if (sent) {
		LOG_INF("Drained %d stored message(s)", sent);
	}
}

/* Puts the variant of the message to store into m_transfer_buf: the one of
 * @p spool_cb with @p user_data; without @p spool_cb, m_transfer_buf holds the
 * message to send, which is the one stored then. m_lock must be held.
 *
 * @retval 0  m_transfer_buf holds the variant to store.
 * @retval <0 @p spool_cb failed: the message cannot be stored. */
static int encode_spool_variant(hio_cloud_data_encode_cb spool_cb, void *user_data)
{
	if (!spool_cb) {
		return 0;
	}

	int ret = encode_cb(spool_cb, user_data);

	if (ret) {
		LOG_WRN("Spool variant not encoded, message not stored");
	}

	return ret;
}

/* Stores the message (its variant of @p spool_cb, see
 * encode_spool_variant()), waiting at most SPOOL_LOCK_TIMEOUT for the spool
 * lock.
 *
 * @retval 0  Stored.
 * @retval <0 Not stored. */
static int spool_store_variant(hio_cloud_data_encode_cb spool_cb, void *user_data)
{
	hio_spool_id id = 0;
	int ret = encode_spool_variant(spool_cb, user_data);

	return ret ? ret : spool_store_current(SPOOL_LOCK_TIMEOUT, false, &id);
}

/* With no time left for the transfer: stores the message, see
 * spool_store_variant().
 *
 * @retval HIO_CLOUD_SEND_SPOOLED Stored.
 * @retval -ETIMEDOUT             Not stored either. */
static int spool_store_no_time(hio_cloud_data_encode_cb spool_cb, void *user_data)
{
	LOG_WRN("No time left for the transfer");

	return spool_store_variant(spool_cb, user_data) ? -ETIMEDOUT : HIO_CLOUD_SEND_SPOOLED;
}

/* write-ahead with no time left for the transfer after the save of the
 * message: @p save_ret and @p id of spool_store_current().
 *
 * @retval HIO_CLOUD_SEND_SPOOLED Stored (the message stays).
 * @retval -ETIMEDOUT             Not stored. */
static int spool_wa_no_time(int save_ret, hio_spool_id id)
{
	LOG_WRN("No time left for the transfer after the save");

	if (save_ret) {
		return -ETIMEDOUT;
	}

	spool_finish_transfer(id, -ETIMEDOUT);

	return HIO_CLOUD_SEND_SPOOLED;
}

/* send_spooled() while an export transaction holds the spool: stores the
 * message without a transfer (spool_store_variant()), in both modes and
 * with or without time left, so that nothing leaves the spool meanwhile. A
 * message that cannot be stored is sent without the spool and without a
 * drain, while there is time for it. Each callback is called at most once.
 *
 * @retval HIO_CLOUD_SEND_SPOOLED Stored.
 * @retval 0                      Not stored, sent.
 * @retval <0                     Neither: the error of @p data_cb, the
 *                                transfer error, -ETIMEDOUT with no time
 *                                left. */
static int send_held(k_timepoint_t end, hio_cloud_data_encode_cb data_cb,
		     hio_cloud_data_encode_cb spool_cb, void *user_data)
{
	int ret;

	/* Without spool_cb the message to send is the one stored */
	if (data_cb && !spool_cb) {
		ret = encode_cb(data_cb, user_data);
		if (ret) {
			return ret;
		}

		data_cb = NULL;
	}

	if (!spool_store_variant(spool_cb, user_data)) {
		return HIO_CLOUD_SEND_SPOOLED;
	}

	if (data_cb && !sys_timepoint_expired(end)) {
		ret = encode_cb(data_cb, user_data);
		if (ret) {
			return ret;
		}
	}

	if (sys_timepoint_expired(end)) {
		LOG_WRN("No time left for the transfer");
		return -ETIMEDOUT;
	}

	return send_transfer(end);
}

/* Sends a data message with the spool active, as the `spool-mode` config item
 * says; m_lock must be held. m_transfer_buf holds the message, unless
 * @p data_cb with @p user_data encodes it here. @p spool_cb with @p user_data
 * (only with @p data_cb) encodes the variant to store; without it, the
 * message sent is the one stored. Each callback is called at most once, and
 * with @p spool_cb the message of @p data_cb is never stored. With no time
 * left for the transfer the message is stored, in both modes. While an export
 * transaction holds the spool, see send_held().
 *
 * @retval 0                      Sent.
 * @retval HIO_CLOUD_SEND_SPOOLED Not sent, stored.
 * @retval <0                     Neither sent nor stored: the error of
 *                                @p data_cb, the transfer error, -ETIMEDOUT
 *                                with no time left. */
static int send_spooled(k_timepoint_t end, hio_cloud_data_encode_cb data_cb,
			hio_cloud_data_encode_cb spool_cb, void *user_data)
{
	bool write_ahead = g_hio_cloud_config.spool_mode != HIO_CLOUD_SPOOL_MODE_ON_FAILURE;
	hio_spool_id id = 0;
	int ret;

	if (hio_cloud_spool_tx_held()) {
		return send_held(end, data_cb, spool_cb, user_data);
	}

	/* The message to send first, unless it is not the one stored and
	 * write-ahead stores first, or there is no time to send it */
	if (data_cb && (!spool_cb || (!write_ahead && !sys_timepoint_expired(end)))) {
		ret = encode_cb(data_cb, user_data);
		if (ret) {
			return ret;
		}

		data_cb = NULL;
	}

	if (sys_timepoint_expired(end)) {
		return spool_store_no_time(spool_cb, user_data);
	}

	if (!write_ahead) {
		ret = send_transfer(end);
		if (!ret) {
			spool_drain(end);
			return 0;
		}

		/* A failed transfer leaves the frame in m_transfer_buf, the one
		 * stored unless spool_cb encodes another */
		if (spool_store_variant(spool_cb, user_data)) {
			return ret;
		}

		return HIO_CLOUD_SEND_SPOOLED;
	}

	/* write-ahead: the save waits for the spool lock at most SPOOL_LOCK_TIMEOUT
	 * and at most until the deadline. A variant that cannot be encoded is
	 * not stored, as after a failed save (-ECANCELED). */
	int save_ret = encode_spool_variant(spool_cb, user_data)
			       ? -ECANCELED
			       : spool_store_current(spool_lock_timeout(end), true, &id);

	if (sys_timepoint_expired(end)) {
		/* The spool lock stayed busy until the deadline; m_transfer_buf
		 * still holds the variant to store */
		if (save_ret == -EBUSY) {
			return spool_store_no_time(NULL, NULL);
		}

		return spool_wa_no_time(save_ret, id);
	}

	/* The message to send, after the stored variant of spool_cb */
	if (data_cb) {
		ret = encode_cb(data_cb, user_data);
		if (ret) {
			if (save_ret) {
				return ret;
			}

			/* The stored message stays: what the application wanted stored */
			spool_finish_transfer(id, ret);

			return HIO_CLOUD_SEND_SPOOLED;
		}

		if (sys_timepoint_expired(end)) {
			return spool_wa_no_time(save_ret, id);
		}
	}

	ret = send_transfer(end);

	/* Not stored: the result of the transfer. Without the spool lock (-EBUSY)
	 * or the RTC (-EAGAIN), or with a sent message not deleted (-EALREADY),
	 * the spool is left alone. */
	if (save_ret) {
		if (!ret && save_ret != -EBUSY && save_ret != -EAGAIN && save_ret != -EALREADY) {
			spool_drain(end);
		}

		return ret;
	}

	bool drain = spool_finish_transfer(id, ret);

	if (ret) {
		return HIO_CLOUD_SEND_SPOOLED;
	}

	if (drain) {
		spool_drain(end);
	}

	return 0;
}
#endif

/* Body of hio_cloud_send_data(); m_lock must be held. @p spool: through the
 * spool, see send_spooled(). */
static int send_data_locked(const void *buf, size_t len, k_timepoint_t end, bool spool)
{
	int ret;

	LOG_INF("Request SEND started");

	hio_buf_reset(&m_transfer_buf);

	ret = hio_cloud_msg_pack_data(&m_transfer_buf, m_options->decoder_hash, buf, len);
	if (ret) {
		LOG_ERR("Call `hio_cloud_msg_pack_data` failed: %d", ret);
		return ret;
	}

#if defined(CONFIG_HIO_CLOUD_SPOOL)
	if (spool) {
		return send_spooled(end, NULL, NULL, NULL);
	}
#else
	ARG_UNUSED(spool);
#endif

	return send_transfer(end);
}

/* hio_cloud_send_data() with the spool decided by the caller */
static int send_data(const void *buf, size_t len, k_timeout_t timeout, bool spool)
{
	int ret;

	if (!buf || !len || forever_refused(timeout, spool)) {
		return -EINVAL;
	}

	if (!is_started()) {
		LOG_WRN("Cloud is not initialized");
		return -EPERM;
	}

	ret = lock_transfer_buf(K_FOREVER);
	if (ret) {
		return ret;
	}

	/* The timeout applies to the transfer only: the deadline counts from the lock */
	ret = send_data_locked(buf, len, sys_timepoint_calc(timeout), spool);

	return send_finish(ret);
}

int hio_cloud_send_data(const void *buf, size_t len, k_timeout_t timeout)
{
	return send_data(buf, len, timeout, spool_active());
}

/* Body of hio_cloud_send_data_cb_spool_cb(); m_lock must be held. @p spool:
 * through the spool, see send_spooled(); only then is @p spool_cb used. */
static int send_cb_locked(hio_cloud_data_encode_cb data_cb, hio_cloud_data_encode_cb spool_cb,
			  void *user_data, k_timepoint_t end, bool spool)
{
	int ret;

	/* No time left for the transfer: do not let the callback encode in vain.
	 * Through the spool, the message is still encoded and stored. */
	if (!spool && sys_timepoint_expired(end)) {
		return -ETIMEDOUT;
	}

	LOG_INF("Request SEND started");

#if defined(CONFIG_HIO_CLOUD_SPOOL)
	if (spool) {
		return send_spooled(end, data_cb, spool_cb, user_data);
	}
#endif
	ARG_UNUSED(spool_cb);

	ret = encode_cb(data_cb, user_data);
	if (ret) {
		return ret;
	}

	/* A transfer with no time left would fail and count against the server
	 * address in the transport failover */
	if (sys_timepoint_expired(end)) {
		LOG_WRN("Deadline expired while encoding");
		hio_buf_reset(&m_transfer_buf);
		return -ETIMEDOUT;
	}

	return send_transfer(end);
}

int hio_cloud_send_data_cb(hio_cloud_data_encode_cb cb, void *user_data, k_timeout_t timeout)
{
	return hio_cloud_send_data_cb_spool_cb(cb, NULL, user_data, timeout);
}

int hio_cloud_send_data_cb_spool_cb(hio_cloud_data_encode_cb data_cb,
				    hio_cloud_data_encode_cb spool_cb, void *user_data,
				    k_timeout_t timeout)
{
	int ret;
	bool spool = spool_active();

	if (!data_cb || forever_refused(timeout, spool)) {
		return -EINVAL;
	}

	if (!is_started()) {
		LOG_WRN("Cloud is not initialized");
		return -EPERM;
	}

	k_timepoint_t end = sys_timepoint_calc(timeout);

	ret = lock_transfer_buf(sys_timepoint_timeout(end));
	if (ret) {
		return ret;
	}

	ret = send_cb_locked(data_cb, spool_cb, user_data, end, spool);

	return send_finish(ret);
}

int hio_cloud_recv(void)
{
	int ret;

	if (!is_started()) {
		LOG_WRN("Cloud is not initialized");
		return -EPERM;
	}

	/* Bounded, so that a hanging poll does not keep the lock from the senders */
	k_timepoint_t end = sys_timepoint_calc(POLL_TIMEOUT);

	ret = lock_transfer_buf(sys_timepoint_timeout(end));
	if (ret) {
		return ret;
	}

	LOG_DBG("Request RECV started");

	hio_buf_reset(&m_transfer_buf);

	ret = transfer(&m_transfer_buf, end, false);

	if (ret) {
		LOG_ERR("Call `transfer` failed: %d", ret);
		k_mutex_unlock(&m_lock);
		return ret;
	}

	k_mutex_unlock(&m_lock);

	LOG_DBG("Request RECV finished");

	return 0;
}

int hio_cloud_get_last_seen_ts(int64_t *ts)
{
	if (!ts) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock_state, K_FOREVER);

	ASERT_SESSION_AND_OPTIONS(&m_lock_state)

	*ts = m_state_last_seen_ts;

	k_mutex_unlock(&m_lock_state);

	return 0;
}

struct config_hash_cache {
	bool valid;
	/* The hash switches from the current to the saved values with unsaved
	 * changes, and a save changes the saved values without counting as a
	 * change (gen), so the dirty flag is part of the key */
	bool dirty;
	uint32_t gen;
	int nmodules;
	uint64_t hash;
};

static K_MUTEX_DEFINE(m_config_hash_lock);
static struct config_hash_cache m_config_hash_cache;

static int count_modules_cb(const struct hio_config *module, void *user_data)
{
	(*(int *)user_data)++;
	return 0;
}

int hio_cloud_get_config_hash(uint64_t *hash)
{
	int ret;

	if (!hash) {
		return -EINVAL;
	}

	/* Modules only get registered, never removed, so a new module changes
	 * the count and invalidates the cache */
	int nmodules = 0;
	hio_config_iter_modules(count_modules_cb, &nmodules);

	k_mutex_lock(&m_config_hash_lock, K_FOREVER);

	struct config_hash_cache *cache = &m_config_hash_cache;
	uint32_t gen = hio_config_get_gen();
	bool dirty = hio_config_is_dirty();

	if (!cache->valid || cache->gen != gen || cache->dirty != dirty ||
	    cache->nmodules != nmodules) {
		uint64_t value;

		ret = hio_cloud_msg_config_hash(&value);
		if (ret) {
			LOG_ERR("Call `hio_cloud_msg_config_hash` failed: %d", ret);
			k_mutex_unlock(&m_config_hash_lock);
			return ret;
		}

		/* Do not cache a hash of a config that changed meanwhile */
		cache->valid = hio_config_get_gen() == gen && hio_config_is_dirty() == dirty;
		cache->dirty = dirty;
		cache->gen = gen;
		cache->nmodules = nmodules;
		cache->hash = value;
	}

	*hash = cache->hash;

	k_mutex_unlock(&m_config_hash_lock);

	return 0;
}

int hio_cloud_get_session_config_hash(uint64_t *hash)
{
	if (!hash) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock_state, K_FOREVER);

	if (m_session.id == 0) {
		k_mutex_unlock(&m_lock_state);
		return -ENODATA;
	}

	*hash = m_session.config_hash;

	k_mutex_unlock(&m_lock_state);

	return 0;
}

int hio_cloud_get_dfu_status(struct hio_cloud_dfu_status *status)
{
	if (!status) {
		return -EINVAL;
	}

	hio_cloud_process_get_dfu_status(status);

	return 0;
}

int hio_cloud_firmware_update(const char *firmware)
{
	int ret;

	size_t len = strlen(firmware);
	if (len == 0) {
		LOG_ERR("Invalid argument `firmware` is empty");
		return -EINVAL;
	}

	if (len > 200) {
		LOG_ERR("Invalid argument `firmware` is too long");
		return -EINVAL;
	}

	if (!is_started()) {
		LOG_WRN("Cloud is not initialized");
		return -EPERM;
	}

	ret = lock_transfer_buf(K_FOREVER);
	if (ret) {
		return ret;
	}

	LOG_INF("Request FIRMWARE UPDATE started");

	hio_buf_reset(&m_transfer_buf);

	struct hio_cloud_upfirmware upfirmware = {
		.target = "app",
		.type = "download",
		.max_length = 256,
		.firmware = firmware,
	};

	ret = hio_cloud_msg_pack_firmware(&m_transfer_buf, &upfirmware);
	if (ret) {
		LOG_ERR("Call `hio_cloud_msg_pack_firmware` failed: %d", ret);
		k_mutex_unlock(&m_lock);
		return ret;
	}

	ret = transfer(&m_transfer_buf, sys_timepoint_calc(K_FOREVER), false);

	if (ret) {
		LOG_ERR("Call `transfer` failed: %d", ret);
		k_mutex_unlock(&m_lock);
		return ret;
	}

	k_mutex_unlock(&m_lock);

	return 0;
}
