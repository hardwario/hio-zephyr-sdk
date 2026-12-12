/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* The spool of the cloud over the real hio_spool library on LittleFS on the
 * flash simulator, as in tests/subsys/hio_spool: a stored file holds exactly
 * the frame, a send drains it, the export line takes stored_at from the
 * identifier, and clear keeps the message in flight. Only with
 * TEST_SPOOL_LFS. */

#include "fake_backend.h"

#include "hio_cloud_config.h"
#include "hio_cloud_msg.h"
#include "hio_cloud_spool.h"
#include "hio_spool_config.h"

/* HIO includes */
#include <hio/hio_cloud.h>
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/fs/fs.h>
#include <zephyr/fs/littlefs.h>
#include <zephyr/kernel.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

/* Standard includes */
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define SPOOL_DIR "/lfs1/spool"

/* Time of the RTC stub: 2026-01-01T00:00:00Z */
#define RTC_TS 1767225600LL

/* hio_spool.c, CONFIG_ZTEST only: drops the state in RAM as a reboot does */
void hio_spool_test_reboot(void);

/* hio_cloud_spool.c, CONFIG_ZTEST only: drops the identifiers of the last
 * listing of a page, as a reboot does */
void hio_cloud_spool_test_reset(void);

/* A reboot: the state in RAM of the spool and of the pages is gone (the
 * identifiers may repeat with the RTC stub fixed) */
static void reboot(void)
{
	hio_spool_test_reboot();
	hio_cloud_spool_test_reset();
}

/* No MCUboot in the test: the largest partition of native_sim */
#define TEST_PARTITION slot1_partition

/* Test vector of the export format (serial number and token) */
#define VEC_SN    2159017985U
#define VEC_TOKEN "98a8856ba6534bd5212176b22f3acbb3"

static const uint8_t VEC_TOKEN_RAW[16] = {0x98, 0xa8, 0x85, 0x6b, 0xa6, 0x53, 0x4b, 0xd5,
					  0x21, 0x21, 0x76, 0xb2, 0x2f, 0x3a, 0xcb, 0xb3};

/* UL_UPLOAD_DATA and the decoder hash of the test options */
static const uint8_t m_hdr[HDR_LEN] = {0x06, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};

FS_LITTLEFS_DECLARE_DEFAULT_CONFIG(m_lfs_data);

static struct fs_mount_t m_mnt = {
	.type = FS_LITTLEFS,
	.fs_data = &m_lfs_data,
	.storage_dev = (void *)PARTITION_ID(TEST_PARTITION),
	.mnt_point = "/lfs1",
};

int spool_lfs_mount(void)
{
	const struct flash_area *fa;
	int ret;

	/* The flash simulator persists in flash.bin: start from scratch */
	ret = flash_area_open(PARTITION_ID(TEST_PARTITION), &fa);
	if (ret) {
		printk("flash_area_open failed: %d\n", ret);
		return ret;
	}

	ret = flash_area_erase(fa, 0, fa->fa_size);
	flash_area_close(fa);

	if (ret) {
		printk("flash_area_erase failed: %d\n", ret);
		return ret;
	}

	ret = fs_mount(&m_mnt);
	if (ret) {
		printk("fs_mount failed: %d\n", ret);
	}

	return ret;
}

/* Number of files in the spool directory; the name of the last one into
 * @p name (may be NULL) */
static int count_files(char name[MAX_FILE_NAME + 1])
{
	struct fs_dir_t dir;
	struct fs_dirent entry;
	int count = 0;
	int ret;

	fs_dir_t_init(&dir);

	ret = fs_opendir(&dir, SPOOL_DIR);
	if (ret == -ENOENT) {
		return 0;
	}

	zassert_ok(ret);

	while (!fs_readdir(&dir, &entry) && entry.name[0]) {
		if (name) {
			strcpy(name, entry.name);
		}

		count++;
	}

	zassert_ok(fs_closedir(&dir));

	return count;
}

/* Asserts the spool directory holds one file, which is the data header
 * followed by @p payload */
