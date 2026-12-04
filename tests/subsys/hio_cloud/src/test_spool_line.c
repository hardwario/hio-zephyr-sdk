/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* The export line of a stored message (hio_cloud_spool_render()) over a
 * memory source. The hash functions are wrapped by the linker (--wrap, see
 * CMakeLists.txt) to count them: every hash begun must end in exactly one
 * finish or abort, or in a failed update, which releases the hash itself. Only
 * with TEST_SPOOL. */

#include "fake_backend.h"

#include "hio_cloud_msg.h"
#include "hio_cloud_spool.h"
#include "hio_cloud_util.h"

/* HIO includes */
#include <hio/hio_cloud.h>
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

/* Crypto includes */
#include <psa/crypto.h>

/* Standard includes */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Test vector of the export format */
#define VEC_SN        2159017985U
#define VEC_STORED_AT 1763461760LL
#define VEC_LINE      "0180b0000100000000691c4a800102030405060708a101025c2d4ffbec07c65d"

static const uint8_t VEC_TOKEN[16] = {0x98, 0xa8, 0x85, 0x6b, 0xa6, 0x53, 0x4b, 0xd5,
				      0x21, 0x21, 0x76, 0xb2, 0x2f, 0x3a, 0xcb, 0xb3};
/* Message type, decoder hash, CBOR */
static const uint8_t VEC_FRAME[] = {
	UL_UPLOAD_DATA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0xa1, 0x01, 0x02,
};

/* Version, serial number, stored_at; tag */
#define LINE_PREFIX_LEN 13
#define LINE_TAG_LEN    8
#define FRAME_HDR_LEN   9
#define CBOR_MAX        16375
#define STORED_AT_MIN   946684800LL
#define PIECE_MAX       64

/* A frame with the longest CBOR the line allows, and one byte more */
#define FRAME_BUF_LEN (FRAME_HDR_LEN + CBOR_MAX + 1)
#define OUT_BUF_LEN   (2 * (LINE_PREFIX_LEN + FRAME_BUF_LEN + LINE_TAG_LEN) + 1)

/* Calls of the wrapped hash functions */
static int m_begin;
static int m_finish;
static int m_abort;
static int m_update_failed;
/* The hio_cloud_hash_update() call (1-based) to fail, 0 for none */
static int m_update_fail_at;
static int m_update_calls;

int __real_hio_cloud_hash_begin(struct hio_cloud_hash *h);
int __real_hio_cloud_hash_update(struct hio_cloud_hash *h, const void *data, size_t len);
int __real_hio_cloud_hash_finish(struct hio_cloud_hash *h, uint8_t hash[8]);
void __real_hio_cloud_hash_abort(struct hio_cloud_hash *h);

int __wrap_hio_cloud_hash_begin(struct hio_cloud_hash *h)
{
	m_begin++;

	return __real_hio_cloud_hash_begin(h);
}

int __wrap_hio_cloud_hash_update(struct hio_cloud_hash *h, const void *data, size_t len)
{
	if (++m_update_calls == m_update_fail_at) {
		/* As a failing update does: it releases the hash itself */
		m_update_failed++;
		__real_hio_cloud_hash_abort(h);

		return -EINVAL;
	}

	return __real_hio_cloud_hash_update(h, data, len);
}

int __wrap_hio_cloud_hash_finish(struct hio_cloud_hash *h, uint8_t hash[8])
{
	m_finish++;

	return __real_hio_cloud_hash_finish(h, hash);
}

void __wrap_hio_cloud_hash_abort(struct hio_cloud_hash *h)
{
	m_abort++;

	__real_hio_cloud_hash_abort(h);
}

/* Every hash begun is released exactly once */
static void assert_hash_released(void)
{
	zassert_equal(m_begin, m_finish + m_abort + m_update_failed,
		      "hash not released once: begin %d, finish %d, abort %d, failed update %d",
		      m_begin, m_finish, m_abort, m_update_failed);
}

/* Memory source of a frame, in chunks of mem_src.chunk (0: all at once) */
struct mem_src {
	const uint8_t *data;
	size_t len;
	/* Length at the second and later reads, when len2_set */
	size_t len2;
	bool len2_set;
	size_t chunk;
	/* Returned by the read err_call (1-based; 0: every read) when not 0 */
	int err;
	int err_call;
	int calls;
};

