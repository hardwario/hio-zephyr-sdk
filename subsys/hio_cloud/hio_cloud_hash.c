/*
 * Copyright (c) 2025 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* XOR-folded SHA-256 of the cloud protocol, declared in hio_cloud_util.h */

#include "hio_cloud_util.h"

/* Nordic includes */
#include <ncs_version.h>

/* Standard includes */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

/* Zephyr includes */
#include <zephyr/logging/log.h>

/* Part of the log module of hio_cloud_util.c, as before the split */
LOG_MODULE_DECLARE(cloud_util, CONFIG_HIO_CLOUD_LOG_LEVEL);

int hio_cloud_hash_begin(struct hio_cloud_hash *h)
{
#if IS_ENABLED(CONFIG_HIO_CLOUD_HASH_MBEDTLS)
	int ret;

	mbedtls_sha256_init(&h->ctx);
	ret = mbedtls_sha256_starts(&h->ctx, 0);
	if (ret) {
		LOG_ERR("Call `mbedtls_sha256_starts` failed: %d", ret);
		mbedtls_sha256_free(&h->ctx);
		return -EINVAL;
	}
#elif IS_ENABLED(CONFIG_HIO_CLOUD_HASH_PSA)
	psa_status_t status;

#if NCS_VERSION_NUMBER >= 0x30400
	/* PSA_HASH_OPERATION_INIT is an empty initializer `{ }` here, which is
	 * not valid in an assignment */
	h->op = psa_hash_operation_init();
#else
	h->op = PSA_HASH_OPERATION_INIT;
#endif
	status = psa_hash_setup(&h->op, PSA_ALG_SHA_256);
	if (status != PSA_SUCCESS) {
		LOG_ERR("Call `psa_hash_setup` failed: %d", status);
		return -EINVAL;
	}
#else
	int ret;

	ret = tc_sha256_init(&h->s);
	if (ret != TC_CRYPTO_SUCCESS) {
		LOG_ERR("Call `tc_sha256_init` failed: %d", ret);
		return -EINVAL;
	}
#endif

	return 0;
}

int hio_cloud_hash_update(struct hio_cloud_hash *h, const void *data, size_t len)
{
#if IS_ENABLED(CONFIG_HIO_CLOUD_HASH_MBEDTLS)
	int ret;

	ret = mbedtls_sha256_update(&h->ctx, data, len);
	if (ret) {
		LOG_ERR("Call `mbedtls_sha256_update` failed: %d", ret);
		mbedtls_sha256_free(&h->ctx);
		return -EINVAL;
	}
#elif IS_ENABLED(CONFIG_HIO_CLOUD_HASH_PSA)
	psa_status_t status;

	status = psa_hash_update(&h->op, data, len);
	if (status != PSA_SUCCESS) {
		LOG_ERR("Call `psa_hash_update` failed: %d", status);
		psa_hash_abort(&h->op);
		return -EINVAL;
	}
#else
	int ret;

	ret = tc_sha256_update(&h->s, data, len);
	if (ret != TC_CRYPTO_SUCCESS) {
		LOG_ERR("Call `tc_sha256_update` failed: %d", ret);
		return -EINVAL;
	}
#endif

	return 0;
}

int hio_cloud_hash_finish(struct hio_cloud_hash *h, uint8_t hash[8])
{
	uint8_t digest[32];

#if IS_ENABLED(CONFIG_HIO_CLOUD_HASH_MBEDTLS)
	int ret;

	ret = mbedtls_sha256_finish(&h->ctx, digest);
	if (ret) {
		LOG_ERR("Call `mbedtls_sha256_finish` failed: %d", ret);
		mbedtls_sha256_free(&h->ctx);
		return -EINVAL;
	}
	mbedtls_sha256_free(&h->ctx);
#elif IS_ENABLED(CONFIG_HIO_CLOUD_HASH_PSA)
	psa_status_t status;
	size_t hash_len;

	status = psa_hash_finish(&h->op, digest, sizeof(digest), &hash_len);
	if (status != PSA_SUCCESS) {
		LOG_ERR("Call `psa_hash_finish` failed: %d", status);
		psa_hash_abort(&h->op);
		return -EINVAL;
	}
#else
	int ret;

	ret = tc_sha256_final(digest, &h->s);
	if (ret != TC_CRYPTO_SUCCESS) {
		LOG_ERR("Call `tc_sha256_final` failed: %d", ret);
		return -EINVAL;
	}
#endif

	for (int i = 0; i < 8; i++) {
		hash[i] = digest[i] ^ digest[8 + i] ^ digest[16 + i] ^ digest[24 + i];
	}

	return 0;
}

void hio_cloud_hash_abort(struct hio_cloud_hash *h)
{
#if IS_ENABLED(CONFIG_HIO_CLOUD_HASH_MBEDTLS)
	mbedtls_sha256_free(&h->ctx);
#elif IS_ENABLED(CONFIG_HIO_CLOUD_HASH_PSA)
	psa_hash_abort(&h->op);
#else
	/* TinyCrypt keeps no external resources tied to the state struct. */
#endif
}

int hio_cloud_calculate_hash(uint8_t hash[8],
			     const uint8_t *buf1, size_t len1,
			     const uint8_t *buf2, size_t len2)
{
	int ret;
	struct hio_cloud_hash h;

	ret = hio_cloud_hash_begin(&h);
	if (ret) {
		return ret;
	}

	ret = hio_cloud_hash_update(&h, buf1, len1);
	if (ret) {
		return ret;
	}

	if (buf2 != NULL && len2 > 0) {
		ret = hio_cloud_hash_update(&h, buf2, len2);
		if (ret) {
			return ret;
		}
	}

	return hio_cloud_hash_finish(&h, hash);
}