static void assert_one_file(const uint8_t *payload, size_t len)
{
	char name[MAX_FILE_NAME + 1];
	char path[sizeof(SPOOL_DIR) + 1 + MAX_FILE_NAME];
	uint8_t data[64];
	struct fs_file_t file;
	ssize_t n;

	zassert_equal(count_files(name), 1);
	snprintf(path, sizeof(path), SPOOL_DIR "/%s", name);

	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, path, FS_O_READ));
	n = fs_read(&file, data, sizeof(data));
	zassert_ok(fs_close(&file));

	zassert_equal(n, HDR_LEN + len, "file of %zd B", n);
	zassert_mem_equal(data, m_hdr, HDR_LEN);
	zassert_mem_equal(&data[HDR_LEN], payload, len);
}

static int send(const uint8_t *payload, size_t len)
{
	return hio_cloud_send_data(payload, len, K_SECONDS(10));
}

static bool m_sending;

static int send_payload(void *arg)
{
	ARG_UNUSED(arg);

	return send(g_payload, sizeof(g_payload));
}

/* Starts a send of g_payload in helper 0 whose uplink blocks */
static void start_send_blocked(void)
{
	g_fake.uplink_block = 1;
	m_sending = true;
	helper_start(0, send_payload, NULL);
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));
}

static void release_and_join(void)
{
	int ret = INT_MIN;

	fake_release();
	zassert_ok(helper_join(0, K_SECONDS(15), &ret));
	m_sending = false;
	zassert_ok(ret);
}

/* Stores g_payload: an on-failure send that fails */
static void store_payload(void)
{
	g_hio_cloud_config.spool_mode = HIO_CLOUD_SPOOL_MODE_ON_FAILURE;
	g_fake.uplink_ret = -EIO;

	zassert_equal(send(g_payload, sizeof(g_payload)), HIO_CLOUD_SEND_SPOOLED);

	fake_reset();
}

static enum hio_cloud_spool_mode m_mode;

static void before(void *fixture)
{
	fake_before(fixture);

	m_mode = g_hio_cloud_config.spool_mode;
	m_sending = false;
	g_hio_spool_config.size = 10;
	g_hio_spool_config.on_full = HIO_SPOOL_ON_FULL_DROP_OLDEST;
	g_stub_rtc_ts = RTC_TS;
	g_stub_serial_number = VEC_SN;
	g_stub_claim_token = VEC_TOKEN;

	zassert_ok(hio_spool_clear());
	hio_cloud_spool_test_reset();
	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT));
	hio_cloud_spool_set_inflight(NULL);
	hio_cloud_spool_set_sent(NULL);
	hio_cloud_spool_unlock();
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	/* A failed test must not leave the send blocked */
	if (m_sending) {
		fake_release();
		helper_join(0, K_SECONDS(15), NULL);
	}

	g_hio_cloud_config.spool_mode = m_mode;
	hio_cloud_spool_tx_test_set(HIO_CLOUD_SPOOL_TX_IDLE);
	g_stub_rtc_ts = 0;
	g_stub_serial_number = STUB_SERIAL_NUMBER;
	g_stub_claim_token = STUB_CLAIM_TOKEN;
}

ZTEST_SUITE(hio_cloud_spool_lfs, phase_started, NULL, before, after, NULL);

ZTEST(hio_cloud_spool_lfs, test_wa_sent_dir_empty)
{
	g_hio_cloud_config.spool_mode = HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD;

	/* Stored during the transfer, deleted once sent */
	start_send_blocked();
	assert_one_file(g_payload, sizeof(g_payload));
	release_and_join();

	zassert_equal(g_fake.uplink_count, 1);
	assert_data_msg(0, g_payload, sizeof(g_payload));
	zassert_equal(count_files(NULL), 0);
}

ZTEST(hio_cloud_spool_lfs, test_size_unlimited_active)
{
	/* -1: as many messages as fit, the spool is active */
	g_hio_spool_config.size = -1;

	zassert_equal(hio_cloud_send_data(g_payload, sizeof(g_payload), K_FOREVER), -EINVAL);
	zassert_equal(g_fake.uplink_count, 0);

	store_payload();
	assert_one_file(g_payload, sizeof(g_payload));
}

ZTEST(hio_cloud_spool_lfs, test_size_zero_inactive)
{
	g_hio_spool_config.size = 0;
	g_hio_cloud_config.spool_mode = HIO_CLOUD_SPOOL_MODE_ON_FAILURE;
	g_fake.uplink_ret = -EIO;

	/* Neither sent nor stored */
	zassert_equal(send(g_payload, sizeof(g_payload)), -EIO);
	zassert_equal(count_files(NULL), 0);

	fake_reset();
	zassert_ok(hio_cloud_send_data(g_payload, sizeof(g_payload), K_FOREVER));
	zassert_equal(g_fake.uplink_count, 1);
	assert_data_msg(0, g_payload, sizeof(g_payload));
}