static int mem_src(void *ctx, hio_spool_chunk_cb cb, void *cb_data)
{
	struct mem_src *src = ctx;
	size_t len = src->len;

	src->calls++;

	if (src->err && (!src->err_call || src->err_call == src->calls)) {
		return src->err;
	}

	if (src->calls > 1 && src->len2_set) {
		len = src->len2;
	}

	for (size_t off = 0; off < len;) {
		size_t n = src->chunk ? MIN(src->chunk, len - off) : len - off;
		int ret = cb(src->data + off, n, cb_data);

		/* As hio_spool_load_cb(): a negative value stops the read */
		if (ret < 0) {
			return ret;
		}

		off += n;
	}

	return 0;
}

/* Output of the line callback */
struct out {
	char buf[OUT_BUF_LEN];
	size_t len;
	int calls;
	/* The call (1-based) returning fail_ret, 0 for none */
	int fail_at;
	int fail_ret;
};

static int out_cb(const char *hex, void *user_data)
{
	struct out *out = user_data;
	size_t n = strlen(hex);

	out->calls++;

	zassert_true(n >= 1 && n <= PIECE_MAX, "piece of %zu chars", n);
	zassert_true(out->len + n < sizeof(out->buf));

	for (size_t i = 0; i < n; i++) {
		zassert_true((hex[i] >= '0' && hex[i] <= '9') || (hex[i] >= 'a' && hex[i] <= 'f'),
			     "not lowercase hex: 0x%02x", hex[i]);
	}

	if (out->calls == out->fail_at) {
		return out->fail_ret;
	}

	memcpy(&out->buf[out->len], hex, n + 1);
	out->len += n;

	return 0;
}

static uint8_t m_frame[FRAME_BUF_LEN];
static struct out m_out;

/* Fills m_frame with a data frame of decoder hash 1..8 and @p cbor_len bytes of CBOR */
static size_t make_frame(size_t cbor_len)
{
	zassert_true(FRAME_HDR_LEN + cbor_len <= sizeof(m_frame));

	m_frame[0] = UL_UPLOAD_DATA;

	for (int i = 1; i < FRAME_HDR_LEN; i++) {
		m_frame[i] = i;
	}

	for (size_t i = 0; i < cbor_len; i++) {
		m_frame[FRAME_HDR_LEN + i] = (uint8_t)(i * 7 + 3);
	}

	return FRAME_HDR_LEN + cbor_len;
}

/* hio_cloud_spool_render() into m_out, checked for the release of the hash */
static int render(uint32_t sn, int64_t stored_at, struct mem_src *src)
{
	int ret = hio_cloud_spool_render(sn, VEC_TOKEN, stored_at, mem_src, src, out_cb, &m_out);

	assert_hash_released();

	return ret;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	m_begin = 0;
	m_finish = 0;
	m_abort = 0;
	m_update_failed = 0;
	m_update_fail_at = 0;
	m_update_calls = 0;
	memset(&m_out, 0, sizeof(m_out));
}

/* Pure function of its arguments; before the init so that it runs once */
ZTEST_SUITE(hio_cloud_spool_line, phase_before_init, NULL, before, NULL, NULL);

ZTEST(hio_cloud_spool_line, test_vector)
{
	struct mem_src src = {.data = VEC_FRAME, .len = sizeof(VEC_FRAME)};

	zassert_ok(render(VEC_SN, VEC_STORED_AT, &src));
	zassert_str_equal(m_out.buf, VEC_LINE);
	/* Two reads: checks and tag, then the output */
	zassert_equal(src.calls, 2);
	zassert_equal(m_begin, 1);
	zassert_equal(m_finish, 1);
	zassert_equal(m_abort, 0);
}

