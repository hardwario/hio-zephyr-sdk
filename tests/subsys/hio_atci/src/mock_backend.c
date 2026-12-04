/*
 * Copyright (c) 2025 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#include "mock_backend.h"

/* HIO includes */
#include <hio/hio_atci.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

/* Standard includes */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct mock_backend_state m_mock;

static int mock_init(const struct hio_atci_backend *backend, const void *config,
		     hio_atci_backend_handler_t handler, void *ctx)
{
	ARG_UNUSED(backend);
	ARG_UNUSED(config);

	m_mock.handler = handler;
	m_mock.handler_ctx = ctx;

	return 0;
}

static int mock_enable(const struct hio_atci_backend *backend)
{
	ARG_UNUSED(backend);
	return 0;
}

static int mock_disable(const struct hio_atci_backend *backend)
{
	ARG_UNUSED(backend);
	return 0;
}

static int mock_write(const struct hio_atci_backend *backend, const void *data, size_t length,
		      size_t *cnt)
{
	ARG_UNUSED(backend);

	k_spinlock_key_t key = k_spin_lock(&m_mock.tx_lock);

	size_t space = MOCK_TX_CAP_SIZE - m_mock.tx_len;
	size_t n = MIN(space, length);

	if (n) {
		memcpy(&m_mock.tx_buf[m_mock.tx_len], data, n);
		m_mock.tx_len += n;
	}

	k_spin_unlock(&m_mock.tx_lock, key);

	if (cnt) {
		/* Report the full length as accepted so the core does not block on
		 * a TXDONE event (the mock has effectively unlimited capacity for
		 * the test payloads). */
		*cnt = length;
	}

	return 0;
}

static int mock_read(const struct hio_atci_backend *backend, void *data, size_t length, size_t *cnt)
{
	ARG_UNUSED(backend);

	k_spinlock_key_t key = k_spin_lock(&m_mock.rx_lock);

	size_t n = 0;
	uint8_t *out = data;

	while (n < length && m_mock.rx_tail != m_mock.rx_head) {
		out[n++] = m_mock.rx_buf[m_mock.rx_tail];
		m_mock.rx_tail = (m_mock.rx_tail + 1) % MOCK_RX_RING_SIZE;
	}

	k_spin_unlock(&m_mock.rx_lock, key);

	if (cnt) {
		*cnt = n;
	}

	return 0;
}

static const struct hio_atci_backend_api mock_backend_api = {
	.init = mock_init,
	.enable = mock_enable,
	.disable = mock_disable,
	.write = mock_write,
	.read = mock_read,
	.update = NULL,
};

const struct hio_atci_backend mock_backend = {
	.api = &mock_backend_api,
	.ctx = NULL,
};

void mock_tx_reset(void)
{
	k_spinlock_key_t key = k_spin_lock(&m_mock.tx_lock);
	m_mock.tx_len = 0;
	m_mock.tx_buf[0] = '\0';
	k_spin_unlock(&m_mock.tx_lock, key);
}

void mock_feed(const char *s)
{
	size_t len = strlen(s);

	k_spinlock_key_t key = k_spin_lock(&m_mock.rx_lock);
	for (size_t i = 0; i < len; i++) {
		size_t next = (m_mock.rx_head + 1) % MOCK_RX_RING_SIZE;
		if (next == m_mock.rx_tail) {
			/* Ring full; should not happen for test payloads. */
			break;
		}
		m_mock.rx_buf[m_mock.rx_head] = (uint8_t)s[i];
		m_mock.rx_head = next;
	}
	k_spin_unlock(&m_mock.rx_lock, key);

	if (m_mock.handler) {
		m_mock.handler(HIO_ATCI_BACKEND_EVT_RX_RDY, m_mock.handler_ctx);
	}
}

/* Copy the current TX capture into a NUL-terminated caller buffer. */
size_t mock_tx_snapshot(char *dst, size_t dst_size)
{
	k_spinlock_key_t key = k_spin_lock(&m_mock.tx_lock);
	size_t n = MIN(m_mock.tx_len, dst_size - 1);
	memcpy(dst, m_mock.tx_buf, n);
	dst[n] = '\0';
	k_spin_unlock(&m_mock.tx_lock, key);
	return n;
}

/* Poll the capture buffer until `needle` appears or `timeout_ms` elapses. */
bool mock_tx_wait_for(const char *needle, int timeout_ms)
{
	static char snap[MOCK_TX_CAP_SIZE];
	int64_t deadline = k_uptime_get() + timeout_ms;

	while (true) {
		mock_tx_snapshot(snap, sizeof(snap));
		if (strstr(snap, needle) != NULL) {
			return true;
		}
		if (k_uptime_get() >= deadline) {
			/* One last check after the deadline. */
			mock_tx_snapshot(snap, sizeof(snap));
			return strstr(snap, needle) != NULL;
		}
		k_msleep(2);
	}
}