ZTEST(hio_cloud_spool_lfs, test_of_error_file_is_frame)
{
	store_payload();

	assert_one_file(g_payload, sizeof(g_payload));
}

ZTEST(hio_cloud_spool_lfs, test_next_send_drains)
{
	store_payload();

	zassert_ok(send(g_payload2, sizeof(g_payload2)));

	/* The current message first, then the stored one */
	zassert_equal(g_fake.uplink_count, 2);
	assert_data_msg(0, g_payload2, sizeof(g_payload2));
	assert_data_msg(1, g_payload, sizeof(g_payload));
	zassert_equal(count_files(NULL), 0);
}

/* Output of the line callback */
struct out {
	char buf[256];
	size_t len;
};

static int out_cb(const char *hex, void *user_data)
{
	struct out *out = user_data;
	size_t n = strlen(hex);

	if (out->len + n >= sizeof(out->buf)) {
		return -ENOMEM;
	}

	memcpy(&out->buf[out->len], hex, n + 1);
	out->len += n;

	return 0;
}

/* Source of the frame in RAM for hio_cloud_spool_render() */
struct mem_src {
	const uint8_t *data;
	size_t len;
};

static int mem_src(void *ctx, hio_spool_chunk_cb cb, void *cb_data)
{
	const struct mem_src *src = ctx;

	return cb(src->data, src->len, cb_data);
}

ZTEST(hio_cloud_spool_lfs, test_read_line_stored_at_from_id)
{
	uint8_t frame[HDR_LEN + sizeof(g_payload)];
	struct mem_src src = {.data = frame, .len = sizeof(frame)};
	struct out line = {0};
	struct out expected = {0};
	hio_spool_id stored;
	hio_spool_id id = 0;
	int64_t stored_at;

	/* A second later than the RTC: the identifier is the time of the save */
	g_stub_rtc_ts = RTC_TS + 1;
	store_payload();
	zassert_ok(hio_spool_peek(&stored));
	zassert_ok(hio_spool_get_stored_at(stored, &stored_at));
	zassert_equal(stored_at, stored / 1000);
	zassert_equal(stored_at, RTC_TS + 1);

	zassert_ok(hio_cloud_spool_read(NULL, &id, out_cb, &line, K_SECONDS(1)));
	zassert_equal(id, stored);

	/* The same line rendered from the frame in RAM */
	memcpy(frame, m_hdr, HDR_LEN);
	memcpy(&frame[HDR_LEN], g_payload, sizeof(g_payload));
	zassert_ok(hio_cloud_spool_render(VEC_SN, VEC_TOKEN_RAW, stored / 1000, mem_src, &src,
					  out_cb, &expected));
	zassert_str_equal(line.buf, expected.buf);
	zassert_equal(line.len, 2 * (13 + sizeof(frame) - 1 + 8));
	zassert_equal(count_files(NULL), 1);
}

ZTEST(hio_cloud_spool_lfs, test_clear_keeps_inflight_item)
{
	hio_spool_id inflight;
	hio_spool_id id;

	zassert_ok(hio_cloud_spool_fake(2, K_SECONDS(1)));
	zassert_equal(count_files(NULL), 2);

	g_hio_cloud_config.spool_mode = HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD;
	start_send_blocked();

	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT));
	zassert_true(hio_cloud_spool_get_inflight(&inflight));
	hio_cloud_spool_unlock();

	zassert_ok(hio_cloud_spool_clear(K_SECONDS(1)));
	assert_one_file(g_payload, sizeof(g_payload));
	zassert_ok(hio_spool_peek(&id));
	zassert_equal(id, inflight);

	/* The send deletes it */
	release_and_join();
	zassert_equal(count_files(NULL), 0);
}

/* ---- The export over the real library (M2) ---- */

/* Opens and stats of files, counted from fs_counts_reset() */
static int m_fs_opens;
static int m_fs_stats;

int __real_fs_open(struct fs_file_t *zfp, const char *file_name, fs_mode_t flags);

int __wrap_fs_open(struct fs_file_t *zfp, const char *file_name, fs_mode_t flags)
{
	m_fs_opens++;

	return __real_fs_open(zfp, file_name, flags);
}