ZTEST(hio_cloud_spool_line, test_chunking_same_output)
{
	static char whole[OUT_BUF_LEN];
	static const size_t chunks[] = {1, 7, 128};
	size_t len = make_frame(300);
	struct mem_src src = {.data = m_frame, .len = len};

	zassert_ok(render(VEC_SN, VEC_STORED_AT, &src));
	strcpy(whole, m_out.buf);
	zassert_equal(strlen(whole), 2 * (LINE_PREFIX_LEN + len - 1 + LINE_TAG_LEN));

	for (size_t i = 0; i < ARRAY_SIZE(chunks); i++) {
		memset(&m_out, 0, sizeof(m_out));
		src = (struct mem_src){.data = m_frame, .len = len, .chunk = chunks[i]};

		zassert_ok(render(VEC_SN, VEC_STORED_AT, &src));
		zassert_str_equal(m_out.buf, whole, "chunk %zu", chunks[i]);
		/* Full pieces of 64 chars but the last */
		zassert_equal(m_out.calls, DIV_ROUND_UP(strlen(whole), PIECE_MAX));
	}

	/* The vector in chunks of 1 */
	memset(&m_out, 0, sizeof(m_out));
	src = (struct mem_src){.data = VEC_FRAME, .len = sizeof(VEC_FRAME), .chunk = 1};
	zassert_ok(render(VEC_SN, VEC_STORED_AT, &src));
	zassert_str_equal(m_out.buf, VEC_LINE);
}

ZTEST(hio_cloud_spool_line, test_tag_matches_reference)
{
	static uint8_t input[9 + 16 + LINE_PREFIX_LEN + FRAME_HDR_LEN - 1 + 300];
	size_t len = make_frame(300);
	struct mem_src src = {.data = m_frame, .len = len, .chunk = 128};
	uint8_t digest[32];
	size_t digest_len;
	uint8_t tag[LINE_TAG_LEN];
	char tag_hex[2 * LINE_TAG_LEN + 1];
	size_t n = 0;

	zassert_ok(render(VEC_SN, VEC_STORED_AT, &src));
	zassert_equal(m_out.len, 2 * (1 + 4 + 8 + 8 + 300 + 8));

	/* "hio-spool" || token || the line before the tag */
	memcpy(&input[n], "hio-spool", 9);
	n += 9;
	memcpy(&input[n], VEC_TOKEN, sizeof(VEC_TOKEN));
	n += sizeof(VEC_TOKEN);
	input[n++] = 0x01;
	sys_put_be32(VEC_SN, &input[n]);
	n += 4;
	sys_put_be64(VEC_STORED_AT, &input[n]);
	n += 8;
	memcpy(&input[n], &m_frame[1], len - 1);
	n += len - 1;
	zassert_equal(n, sizeof(input));

	zassert_equal(psa_crypto_init(), PSA_SUCCESS);
	zassert_equal(
		psa_hash_compute(PSA_ALG_SHA_256, input, n, digest, sizeof(digest), &digest_len),
		PSA_SUCCESS);
	zassert_equal(digest_len, sizeof(digest));

	for (int i = 0; i < LINE_TAG_LEN; i++) {
		tag[i] = digest[i] ^ digest[i + 8] ^ digest[i + 16] ^ digest[i + 24];
	}

	zassert_equal(bin2hex(tag, sizeof(tag), tag_hex, sizeof(tag_hex)), 2 * LINE_TAG_LEN);
	zassert_str_equal(&m_out.buf[m_out.len - 2 * LINE_TAG_LEN], tag_hex);
}

ZTEST(hio_cloud_spool_line, test_render_rejects_non_data_frame)
{
	size_t len = make_frame(3);
	struct mem_src src = {.data = m_frame, .len = len};

	m_frame[0] = UL_UPLOAD_DATA + 1;

	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -EBADMSG);
	zassert_equal(m_out.calls, 0);
}

ZTEST(hio_cloud_spool_line, test_render_rejects_short)
{
	struct mem_src src = {.data = m_frame, .len = make_frame(0)};

	/* No CBOR */
	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -EBADMSG);
	zassert_equal(m_out.calls, 0);

	/* Shorter than the header, and empty */
	src = (struct mem_src){.data = m_frame, .len = 1};
	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -EBADMSG);
	src = (struct mem_src){.data = m_frame, .len = 0};
	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -EBADMSG);
	zassert_equal(m_out.calls, 0);

	/* One byte of CBOR */
	src = (struct mem_src){.data = m_frame, .len = make_frame(1)};
	zassert_ok(render(VEC_SN, VEC_STORED_AT, &src));
	zassert_equal(m_out.len, 2 * (LINE_PREFIX_LEN + FRAME_HDR_LEN - 1 + 1 + LINE_TAG_LEN));
}

