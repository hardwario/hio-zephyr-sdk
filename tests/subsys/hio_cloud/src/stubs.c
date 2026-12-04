/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* Link stubs for the hio_cloud.c externals. Only the init handshake (CREATE
 * SESSION answered by SET SESSION), the packets of the guarded functions and a
 * shell downlink answered by a shell uplink are functional; config/decoder/encoder
 * uploads are skipped (no decoder and encoder set, the config hash matches the
 * session). */

#include "fake_backend.h"
#include "hio_cloud_config.h"
#include "hio_cloud_msg.h"
#include "hio_cloud_process.h"

/* HIO includes */
#include <hio/hio_buf.h>
#include <hio/hio_cloud.h>
#include <hio/hio_config.h>
#include <hio/hio_info.h>
#include <hio/hio_rtc.h>

/* Standard includes */
#include <errno.h>
#include <string.h>

int hio_cloud_msg_pack_create_session(struct hio_buf *buf)
{
	return hio_buf_append_u8(buf, UL_CREATE_SESSION);
}

int hio_cloud_msg_unpack_set_session(struct hio_buf *buf, struct hio_cloud_session *session)
{
	memset(session, 0, sizeof(*session));
	session->id = 1;

	return 0;
}

int hio_cloud_msg_unpack_set_timestamp(struct hio_buf *buf, int64_t *timestamp)
{
	return -ENOTSUP;
}

int hio_cloud_msg_pack_decoder(struct hio_buf *buf, uint64_t hash, const uint8_t *decoder_buf,
			       size_t decoder_len)
{
	return -ENOTSUP;
}

int hio_cloud_msg_pack_encoder(struct hio_buf *buf, uint64_t hash, const uint8_t *encoder_buf,
			       size_t encoder_len)
{
	return -ENOTSUP;
}

int hio_cloud_msg_pack_config(struct hio_buf *buf)
{
#if TEST_CONFIG_PACK_FAIL
	/* e.g. the config does not fit */
	return -ENOSPC;
#else
	return 0;
#endif
}

int hio_cloud_msg_unpack_config(struct hio_buf *buf, struct hio_cloud_msg_dlconfig *config)
{
	return -ENOTSUP;
}

int hio_cloud_msg_get_hash(struct hio_buf *buf, uint64_t *hash)
{
	/* Same as the session config hash: no config upload */
	*hash = 0;

	return 0;
}

int hio_cloud_msg_config_hash(uint64_t *hash)
{
	return -ENOTSUP;
}

int hio_cloud_msg_unpack_dlshell(struct hio_buf *buf, struct hio_cloud_msg_dlshell *msg)
{
	/* The commands are not looked at, see hio_cloud_process_dlshell() */
	return 0;
}

int hio_cloud_msg_pack_firmware(struct hio_buf *buf, const struct hio_cloud_upfirmware *upfirmware)
{
	/* A real packet type, different from the data packet, so that a nested
	 * hio_cloud_firmware_update() that gets through visibly breaks the message */
	int ret = hio_buf_append_u8(buf, UL_UPLOAD_FIRMWARE);

	if (ret) {
		return ret;
	}

	if (!upfirmware->firmware) {
		/* The ack of an update: its id, for the test to check */
		return hio_buf_append_mem(buf, upfirmware->id, sizeof(hio_cloud_uuid_t));
	}

	return hio_buf_append_str(buf, upfirmware->firmware);
}

int hio_cloud_msg_unpack_dlfirmware(struct hio_buf *buf,
				    struct hio_cloud_msg_dlfirmware *dlfirmware)
{
	return -ENOTSUP;
}

int hio_cloud_process_dlconfig(struct hio_cloud_msg_dlconfig *msg)
{
	return -ENOTSUP;
}

int hio_cloud_process_dlshell(struct hio_cloud_msg_dlshell *msg, struct hio_buf *buf)
{
	/* The response, which hio_cloud.c sends in the same transfer */
	return hio_buf_append_u8(buf, UL_UPLOAD_SHELL);
}

int hio_cloud_process_dlfirmware(struct hio_cloud_msg_dlfirmware *msg, struct hio_buf *buf)
{
	return -ENOTSUP;
}

void hio_cloud_process_get_dfu_status(struct hio_cloud_dfu_status *status)
{
	memset(status, 0, sizeof(*status));
}

#if TEST_SPOOL
/* The real hio_cloud_config.c (the spool items): its module is captured for
 * test_config_spool_items and gets the defaults, as the real registration
 * without stored settings */
const struct hio_config *g_stub_config_module;

int hio_config_register(struct hio_config *module)
{
	g_stub_config_module = module;

	for (int i = 0; i < module->nitems; i++) {
		const struct hio_config_item *item = &module->items[i];

		switch (item->type) {
		case HIO_CONFIG_TYPE_INT:
			*(int *)item->variable = item->default_int;
			break;
		case HIO_CONFIG_TYPE_ENUM:
			memcpy(item->variable, &item->default_enum, item->size);
			break;
		case HIO_CONFIG_TYPE_STRING:
			strncpy(item->variable, item->default_string, item->size - 1);
			break;
		default:
			break;
		}
	}

	memcpy(module->final, module->interim, module->size);

	return 0;
}
#else
int hio_cloud_config_init(void)
{
	return 0;
}
#endif

uint32_t g_stub_serial_number = STUB_SERIAL_NUMBER;
const char *g_stub_claim_token = STUB_CLAIM_TOKEN;
int g_stub_info_state;
int g_stub_claim_token_ret;
int64_t g_stub_rtc_ts;

/* As subsys/hio_info/hio_info.c: the state of the PIB first, -EINVAL for the
 * serial number 0 */
int hio_info_get_serial_number_uint32(uint32_t *serial_number)
{
	*serial_number = g_stub_serial_number;

	if (g_stub_info_state) {
		return g_stub_info_state;
	}

	if (!g_stub_serial_number) {
		return -EINVAL;
	}

	return 0;
}

/* As subsys/hio_info/hio_info.c: the token and the state of the PIB */
int hio_info_get_claim_token(const char **claim_token)
{
	*claim_token = g_stub_claim_token;

	return g_stub_claim_token_ret ? g_stub_claim_token_ret : g_stub_info_state;
}

int hio_rtc_set_ts(int64_t ts)
{
	return 0;
}

int hio_rtc_get_ts(int64_t *ts)
{
	*ts = g_stub_rtc_ts;

	return 0;
}

uint32_t hio_config_get_gen(void)
{
	return 0;
}

bool hio_config_is_dirty(void)
{
	return false;
}

int hio_config_iter_modules(hio_config_module_cb_t cb, void *user_data)
{
	return 0;
}