int __real_fs_stat(const char *path, struct fs_dirent *entry);

int __wrap_fs_stat(const char *path, struct fs_dirent *entry)
{
	m_fs_stats++;

	return __real_fs_stat(path, entry);
}

static void fs_counts_reset(void)
{
	m_fs_opens = 0;
	m_fs_stats = 0;
}

/* The frame of the test message @p i of hio_cloud_spool_fake() */
static void fake_frame(uint8_t frame[HDR_LEN + 16], int i)
{
	memset(frame, 0, HDR_LEN);
	frame[0] = UL_UPLOAD_DATA;
	memset(&frame[HDR_LEN], i, 16);
}

/* Asserts @p line is the line of the test message @p i stored as @p id */
static void assert_fake_line(const struct out *line, int i, hio_spool_id id)
{
	uint8_t frame[HDR_LEN + 16];
	struct mem_src src = {.data = frame, .len = sizeof(frame)};
	struct out expected = {0};

	fake_frame(frame, i);
	zassert_ok(hio_cloud_spool_render(VEC_SN, VEC_TOKEN_RAW, id / 1000, mem_src, &src, out_cb,
					  &expected));
	zassert_str_equal(line->buf, expected.buf);
}

static int read_line(const hio_spool_id *after, hio_spool_id *id, struct out *line)
{
	memset(line, 0, sizeof(*line));

	return hio_cloud_spool_read(after, id, out_cb, line, K_SECONDS(1));
}

static int pop_line(hio_spool_id *id, struct out *line)
{
	memset(line, 0, sizeof(*line));

	return hio_cloud_spool_pop(id, out_cb, line, K_SECONDS(1));
}

/* The identifiers of the stored messages, oldest first; their number */
static int stored_ids(hio_spool_id *ids, int max)
{
	int n = 0;
	int ret = hio_spool_peek(&ids[0]);

	while (!ret && ++n < max) {
		ret = hio_spool_read_after(ids[n - 1], &ids[n]);
	}

	zassert_true(!ret || ret == -ENOENT || n == max, "walk failed: %d", ret);

	return n;
}

ZTEST(hio_cloud_spool_lfs, test_pop_oldest_then_next)
{
	struct out line;
	hio_spool_id ids[2];
	hio_spool_id id = 0;

	zassert_ok(hio_cloud_spool_fake(2, K_SECONDS(1)));
	zassert_equal(stored_ids(ids, ARRAY_SIZE(ids)), 2);

	zassert_ok(pop_line(&id, &line));
	zassert_equal(id, ids[0]);
	assert_fake_line(&line, 0, ids[0]);
	zassert_equal(count_files(NULL), 1);

	zassert_ok(pop_line(&id, &line));
	zassert_equal(id, ids[1]);
	assert_fake_line(&line, 1, ids[1]);
	zassert_equal(count_files(NULL), 0);

	zassert_equal(pop_line(&id, &line), -ENOENT);
	zassert_equal(id, ids[1]);
}

/* Creates an empty file behind the library, named for the time @p ts [s] */
static void add_empty_file(int64_t ts)
{
	char path[sizeof(SPOOL_DIR) + 1 + MAX_FILE_NAME];
	struct fs_file_t file;
	time_t t = ts;
	const struct tm *tm = gmtime(&t);

	zassert_not_null(tm);
	snprintf(path, sizeof(path), SPOOL_DIR "/%04d-%02d-%02dT%02d-%02d-%02d-000Z",
		 tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday, tm->tm_hour, tm->tm_min,
		 tm->tm_sec);

	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, path, FS_O_CREATE | FS_O_WRITE));
	zassert_ok(fs_close(&file));
}

ZTEST(hio_cloud_spool_lfs, test_empty_file_deleted_on_the_way)
{
	struct out line;
	hio_spool_id valid;
	hio_spool_id id = 0;

	zassert_ok(hio_cloud_spool_fake(1, K_SECONDS(1)));
	zassert_ok(hio_spool_peek(&valid));

	/* Older than the test message; the library reads the directory again */
	add_empty_file(RTC_TS - 10);
	reboot();
	zassert_equal(count_files(NULL), 2);

	/* One open of each file */
	fs_counts_reset();
	zassert_ok(read_line(NULL, &id, &line));
	zassert_equal(m_fs_opens, 2);
	zassert_equal(m_fs_stats, 0);
	zassert_equal(id, valid);
	assert_fake_line(&line, 0, valid);
	zassert_equal(count_files(NULL), 1);

	add_empty_file(RTC_TS - 20);
	reboot();
	zassert_equal(count_files(NULL), 2);

	zassert_ok(pop_line(&id, &line));
	zassert_equal(id, valid);
	assert_fake_line(&line, 0, valid);
	zassert_equal(count_files(NULL), 0);
}