ZTEST(hio_cloud_spool_line, test_render_rejects_too_long)
{
	/* Chunks of 128 B, as hio_spool_load_cb() */
	struct mem_src src = {.data = m_frame, .len = make_frame(CBOR_MAX + 1), .chunk = 128};

	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -EFBIG);
	zassert_equal(m_out.calls, 0);
	zassert_equal(src.calls, 1);

	src = (struct mem_src){.data = m_frame, .len = make_frame(CBOR_MAX), .chunk = 128};
	zassert_ok(render(VEC_SN, VEC_STORED_AT, &src));
	zassert_equal(m_out.len,
		      2 * (LINE_PREFIX_LEN + FRAME_HDR_LEN - 1 + CBOR_MAX + LINE_TAG_LEN));
}

ZTEST(hio_cloud_spool_line, test_render_rejects_rtc_unset)
{
	struct mem_src src = {.data = VEC_FRAME, .len = sizeof(VEC_FRAME)};

	zassert_equal(render(VEC_SN, STORED_AT_MIN - 1, &src), -ERANGE);
	zassert_equal(render(VEC_SN, 0, &src), -ERANGE);
	zassert_equal(render(VEC_SN, -1, &src), -ERANGE);
	zassert_equal(m_out.calls, 0);
	/* Checked before the hash and the read */
	zassert_equal(m_begin, 0);
	zassert_equal(src.calls, 0);

	zassert_ok(render(VEC_SN, STORED_AT_MIN, &src));
	zassert_equal(strncmp(m_out.buf, "0180b0000100000000386d4380", 26), 0, "%s", m_out.buf);
}

ZTEST(hio_cloud_spool_line, test_render_sn_zero_enodev)
{
	struct mem_src src = {.data = VEC_FRAME, .len = sizeof(VEC_FRAME)};

	zassert_equal(render(0, VEC_STORED_AT, &src), -ENODEV);
	zassert_equal(m_out.calls, 0);
	/* Checked before the hash and the read */
	zassert_equal(m_begin, 0);
	zassert_equal(src.calls, 0);
}

ZTEST(hio_cloud_spool_line, test_render_null_args)
{
	struct mem_src src = {.data = VEC_FRAME, .len = sizeof(VEC_FRAME)};

	zassert_equal(
		hio_cloud_spool_render(VEC_SN, NULL, VEC_STORED_AT, mem_src, &src, out_cb, &m_out),
		-EINVAL);
	zassert_equal(hio_cloud_spool_render(VEC_SN, VEC_TOKEN, VEC_STORED_AT, NULL, &src, out_cb,
					     &m_out),
		      -EINVAL);
	zassert_equal(hio_cloud_spool_render(VEC_SN, VEC_TOKEN, VEC_STORED_AT, mem_src, &src, NULL,
					     &m_out),
		      -EINVAL);
	zassert_equal(m_begin, 0);
	zassert_equal(src.calls, 0);
}

ZTEST(hio_cloud_spool_line, test_render_cb_error_stops)
{
	struct mem_src src = {.data = m_frame, .len = make_frame(300), .chunk = 7};

	m_out.fail_at = 2;
	m_out.fail_ret = -EIO;

	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -EIO);
	zassert_equal(m_out.calls, 2);

	/* A positive value is not allowed */
	memset(&m_out, 0, sizeof(m_out));
	m_out.fail_at = 1;
	m_out.fail_ret = 1;
	src.calls = 0;

	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -EINVAL);
	zassert_equal(m_out.calls, 1);

	/* At the last piece, which holds the tag */
	memset(&m_out, 0, sizeof(m_out));
	m_out.fail_at = DIV_ROUND_UP(2 * (LINE_PREFIX_LEN + 8 + 300 + LINE_TAG_LEN), PIECE_MAX);
	m_out.fail_ret = -ENOSPC;
	src.calls = 0;

	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -ENOSPC);
	zassert_equal(m_out.calls, m_out.fail_at);
}

