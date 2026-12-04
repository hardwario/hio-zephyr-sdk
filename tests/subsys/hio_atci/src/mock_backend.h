/*
 * Copyright (c) 2025 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#ifndef TESTS_SUBSYS_HIO_ATCI_MOCK_BACKEND_H_
#define TESTS_SUBSYS_HIO_ATCI_MOCK_BACKEND_H_

/* Mock ATCI transport backend: an RX ring filled by the test and a TX capture
 * buffer of everything the subsystem writes. Shared by the hio_atci and the
 * hio_cloud_atci tests; the test defines its ATCI instance on mock_backend
 * with HIO_ATCI_DEFINE(). */

/* HIO includes */
#include <hio/hio_atci.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>

/* Standard includes */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MOCK_RX_RING_SIZE 1024
#define MOCK_TX_CAP_SIZE  4096

struct mock_backend_state {
	/* RX ring filled by the test, drained by the ATCI thread via read(). */
	uint8_t rx_buf[MOCK_RX_RING_SIZE];
	volatile size_t rx_head; /* write index (test) */
	volatile size_t rx_tail; /* read index (ATCI thread) */
	struct k_spinlock rx_lock;

	/* TX capture: everything the subsystem writes is accumulated here. */
	char tx_buf[MOCK_TX_CAP_SIZE];
	volatile size_t tx_len;
	struct k_spinlock tx_lock;

	hio_atci_backend_handler_t handler;
	void *handler_ctx;
};

extern struct mock_backend_state m_mock;

extern const struct hio_atci_backend mock_backend;

void mock_tx_reset(void);

void mock_feed(const char *s);

/* Copy the current TX capture into a NUL-terminated caller buffer. */
size_t mock_tx_snapshot(char *dst, size_t dst_size);

/* Poll the capture buffer until `needle` appears or `timeout_ms` elapses. */
bool mock_tx_wait_for(const char *needle, int timeout_ms);

#endif /* TESTS_SUBSYS_HIO_ATCI_MOCK_BACKEND_H_ */