/* The message in flight is the newest: read skips it and ends at the RAM
 * bound of read_after(); the same variable as bound and result */
ZTEST(hio_cloud_spool_lfs, test_read_skips_newest_inflight)
{
	struct out line;
	hio_spool_id stored;
	hio_spool_id id = 0;

	zassert_ok(hio_cloud_spool_fake(1, K_SECONDS(1)));
	zassert_ok(hio_spool_peek(&stored));

	g_hio_cloud_config.spool_mode = HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD;
	start_send_blocked();
	zassert_equal(count_files(NULL), 2);

	zassert_ok(read_line(&id, &id, &line));
	zassert_equal(id, stored);
	assert_fake_line(&line, 0, stored);

	zassert_equal(read_line(&id, &id, &line), -ENOENT);
	zassert_equal(id, stored);
	zassert_equal(line.len, 0);

	release_and_join();
	zassert_equal(count_files(NULL), 0);
}

ZTEST(hio_cloud_spool_lfs, test_delete_missing_enoent)
{
	struct out line;
	hio_spool_id f;
	hio_spool_id g;
	hio_spool_id id = 0;

	zassert_ok(hio_cloud_spool_fake(1, K_SECONDS(1)));
	zassert_ok(hio_spool_peek(&f));

	zassert_equal(hio_cloud_spool_delete(f + 1000, K_SECONDS(1)), -ENOENT);
	zassert_ok(hio_cloud_spool_delete(f, K_SECONDS(1)));
	zassert_equal(hio_cloud_spool_delete(f, K_SECONDS(1)), -ENOENT);
	zassert_equal(count_files(NULL), 0);

	/* The spool still knows itself after the errors */
	zassert_ok(hio_cloud_spool_fake(1, K_SECONDS(1)));
	zassert_ok(hio_spool_peek(&g));
	zassert_true(g > f);

	zassert_ok(read_line(NULL, &id, &line));
	zassert_equal(id, g);
	assert_fake_line(&line, 0, g);
}

/* The message sent but not deleted: read skips it, pop deletes it and gives
 * the next one, delete reports it gone */
ZTEST(hio_cloud_spool_lfs, test_sent_slot)
{
	struct out line;
	hio_spool_id ids[3];
	hio_spool_id id = 0;

	zassert_ok(hio_cloud_spool_fake(3, K_SECONDS(1)));
	zassert_equal(stored_ids(ids, ARRAY_SIZE(ids)), 3);

	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT));
	hio_cloud_spool_set_sent(&ids[0]);
	hio_cloud_spool_unlock();

	zassert_ok(read_line(NULL, &id, &line));
	zassert_equal(id, ids[1]);
	assert_fake_line(&line, 1, ids[1]);

	zassert_ok(pop_line(&id, &line));
	zassert_equal(id, ids[1]);
	assert_fake_line(&line, 1, ids[1]);
	zassert_equal(count_files(NULL), 1);

	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT));
	zassert_false(hio_cloud_spool_get_sent(NULL));
	hio_cloud_spool_set_sent(&ids[2]);
	hio_cloud_spool_unlock();

	zassert_equal(hio_cloud_spool_delete(ids[2], K_SECONDS(1)), -ENOENT);
	zassert_equal(count_files(NULL), 0);

	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT));
	zassert_false(hio_cloud_spool_get_sent(NULL));
	hio_cloud_spool_unlock();
}

/* ---- Pages over the real library ---- */

/* Listings by the cloud (the library lists also inside read_after, which the
 * wrap does not see) */
static int m_lists;

int __real_hio_spool_list_after(const hio_spool_id *after, hio_spool_id *ids, size_t max,
				size_t *n);

int __wrap_hio_spool_list_after(const hio_spool_id *after, hio_spool_id *ids, size_t max,
				size_t *n)
{
	m_lists++;

	return __real_hio_spool_list_after(after, ids, max, n);
}