ZTEST(hio_cloud_spool_line, test_render_src_error)
{
	struct mem_src src = {.data = VEC_FRAME, .len = sizeof(VEC_FRAME), .err = -EIO};

	/* At the first read: nothing output, the hash aborted */
	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -EIO);
	zassert_equal(m_out.calls, 0);
	zassert_equal(m_begin, 1);
	zassert_equal(m_abort, 1);

	/* Any error passes through, -ENODATA (an empty message) too */
	src.err = -ENODATA;
	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -ENODATA);
	zassert_equal(m_out.calls, 0);

	/* At the second read, after the tag */
	src = (struct mem_src){
		.data = VEC_FRAME, .len = sizeof(VEC_FRAME), .err = -ENOENT, .err_call = 2};
	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -ENOENT);
	zassert_equal(src.calls, 2);
	zassert_equal(m_finish, 1);
}

ZTEST(hio_cloud_spool_line, test_render_src_changed_between_reads)
{
	size_t len = make_frame(300);
	struct mem_src src = {.data = m_frame, .len = len, .len2 = len - 1, .len2_set = true};

	/* Shorter: no tag at the end */
	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -EIO);
	zassert_equal(m_out.len, 2 * (LINE_PREFIX_LEN + len - 2));

	/* Longer: stops at the first byte over */
	memset(&m_out, 0, sizeof(m_out));
	src = (struct mem_src){.data = m_frame, .len = len - 1, .len2 = len, .len2_set = true};
	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -EIO);
	zassert_true(m_out.len <= 2 * (LINE_PREFIX_LEN + len - 2));
}

/* BH4: each path between hio_cloud_hash_begin() and hio_cloud_hash_finish()
 * releases the hash exactly once: abort on a rejection or a read error,
 * nothing more after a failed update */
ZTEST(hio_cloud_spool_line, test_render_releases_hash_on_every_path)
{
	struct mem_src src;

	/* Not a data message */
	src = (struct mem_src){.data = m_frame, .len = make_frame(3)};
	m_frame[0] = 0x07;
	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -EBADMSG);
	zassert_equal(m_abort, 1);

	/* No CBOR */
	src = (struct mem_src){.data = m_frame, .len = make_frame(0)};
	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -EBADMSG);
	zassert_equal(m_abort, 2);

	/* CBOR too long */
	src = (struct mem_src){.data = m_frame, .len = make_frame(CBOR_MAX + 1), .chunk = 128};
	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -EFBIG);
	zassert_equal(m_abort, 3);

	/* Read error */
	src = (struct mem_src){.data = VEC_FRAME, .len = sizeof(VEC_FRAME), .err = -EIO};
	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -EIO);
	zassert_equal(m_abort, 4);

	/* The update of the prefix fails: no abort */
	m_update_calls = 0;
	m_update_fail_at = 1;
	src = (struct mem_src){.data = VEC_FRAME, .len = sizeof(VEC_FRAME)};
	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -EINVAL);
	zassert_equal(m_abort, 4);
	zassert_equal(m_update_failed, 1);
	zassert_equal(src.calls, 0);

	/* An update of the frame fails: no abort, the read stops */
	m_update_calls = 0;
	m_update_fail_at = 3;
	src = (struct mem_src){.data = m_frame, .len = make_frame(300), .chunk = 7};
	zassert_equal(render(VEC_SN, VEC_STORED_AT, &src), -EINVAL);
	zassert_equal(m_abort, 4);
	zassert_equal(m_update_failed, 2);
	zassert_equal(m_update_calls, 3);
	zassert_equal(m_out.calls, 0);

	/* Success: finish only */
	m_update_fail_at = 0;
	src = (struct mem_src){.data = VEC_FRAME, .len = sizeof(VEC_FRAME)};
	zassert_ok(render(VEC_SN, VEC_STORED_AT, &src));
	zassert_equal(m_abort, 4);
	zassert_equal(m_finish, 1);
	zassert_equal(m_begin, 7);
}