/* The end callbacks of a page */
struct lfs_page {
	hio_spool_id id;
	struct out line;
	int ends;
	hio_spool_id end_id[HIO_CLOUD_SPOOL_PAGE_BATCH];
	int end_err[HIO_CLOUD_SPOOL_PAGE_BATCH];
	struct out end_line[HIO_CLOUD_SPOOL_PAGE_BATCH];
};

static struct lfs_page m_lfs_page;

static int lfs_page_line_cb(const char *hex, void *user_data)
{
	struct lfs_page *page = user_data;

	return out_cb(hex, &page->line);
}

/* No zassert here: the page holds its lock */
static int lfs_page_end_cb(hio_spool_id id, int err, void *user_data)
{
	struct lfs_page *page = user_data;

	if (page->ends >= HIO_CLOUD_SPOOL_PAGE_BATCH) {
		return -ECANCELED;
	}

	page->end_id[page->ends] = id;
	page->end_err[page->ends] = err;
	page->end_line[page->ends] = page->line;
	page->ends++;
	memset(&page->line, 0, sizeof(page->line));

	return 0;
}

static int lfs_page_ex(const hio_spool_id *after, int count, k_timeout_t page_time)
{
	memset(&m_lfs_page, 0, sizeof(m_lfs_page));

	return hio_cloud_spool_read_page(after, count, K_SECONDS(1), page_time, &m_lfs_page.id,
					 lfs_page_line_cb, lfs_page_end_cb, &m_lfs_page);
}

static int lfs_page(const hio_spool_id *after, int count)
{
	return lfs_page_ex(after, count, K_SECONDS(60));
}

/* The page holds the lines of the test messages @p first.. in order */
static void assert_lfs_page(const hio_spool_id *ids, int first, int count)
{
	zassert_equal(m_lfs_page.ends, count, "%d lines", m_lfs_page.ends);

	for (int i = 0; i < count; i++) {
		zassert_equal(m_lfs_page.end_id[i], ids[first + i], "line %d", i);
		zassert_ok(m_lfs_page.end_err[i], "line %d", i);
		assert_fake_line(&m_lfs_page.end_line[i], first + i, ids[first + i]);
	}
}

/* One walk of the directory a page, at most HIO_CLOUD_SPOOL_PAGE_BATCH lines */
ZTEST(hio_cloud_spool_lfs, test_lfs_page_batches)
{
	static hio_spool_id ids[70];

	g_hio_spool_config.size = 100;
	zassert_ok(hio_cloud_spool_fake(ARRAY_SIZE(ids), K_SECONDS(10)));
	zassert_equal(stored_ids(ids, ARRAY_SIZE(ids)), ARRAY_SIZE(ids));

	m_lists = 0;

	zassert_ok(lfs_page(NULL, INT_MAX));
	assert_lfs_page(ids, 0, HIO_CLOUD_SPOOL_PAGE_BATCH);
	zassert_equal(m_lists, 1);

	zassert_ok(lfs_page(&ids[HIO_CLOUD_SPOOL_PAGE_BATCH - 1], INT_MAX));
	assert_lfs_page(ids, HIO_CLOUD_SPOOL_PAGE_BATCH,
			ARRAY_SIZE(ids) - HIO_CLOUD_SPOOL_PAGE_BATCH);
	zassert_equal(m_lists, 2);

	zassert_ok(lfs_page(&ids[ARRAY_SIZE(ids) - 1], INT_MAX));
	zassert_equal(m_lfs_page.ends, 0);
	zassert_equal(m_lists, 3);
	zassert_equal(count_files(NULL), ARRAY_SIZE(ids));
}

/* A full batch of two left out (the message sent, an empty one in flight):
 * the relist passes the last identifier of the batch in the buffer it lists
 * into, which the library allows (hio_spool_list_after()) */
ZTEST(hio_cloud_spool_lfs, test_lfs_page_relist_after_batch)
{
	hio_spool_id ids[4];

	/* sent < empty < test messages 0, 1: identifiers only grow, so the
	 * empty file is named after the newest one and read in before the
	 * second fake() */
	zassert_ok(hio_cloud_spool_fake(1, K_SECONDS(1)));
	add_empty_file(RTC_TS + 1);
	reboot();
	zassert_ok(hio_cloud_spool_fake(2, K_SECONDS(1)));
	zassert_equal(stored_ids(ids, ARRAY_SIZE(ids)), ARRAY_SIZE(ids));
	zassert_equal(ids[1], (RTC_TS + 1) * 1000);

	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT));
	hio_cloud_spool_set_sent(&ids[0]);
	hio_cloud_spool_set_inflight(&ids[1]);
	hio_cloud_spool_unlock();

	m_lists = 0;

	/* Test messages 0 and 1 of the second fake() */
	zassert_ok(lfs_page(NULL, 2));
	assert_lfs_page(&ids[2], 0, 2);
	zassert_equal(m_lists, 2);
	/* The empty message in flight stays */
	zassert_equal(count_files(NULL), ARRAY_SIZE(ids));
}

/* Pages of one line each (the time is up after the first message) go on with
 * the identifiers of a listing: one walk for every batch, none for a message
 * saved meanwhile, which comes in order with the next listing */
ZTEST(hio_cloud_spool_lfs, test_lfs_page_reuse)
{
	static hio_spool_id got[71];
	static hio_spool_id ids[71];
	hio_spool_id *after = NULL;
	int pages = 0;
	int lines = 0;

	g_hio_spool_config.size = 100;
	zassert_ok(hio_cloud_spool_fake(70, K_SECONDS(10)));

	m_lists = 0;

	for (;;) {
		zassert_ok(lfs_page_ex(after, INT_MAX, K_NO_WAIT));
		pages++;

		if (!m_lfs_page.ends) {
			break;
		}

		zassert_equal(m_lfs_page.ends, 1, "page %d", pages);
		zassert_true(lines < ARRAY_SIZE(got), "page %d", pages);
		zassert_ok(m_lfs_page.end_err[0]);
		got[lines] = m_lfs_page.end_id[0];
		after = &got[lines++];

		if (pages == 30) {
			zassert_ok(hio_cloud_spool_fake(1, K_SECONDS(1)));
		}
	}

	zassert_equal(pages, 72);
	zassert_equal(m_lists, 3);

	/* Every stored message once, in order, the new one last */
	zassert_equal(lines, ARRAY_SIZE(ids));
	zassert_equal(count_files(NULL), ARRAY_SIZE(ids));
	zassert_equal(stored_ids(ids, ARRAY_SIZE(ids)), ARRAY_SIZE(ids));
	zassert_mem_equal(got, ids, sizeof(ids));
}

/* A page goes on with a listing made before the spool read its state, after
 * a clear and a save with the clock behind the listed messages: the new
 * message has a higher identifier (hio_spool_list_after()), so the page finds
 * it */
ZTEST(hio_cloud_spool_lfs, test_lfs_page_reuse_needs_new_id_above_listing)
{
	/* Below the time of the RTC stub, so that the bound of the identifiers
	 * stays below the saves of the other tests */
	const int64_t ts = RTC_TS - 10;
	hio_spool_id ids[3];
	hio_spool_id id;

	/* From an empty spool with no bound of the identifiers */
	reboot();

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		g_stub_rtc_ts = ts + 2 * i;
		zassert_ok(hio_cloud_spool_fake(1, K_SECONDS(1)));
	}

	zassert_equal(stored_ids(ids, ARRAY_SIZE(ids)), ARRAY_SIZE(ids));
	zassert_equal(ids[0], ts * 1000);
	zassert_equal(ids[2], (ts + 4) * 1000);

	/* The state read nowhere before the listing */
	reboot();

	zassert_ok(lfs_page_ex(NULL, INT_MAX, K_NO_WAIT));
	assert_lfs_page(ids, 0, 1);

	zassert_ok(hio_cloud_spool_clear(K_SECONDS(1)));
	g_stub_rtc_ts = ts + 1;
	zassert_ok(hio_cloud_spool_fake(1, K_SECONDS(1)));
	zassert_ok(hio_spool_peek(&id));

	zassert_ok(lfs_page_ex(&ids[0], INT_MAX, K_NO_WAIT));
	assert_lfs_page(&id, 0, 1);
}

/* The export opens the file of each message once and stats none */
ZTEST(hio_cloud_spool_lfs, test_lfs_export_one_lookup)
{
	struct out line;
	hio_spool_id ids[10];
	hio_spool_id id = 0;

	zassert_ok(hio_cloud_spool_fake(ARRAY_SIZE(ids), K_SECONDS(10)));
	zassert_equal(stored_ids(ids, ARRAY_SIZE(ids)), ARRAY_SIZE(ids));

	fs_counts_reset();
	zassert_ok(lfs_page(NULL, INT_MAX));
	assert_lfs_page(ids, 0, ARRAY_SIZE(ids));
	zassert_equal(m_fs_opens, ARRAY_SIZE(ids));
	zassert_equal(m_fs_stats, 0);

	fs_counts_reset();
	zassert_ok(read_line(NULL, &id, &line));
	zassert_equal(id, ids[0]);
	assert_fake_line(&line, 0, ids[0]);
	zassert_equal(m_fs_opens, 1);
	zassert_equal(m_fs_stats, 0);

	fs_counts_reset();
	zassert_ok(pop_line(&id, &line));
	zassert_equal(id, ids[0]);
	assert_fake_line(&line, 0, ids[0]);
	zassert_equal(m_fs_opens, 1);
	zassert_equal(m_fs_stats, 0);
	zassert_equal(count_files(NULL), ARRAY_SIZE(ids) - 1);
}

/* ---- Export transaction over LittleFS (no notify hook: the weak one) ---- */

static const int m_tx_owner;

/* Opens a transaction whose window is ids[first..last], continued from
 * ids[first - 1], and commits it */
static void tx_commit_window(const hio_spool_id *ids, int first, int last)
{
	zassert_ok(hio_cloud_spool_tx_begin(&m_tx_owner));

	for (int i = first; i <= last; i++) {
		hio_cloud_spool_tx_exported(&m_tx_owner, &ids[first - 1], ids[i], 0);
	}

	zassert_ok(hio_cloud_spool_tx_commit(&m_tx_owner));
}

static void assert_no_record(void)
{
	hio_spool_id from;
	hio_spool_id to;
	uint32_t count;

	zassert_equal(hio_spool_mark_get(&from, &to, &count), -ENOENT);
}

/* Bar 4, 9: a window over more than one listing batch; the record is in the
 * file system until the delete clears it */
ZTEST(hio_cloud_spool_lfs, test_lfs_commit_batches)
{
	static hio_spool_id ids[70];
	static hio_spool_id left[3];
	hio_spool_id from;
	hio_spool_id to;
	uint32_t count;
	int result;

	g_hio_spool_config.size = 100;
	zassert_ok(hio_cloud_spool_fake(ARRAY_SIZE(ids), K_SECONDS(10)));
	zassert_equal(stored_ids(ids, ARRAY_SIZE(ids)), ARRAY_SIZE(ids));

	tx_commit_window(ids, 1, ARRAY_SIZE(ids) - 2);
	zassert_ok(hio_spool_mark_get(&from, &to, &count));
	zassert_equal(from, ids[1]);
	zassert_equal(to, ids[ARRAY_SIZE(ids) - 2]);
	zassert_equal(count, ARRAY_SIZE(ids) - 2);

	hio_cloud_spool_tx_run();

	zassert_equal(hio_cloud_spool_tx_get(&result), HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_equal(result, ARRAY_SIZE(ids) - 2);
	zassert_equal(stored_ids(left, ARRAY_SIZE(left)), 2);
	zassert_equal(left[0], ids[0]);
	zassert_equal(left[1], ids[ARRAY_SIZE(ids) - 1]);
	assert_no_record();
}

/* Bar 10: a commit cut by a reset before its delete: the boot deletes the
 * window of the record, the messages before and after it stay */
ZTEST(hio_cloud_spool_lfs, test_lfs_boot_completes)
{
	hio_spool_id ids[5];
	hio_spool_id left[3];
	int result;

	zassert_ok(hio_cloud_spool_fake(ARRAY_SIZE(ids), K_SECONDS(10)));
	zassert_equal(stored_ids(ids, ARRAY_SIZE(ids)), ARRAY_SIZE(ids));

	tx_commit_window(ids, 1, 3);

	reboot();
	hio_cloud_spool_tx_test_set(HIO_CLOUD_SPOOL_TX_BOOT);
	hio_cloud_spool_tx_boot_done();

	zassert_equal(hio_cloud_spool_tx_get(&result), HIO_CLOUD_SPOOL_TX_IDLE);
	zassert_equal(result, 3);
	zassert_equal(stored_ids(left, ARRAY_SIZE(left)), 2);
	zassert_equal(left[0], ids[0]);
	zassert_equal(left[1], ids[4]);
	assert_no_record();
}
