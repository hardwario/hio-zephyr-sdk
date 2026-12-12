/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/*
 * Spool tests - run against a real LittleFS mounted on the flash simulator;
 * only the RTC and the config registration are stubbed (src/stubs.c).
 */

#include "hio_spool_backend.h"
#include "hio_spool_config.h"
#include "hio_spool_littlefs.h"

/* HIO includes */
#include <hio/hio_buf.h>
#include <hio/hio_config.h>
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/fs/fs.h>
#include <zephyr/fs/littlefs.h>
#include <zephyr/kernel.h>
#include <zephyr/stats/stats.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>
#include <zephyr/ztest_error_hook.h>

/* Standard includes */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define DIR_SPOOL "/lfs1/spool"

/* A file outside the spool directory that fills the file system */
#define FILLER_PATH "/lfs1/filler"

/* Files of one block each that take the blocks it leaves free
 * (fill_fs_blocks()) */
#define FILLER_BLOCK_PATH "/lfs1/filler%d"
#define FILLER_BLOCKS_MAX 4

/* The commit record of the backend (hio_spool_mark_*()) */
#define MARK_PATH DIR_SPOOL ".mark"

/* Base timestamp [s]: 2026-01-01T00:00:00Z */
#define TS_BASE_S 1767225600LL
#define ID_BASE   ((hio_spool_id)TS_BASE_S * 1000)

/* An identifier no test stores, newer than every stored one
 * (9999-12-31T23:59:59Z) */
#define ID_MISSING ((hio_spool_id)253402300799000)

/* Geometry of the test file system -------------------------------------------*/

#if DT_NODE_EXISTS(DT_NODELABEL(spool_lfs_partition))
/* hio_spool.block64k: the LittleFS of wimber (block64k.overlay) */
#define TEST_PARTITION spool_lfs_partition
#else
/* No MCUboot in the test - reuse the largest native_sim partition */
#define TEST_PARTITION slot1_partition
#endif

#define BLOCK_SIZE DT_PROP(DT_NODELABEL(flash0), erase_block_size)
#define BLOCK64K   (BLOCK_SIZE == 65536)

/* Stubs (src/stubs.c) --------------------------------------------------------*/

extern int64_t g_stub_rtc_ts;
extern int g_stub_rtc_ret;
extern struct hio_config *g_stub_config_module;

/* Fixture --------------------------------------------------------------------*/

/* Deletes of the backend (CMakeLists.txt routes its calls of fs_unlink() to
 * test_fs_unlink()); the next one fails with m_unlink_ret when set */
static int m_unlink_ret;

int test_fs_unlink(const char *path)
{
	if (m_unlink_ret) {
		int ret = m_unlink_ret;
		m_unlink_ret = 0;
		return ret;
	}

	return fs_unlink(path);
}

/* The next directory scan of the front-end fails with it when set */
static int m_scan_ret;

/* When set, the directory read of the backend that many reads from now fails
 * with -EIO (test_fs_readdir()) */
static int m_readdir_fail_in;

/* When set, the next read or seek in a file of the backend fails with it
 * (test_fs_read(), test_fs_seek()) */
static int m_read_ret;
static int m_seek_ret;

/* When set, the next read in a file of the backend finds its end, as in a
 * file shorter than its size (test_fs_read()) */
static bool m_read_eof;

/* When set, the next close of a file of the backend fails with it
 * (test_fs_close()) */
static int m_close_ret;

/* When set, the next write to a file of the backend fails with it, writing
 * nothing (test_fs_write()) */
static int m_write_ret;

/* When set, the next write to a file of the backend fails with it after the
 * data reached the file (test_fs_write()) */
static int m_write_after_ret;

FS_LITTLEFS_DECLARE_DEFAULT_CONFIG(m_lfs_data);

static struct fs_mount_t m_mnt = {
	.type = FS_LITTLEFS,
	.fs_data = &m_lfs_data,
	.storage_dev = (void *)PARTITION_ID(TEST_PARTITION),
	.mnt_point = "/lfs1",
};

static void *setup(void)
{
	const struct flash_area *fa;

	/* The flash simulator persists in flash.bin - start from scratch */
	zassert_ok(flash_area_open(PARTITION_ID(TEST_PARTITION), &fa));
	zassert_ok(flash_area_erase(fa, 0, fa->fa_size));
	flash_area_close(fa);

	zassert_ok(fs_mount(&m_mnt));

	return NULL;
}

/* Remove the spool directory with everything in it, bypassing the spool API */
static void remove_spool_dir(void)
{
	int ret;
	struct fs_dir_t dir;
	struct fs_dirent entry;
	char path[sizeof(DIR_SPOOL) + sizeof(entry.name)];

	fs_dir_t_init(&dir);

	ret = fs_opendir(&dir, DIR_SPOOL);
	if (ret == -ENOENT) {
		return;
	}
	zassert_ok(ret);

	while (!fs_readdir(&dir, &entry) && entry.name[0]) {
		snprintf(path, sizeof(path), DIR_SPOOL "/%s", entry.name);
		zassert_ok(fs_unlink(path));
	}

	zassert_ok(fs_closedir(&dir));
	zassert_ok(fs_unlink(DIR_SPOOL));
}

/* hio_spool.c, CONFIG_ZTEST only: drop the state in RAM as a reboot does */
void hio_spool_test_reboot(void);

/* The spool keeps its state in RAM - make it read the storage again (a storage
 * error does, also on an empty spool; the bound of the newest identifier and
 * the deletes it remembers stay) */
static void forget_cache(void)
{
	m_unlink_ret = -EIO;
	zassert_equal(hio_spool_delete(ID_MISSING), -EIO);
}

/* Delete the files of fill_fs_blocks() */
static void unfill_fs_blocks(void)
{
	char path[32];

	for (int i = 0; i < FILLER_BLOCKS_MAX; i++) {
		snprintf(path, sizeof(path), FILLER_BLOCK_PATH, i);
		(void)fs_unlink(path);
	}
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	/* Left armed by a failed test */
	m_unlink_ret = 0;
	m_scan_ret = 0;
	m_readdir_fail_in = 0;
	m_read_ret = 0;
	m_seek_ret = 0;
	m_read_eof = false;
	m_close_ret = 0;
	m_write_ret = 0;
	m_write_after_ret = 0;

	remove_spool_dir();

	/* Every test starts with no commit record */
	(void)fs_unlink(MARK_PATH);

	/* Left behind by a failed test that fills the file system */
	(void)fs_unlink(FILLER_PATH);
	unfill_fs_blocks();

	/* Every test starts as after a reboot: the bound of the newest
	 * identifier survives an invalidation, so a forgotten cache would carry
	 * the identifiers of the previous test over */
	hio_spool_test_reboot();

	g_hio_spool_config.size = 10;
	g_hio_spool_config.on_full = HIO_SPOOL_ON_FULL_DROP_OLDEST;
	g_stub_rtc_ts = TS_BASE_S;
	g_stub_rtc_ret = 0;
}

static int count(void)
{
	int count;
	zassert_ok(hio_spool_count(&count));
	return count;
}

static void save(const char *msg, hio_spool_id *id)
{
	zassert_ok(hio_spool_save(msg, strlen(msg), id));
}

static hio_spool_id peek(void)
{
	hio_spool_id id;
	zassert_ok(hio_spool_peek(&id));
	return id;
}

/* Load the message `id` into a fresh buffer and check its content */
static void assert_content(hio_spool_id id, const void *msg, size_t len)
{
	HIO_BUF_DEFINE(buf, 64);

	zassert_ok(hio_spool_load(id, &buf));
	zassert_equal(hio_buf_get_used(&buf), len);
	zassert_mem_equal(hio_buf_get_mem(&buf), msg, len);
}

static void assert_str_content(hio_spool_id id, const char *msg)
{
	assert_content(id, msg, strlen(msg));
}

/* Write `len` bytes of `data` to the file `path` (created when missing),
 * bypassing the spool API */
static void write_raw_path(const char *path, const void *data, size_t len)
{
	struct fs_file_t file;

	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, path, FS_O_CREATE | FS_O_WRITE));
	if (len) {
		zassert_equal(fs_write(&file, data, len), len);
	}
	zassert_ok(fs_close(&file));
}

/* Create a file in the spool directory bypassing the spool API */
static void create_raw_file(const char *name, const void *data, size_t len)
{
	char path[64];
	struct fs_dirent entry;

	if (fs_stat(DIR_SPOOL, &entry)) {
		zassert_ok(fs_mkdir(DIR_SPOOL));
	}

	snprintf(path, sizeof(path), DIR_SPOOL "/%s", name);

	write_raw_path(path, data, len);
}

/* Number of all files in the spool directory, bypassing the spool API */
static int count_files(void)
{
	int ret;
	int count = 0;
	struct fs_dir_t dir;
	struct fs_dirent entry;

	fs_dir_t_init(&dir);

	ret = fs_opendir(&dir, DIR_SPOOL);
	if (ret == -ENOENT) {
		return 0;
	}
	zassert_ok(ret);

	while (!fs_readdir(&dir, &entry) && entry.name[0]) {
		if (entry.type == FS_DIR_ENTRY_FILE) {
			count++;
		}
	}

	zassert_ok(fs_closedir(&dir));

	return count;
}

/* Directory scans of the front-end (CMakeLists.txt routes its calls of
 * hio_spool_backend_scan() here) */
static int m_scans;

int test_backend_scan(struct hio_spool_backend_scan *scan)
{
	m_scans++;

	if (m_scan_ret) {
		int ret = m_scan_ret;
		m_scan_ret = 0;
		return ret;
	}

	return hio_spool_backend_scan(scan);
}

/* Scans of the next count(), which must give `expected` */
static int count_scans(int expected)
{
	int scans = m_scans;

	zassert_equal(count(), expected);

	return m_scans - scans;
}

/* File operations of the backend (CMakeLists.txt routes its calls of
 * fs_open(), fs_stat(), fs_read(), fs_seek(), fs_close() and fs_write()
 * here): the opens and stats counted, a read, seek, close or write failed
 * with m_read_ret, m_seek_ret, m_close_ret or m_write_ret */
static int m_opens;
static int m_stats;

int test_fs_open(struct fs_file_t *zfp, const char *name, fs_mode_t flags)
{
	m_opens++;

	return fs_open(zfp, name, flags);
}

int test_fs_stat(const char *path, struct fs_dirent *entry)
{
	m_stats++;

	return fs_stat(path, entry);
}

ssize_t test_fs_read(struct fs_file_t *zfp, void *ptr, size_t size)
{
	if (m_read_ret) {
		int ret = m_read_ret;
		m_read_ret = 0;
		return ret;
	}

	if (m_read_eof) {
		m_read_eof = false;
		return 0;
	}

	return fs_read(zfp, ptr, size);
}

int test_fs_seek(struct fs_file_t *zfp, off_t offset, int whence)
{
	if (m_seek_ret) {
		int ret = m_seek_ret;
		m_seek_ret = 0;
		return ret;
	}

	return fs_seek(zfp, offset, whence);
}

int test_fs_close(struct fs_file_t *zfp)
{
	const struct fs_mount_t *mp = zfp->mp;
	int ret = fs_close(zfp);

	if (m_close_ret) {
		/* As fs_close() after a failed close of the file system: the
		 * handle stays in use */
		zfp->mp = mp;
		ret = m_close_ret;
		m_close_ret = 0;
	}

	return ret;
}

ssize_t test_fs_write(struct fs_file_t *zfp, const void *ptr, size_t size)
{
	if (m_write_ret) {
		int ret = m_write_ret;
		m_write_ret = 0;
		return ret;
	}

	if (m_write_after_ret) {
		int ret = m_write_after_ret;
		m_write_after_ret = 0;
		(void)fs_write(zfp, ptr, size);
		return ret;
	}

	return fs_write(zfp, ptr, size);
}

/* Failed __ASSERT()s a test expected (ztest_set_assert_valid()): counted, the
 * call goes on (CONFIG_ASSERT_TEST); an unexpected one still panics */
static int m_asserts;

void ztest_post_assert_fail_hook(void)
{
	m_asserts++;
}

/* Directory entries read by the backend (CMakeLists.txt routes its calls of
 * fs_readdir() here); the end of the directory counts as one */
static int m_readdirs;

int test_fs_readdir(struct fs_dir_t *dir, struct fs_dirent *entry)
{
	m_readdirs++;

	if (m_readdir_fail_in && !--m_readdir_fail_in) {
		return -EIO;
	}

	return fs_readdir(dir, entry);
}

static uint32_t m_flash_read_calls;
static uint32_t m_flash_erase_calls;
static uint32_t m_flash_write_calls;

static int stats_cb(struct stats_hdr *hdr, void *arg, const char *name, uint16_t off)
{
	ARG_UNUSED(arg);

	if (!strcmp(name, "flash_read_calls")) {
		m_flash_read_calls = *(uint32_t *)((uint8_t *)hdr + off);
	} else if (!strcmp(name, "flash_erase_calls")) {
		m_flash_erase_calls = *(uint32_t *)((uint8_t *)hdr + off);
	} else if (!strcmp(name, "flash_write_calls")) {
		m_flash_write_calls = *(uint32_t *)((uint8_t *)hdr + off);
	}

	return 0;
}

/* Calls of flash_read() so far (flash simulator statistics) */
static uint32_t flash_reads(void)
{
	struct stats_hdr *hdr = stats_group_find("flash_sim_stats");

	zassert_not_null(hdr);
	zassert_ok(stats_walk(hdr, stats_cb, NULL));

	return m_flash_read_calls;
}

/* Calls of flash_erase() so far (flash simulator statistics) */
static uint32_t flash_erases(void)
{
	(void)flash_reads();

	return m_flash_erase_calls;
}

/* Calls of flash_write() so far (flash simulator statistics) */
static uint32_t flash_writes(void)
{
	(void)flash_reads();

	return m_flash_write_calls;
}

struct cut {
	uint32_t write;
	uint32_t len;
};

static int cut_cb(struct stats_hdr *hdr, void *arg, const char *name, uint16_t off)
{
	const struct cut *cut = arg;

	if (!strcmp(name, "max_write_calls")) {
		*(uint32_t *)((uint8_t *)hdr + off) = cut->write;
	} else if (!strcmp(name, "max_len")) {
		*(uint32_t *)((uint8_t *)hdr + off) = cut->len;
	}

	return 0;
}

/* Make the flash simulator write only the first `len` bytes (0: none) of the
 * write that brings flash_writes() to `n` and ignore every write after it, as
 * after a power loss (`n` 0: no cut) */
static void flash_cut_writes(uint32_t n, uint32_t len)
{
	struct stats_hdr *hdr = stats_group_find("flash_sim_thresholds");
	struct cut cut = {.write = n, .len = len};

	zassert_not_null(hdr);
	zassert_ok(stats_walk(hdr, cut_cb, &cut));
}

/* Bigger than the whole test partition - its save always fails */
#if BLOCK64K
#define HUGE_LEN (8 * 1024 * 1024)
#else
#define HUGE_LEN (512 * 1024)
#endif

static uint8_t m_huge[HUGE_LEN];

/* Tests ported from the CHESTER spool ----------------------------------------*/

ZTEST(hio_spool, test_roundtrip)
{
	hio_spool_id id, peeked;

	save("hello", &id);
	zassert_equal(id, ID_BASE);
	zassert_equal(count(), 1);

	zassert_equal(hio_spool_peek(&peeked), 0);
	zassert_equal(peeked, id);
	assert_str_content(id, "hello");

	zassert_ok(hio_spool_delete(id));
	zassert_equal(hio_spool_peek(&peeked), -ENOENT, "spool should be empty");
}

ZTEST(hio_spool, test_load_appends_to_buffer)
{
	hio_spool_id id;
	HIO_BUF_DEFINE(buf, 64);

	save("payload", &id);

	zassert_ok(hio_buf_append_mem(&buf, (const uint8_t *)"hdr", 3));
	zassert_ok(hio_spool_load(id, &buf));

	zassert_equal(hio_buf_get_used(&buf), 10);
	zassert_mem_equal(hio_buf_get_mem(&buf), "hdrpayload", 10);
}

ZTEST(hio_spool, test_peek_returns_oldest)
{
	/* Created out of order - readdir order is not sorted */
	create_raw_file("2026-01-01T00-00-03-000Z", "third", 5);
	create_raw_file("2026-01-01T00-00-01-000Z", "first", 5);
	create_raw_file("2026-01-01T00-00-02-000Z", "second", 6);

	zassert_equal(peek(), ID_BASE + 1000);
	assert_str_content(ID_BASE + 1000, "first");
}

ZTEST(hio_spool, test_same_ms_keeps_both_messages)
{
	hio_spool_id id_a, id_b;

	/* The RTC has a 1 s resolution - two saves in the same second */
	save("message A", &id_a);
	save("message B", &id_b);

	zassert_equal(count(), 2, "second save must not overwrite the first");
	zassert_equal(id_a, ID_BASE);
	zassert_equal(id_b, ID_BASE + 1, "the later message takes the next millisecond");

	zassert_equal(peek(), id_a);
	assert_str_content(id_a, "message A");

	zassert_ok(hio_spool_delete(id_a));

	zassert_equal(peek(), id_b);
	assert_str_content(id_b, "message B");
}

ZTEST(hio_spool, test_full_drops_oldest)
{
	g_hio_spool_config.size = 3;

	for (int i = 0; i < 4; i++) {
		g_stub_rtc_ts = TS_BASE_S + i;
		save("msg", NULL);
	}

	zassert_equal(count(), 3);
	zassert_equal(peek(), ID_BASE + 1000, "the oldest message should have been dropped");
}

ZTEST(hio_spool, test_disabled)
{
	g_hio_spool_config.size = 0;

	zassert_equal(hio_spool_save("msg", 3, NULL), -ENOSPC);
	zassert_equal(count(), 0);
}

ZTEST(hio_spool, test_clear_removes_all)
{
	for (int i = 0; i < 7; i++) {
		g_stub_rtc_ts = TS_BASE_S + i;
		save("msg", NULL);
	}
	zassert_equal(count(), 7);

	zassert_ok(hio_spool_clear());
	zassert_equal(count(), 0);
}

ZTEST(hio_spool, test_load_empty_file_fails)
{
	HIO_BUF_DEFINE(buf, 64);

	/* Power loss between create and close leaves an empty file behind */
	create_raw_file("2026-01-01T00-00-00-000Z", NULL, 0);

	zassert_equal(hio_spool_load(ID_BASE, &buf), -ENODATA);
	zassert_equal(hio_buf_get_used(&buf), 0);
}

ZTEST(hio_spool, test_load_oversized_file_fails)
{
	hio_spool_id id;
	HIO_BUF_DEFINE(buf, 8);

	save("longer than eight bytes", &id);

	/* A truncated frame must not be sent */
	zassert_equal(hio_spool_load(id, &buf), -EFBIG);
	zassert_equal(hio_buf_get_used(&buf), 0);
}

ZTEST(hio_spool, test_failed_write_leaves_no_file)
{
	memset(m_huge, 0xaa, sizeof(m_huge));

	zassert_true(hio_spool_save(m_huge, sizeof(m_huge), NULL) < 0);
	zassert_equal(count(), 0);
	zassert_equal(count_files(), 0, "a partially written message must be removed");
}

/* New tests ------------------------------------------------------------------*/

ZTEST(hio_spool, test_save_args_einval)
{
	zassert_equal(hio_spool_save(NULL, 4, NULL), -EINVAL);
	zassert_equal(hio_spool_save("msg", 0, NULL), -EINVAL);
	zassert_equal(count(), 0);
}

ZTEST(hio_spool, test_delete_missing_enoent)
{
	zassert_equal(hio_spool_delete(ID_BASE), -ENOENT);

	save("msg", NULL);
	zassert_equal(hio_spool_delete(ID_BASE + 1), -ENOENT);
	zassert_equal(count(), 1);
}

ZTEST(hio_spool, test_legacy_file_readable)
{
	/* A frame stored by the CHESTER spool: UL_UPLOAD_DATA, decoder hash, CBOR */
	static const uint8_t frame[12] = {0x05, 0x01, 0x02, 0x03, 0x04, 0x05,
					  0x06, 0x07, 0x08, 0xa1, 0x01, 0x02};

	create_raw_file("2026-01-01T00-00-00-000Z", frame, sizeof(frame));

	zassert_equal(count(), 1);
	zassert_equal(peek(), ID_BASE);
	assert_content(ID_BASE, frame, sizeof(frame));
}

ZTEST(hio_spool, test_clock_step_back_keeps_order)
{
	hio_spool_id id_a, id_b, id_c;

	g_hio_spool_config.size = 2;

	g_stub_rtc_ts = TS_BASE_S + 10;
	save("A", &id_a);
	zassert_equal(id_a, ID_BASE + 10000);

	/* The clock steps back (time sync) - the new message must still be the
	 * newest one */
	g_stub_rtc_ts = TS_BASE_S;
	save("B", &id_b);
	zassert_equal(id_b, id_a + 1);

	g_stub_rtc_ts = TS_BASE_S + 1;
	save("C", &id_c);
	zassert_equal(id_c, id_b + 1);

	zassert_equal(count(), 2);
	zassert_equal(peek(), id_b, "A (the oldest) should have been dropped, not B");
	assert_str_content(id_b, "B");
	assert_str_content(id_c, "C");
}

ZTEST(hio_spool, test_rtc_unset_refused)
{
	hio_spool_id ids[3];
	hio_spool_id id = 0;

	/* Empty spool and the RTC not set yet - the message would carry a time
	 * from 1970 */
	g_stub_rtc_ts = 5;
	zassert_equal(hio_spool_save("early", 5, &id), -EAGAIN);
	zassert_equal(id, 0);
	zassert_equal(count(), 0);
	zassert_equal(count_files(), 0);

	/* A full spool - the refused save must not drop anything */
	g_hio_spool_config.size = 3;
	for (int i = 0; i < 3; i++) {
		g_stub_rtc_ts = TS_BASE_S + i;
		save("msg", &ids[i]);
	}

	g_stub_rtc_ts = 5;
	zassert_equal(hio_spool_save("lost", 4, NULL), -EAGAIN);
	zassert_equal(count(), 3);
	zassert_equal(peek(), ids[0]);

	/* An RTC error is returned as is, also before any drop */
	g_stub_rtc_ts = TS_BASE_S + 3;
	g_stub_rtc_ret = -EIO;
	zassert_equal(hio_spool_save("msg", 3, NULL), -EIO);
	zassert_equal(count(), 3);
	zassert_equal(peek(), ids[0]);
	g_stub_rtc_ret = 0;

	/* The threshold is 2020-01-01T00:00:00Z */
	g_hio_spool_config.size = 10;
	g_stub_rtc_ts = 1577836799;
	zassert_equal(hio_spool_save("msg", 3, NULL), -EAGAIN);
	zassert_equal(count(), 3);

	g_stub_rtc_ts = 1577836800;
	zassert_ok(hio_spool_save("msg", 3, &id));
	zassert_equal(count(), 4);
	zassert_equal(id, ids[2] + 1, "the new message must still follow the newest one");
}

ZTEST(hio_spool, test_foreign_files_ignored)
{
	hio_spool_id id;

	/* Names a message file never has: they must not count, be the oldest
	 * (nor the newest: 1969 would give a huge identifier) */
	create_raw_file("readme.txt", "text", 4);
	create_raw_file("2026-01-01T00-00-00-000Z.bak", "backup", 6);
	create_raw_file("2026-1-1T0-0-0-0Z", "short", 5);
	create_raw_file("1969-12-31T23-59-59-999Z", "past", 4);

	zassert_equal(count(), 0);
	zassert_equal(hio_spool_peek(&id), -ENOENT);

	save("msg", &id);
	zassert_equal(id, ID_BASE, "the identifier must come from the RTC");
	zassert_equal(count(), 1);
	zassert_equal(peek(), ID_BASE);
	assert_str_content(ID_BASE, "msg");

	/* clear removes the foreign files as well */
	zassert_equal(count_files(), 5);
	zassert_ok(hio_spool_clear());
	zassert_equal(count_files(), 0);
}

/* hio_spool_chunk_cb counting its calls in user_data (int) */
static int count_chunk(const void *data, size_t len, void *user_data)
{
	ARG_UNUSED(data);
	ARG_UNUSED(len);

	(*(int *)user_data)++;

	return 0;
}

static int count_open(struct hio_spool_msg *msg, int64_t stored_at, void *user_data)
{
	ARG_UNUSED(msg);
	ARG_UNUSED(stored_at);

	(*(int *)user_data)++;

	return 0;
}

ZTEST(hio_spool, test_alias_id_enoent)
{
	static const uint64_t offsets[] = {
		/* 2^32 s - a 32-bit time_t wraps */
		4294967296000ULL,
		/* 10 000 years - the year field has 4 digits */
		315569520000000ULL,
		/* 10 000 000 years */
		315569520000000000ULL,
	};
	hio_spool_id id, next;
	int64_t stored_at;
	int calls = 0;
	HIO_BUF_DEFINE(buf, 64);

	save("msg", &id);

	for (size_t i = 0; i < ARRAY_SIZE(offsets); i++) {
		zassert_equal(hio_spool_load(id + offsets[i], &buf), -ENOENT, "offset %zu", i);
		zassert_equal(hio_buf_get_used(&buf), 0);
		zassert_equal(hio_spool_delete(id + offsets[i]), -ENOENT, "offset %zu", i);
		zassert_equal(hio_spool_get_stored_at(id + offsets[i], &stored_at), -ENOENT,
			      "offset %zu", i);
		zassert_equal(hio_spool_load_cb(id + offsets[i], count_chunk, &calls), -ENOENT,
			      "offset %zu", i);
		zassert_equal(calls, 0);
		zassert_equal(hio_spool_open_msg(id + offsets[i], count_open, &calls), -ENOENT,
			      "offset %zu", i);
		zassert_equal(calls, 0);

		/* read_after() takes any value as a bound */
		zassert_equal(hio_spool_read_after(id + offsets[i], &next), -ENOENT, "offset %zu",
			      i);
	}

	zassert_equal(count(), 1, "the message must stay");
	assert_str_content(id, "msg");
}

ZTEST(hio_spool, test_id_after_2038)
{
	hio_spool_id id;
	struct fs_dirent entry;

	/* 2040-01-01T00:00:00Z - beyond a 32-bit time_t */
	g_stub_rtc_ts = 2208988800LL;
	save("msg", &id);
	zassert_equal(id, 2208988800000ULL);

	zassert_ok(fs_stat(DIR_SPOOL "/2040-01-01T00-00-00-000Z", &entry));
	zassert_equal(peek(), id);
	assert_str_content(id, "msg");
}

ZTEST(hio_spool, test_get_size)
{
	g_hio_spool_config.size = 37;
	zassert_equal(hio_spool_get_size(), 37);

	/* As many as fit */
	g_hio_spool_config.size = -1;
	zassert_equal(hio_spool_get_size(), -1);
}

static const struct hio_config_item *find_item(const struct hio_config *module, const char *name)
{
	for (int i = 0; i < module->nitems; i++) {
		if (!strcmp(module->items[i].name, name)) {
			return &module->items[i];
		}
	}

	return NULL;
}

ZTEST(hio_spool, test_config_items)
{
	const struct hio_config *module = g_stub_config_module;
	const struct hio_config_item *item;

	/* Registered by SYS_INIT before the tests run */
	zassert_not_null(module);
	zassert_str_equal(module->name, "spool");
	zassert_equal(module->nitems, 2);
	zassert_equal_ptr(module->final, &g_hio_spool_config);
	zassert_equal(module->size, sizeof(struct hio_spool_config));
	zassert_not_null(module->interim);

	/* The items write the interim copy, the commit copies it to the final */
	item = find_item(module, "size");
	zassert_not_null(item);
	zassert_equal(item->type, HIO_CONFIG_TYPE_INT);
	zassert_equal_ptr(item->variable,
			  (uint8_t *)module->interim + offsetof(struct hio_spool_config, size));
	/* -1 = as many as fit, 0 = disabled */
	zassert_equal(item->min, -1);
	zassert_equal(item->max, 10000);
	zassert_equal(item->default_int, TEST_DEFAULTS ? 5 : 10);

	item = find_item(module, "on-full");
	zassert_not_null(item);
	zassert_equal(item->type, HIO_CONFIG_TYPE_ENUM);
	zassert_equal_ptr(item->variable,
			  (uint8_t *)module->interim + offsetof(struct hio_spool_config, on_full));
	zassert_equal(item->size, sizeof(g_hio_spool_config.on_full));
	zassert_equal(item->max, 2);
	zassert_str_equal(item->enums[HIO_SPOOL_ON_FULL_DROP_OLDEST], "drop-oldest");
	zassert_str_equal(item->enums[HIO_SPOOL_ON_FULL_DROP_NEW], "drop-new");
	zassert_equal(item->default_enum,
		      TEST_DEFAULTS ? HIO_SPOOL_ON_FULL_DROP_NEW : HIO_SPOOL_ON_FULL_DROP_OLDEST);
}

/* read_after, pop, load_cb, stored_at, on-full ------------------------------*/

static const char *const m_abc[] = {"A", "B", "C"};

/* Save "A", "B" and "C" one second apart */
static void save_abc(hio_spool_id ids[3])
{
	for (int i = 0; i < 3; i++) {
		g_stub_rtc_ts = TS_BASE_S + i;
		save(m_abc[i], &ids[i]);
	}
}

/* Save `n` messages one second apart, with room for all of them */
static void save_n(hio_spool_id *ids, int n)
{
	char msg[16];

	g_hio_spool_config.size = n;

	for (int i = 0; i < n; i++) {
		g_stub_rtc_ts = TS_BASE_S + i;
		snprintf(msg, sizeof(msg), "message %d", i);
		save(msg, &ids[i]);
	}
}

static hio_spool_id read_after(hio_spool_id after)
{
	hio_spool_id id;
	zassert_ok(hio_spool_read_after(after, &id));
	return id;
}

ZTEST(hio_spool, test_new_api_args_einval)
{
	hio_spool_id id;
	int64_t stored_at;
	size_t n;
	HIO_BUF_DEFINE(buf, 8);

	zassert_equal(hio_spool_read_after(0, NULL), -EINVAL);
	n = 99;
	zassert_equal(hio_spool_list_after(NULL, NULL, 1, &n), -EINVAL);
	zassert_equal(n, 0);
	zassert_equal(hio_spool_list_after(NULL, &id, 1, NULL), -EINVAL);
	n = 99;
	zassert_equal(hio_spool_list_after(NULL, &id, 0, &n), -EINVAL);
	zassert_equal(n, 0);
	zassert_equal(hio_spool_pop(NULL, &id), -EINVAL);
	zassert_equal(hio_spool_pop(&buf, NULL), -EINVAL);
	zassert_equal(hio_spool_load_cb(ID_BASE, NULL, NULL), -EINVAL);
	zassert_equal(hio_spool_get_stored_at(ID_BASE, NULL), -EINVAL);
	zassert_equal(hio_spool_get_stored_at(ID_BASE, &stored_at), -ENOENT);
}

ZTEST(hio_spool, test_read_after_walks_in_order)
{
	hio_spool_id ids[3], id;

	save_abc(ids);

	zassert_equal(read_after(ids[0]), ids[1]);
	zassert_equal(read_after(ids[1]), ids[2]);
	zassert_equal(hio_spool_read_after(ids[2], &id), -ENOENT);
	zassert_equal(count(), 3);
}

ZTEST(hio_spool, test_read_after_skips_deleted)
{
	hio_spool_id ids[3];

	save_abc(ids);
	zassert_ok(hio_spool_delete(ids[1]));

	zassert_equal(read_after(ids[0]), ids[2]);
}

ZTEST(hio_spool, test_read_after_nonexistent_id)
{
	hio_spool_id ids[3], id;

	zassert_equal(hio_spool_read_after(0, &id), -ENOENT, "empty spool");

	save_abc(ids);

	zassert_equal(read_after(ids[0] + 1), ids[1]);
	zassert_equal(read_after(0), ids[0]);
}

ZTEST(hio_spool, test_read_after_newest_no_walk)
{
	static hio_spool_id ids[100];
	hio_spool_id id;
	int readdirs;

	save_n(ids, ARRAY_SIZE(ids));

	/* Valid cache (the saves keep it) */
	zassert_equal(count(), ARRAY_SIZE(ids));

	readdirs = m_readdirs;
	zassert_equal(hio_spool_read_after(ids[ARRAY_SIZE(ids) - 1], &id), -ENOENT);
	zassert_equal(hio_spool_read_after(ids[ARRAY_SIZE(ids) - 1] + 1000, &id), -ENOENT);
	zassert_equal(m_readdirs - readdirs, 0, "read_after(newest) walks the directory");

	zassert_equal(read_after(ids[ARRAY_SIZE(ids) - 2]), ids[ARRAY_SIZE(ids) - 1]);
}

ZTEST(hio_spool, test_read_after_empty_no_walk)
{
	hio_spool_id id;
	int readdirs;

	/* An empty spool with a valid cache */
	zassert_equal(count(), 0);

	readdirs = m_readdirs;
	zassert_equal(hio_spool_read_after(0, &id), -ENOENT);
	zassert_equal(m_readdirs - readdirs, 0, "read_after on an empty spool walks");
}

ZTEST(hio_spool, test_read_after_invalid_cache_walks)
{
	hio_spool_id ids[3];

	save_abc(ids);

	/* Cache invalid, newest unknown (0) - must not be taken as a bound */
	hio_spool_test_reboot();

	zassert_equal(read_after(0), ids[0]);
	zassert_equal(read_after(ids[0]), ids[1]);

	hio_spool_test_reboot();
	zassert_equal(read_after(ids[1]), ids[2]);
}

/* list_after ------------------------------------------------------------------*/

#define LIST_MAX 8

static hio_spool_id m_listed[LIST_MAX];

/* List up to `max` messages after `after`: `want` (`len` of them) */
static void assert_listed(const hio_spool_id *after, size_t max, const hio_spool_id *want,
			  size_t len)
{
	size_t n = 0;

	zassert_ok(hio_spool_list_after(after, m_listed, max, &n));
	zassert_equal(n, len);
	zassert_mem_equal(m_listed, want, len * sizeof(want[0]));
}

/* Nothing to list after `after` */
static void assert_list_enoent(const hio_spool_id *after)
{
	size_t n = 99;

	zassert_equal(hio_spool_list_after(after, m_listed, LIST_MAX, &n), -ENOENT);
	zassert_equal(n, 0);
}

ZTEST(hio_spool, test_list_after_in_order)
{
	hio_spool_id ids[3];

	save_abc(ids);

	assert_listed(NULL, LIST_MAX, ids, 3);
	assert_listed(&ids[0], LIST_MAX, &ids[1], 2);
	assert_list_enoent(&ids[2]);
}

/* The walk stops at the last identifier listed */
ZTEST(hio_spool, test_list_after_early_stop)
{
	hio_spool_id ids[20];
	int readdirs;

	save_n(ids, ARRAY_SIZE(ids));

	readdirs = m_readdirs;
	assert_listed(&ids[2], LIST_MAX, &ids[3], LIST_MAX);
	zassert_equal(m_readdirs - readdirs, 3 + LIST_MAX, "%d entries read",
		      m_readdirs - readdirs);
}

/* A bound need not name a message; fewer than `max` at the end */
ZTEST(hio_spool, test_list_after_bound_between)
{
	hio_spool_id ids[20];
	hio_spool_id after;

	save_n(ids, ARRAY_SIZE(ids));

	after = ids[15] + 1;
	assert_listed(&after, LIST_MAX, &ids[16], 4);

	after = 0;
	assert_listed(&after, LIST_MAX, ids, LIST_MAX);
}

/* With the cached state valid, nothing newer than the newest message (or an
 * empty spool) answers from RAM */
ZTEST(hio_spool, test_list_after_newest_no_walk)
{
	hio_spool_id ids[3];
	hio_spool_id after;
	int readdirs;

	/* An empty spool whose walk would read an entry */
	create_raw_file("readme.txt", "text", 4);
	zassert_equal(count(), 0);

	readdirs = m_readdirs;
	assert_list_enoent(NULL);
	zassert_equal(m_readdirs - readdirs, 0, "list_after on an empty spool walks");

	/* The saves keep the cache valid */
	save_abc(ids);

	readdirs = m_readdirs;
	assert_list_enoent(&ids[2]);
	after = UINT64_MAX;
	assert_list_enoent(&after);
	zassert_equal(m_readdirs - readdirs, 0, "list_after(newest) walks the directory");

	assert_listed(&ids[1], LIST_MAX, &ids[2], 1);
}

ZTEST(hio_spool, test_list_after_invalid_cache_walks)
{
	hio_spool_id ids[3];

	save_abc(ids);

	/* Cache invalid, newest unknown (0) - must not be taken as a bound */
	hio_spool_test_reboot();
	assert_listed(&ids[0], LIST_MAX, &ids[1], 2);

	hio_spool_test_reboot();
	assert_list_enoent(&ids[2]);
}

ZTEST(hio_spool, test_list_after_skips_deleted_and_foreign)
{
	hio_spool_id ids[3];

	/* Foreign names before, between and after the messages */
	create_raw_file("1969-12-31T23-59-59-999Z", "past", 4);
	save_abc(ids);
	create_raw_file("2026-01-01T00-00-00-000Z.bak", "backup", 6);
	create_raw_file("readme.txt", "text", 4);
	zassert_ok(hio_spool_delete(ids[1]));

	const hio_spool_id want[] = {ids[0], ids[2]};

	assert_listed(NULL, 2, want, 2);
}

/* The paging idiom: the bound is the last identifier the previous call
 * listed, in the array the call fills */
ZTEST(hio_spool, test_list_after_aliased_bound)
{
	hio_spool_id ids[5];
	int readdirs;

	save_n(ids, ARRAY_SIZE(ids));

	/* Pages of 2 into m_listed; the bound is the last identifier of the page
	 * before (m_listed[n - 1]) */
	assert_listed(NULL, 2, &ids[0], 2);
	assert_listed(&m_listed[1], 2, &ids[2], 2);
	assert_listed(&m_listed[1], 2, &ids[4], 1);
	assert_list_enoent(&m_listed[0]);

	/* The deleted oldest message as the bound the walk overwrites: the walk
	 * starts below every stored message, the next peek reads nothing */
	zassert_ok(hio_spool_delete(ids[0]));
	m_listed[0] = ids[0];
	assert_listed(&m_listed[0], 2, &ids[1], 2);

	readdirs = m_readdirs;
	zassert_equal(peek(), ids[1]);
	zassert_equal(m_readdirs - readdirs, 0, "peek walks the directory");
}

/* An error of the walk: nothing listed, and the state is read again */
ZTEST(hio_spool, test_list_after_walk_error_invalidates)
{
	hio_spool_id ids[3];
	size_t n = 99;

	save_abc(ids);
	zassert_equal(count(), 3);

	/* The second entry, after one was listed */
	m_readdir_fail_in = 2;
	zassert_equal(hio_spool_list_after(NULL, m_listed, LIST_MAX, &n), -EIO);
	zassert_equal(n, 0);

	zassert_equal(count_scans(3), 1);
}

/* A message saved after a listing comes after every one listed, also when the
 * listing came before the first scan (the newest identifier unknown) and a
 * clear and the clock set back followed: a caller may go on with what it
 * listed */
ZTEST(hio_spool, test_list_after_bounds_new_id)
{
	hio_spool_id ids[3], id;
	int scans;

	save_abc(ids);

	hio_spool_test_reboot();
	scans = m_scans;
	assert_listed(NULL, LIST_MAX, ids, 3);
	zassert_equal(m_scans - scans, 0, "list_after scanned");

	zassert_ok(hio_spool_clear());

	g_stub_rtc_ts = TS_BASE_S;
	save("D", &id);
	zassert_true(id > ids[2], "new %llu, listed up to %llu", (unsigned long long)id,
		     (unsigned long long)ids[2]);

	/* A listing the cache explains keeps it */
	assert_listed(NULL, LIST_MAX, &id, 1);
	zassert_equal(count_scans(1), 0);
}

/* As above with the last message listed deleted instead of a clear: the scan
 * of the save finds the newest message below it */
ZTEST(hio_spool, test_list_after_bounds_new_id_after_delete)
{
	hio_spool_id ids[3], id;

	save_abc(ids);

	hio_spool_test_reboot();
	assert_listed(NULL, LIST_MAX, ids, 3);

	zassert_ok(hio_spool_delete(ids[2]));

	g_stub_rtc_ts = TS_BASE_S;
	save("D", &id);
	zassert_true(id > ids[2], "new %llu, listed up to %llu", (unsigned long long)id,
		     (unsigned long long)ids[2]);
}

/* A listing above the newest identifier the spool knows: a file added behind
 * the spool - the state is read again, and a new message comes after it */
ZTEST(hio_spool, test_list_after_above_newest_rescans)
{
	hio_spool_id ids[3], id;

	save_abc(ids);
	zassert_equal(count(), 3);

	create_raw_file("2026-01-01T00-00-09-000Z", "late", 4);

	const hio_spool_id want[] = {ids[2], ID_BASE + 9000};

	assert_listed(&ids[1], LIST_MAX, want, 2);
	zassert_equal(count_scans(4), 1);

	g_stub_rtc_ts = TS_BASE_S + 3;
	save("D", &id);
	zassert_equal(id, ID_BASE + 9001);
}

/* The same with no scan between the listing and the save: the bound rises at
 * the listing, also with the cache valid */
ZTEST(hio_spool, test_list_after_above_newest_bounds_new_id)
{
	hio_spool_id ids[3], id;

	save_abc(ids);
	zassert_equal(count(), 3);

	create_raw_file("2026-01-01T00-00-09-000Z", "late", 4);

	const hio_spool_id want[] = {ids[2], ID_BASE + 9000};

	assert_listed(&ids[1], LIST_MAX, want, 2);

	zassert_ok(hio_spool_clear());

	g_stub_rtc_ts = TS_BASE_S;
	save("D", &id);
	zassert_true(id > ID_BASE + 9000, "new %llu", (unsigned long long)id);
}

ZTEST(hio_spool, test_pop_returns_oldest_and_deletes)
{
	hio_spool_id ids[3], id;
	HIO_BUF_DEFINE(buf, 64);

	save_abc(ids);

	for (int i = 0; i < 3; i++) {
		hio_buf_reset(&buf);
		zassert_ok(hio_spool_pop(&buf, &id), "pop %d", i);
		zassert_equal(id, ids[i], "pop %d", i);
		zassert_equal(hio_buf_get_used(&buf), 1, "pop %d", i);
		zassert_mem_equal(hio_buf_get_mem(&buf), m_abc[i], 1, "pop %d", i);
		zassert_equal(count(), 2 - i, "pop %d", i);
	}

	zassert_equal(hio_spool_pop(&buf, &id), -ENOENT);
}

ZTEST(hio_spool, test_pop_too_big_keeps_item)
{
	hio_spool_id id1;
	hio_spool_id id = 0;
	HIO_BUF_DEFINE(buf, 4);

	save("0123456789", &id1);

	zassert_equal(hio_spool_pop(&buf, &id), -EFBIG);
	zassert_equal(id, id1);
	zassert_equal(count(), 1);
	zassert_equal(hio_buf_get_used(&buf), 0);
}

ZTEST(hio_spool, test_pop_empty_item_keeps_item)
{
	hio_spool_id id = 0;
	HIO_BUF_DEFINE(buf, 64);

	create_raw_file("2026-01-01T00-00-00-000Z", NULL, 0);

	zassert_equal(hio_spool_pop(&buf, &id), -ENODATA);
	zassert_equal(id, ID_BASE);
	zassert_equal(count(), 1);
	zassert_equal(hio_buf_get_used(&buf), 0);
}

/* Big messages: 16000 B take 4 blocks of 4 KiB, one of 64 KiB */
#define BIG_LEN 16000

static uint8_t m_big[BIG_LEN];
static uint8_t m_big_load[BIG_LEN];

/* Pattern of the message `idx` in m_big */
static void fill_big(size_t len, int idx)
{
	for (size_t i = 0; i < len; i++) {
		m_big[i] = (uint8_t)(idx * 31 + i * 7 + (i >> 8));
	}
}

/* Save the message `idx` of `len` bytes, one second after the previous */
static int save_big(size_t len, int idx, hio_spool_id *id)
{
	fill_big(len, idx);
	g_stub_rtc_ts = TS_BASE_S + idx;
	return hio_spool_save(m_big, len, id);
}

struct chunks {
	uint8_t data[1000];
	size_t len;
	size_t max_len;
	int calls;
	/* The call that fails with -EIO, 0 = none */
	int fail_at;
};

static int collect_chunk(const void *data, size_t len, void *user_data)
{
	struct chunks *c = user_data;

	if (++c->calls == c->fail_at) {
		return -EIO;
	}

	if (c->len + len <= sizeof(c->data)) {
		memcpy(c->data + c->len, data, len);
	}

	c->len += len;
	c->max_len = MAX(c->max_len, len);

	return 0;
}

ZTEST(hio_spool, test_load_cb_streams_whole_item)
{
	static struct chunks c;
	hio_spool_id id;

	memset(&c, 0, sizeof(c));

	zassert_ok(save_big(sizeof(c.data), 7, &id));

	zassert_ok(hio_spool_load_cb(id, collect_chunk, &c));
	zassert_equal(c.len, sizeof(c.data));
	zassert_mem_equal(c.data, m_big, sizeof(c.data));
	zassert_true(c.max_len <= 128, "chunk of %zu bytes", c.max_len);
	zassert_true(c.calls >= 8, "%d calls", c.calls);
	zassert_equal(count(), 1);
}

ZTEST(hio_spool, test_load_cb_error_stops)
{
	static struct chunks c;
	hio_spool_id id;

	memset(&c, 0, sizeof(c));
	c.fail_at = 2;

	zassert_ok(save_big(sizeof(c.data), 7, &id));

	zassert_equal(hio_spool_load_cb(id, collect_chunk, &c), -EIO);
	zassert_equal(c.calls, 2);
	zassert_equal(count(), 1);
}

ZTEST(hio_spool, test_load_cb_missing_enoent)
{
	int calls = 0;

	zassert_equal(hio_spool_load_cb(ID_BASE, count_chunk, &calls), -ENOENT);
	zassert_equal(calls, 0);
}

ZTEST(hio_spool, test_load_cb_empty_enodata)
{
	int calls = 0;

	create_raw_file("2026-01-01T00-00-00-000Z", NULL, 0);

	zassert_equal(hio_spool_load_cb(ID_BASE, count_chunk, &calls), -ENODATA);
	zassert_equal(calls, 0);
}

static K_THREAD_STACK_DEFINE(m_helper_stack, 4096);
static struct k_thread m_helper_thread;
static volatile bool m_helper_done;

static void helper(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	int count;
	(void)hio_spool_count(&count);

	m_helper_done = true;
}

struct lock_probe {
	int calls;
	bool helper_done_in_cb;
};

/* No assertions here - a failure would end the test with the lock held */
static int lock_probe_chunk(const void *data, size_t len, void *user_data)
{
	ARG_UNUSED(data);
	ARG_UNUSED(len);

	struct lock_probe *probe = user_data;

	if (probe->calls++) {
		return 0;
	}

	/* A higher priority thread that needs the library mutex */
	k_thread_create(&m_helper_thread, m_helper_stack, K_THREAD_STACK_SIZEOF(m_helper_stack),
			helper, NULL, NULL, NULL, k_thread_priority_get(k_current_get()) - 1, 0,
			K_NO_WAIT);

	k_msleep(50);

	probe->helper_done_in_cb = m_helper_done;

	return 0;
}

ZTEST(hio_spool, test_load_cb_holds_lock)
{
	hio_spool_id id;
	struct lock_probe probe = {0};

	m_helper_done = false;

	save("locked", &id);

	zassert_ok(hio_spool_load_cb(id, lock_probe_chunk, &probe));
	zassert_ok(k_thread_join(&m_helper_thread, K_SECONDS(1)));
	zassert_false(probe.helper_done_in_cb, "hio_spool_count() ran during the callback");
	zassert_true(m_helper_done);
}

ZTEST(hio_spool, test_stored_at_from_id)
{
	hio_spool_id id1, id2;
	int64_t stored_at;

	g_stub_rtc_ts = 1763461760;
	save("A", &id1);
	zassert_ok(hio_spool_get_stored_at(id1, &stored_at));
	zassert_equal(stored_at, 1763461760);

	/* The same second */
	save("B", &id2);
	zassert_equal(id2, id1 + 1);
	zassert_ok(hio_spool_get_stored_at(id2, &stored_at));
	zassert_equal(stored_at, 1763461760);

	zassert_equal(hio_spool_get_stored_at(id2 + 1, &stored_at), -ENOENT);
}

ZTEST(hio_spool, test_full_drop_new)
{
	hio_spool_id ids[3];

	g_hio_spool_config.size = 3;
	g_hio_spool_config.on_full = HIO_SPOOL_ON_FULL_DROP_NEW;

	save_abc(ids);

	g_stub_rtc_ts = TS_BASE_S + 3;
	zassert_equal(hio_spool_save("D", 1, NULL), -ENOSPC);
	zassert_equal(count(), 3);
	zassert_equal(peek(), ids[0]);
}

#if BLOCK64K
/* Messages of BIG_LEN bytes that fit the empty test file system (measured) */
#define FS_FULL_BIG_COUNT 110
/* A count limit above what fits, so that the file system fills first */
#define FS_FULL_SIZE      200
/* A message that takes four blocks */
#define FOUR_BLOCK_LEN    200000
#else
#define FS_FULL_BIG_COUNT 25
#define FS_FULL_SIZE      100
#define FOUR_BLOCK_LEN    BIG_LEN
#endif

/* Save the message `idx` of FOUR_BLOCK_LEN bytes, one second after the
 * previous */
static int save_four_blocks(int idx, hio_spool_id *id)
{
	memset(m_huge, idx, FOUR_BLOCK_LEN);
	g_stub_rtc_ts = TS_BASE_S + idx;
	return hio_spool_save(m_huge, FOUR_BLOCK_LEN, id);
}

/* The file system fills before the spool holds `size` messages (-1: no count
 * limit at all) */
static void fs_full_drops_oldest(int size)
{
	hio_spool_id ids[FS_FULL_BIG_COUNT + 15];
	struct hio_buf buf;
	int prev = 0;
	bool full = false;

	g_hio_spool_config.size = size;

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		zassert_ok(save_big(BIG_LEN, i, &ids[i]), "save %d", i);

		/* Once the file system is full, every save drops exactly one
		 * message */
		int now = count();
		if (now == prev) {
			full = true;
		} else {
			zassert_false(full, "save %d: count %d -> %d when full", i, prev, now);
			zassert_equal(now, prev + 1, "save %d: count %d -> %d", i, prev, now);
		}

		prev = now;
	}

	zassert_equal(prev, FS_FULL_BIG_COUNT);
	zassert_equal(peek(), ids[ARRAY_SIZE(ids) - FS_FULL_BIG_COUNT]);

	zassert_ok(hio_buf_init(&buf, m_big_load, sizeof(m_big_load)));
	zassert_ok(hio_spool_load(ids[ARRAY_SIZE(ids) - 1], &buf));
	fill_big(BIG_LEN, ARRAY_SIZE(ids) - 1);
	zassert_equal(hio_buf_get_used(&buf), BIG_LEN);
	zassert_mem_equal(m_big_load, m_big, BIG_LEN);
}

ZTEST(hio_spool, test_fs_full_drops_oldest)
{
	fs_full_drops_oldest(FS_FULL_SIZE);
}

ZTEST(hio_spool, test_unlimited_fs_full_drops_oldest)
{
	fs_full_drops_oldest(-1);
}

static void fs_full_drop_new_enospc(int size)
{
	hio_spool_id first;
	int saved = 0;
	int ret;

	g_hio_spool_config.size = size;
	g_hio_spool_config.on_full = HIO_SPOOL_ON_FULL_DROP_NEW;

	for (int i = 0; i < FS_FULL_BIG_COUNT + 15; i++) {
		ret = save_big(BIG_LEN, i, i ? NULL : &first);
		if (ret) {
			break;
		}

		saved++;
	}

	zassert_equal(ret, -ENOSPC);
	zassert_equal(saved, FS_FULL_BIG_COUNT);
	zassert_equal(count(), saved);
	zassert_equal(peek(), first);
}

ZTEST(hio_spool, test_fs_full_drop_new_enospc)
{
	fs_full_drop_new_enospc(FS_FULL_SIZE);
}

ZTEST(hio_spool, test_unlimited_fs_full_drop_new_enospc)
{
	fs_full_drop_new_enospc(-1);
}

/* Messages of 300 bytes take a block each (above the inline limit) */
#define BLOCK_LEN 300

/* Without a count limit the spool takes messages until the file system is
 * full, far past the default size. The estimate of the build check of the
 * default size refuses one message more than fit, also after the file system
 * turned over (the oldest messages dropped for the new ones). */
ZTEST(hio_spool, test_unlimited_fills_fs)
{
	struct fs_statvfs st;
	int saved;
	int ret = 0;

	zassert_ok(fs_statvfs("/lfs1", &st));

	g_hio_spool_config.size = -1;
	g_hio_spool_config.on_full = HIO_SPOOL_ON_FULL_DROP_NEW;

	for (saved = 0; saved < (int)st.f_blocks; saved++) {
		ret = save_big(BLOCK_LEN, saved, NULL);
		if (ret) {
			break;
		}
	}

	zassert_equal(ret, -ENOSPC, "save %d: %d", saved, ret);
	zassert_equal(count(), saved);
	zassert_true(saved > CONFIG_HIO_SPOOL_DEFAULT_SIZE, "only %d saved", saved);

	g_hio_spool_config.on_full = HIO_SPOOL_ON_FULL_DROP_OLDEST;
	for (int i = 0; i < saved; i++) {
		zassert_ok(save_big(BLOCK_LEN, saved + i, NULL), "save %d", saved + i);
	}

	int turned = count();
	int most = MAX(saved, turned);

	TC_PRINT("%lu blocks of %lu B: %d messages, %d after the turn over\n",
		 (unsigned long)st.f_blocks, (unsigned long)st.f_frsize, saved, turned);

	zassert_true(HIO_SPOOL_LITTLEFS_BLOCKS(most + 1, st.f_frsize) > st.f_blocks,
		     "%d messages estimated to fit", most + 1);
	/* Off by a few messages at most */
	zassert_true(HIO_SPOOL_LITTLEFS_BLOCKS(most - most / 16, st.f_frsize) <= st.f_blocks,
		     "%d messages estimated not to fit", most - most / 16);
}

/* The build check finds the partition and the block size of the file system
 * from its fstab entry (block64k.overlay: the one of wimber) */
ZTEST(hio_spool, test_build_check_geometry)
{
#if defined(HIO_SPOOL_LITTLEFS_FS_SIZE)
	zassert_equal(HIO_SPOOL_LITTLEFS_FS_SIZE, DT_REG_SIZE(DT_NODELABEL(TEST_PARTITION)));
	zassert_equal(HIO_SPOOL_LITTLEFS_FS_BLOCK_SIZE, BLOCK_SIZE);
#else
	zassert_false(BLOCK64K, "the fstab entry of block64k.overlay not found");
	ztest_test_skip();
#endif
}

ZTEST(hio_spool, test_fs_full_multi_drop)
{
	static hio_spool_id ids[FS_FULL_SIZE];
	int saved;
	int ret;

	g_hio_spool_config.size = ARRAY_SIZE(ids);
	g_hio_spool_config.on_full = HIO_SPOOL_ON_FULL_DROP_NEW;

	/* Fill the file system up */
	for (saved = 0; saved < ARRAY_SIZE(ids); saved++) {
		ret = save_big(BLOCK_LEN, saved, &ids[saved]);
		if (ret) {
			break;
		}
	}

	zassert_equal(ret, -ENOSPC);

	/* The big message needs four blocks, so four drops */
	g_hio_spool_config.on_full = HIO_SPOOL_ON_FULL_DROP_OLDEST;
	zassert_ok(save_four_blocks(saved, NULL));
	zassert_equal(count(), saved - 4 + 1);
	zassert_equal(peek(), ids[4]);
}

ZTEST(hio_spool, test_fs_full_drop_limit)
{
	hio_spool_id ids[10];

	g_hio_spool_config.size = 100;

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		zassert_ok(save_big(BLOCK_LEN, i, &ids[i]));
	}

	/* Every drop frees a block but the message never fits - at most 8
	 * drops */
	memset(m_huge, 0x55, sizeof(m_huge));
	zassert_equal(hio_spool_save(m_huge, sizeof(m_huge), NULL), -ENOSPC);
	zassert_equal(count(), 2);
	zassert_equal(peek(), ids[8]);
}

/* Fill the file system with a file outside the spool directory */
static void fill_fs(void)
{
	struct fs_file_t file;

	memset(m_big, 0x55, 4096);

	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, FILLER_PATH, FS_O_CREATE | FS_O_WRITE));

	/* LittleFS discards the data written after the last sync when a write
	 * fails - sync every block */
	while (fs_write(&file, m_big, 4096) == 4096) {
		zassert_ok(fs_sync(&file));
	}

	zassert_ok(fs_close(&file));
}

ZTEST(hio_spool, test_fs_full_inline_drop_stops)
{
	hio_spool_id ids[3];
	struct fs_statvfs st;

	g_hio_spool_config.size = 100;

	/* Messages this short are inline in the directory metadata - dropping
	 * them frees no block */
	save_abc(ids);

	/* Not even room for the data of the new message */
	fill_fs();
	zassert_ok(fs_statvfs("/lfs1", &st));
	zassert_true(st.f_bfree < 4, "%lu blocks free", (unsigned long)st.f_bfree);

	zassert_equal(save_four_blocks(10, NULL), -ENOSPC);
	zassert_equal(count(), 2, "exactly one message should have been dropped");
	zassert_equal(peek(), ids[1]);

	zassert_ok(fs_unlink(FILLER_PATH));
}

/* A full file system and a directory that cannot grow: LittleFS fails the
 * create, a drop makes room in the directory without freeing a block */
ZTEST(hio_spool, test_fs_full_dir_drops_oldest)
{
	static const char msg[] = "0123456789abcdef";
	hio_spool_id ids[100];
	struct fs_statvfs st;
	int saved;
	int ret = 0;

	g_hio_spool_config.size = ARRAY_SIZE(ids);
	g_hio_spool_config.on_full = HIO_SPOOL_ON_FULL_DROP_NEW;

	save(msg, &ids[0]);
	fill_fs();

	for (saved = 1; saved < ARRAY_SIZE(ids); saved++) {
		g_stub_rtc_ts = TS_BASE_S + saved;
		ret = hio_spool_save(msg, strlen(msg), &ids[saved]);
		if (ret) {
			break;
		}
	}

	if (!ret) {
		/* Blocks this big take the whole spool */
		zassert_ok(fs_unlink(FILLER_PATH));
		ztest_test_skip();
	}

	zassert_equal(ret, -ENOSPC, "save %d: %d", saved, ret);
	zassert_equal(count(), saved);
	zassert_equal(count_files(), saved, "the refused message left a file");

	zassert_ok(fs_statvfs("/lfs1", &st));
	unsigned long free_before = st.f_bfree;

	g_hio_spool_config.on_full = HIO_SPOOL_ON_FULL_DROP_OLDEST;
	for (int i = 0; i < 3; i++) {
		g_stub_rtc_ts = TS_BASE_S + saved + i;
		zassert_ok(hio_spool_save(msg, strlen(msg), NULL), "save %d", i);
		zassert_equal(count(), saved, "save %d dropped more than one message", i);
		zassert_equal(peek(), ids[i + 1]);
	}

	zassert_ok(fs_statvfs("/lfs1", &st));
	zassert_equal(st.f_bfree, free_before);
	zassert_equal(count_files(), saved);

	zassert_ok(fs_unlink(FILLER_PATH));
}

ZTEST(hio_spool, test_failed_cleanup_rescans)
{
	hio_spool_id ids[3];
	int scans;

	save_abc(ids);
	memset(m_huge, 0xaa, sizeof(m_huge));

	/* The delete of the partial message fails - it stays, so the error must
	 * not read as a clean -ENOSPC and the next call reads the storage */
	g_hio_spool_config.on_full = HIO_SPOOL_ON_FULL_DROP_NEW;
	g_stub_rtc_ts = TS_BASE_S + 10;
	m_unlink_ret = -EIO;
	zassert_equal(hio_spool_save(m_huge, sizeof(m_huge), NULL), -EIO);
	zassert_equal(m_unlink_ret, 0, "the backend did not delete the partial message");
	zassert_equal(count_files(), 4);

	scans = m_scans;
	zassert_equal(count(), 4);
	zassert_equal(m_scans - scans, 1);
	zassert_equal(peek(), ids[0]);
}

ZTEST(hio_spool, test_hundred_items)
{
	static hio_spool_id ids[100];
	hio_spool_id id;

	save_n(ids, ARRAY_SIZE(ids));

	zassert_equal(count(), ARRAY_SIZE(ids));
	zassert_equal(peek(), ids[0]);

	id = ids[0];
	for (int i = 1; i < ARRAY_SIZE(ids); i++) {
		id = read_after(id);
		zassert_equal(id, ids[i], "read_after %d", i);
	}

	zassert_equal(hio_spool_read_after(id, &id), -ENOENT);
	assert_str_content(ids[57], "message 57");

	g_stub_rtc_ts = TS_BASE_S + ARRAY_SIZE(ids);
	save("message 100", NULL);
	zassert_equal(count(), ARRAY_SIZE(ids));
	zassert_equal(peek(), ids[1]);

	zassert_ok(hio_spool_clear());
	zassert_equal(count(), 0);
	zassert_equal(count_files(), 0);
}

ZTEST(hio_spool, test_clear_keep_one)
{
	hio_spool_id ids[3];

	save_abc(ids);
	create_raw_file("foreign.txt", "x", 1);

	zassert_ok(hio_spool_clear_keep(&ids[1]));
	zassert_equal(count(), 1);
	zassert_equal(peek(), ids[1]);
	zassert_equal(count_files(), 1, "the foreign file should have been removed");
	assert_str_content(ids[1], "B");

	/* Keeping a missing message removes everything */
	zassert_ok(hio_spool_clear_keep(&ids[0]));
	zassert_equal(count_files(), 0);
}

/* State cached in RAM ---------------------------------------------------------*/

/* The cached count and oldest message against a fresh read of the storage */
static void assert_cache_matches_storage(void)
{
	hio_spool_id cached_id = 0;
	hio_spool_id id = 0;
	int cached_count = count();
	int cached_ret = hio_spool_peek(&cached_id);

	forget_cache();

	zassert_equal(count(), cached_count);
	zassert_equal(hio_spool_peek(&id), cached_ret);
	zassert_equal(id, cached_id);
	zassert_equal(count_files(), cached_count);
}

ZTEST(hio_spool, test_peek_count_cached)
{
	hio_spool_id ids[3], id;
	uint32_t reads;
	int scans;

	save_abc(ids);

	/* The saves keep the state - no flash access */
	reads = flash_reads();
	zassert_equal(peek(), ids[0]);
	zassert_equal(count(), 3);
	zassert_equal(flash_reads() - reads, 0, "peek and count read the flash");

	/* A delete of another message than the oldest keeps it */
	zassert_ok(hio_spool_delete(ids[2]));
	reads = flash_reads();
	zassert_equal(peek(), ids[0]);
	zassert_equal(count(), 2);
	zassert_equal(flash_reads() - reads, 0);

	/* The oldest deleted: the count stays, the next oldest is found
	 * without a scan (the first entry of the directory) */
	zassert_ok(hio_spool_delete(ids[0]));
	reads = flash_reads();
	zassert_equal(count(), 1);
	zassert_equal(flash_reads() - reads, 0);

	scans = m_scans;
	zassert_equal(peek(), ids[1]);
	zassert_equal(m_scans - scans, 0);

	reads = flash_reads();
	zassert_equal(peek(), ids[1]);
	zassert_equal(flash_reads() - reads, 0);

	/* An empty spool is known too */
	zassert_ok(hio_spool_delete(ids[1]));
	reads = flash_reads();
	zassert_equal(hio_spool_peek(&id), -ENOENT);
	zassert_equal(count(), 0);
	zassert_equal(flash_reads() - reads, 0);
}

ZTEST(hio_spool, test_full_save_scans_once)
{
	hio_spool_id ids[3];
	uint32_t reads;
	int scans;

	g_hio_spool_config.size = 4;
	save_abc(ids);

	/* Not full: the count and the newest message are known - no scan */
	scans = m_scans;
	reads = flash_reads();
	g_stub_rtc_ts = TS_BASE_S + 3;
	save("D", NULL);
	zassert_equal(m_scans - scans, 0, "a save that drops nothing scanned");
	TC_PRINT("save, not full: %u flash reads\n", flash_reads() - reads);

	/* Full: the first drop knows the oldest message, every next one finds
	 * it without a scan (the first entry of the directory) */
	for (int i = 4; i < 8; i++) {
		scans = m_scans;
		reads = flash_reads();
		g_stub_rtc_ts = TS_BASE_S + i;
		save("E", NULL);
		zassert_equal(m_scans - scans, 0, "save %d: %d scans", i, m_scans - scans);
		TC_PRINT("save %d, full: %d scans, %u flash reads\n", i, m_scans - scans,
			 flash_reads() - reads);
	}

	zassert_equal(count(), 4);
	zassert_equal(peek(), ID_BASE + 4000);
	assert_cache_matches_storage();
}

ZTEST(hio_spool, test_cache_survives_external_change)
{
	hio_spool_id ids[3], id;
	int64_t stored_at;
	HIO_BUF_DEFINE(buf, 64);

	save_abc(ids);
	zassert_equal(peek(), ids[0]);

	/* The oldest message deleted behind the spool: peek still gives it,
	 * its load fails and makes the spool read the storage again */
	zassert_ok(fs_unlink(DIR_SPOOL "/2026-01-01T00-00-00-000Z"));
	zassert_equal(peek(), ids[0]);
	zassert_equal(hio_spool_load(ids[0], &buf), -ENOENT);
	zassert_equal(peek(), ids[1]);
	zassert_equal(count(), 2);

	/* A message added behind the spool shows after an error */
	create_raw_file("2025-12-31T23-59-59-000Z", "early", 5);
	zassert_equal(count(), 2);
	zassert_equal(peek(), ids[1]);
	zassert_equal(hio_spool_get_stored_at(ID_MISSING, &stored_at), -ENOENT);
	zassert_equal(count(), 3);
	zassert_equal(peek(), ID_BASE - 1000);
	assert_str_content(ID_BASE - 1000, "early");

	/* A delete of a message older than the cached oldest one */
	create_raw_file("2025-12-31T23-59-58-000Z", "earlier", 7);
	zassert_ok(hio_spool_delete(ID_BASE - 2000));
	zassert_equal(count(), 3);
	zassert_equal(peek(), ID_BASE - 1000);

	/* pop of the cached oldest message deleted behind the spool takes the
	 * next one (its -ENOENT would mean an empty spool) */
	zassert_ok(fs_unlink(DIR_SPOOL "/2025-12-31T23-59-59-000Z"));
	zassert_ok(hio_spool_pop(&buf, &id));
	zassert_equal(id, ids[1]);
	zassert_mem_equal(hio_buf_get_mem(&buf), "B", 1);
	zassert_equal(count(), 1);
	assert_cache_matches_storage();
}

ZTEST(hio_spool, test_missing_old_id_keeps_cache)
{
	hio_spool_id ids[3];
	int64_t stored_at;
	int calls = 0;
	int scans;
	HIO_BUF_DEFINE(buf, 64);

	g_hio_spool_config.size = 2;
	save_abc(ids);
	zassert_equal(peek(), ids[1]);

	/* The sender still holds the message the save dropped: its -ENOENT is
	 * what the cache says - no scan */
	scans = m_scans;
	zassert_equal(hio_spool_load(ids[0], &buf), -ENOENT);
	zassert_equal(hio_spool_load_cb(ids[0], count_chunk, &calls), -ENOENT);
	zassert_equal(hio_spool_get_stored_at(ids[0], &stored_at), -ENOENT);
	zassert_equal(hio_spool_delete(ids[0]), -ENOENT);
	zassert_equal(count(), 2);
	zassert_equal(peek(), ids[1]);
	zassert_equal(m_scans - scans, 0);

	/* The same while the oldest message is not known */
	zassert_ok(hio_spool_delete(ids[1]));
	zassert_equal(hio_spool_delete(ids[1]), -ENOENT);
	zassert_equal(hio_spool_delete(ids[0]), -ENOENT);
	zassert_equal(count(), 1);
	zassert_equal(m_scans - scans, 0);
	zassert_equal(peek(), ids[2]);

	/* A missing message the cache counts still makes it scan */
	scans = m_scans;
	zassert_ok(fs_unlink(DIR_SPOOL "/2026-01-01T00-00-02-000Z"));
	zassert_equal(hio_spool_delete(ids[2]), -ENOENT);
	zassert_equal(count(), 0);
	zassert_equal(m_scans - scans, 1);
}

/* A message deleted through the spool (e.g. one listed, then deleted before
 * its load): its -ENOENT is what the cache says - no scan */
ZTEST(hio_spool, test_load_deleted_no_rescan)
{
	hio_spool_id ids[10];
	int64_t stored_at;
	int calls = 0;
	int scans;
	HIO_BUF_DEFINE(buf, 64);

	save_n(ids, ARRAY_SIZE(ids));
	zassert_equal(count(), 10);

	scans = m_scans;
	zassert_ok(hio_spool_delete(ids[5]));
	zassert_equal(hio_spool_load(ids[5], &buf), -ENOENT);
	zassert_equal(hio_spool_load_cb(ids[5], count_chunk, &calls), -ENOENT);
	zassert_equal(hio_spool_get_stored_at(ids[5], &stored_at), -ENOENT);
	zassert_equal(hio_spool_delete(ids[5]), -ENOENT, "second delete");
	zassert_equal(count(), 9);
	zassert_equal(m_scans - scans, 0);
	assert_cache_matches_storage();
}

/* -ENOENT of a message the spool did not delete still makes it scan */
ZTEST(hio_spool, test_load_missing_not_deleted_rescans)
{
	hio_spool_id ids[10];
	HIO_BUF_DEFINE(buf, 64);

	save_n(ids, ARRAY_SIZE(ids));
	zassert_ok(hio_spool_delete(ids[5]));
	zassert_equal(count(), 9);

	/* Deleted behind the spool */
	zassert_ok(fs_unlink(DIR_SPOOL "/2026-01-01T00-00-03-000Z"));
	zassert_equal(hio_spool_load(ids[3], &buf), -ENOENT);
	zassert_equal(count_scans(8), 1);

	/* Never stored, within the range */
	zassert_equal(hio_spool_load(ids[4] + 1, &buf), -ENOENT);
	zassert_equal(count_scans(8), 1);
}

/* The spool remembers the last 4 deletes */
ZTEST(hio_spool, test_deleted_ring_overflow_rescans)
{
	hio_spool_id ids[10];
	HIO_BUF_DEFINE(buf, 64);

	save_n(ids, ARRAY_SIZE(ids));
	zassert_equal(count(), 10);

	/* Not the oldest one: below it, -ENOENT says nothing new anyway */
	for (int i = 1; i <= 5; i++) {
		zassert_ok(hio_spool_delete(ids[i]));
	}

	zassert_equal(hio_spool_load(ids[2], &buf), -ENOENT);
	zassert_equal(count_scans(5), 0);

	zassert_equal(hio_spool_load(ids[1], &buf), -ENOENT);
	zassert_equal(count_scans(5), 1);
}

/* Delete the `n` oldest messages in order, as the drain does: peek, then
 * read after the message it deleted */
static void drain(int n)
{
	hio_spool_id id = peek();

	for (int i = 0; i < n; i++) {
		zassert_ok(hio_spool_delete(id));

		if (i + 1 < n) {
			id = read_after(id);
		}
	}
}

/* The deletes of a drain stay below the oldest message (its walk from the
 * deleted one finds the next oldest): they leave the ring to the deletes out
 * of order */
ZTEST(hio_spool, test_drain_deletes_keep_ring)
{
	hio_spool_id ids[10];
	HIO_BUF_DEFINE(buf, 64);

	save_n(ids, ARRAY_SIZE(ids));
	zassert_equal(count(), 10);

	/* Out of order, as the send of the newest message */
	zassert_ok(hio_spool_delete(ids[9]));

	drain(6);

	zassert_equal(hio_spool_load(ids[9], &buf), -ENOENT);
	zassert_equal(hio_spool_load(ids[0], &buf), -ENOENT);
	zassert_equal(hio_spool_load(ids[5], &buf), -ENOENT);
	zassert_equal(count_scans(3), 0);
	assert_cache_matches_storage();
}

/* After a drain, a message deleted behind the spool still makes it scan */
ZTEST(hio_spool, test_drain_then_delete_behind_rescans)
{
	hio_spool_id ids[10];
	HIO_BUF_DEFINE(buf, 64);

	save_n(ids, ARRAY_SIZE(ids));
	zassert_equal(count(), 10);

	drain(6);

	zassert_ok(fs_unlink(DIR_SPOOL "/2026-01-01T00-00-07-000Z"));
	zassert_equal(hio_spool_load(ids[7], &buf), -ENOENT);
	zassert_equal(count_scans(3), 1);
}

/* An export that deletes every message it listed, oldest first: on the empty
 * spool -ENOENT of any message is what the cache says (the deleted oldest one
 * is not remembered) - no scan */
ZTEST(hio_spool, test_drain_to_empty_no_rescan)
{
	hio_spool_id ids[3];
	int64_t stored_at;
	int scans;
	HIO_BUF_DEFINE(buf, 64);

	save_abc(ids);

	/* List first, then delete - the export path, not drain() */
	assert_listed(NULL, LIST_MAX, ids, 3);

	for (int i = 0; i < 3; i++) {
		zassert_ok(hio_spool_delete(ids[i]));
	}

	scans = m_scans;
	zassert_equal(hio_spool_load(ids[0], &buf), -ENOENT);
	zassert_equal(hio_spool_get_stored_at(ID_MISSING, &stored_at), -ENOENT);
	zassert_equal(count(), 0);
	g_stub_rtc_ts = TS_BASE_S + 3;
	save("D", NULL);
	zassert_equal(m_scans - scans, 0);
	assert_cache_matches_storage();
}

/* A walk from above the deleted oldest message does not start below every
 * stored one: its first message is not the oldest one */
ZTEST(hio_spool, test_walk_above_unknown_oldest_no_take)
{
	hio_spool_id ids[5];

	save_n(ids, ARRAY_SIZE(ids));
	zassert_equal(peek(), ids[0]);

	zassert_ok(hio_spool_delete(ids[0]));
	zassert_equal(read_after(ids[2]), ids[3]);
	zassert_equal(peek(), ids[1]);
	zassert_equal(count(), 4);

	zassert_ok(hio_spool_delete(ids[1]));
	assert_listed(&ids[2], LIST_MAX, &ids[3], 2);
	zassert_equal(peek(), ids[2]);
	zassert_equal(count(), 3);
	assert_cache_matches_storage();
}

/* A walk from below every stored message takes its first one as the oldest:
 * the next peek reads nothing */
ZTEST(hio_spool, test_walk_below_unknown_oldest_takes_it)
{
	hio_spool_id ids[5];
	hio_spool_id after;
	int readdirs;

	save_n(ids, ARRAY_SIZE(ids));

	/* A bound below the deleted oldest message */
	zassert_ok(hio_spool_delete(ids[0]));
	after = ids[0] - 1;
	assert_listed(&after, LIST_MAX, &ids[1], 4);
	readdirs = m_readdirs;
	zassert_equal(peek(), ids[1]);
	zassert_equal(m_readdirs - readdirs, 0, "peek walks the directory");

	/* No bound */
	zassert_ok(hio_spool_delete(ids[1]));
	assert_listed(NULL, 2, &ids[2], 2);
	readdirs = m_readdirs;
	zassert_equal(peek(), ids[2]);
	zassert_equal(m_readdirs - readdirs, 0, "peek walks the directory");

	zassert_equal(count(), 3);
	assert_cache_matches_storage();
}

/* A walk from below every stored message whose first one is outside the known
 * range: the storage changed behind the spool - it is read again */
ZTEST(hio_spool, test_walk_take_outside_range_rescans)
{
	hio_spool_id ids[3];

	save_abc(ids);

	/* Older than the deleted oldest message, added behind the spool */
	zassert_ok(hio_spool_delete(ids[0]));
	create_raw_file("2025-12-31T23-59-59-000Z", "early", 5);

	const hio_spool_id want[] = {ID_BASE - 1000, ids[1], ids[2]};

	assert_listed(NULL, LIST_MAX, want, 3);
	zassert_equal(count_scans(3), 1);
	zassert_equal(peek(), ID_BASE - 1000);

	/* Above the newest one, the others deleted behind the spool; the walk of
	 * the drain from the deleted oldest message */
	zassert_ok(hio_spool_delete(ID_BASE - 1000));
	zassert_ok(fs_unlink(DIR_SPOOL "/2026-01-01T00-00-01-000Z"));
	zassert_ok(fs_unlink(DIR_SPOOL "/2026-01-01T00-00-02-000Z"));
	create_raw_file("2026-01-01T00-00-09-000Z", "late", 4);
	zassert_equal(read_after(ID_BASE - 1000), ID_BASE + 9000);
	zassert_equal(count_scans(1), 1);
	zassert_equal(peek(), ID_BASE + 9000);
	assert_cache_matches_storage();
}

/* A walk from below every stored message that finds none while the cache
 * counts some: the storage changed behind the spool - it is read again */
ZTEST(hio_spool, test_walk_finds_none_counted_rescans)
{
	hio_spool_id ids[3], d, id;

	save_abc(ids);

	/* Not below the oldest message: the cache cannot tell, no scan */
	zassert_ok(hio_spool_delete(ids[2]));
	assert_list_enoent(&ids[1]);
	zassert_equal(count_scans(2), 0);

	/* No bound */
	zassert_ok(fs_unlink(DIR_SPOOL "/2026-01-01T00-00-00-000Z"));
	zassert_ok(fs_unlink(DIR_SPOOL "/2026-01-01T00-00-01-000Z"));
	assert_list_enoent(NULL);
	zassert_equal(count_scans(0), 1);

	/* The walk of the drain from the deleted oldest message */
	g_stub_rtc_ts = TS_BASE_S + 3;
	save("D", &d);
	save("E", NULL);
	zassert_ok(hio_spool_delete(d));
	zassert_ok(fs_unlink(DIR_SPOOL "/2026-01-01T00-00-03-001Z"));
	zassert_equal(hio_spool_read_after(d, &id), -ENOENT);
	zassert_equal(count_scans(0), 1);
	assert_cache_matches_storage();
}

/* A delete the spool does not remember: its -ENOENT makes it scan */
static void assert_delete_forgotten(bool reboot_first)
{
	hio_spool_id ids[10];
	HIO_BUF_DEFINE(buf, 64);

	save_n(ids, ARRAY_SIZE(ids));

	if (reboot_first) {
		hio_spool_test_reboot();
	}

	zassert_ok(hio_spool_delete(ids[4]));

	if (!reboot_first) {
		hio_spool_test_reboot();
	}

	zassert_equal(count_scans(9), 1);

	zassert_equal(hio_spool_load(ids[4], &buf), -ENOENT);
	zassert_equal(count_scans(9), 1);
}

/* A delete the cache did not count (it was not valid) is not remembered */
ZTEST(hio_spool, test_deleted_ring_invalid_cache_not_recorded)
{
	assert_delete_forgotten(true);
}

/* The deletes it remembers are gone after a reboot */
ZTEST(hio_spool, test_deleted_ring_cleared_by_reboot)
{
	assert_delete_forgotten(false);
}

ZTEST(hio_spool, test_id_grows_after_drain)
{
	hio_spool_id a, b, c, d, id;
	HIO_BUF_DEFINE(buf, 64);

	g_stub_rtc_ts = TS_BASE_S + 10;
	save("A", &a);
	zassert_ok(hio_spool_delete(a));

	/* The same second on an empty spool */
	save("B", &b);
	zassert_true(b > a, "the identifier of a deleted message came back");

	/* The clock steps back over an empty spool */
	zassert_ok(hio_spool_pop(&buf, &id));
	g_stub_rtc_ts = TS_BASE_S;
	save("C", &c);
	zassert_true(c > b);

	zassert_ok(hio_spool_clear());
	save("D", &d);
	zassert_true(d > c);

	/* A late delete of a message long gone must not hit another one */
	zassert_equal(hio_spool_delete(a), -ENOENT);
	zassert_equal(count(), 1);
	assert_cache_matches_storage();
}

ZTEST(hio_spool, test_id_grows_after_invalidation)
{
	hio_spool_id a, b;

	g_stub_rtc_ts = TS_BASE_S + 10;
	save("A", &a);
	zassert_ok(hio_spool_delete(a));

	/* A storage error invalidates the cache, the spool is empty */
	forget_cache();

	/* The clock steps back: the rescan must not bring the identifier of the
	 * deleted message back */
	g_stub_rtc_ts = TS_BASE_S;
	save("B", &b);
	zassert_true(b > a, "the identifier of a deleted message came back");
	assert_cache_matches_storage();
}

ZTEST(hio_spool, test_delete_below_unknown_oldest)
{
	hio_spool_id ids[3];

	save_abc(ids);
	zassert_ok(hio_spool_delete(ids[0]));

	/* The oldest message is not known now; a message older than the
	 * deleted one was added behind the spool - its delete is none of the
	 * counted messages */
	create_raw_file("2025-12-31T23-59-59-000Z", "early", 5);
	zassert_ok(hio_spool_delete(ID_BASE - 1000));
	zassert_equal(count(), 2);
	zassert_equal(peek(), ids[1]);
}

ZTEST(hio_spool, test_pop_scan_error_clears_id)
{
	hio_spool_id id = 123;
	HIO_BUF_DEFINE(buf, 64);

	save("A", NULL);
	forget_cache();

	m_scan_ret = -EIO;
	zassert_equal(hio_spool_pop(&buf, &id), -EIO);
	zassert_equal(id, 0);
	zassert_equal(hio_buf_get_used(&buf), 0);
	zassert_equal(count(), 1);
}

ZTEST(hio_spool, test_load_cb_error_keeps_cache)
{
	static struct chunks c;
	hio_spool_id id;
	int scans;

	memset(&c, 0, sizeof(c));
	c.fail_at = 2;

	zassert_ok(save_big(sizeof(c.data), 7, &id));

	/* A failed callback (e.g. a send while offline) is no storage error */
	scans = m_scans;
	zassert_equal(hio_spool_load_cb(id, collect_chunk, &c), -EIO);
	zassert_equal(count(), 1);
	zassert_equal(peek(), id);
	zassert_equal(m_scans - scans, 0);
}

ZTEST(hio_spool, test_cache_after_clear_keep)
{
	hio_spool_id ids[3], id;
	int scans;

	save_abc(ids);

	scans = m_scans;
	zassert_ok(hio_spool_clear_keep(&ids[1]));
	zassert_equal(count(), 1);
	zassert_equal(peek(), ids[1]);
	zassert_equal(m_scans - scans, 0, "clear_keep sets the state");

	/* The identifier of the deleted newest message does not come back */
	save("D", &id);
	zassert_equal(id, ids[2] + 1);
	assert_cache_matches_storage();

	/* Keeping a missing message empties the spool */
	scans = m_scans;
	zassert_ok(hio_spool_clear_keep(&ids[0]));
	zassert_equal(count(), 0);
	zassert_equal(hio_spool_peek(&id), -ENOENT);
	zassert_equal(m_scans - scans, 0);
	assert_cache_matches_storage();

	zassert_ok(hio_spool_clear());
	zassert_equal(count(), 0);
	assert_cache_matches_storage();
}

ZTEST(hio_spool, test_newest_kept_after_delete)
{
	hio_spool_id id_a, id_b, id_c;

	g_stub_rtc_ts = TS_BASE_S + 10;
	save("A", &id_a);
	save("B", &id_b);
	zassert_ok(hio_spool_delete(id_b));

	/* The clock steps back - B's identifier must not come back (an export
	 * past B would skip the new message) */
	g_stub_rtc_ts = TS_BASE_S;
	save("C", &id_c);
	zassert_equal(id_c, id_b + 1);
}

ZTEST(hio_spool, test_cache_matches_storage)
{
	hio_spool_id ids[8], id;
	HIO_BUF_DEFINE(buf, 64);

	g_hio_spool_config.size = 5;

	/* The sixth save drops ids[0] */
	for (int i = 0; i < 6; i++) {
		g_stub_rtc_ts = TS_BASE_S + i;
		save("msg", &ids[i]);
		assert_cache_matches_storage();
	}

	/* A middle, the oldest, the newest message */
	zassert_ok(hio_spool_delete(ids[3]));
	assert_cache_matches_storage();
	zassert_ok(hio_spool_delete(ids[1]));
	assert_cache_matches_storage();
	zassert_ok(hio_spool_delete(ids[5]));
	assert_cache_matches_storage();

	/* pop of ids[2] */
	zassert_ok(hio_spool_pop(&buf, &id));
	zassert_equal(id, ids[2]);
	assert_cache_matches_storage();

	/* Two drops in a row: the second one finds the oldest by a walk */
	for (int i = 5; i < 8; i++) {
		g_stub_rtc_ts = TS_BASE_S + i;
		save("msg", &ids[i]);
	}
	g_hio_spool_config.size = 4;
	save("msg", NULL);
	save("msg", NULL);
	zassert_equal(count(), 4);
	zassert_equal(peek(), ids[6]);
	assert_cache_matches_storage();

	/* A lowered size drops more than one */
	g_hio_spool_config.size = 2;
	save("msg", NULL);
	zassert_equal(count(), 2);
	assert_cache_matches_storage();

	/* Down to empty */
	for (int i = 0; i < 2; i++) {
		zassert_ok(hio_spool_pop(&buf, &id));
		assert_cache_matches_storage();
	}
	zassert_equal(count(), 0);
}

/* The sorted directory ---------------------------------------------------------*/

#define SORTED_COUNT 100

/* Name of the message file of ID_BASE + `i` seconds, i < 3600 */
static void make_name(int i, char *name, size_t size)
{
	snprintf(name, size, "2026-01-01T00-%02d-%02d-000Z", i / 60, i % 60);
}

/* The spool directory continues in another metadata pair (LittleFS
 * internals) */
static bool spool_dir_split(void)
{
	lfs_dir_t dir;

	zassert_ok(lfs_dir_open(&m_lfs_data.lfs, &dir, "/spool"));
	bool split = dir.m.split;
	zassert_ok(lfs_dir_close(&m_lfs_data.lfs, &dir));

	return split;
}

/* The backend stops its walks early because LittleFS lists a directory sorted
 * by name, also across its metadata pairs */
ZTEST(hio_spool, test_readdir_sorted)
{
	int ret;
	int n = 0;
	struct fs_dir_t dir;
	struct fs_dirent entry;
	char name[32];
	char prev[sizeof(entry.name)] = "";

	/* Created out of order (37 and SORTED_COUNT are coprime) */
	for (int i = 0; i < SORTED_COUNT; i++) {
		make_name(i * 37 % SORTED_COUNT, name, sizeof(name));
		create_raw_file(name, "0123456789abcdef", 16);
	}

	/* More than one metadata pair on 4 KiB blocks (one 64 KiB block holds
	 * them all) */
	bool split = spool_dir_split();
	TC_PRINT("%d files, more than one metadata pair: %s\n", SORTED_COUNT, split ? "yes" : "no");
	zassert_true(split || BLOCK64K, "one metadata pair holds the directory");

	fs_dir_t_init(&dir);
	zassert_ok(fs_opendir(&dir, DIR_SPOOL));

	while (!(ret = fs_readdir(&dir, &entry)) && entry.name[0]) {
		zassert_true(strcmp(prev, entry.name) < 0, "%s listed after %s", entry.name, prev);
		strcpy(prev, entry.name);
		n++;
	}

	zassert_ok(ret);
	zassert_ok(fs_closedir(&dir));
	zassert_equal(n, SORTED_COUNT);
}

ZTEST(hio_spool, test_peek_after_drop_reads_one_entry)
{
	static hio_spool_id ids[SORTED_COUNT];
	HIO_BUF_DEFINE(buf, 64);
	hio_spool_id id;
	uint32_t reads, walk_reads, scan_reads;
	int readdirs;

	save_n(ids, SORTED_COUNT);

	/* The oldest message deleted: the next oldest one is the first entry
	 * of the directory, the walk reads that one entry */
	zassert_ok(hio_spool_delete(ids[0]));
	readdirs = m_readdirs;
	reads = flash_reads();
	zassert_equal(peek(), ids[1]);
	walk_reads = flash_reads() - reads;
	zassert_equal(m_readdirs - readdirs, 1, "%d entries read", m_readdirs - readdirs);

	/* The same with no state in RAM: a scan of all entries and the end */
	forget_cache();
	readdirs = m_readdirs;
	reads = flash_reads();
	zassert_equal(peek(), ids[1]);
	scan_reads = flash_reads() - reads;
	zassert_equal(m_readdirs - readdirs, SORTED_COUNT - 1 + 1);

	TC_PRINT("next oldest of %d messages: %u flash reads, full scan %u flash reads\n",
		 SORTED_COUNT - 1, walk_reads, scan_reads);

	/* A drain: every pop reads at most the first entry */
	for (int i = 1; i < 4; i++) {
		hio_buf_reset(&buf);
		readdirs = m_readdirs;
		zassert_ok(hio_spool_pop(&buf, &id));
		zassert_equal(id, ids[i]);
		zassert_true(m_readdirs - readdirs <= 1, "pop %d: %d entries read", i,
			     m_readdirs - readdirs);
	}

	zassert_equal(count(), SORTED_COUNT - 4);
	assert_cache_matches_storage();
}

ZTEST(hio_spool, test_read_after_early_stop)
{
	static hio_spool_id ids[SORTED_COUNT];
	hio_spool_id id;
	uint32_t reads;
	int readdirs;

	save_n(ids, SORTED_COUNT);

	/* The walk stops at the first entry above the bound: the second one */
	readdirs = m_readdirs;
	reads = flash_reads();
	zassert_equal(read_after(ids[0]), ids[1]);
	zassert_equal(m_readdirs - readdirs, 2, "%d entries read", m_readdirs - readdirs);
	TC_PRINT("read_after of the 1st of %d messages: %u flash reads\n", SORTED_COUNT,
		 flash_reads() - reads);

	/* A bound between two messages */
	readdirs = m_readdirs;
	zassert_equal(read_after(ids[49] + 1), ids[50]);
	zassert_equal(m_readdirs - readdirs, 51);

	/* Past the newest one with the cache valid: answered from RAM */
	readdirs = m_readdirs;
	zassert_equal(hio_spool_read_after(ids[SORTED_COUNT - 1], &id), -ENOENT);
	zassert_equal(m_readdirs - readdirs, 0);

	/* With the cache invalid: all entries and the end */
	hio_spool_test_reboot();
	readdirs = m_readdirs;
	zassert_equal(hio_spool_read_after(ids[SORTED_COUNT - 1], &id), -ENOENT);
	zassert_equal(m_readdirs - readdirs, SORTED_COUNT + 1);
}

ZTEST(hio_spool, test_foreign_names_do_not_stop_walk)
{
	hio_spool_id ids[3], id;

	/* Listed before and after every message */
	create_raw_file("0000.txt", "first", 5);
	create_raw_file("1969-12-31T23-59-59-999Z", "past", 4);
	create_raw_file("readme.txt", "last", 4);

	save_abc(ids);

	/* The walk for the next oldest one skips the foreign files */
	zassert_ok(hio_spool_delete(ids[0]));
	zassert_equal(peek(), ids[1]);

	/* So does the scan */
	forget_cache();
	zassert_equal(peek(), ids[1]);
	zassert_equal(count(), 2);

	zassert_equal(read_after(0), ids[1]);
	zassert_equal(read_after(ids[1]), ids[2]);
	zassert_equal(hio_spool_read_after(ids[2], &id), -ENOENT);
	zassert_equal(count_files(), 5);
}

ZTEST(hio_spool, test_oldest_walk_outside_range_scans)
{
	hio_spool_id ids[3], id;

	save_abc(ids);

	/* Older than the deleted oldest message, added behind the spool: the
	 * walk finds it, a scan counts it */
	zassert_ok(hio_spool_delete(ids[0]));
	create_raw_file("2025-12-31T23-59-59-000Z", "early", 5);
	zassert_equal(peek(), ID_BASE - 1000);
	zassert_equal(count(), 3);

	/* The other messages deleted behind the spool: the walk finds none */
	zassert_ok(hio_spool_delete(ID_BASE - 1000));
	zassert_ok(fs_unlink(DIR_SPOOL "/2026-01-01T00-00-01-000Z"));
	zassert_ok(fs_unlink(DIR_SPOOL "/2026-01-01T00-00-02-000Z"));
	zassert_equal(hio_spool_peek(&id), -ENOENT);
	zassert_equal(count(), 0);

	/* Only a message above the newest one, added behind the spool */
	g_stub_rtc_ts = TS_BASE_S + 3;
	save("D", &ids[0]);
	save("E", &ids[1]);
	zassert_ok(hio_spool_delete(ids[0]));
	zassert_ok(fs_unlink(DIR_SPOOL "/2026-01-01T00-00-03-001Z"));
	create_raw_file("2026-01-01T00-00-09-000Z", "late", 4);
	zassert_equal(peek(), ID_BASE + 9000);
	zassert_equal(count(), 1);
	assert_cache_matches_storage();
}

ZTEST(hio_spool, test_preload_fills_cache)
{
	hio_spool_id ids[3], id;
	uint32_t reads;
	int scans;

	save_abc(ids);

	/* No state in RAM: one scan, then peek and count read nothing */
	forget_cache();
	scans = m_scans;
	zassert_ok(hio_spool_preload());
	zassert_equal(m_scans - scans, 1);

	reads = flash_reads();
	zassert_equal(peek(), ids[0]);
	zassert_equal(count(), 3);
	zassert_equal(flash_reads() - reads, 0, "peek and count read the flash");

	/* The state in RAM: nothing to do */
	reads = flash_reads();
	zassert_ok(hio_spool_preload());
	zassert_equal(flash_reads() - reads, 0, "a second preload read the flash");

	/* The oldest message unknown after its delete: found by the preload */
	zassert_ok(hio_spool_delete(ids[0]));
	scans = m_scans;
	zassert_ok(hio_spool_preload());
	zassert_equal(m_scans - scans, 0);

	reads = flash_reads();
	zassert_equal(peek(), ids[1]);
	zassert_equal(flash_reads() - reads, 0);

	/* No spool directory */
	remove_spool_dir();
	forget_cache();
	zassert_ok(hio_spool_preload());

	reads = flash_reads();
	zassert_equal(hio_spool_peek(&id), -ENOENT);
	zassert_equal(count(), 0);
	zassert_equal(flash_reads() - reads, 0);
}

/* Write-ahead churn: COST_KEPT messages wait while every new one is saved and
 * deleted again after it is sent */
#define COST_KEPT       9
#define COST_CYCLES     1000
#define COST_SCAN_EVERY 100

struct cost {
	uint32_t min;
	uint32_t max;
	uint64_t sum;
	int n;
};

static void cost_add(struct cost *c, uint32_t reads)
{
	c->min = c->n ? MIN(c->min, reads) : reads;
	c->max = MAX(c->max, reads);
	c->sum += reads;
	c->n++;
}

static void cost_print(const char *what, const struct cost *c)
{
	TC_PRINT("%s: flash reads min %u, avg %u, max %u (%d samples)\n", what, c->min,
		 c->n ? (uint32_t)(c->sum / c->n) : 0, c->max, c->n);
}

ZTEST(hio_spool, test_scan_cost_block64k)
{
	static struct cost save_cost, peek_cost, count_cost, delete_cost, scan_cost;
	hio_spool_id id;
	uint32_t reads;
	int scans;
	int save_scans = 0;

	if (!BLOCK64K) {
		ztest_test_skip();
	}

	memset(&save_cost, 0, sizeof(save_cost));
	memset(&peek_cost, 0, sizeof(peek_cost));
	memset(&count_cost, 0, sizeof(count_cost));
	memset(&delete_cost, 0, sizeof(delete_cost));
	memset(&scan_cost, 0, sizeof(scan_cost));

	for (int i = 0; i < COST_KEPT; i++) {
		zassert_ok(save_big(BLOCK_LEN, i, NULL));
	}

	for (int c = 0; c < COST_CYCLES; c++) {
		scans = m_scans;
		reads = flash_reads();
		zassert_ok(save_big(BLOCK_LEN, COST_KEPT + c, &id));
		cost_add(&save_cost, flash_reads() - reads);
		save_scans += m_scans - scans;

		reads = flash_reads();
		zassert_equal(peek(), ID_BASE);
		cost_add(&peek_cost, flash_reads() - reads);

		reads = flash_reads();
		zassert_equal(count(), COST_KEPT + 1);
		cost_add(&count_cost, flash_reads() - reads);

		/* What one scan of COST_KEPT + 1 messages costs by now */
		if (c % COST_SCAN_EVERY == COST_SCAN_EVERY - 1) {
			forget_cache();
			reads = flash_reads();
			zassert_equal(count(), COST_KEPT + 1);
			cost_add(&scan_cost, flash_reads() - reads);
		}

		reads = flash_reads();
		zassert_ok(hio_spool_delete(id));
		cost_add(&delete_cost, flash_reads() - reads);
	}

	TC_PRINT("%d kept messages, %d save+delete cycles of %d B, 64 KiB blocks\n", COST_KEPT,
		 COST_CYCLES, BLOCK_LEN);
	cost_print("save", &save_cost);
	cost_print("peek", &peek_cost);
	cost_print("count", &count_cost);
	cost_print("delete", &delete_cost);
	cost_print("one scan", &scan_cost);
	TC_PRINT("scans in the saves: %d\n", save_scans);

	zassert_equal(peek_cost.max, 0, "peek read the flash");
	zassert_equal(count_cost.max, 0, "count read the flash");
	zassert_equal(save_scans, 0, "a save scanned");
}

/* hio_spool_open_msg(), one lookup per load ---------------------------------*/

/* A message of three chunks (128 + 128 + 44 bytes) */
#define OPEN_LEN 300

/* The callback of hio_spool_open_msg() */
struct open_ctx {
	/* Reads of the message in the callback, each from its start into c */
	int reads;
	/* Armed in the callback, before its reads (the open seeks as well) */
	int seek_ret;
	/* Returned when the reads went well */
	int ret;
	int calls;
	int64_t stored_at;
	struct chunks c;
};

static void open_reset(struct open_ctx *o, int reads)
{
	memset(o, 0, sizeof(*o));
	o->reads = reads;
}

static int open_cb(struct hio_spool_msg *msg, int64_t stored_at, void *user_data)
{
	struct open_ctx *o = user_data;

	o->calls++;
	o->stored_at = stored_at;
	m_seek_ret = o->seek_ret;

	for (int i = 0; i < o->reads; i++) {
		int ret = hio_spool_msg_read(msg, collect_chunk, &o->c);
		if (ret) {
			return ret;
		}
	}

	return o->ret;
}

/* The reads of the callback each gave the whole message `idx` (save_big()) */
static void assert_open_reads(const struct open_ctx *o, int idx)
{
	fill_big(OPEN_LEN, idx);

	zassert_equal(o->calls, 1);
	zassert_equal(o->c.len, o->reads * OPEN_LEN);
	zassert_true(o->c.max_len <= 128, "chunk of %zu bytes", o->c.max_len);

	for (int i = 0; i < o->reads; i++) {
		zassert_mem_equal(&o->c.data[i * OPEN_LEN], m_big, OPEN_LEN, "read %d", i);
	}
}

/* Each read of an open message gives all of it; one lookup in all */
ZTEST(hio_spool, test_open_reads_each_time_one_lookup)
{
	static struct open_ctx o;
	hio_spool_id id;
	int64_t stored_at;
	int opens;
	int stats;

	zassert_ok(save_big(OPEN_LEN, 7, &id));

	open_reset(&o, 3);
	opens = m_opens;
	stats = m_stats;
	zassert_ok(hio_spool_open_msg(id, open_cb, &o));
	zassert_equal(m_opens - opens, 1);
	zassert_equal(m_stats - stats, 0);

	assert_open_reads(&o, 7);
	zassert_ok(hio_spool_get_stored_at(id, &stored_at));
	zassert_equal(o.stored_at, stored_at);
	zassert_equal(count(), 1);
}

/* No message: the callback is not called; the cache scans only for one gone
 * behind the spool */
ZTEST(hio_spool, test_open_missing_enoent)
{
	static struct open_ctx o;
	hio_spool_id ids[3];

	save_abc(ids);
	zassert_ok(hio_spool_delete(ids[1]));
	zassert_equal(count(), 2);

	open_reset(&o, 1);
	zassert_equal(hio_spool_open_msg(ids[1], open_cb, &o), -ENOENT);
	zassert_equal(o.calls, 0);
	zassert_equal(count_scans(2), 0);

	zassert_ok(fs_unlink(DIR_SPOOL "/2026-01-01T00-00-02-000Z"));
	zassert_equal(hio_spool_open_msg(ids[2], open_cb, &o), -ENOENT);
	zassert_equal(o.calls, 0);
	zassert_equal(count_scans(1), 1);
}

ZTEST(hio_spool, test_open_empty_enodata)
{
	static struct open_ctx o;

	create_raw_file("2026-01-01T00-00-00-000Z", NULL, 0);
	zassert_equal(count(), 1);

	open_reset(&o, 1);
	zassert_equal(hio_spool_open_msg(ID_BASE, open_cb, &o), -ENODATA);
	zassert_equal(o.calls, 1);
	zassert_equal(o.c.calls, 0);
	zassert_equal(count_scans(1), 0);
}

/* An error of the chunk callback or of the callback of the open is no storage
 * error */
ZTEST(hio_spool, test_open_cb_error_keeps_cache)
{
	static struct open_ctx o;
	hio_spool_id id;

	zassert_ok(save_big(OPEN_LEN, 7, &id));
	zassert_equal(count(), 1);

	open_reset(&o, 1);
	o.c.fail_at = 2;
	zassert_equal(hio_spool_open_msg(id, open_cb, &o), -EIO);
	zassert_equal(o.c.calls, 2);
	zassert_equal(count_scans(1), 0);

	open_reset(&o, 1);
	o.ret = -EIO;
	zassert_equal(hio_spool_open_msg(id, open_cb, &o), -EIO);
	assert_open_reads(&o, 7);
	zassert_equal(count_scans(1), 0);
}

/* A storage error of the open or of a read makes the spool read the storage
 * again */
ZTEST(hio_spool, test_open_read_error_rescans)
{
	static struct open_ctx o;
	hio_spool_id id;

	zassert_ok(save_big(OPEN_LEN, 7, &id));
	zassert_equal(count(), 1);

	/* At the size of the file */
	open_reset(&o, 1);
	m_seek_ret = -EIO;
	zassert_equal(hio_spool_open_msg(id, open_cb, &o), -EIO);
	zassert_equal(o.calls, 0);
	zassert_equal(count_scans(1), 1);

	open_reset(&o, 1);
	m_read_ret = -EIO;
	zassert_equal(hio_spool_open_msg(id, open_cb, &o), -EIO);
	zassert_equal(o.c.calls, 0);
	zassert_equal(count_scans(1), 1);

	open_reset(&o, 1);
	o.seek_ret = -EIO;
	zassert_equal(hio_spool_open_msg(id, open_cb, &o), -EIO);
	zassert_equal(o.c.calls, 0);
	zassert_equal(count_scans(1), 1);
}

/* More failed loads than LittleFS has open files */
#define CLOSE_TRIES 6
BUILD_ASSERT(CLOSE_TRIES > CONFIG_FS_LITTLEFS_NUM_FILES);

/* Every error after the open of a message closes its file */
ZTEST(hio_spool, test_open_closes_file)
{
	static struct open_ctx o;
	static struct chunks c;
	HIO_BUF_DEFINE(buf, OPEN_LEN);
	HIO_BUF_DEFINE(small, 8);
	hio_spool_id id;
	int calls = 0;

	create_raw_file("2026-01-01T00-00-00-000Z", NULL, 0);
	zassert_ok(save_big(OPEN_LEN, 7, &id));

	for (int i = 0; i < CLOSE_TRIES; i++) {
		/* Empty */
		zassert_equal(hio_spool_load(ID_BASE, &buf), -ENODATA, "try %d", i);
		zassert_equal(hio_spool_load_cb(ID_BASE, count_chunk, &calls), -ENODATA);
		open_reset(&o, 1);
		zassert_equal(hio_spool_open_msg(ID_BASE, open_cb, &o), -ENODATA);

		/* Bigger than the buffer */
		zassert_equal(hio_spool_load(id, &small), -EFBIG);

		/* An error of the chunk callback */
		memset(&c, 0, sizeof(c));
		c.fail_at = 1;
		zassert_equal(hio_spool_load_cb(id, collect_chunk, &c), -EIO);
		open_reset(&o, 1);
		o.c.fail_at = 1;
		zassert_equal(hio_spool_open_msg(id, open_cb, &o), -EIO);

		/* An error of the callback of the open */
		open_reset(&o, 1);
		o.ret = -ENODEV;
		zassert_equal(hio_spool_open_msg(id, open_cb, &o), -ENODEV);

		/* A read of the file fails */
		m_read_ret = -EIO;
		zassert_equal(hio_spool_load(id, &buf), -EIO);
		m_read_ret = -EIO;
		zassert_equal(hio_spool_load_cb(id, count_chunk, &calls), -EIO);
		open_reset(&o, 1);
		m_read_ret = -EIO;
		zassert_equal(hio_spool_open_msg(id, open_cb, &o), -EIO);

		/* A seek in the file fails: at its open, or before a read */
		m_seek_ret = -EIO;
		zassert_equal(hio_spool_load(id, &buf), -EIO);
		m_seek_ret = -EIO;
		zassert_equal(hio_spool_load_cb(id, count_chunk, &calls), -EIO);
		open_reset(&o, 1);
		m_seek_ret = -EIO;
		zassert_equal(hio_spool_open_msg(id, open_cb, &o), -EIO);
		zassert_equal(o.calls, 0);
		open_reset(&o, 1);
		o.seek_ret = -EIO;
		zassert_equal(hio_spool_open_msg(id, open_cb, &o), -EIO);
		zassert_equal(o.calls, 1);
	}

	zassert_equal(calls, 0);
	zassert_equal(hio_buf_get_used(&buf), 0);

	open_reset(&o, 2);
	zassert_ok(hio_spool_open_msg(id, open_cb, &o));
	assert_open_reads(&o, 7);

	zassert_ok(hio_spool_load(id, &buf));
	zassert_equal(hio_buf_get_used(&buf), OPEN_LEN);
	zassert_mem_equal(hio_buf_get_mem(&buf), m_big, OPEN_LEN);
}

/* A failed close of the open message leaves its handle in use (fs_close()):
 * the next open starts with a new one */
ZTEST(hio_spool, test_open_close_error_next_open)
{
	static struct open_ctx o;
	hio_spool_id id;

	zassert_ok(save_big(OPEN_LEN, 7, &id));
	zassert_equal(count(), 1);

	for (int i = 0; i < CLOSE_TRIES; i++) {
		open_reset(&o, 1);
		m_close_ret = -EIO;
		zassert_ok(hio_spool_open_msg(id, open_cb, &o), "try %d", i);
		zassert_equal(m_close_ret, 0, "try %d", i);

		open_reset(&o, 1);
		zassert_ok(hio_spool_open_msg(id, open_cb, &o), "try %d", i);
		assert_open_reads(&o, 7);
	}

	zassert_equal(count_scans(1), 0);
}

/* A file that ends before its size is a storage error */
ZTEST(hio_spool, test_read_ends_early_eio)
{
	static struct open_ctx o;
	static struct chunks c;
	HIO_BUF_DEFINE(buf, OPEN_LEN);
	hio_spool_id id;

	zassert_ok(save_big(OPEN_LEN, 7, &id));
	zassert_equal(count(), 1);

	m_read_eof = true;
	zassert_equal(hio_spool_load(id, &buf), -EIO);
	zassert_equal(hio_buf_get_used(&buf), 0);
	zassert_equal(count_scans(1), 1);

	memset(&c, 0, sizeof(c));
	m_read_eof = true;
	zassert_equal(hio_spool_load_cb(id, collect_chunk, &c), -EIO);
	zassert_equal(c.calls, 0);
	zassert_equal(count_scans(1), 1);

	open_reset(&o, 1);
	m_read_eof = true;
	zassert_equal(hio_spool_open_msg(id, open_cb, &o), -EIO);
	zassert_equal(o.c.calls, 0);
	zassert_equal(count_scans(1), 1);
}

/* The callback of hio_spool_open_msg() that opens another message */
struct nested_ctx {
	hio_spool_id other;
	int ret;
	struct open_ctx inner;
	struct open_ctx outer;
};

static int nested_open_cb(struct hio_spool_msg *msg, int64_t stored_at, void *user_data)
{
	struct nested_ctx *n = user_data;

	ztest_set_assert_valid(true);
	n->ret = hio_spool_open_msg(n->other, open_cb, &n->inner);
	ztest_set_assert_valid(false);

	return open_cb(msg, stored_at, &n->outer);
}

/* An open from the callback of another one is refused (one message open at a
 * time); the outer one goes on */
ZTEST(hio_spool, test_open_nested_ebusy)
{
	static struct nested_ctx n;
	hio_spool_id ids[2];

	zassert_ok(save_big(OPEN_LEN, 7, &ids[0]));
	zassert_ok(save_big(OPEN_LEN, 8, &ids[1]));
	zassert_equal(count(), 2);

	memset(&n, 0, sizeof(n));
	n.other = ids[1];
	open_reset(&n.inner, 1);
	open_reset(&n.outer, 1);
	m_asserts = 0;

	zassert_ok(hio_spool_open_msg(ids[0], nested_open_cb, &n));
	zassert_equal(n.ret, -EBUSY);
	zassert_equal(m_asserts, 1);
	zassert_equal(n.inner.calls, 0);
	assert_open_reads(&n.outer, 7);
	zassert_equal(count_scans(2), 0);
}

/* No assertions here - a failure would end the test with the lock held */
static int lock_probe_open(struct hio_spool_msg *msg, int64_t stored_at, void *user_data)
{
	ARG_UNUSED(msg);
	ARG_UNUSED(stored_at);

	return lock_probe_chunk(NULL, 0, user_data);
}

ZTEST(hio_spool, test_open_holds_lock)
{
	hio_spool_id id;
	struct lock_probe probe = {0};

	m_helper_done = false;

	save("locked", &id);

	zassert_ok(hio_spool_open_msg(id, lock_probe_open, &probe));
	zassert_ok(k_thread_join(&m_helper_thread, K_SECONDS(1)));
	zassert_false(probe.helper_done_in_cb, "hio_spool_count() ran during the callback");
	zassert_true(m_helper_done);
}

/* A load finds its message once, without a stat */
ZTEST(hio_spool, test_load_one_lookup)
{
	hio_spool_id id;
	int opens;
	int stats;

	save("message", &id);

	opens = m_opens;
	stats = m_stats;
	assert_str_content(id, "message");
	zassert_equal(m_opens - opens, 1);
	zassert_equal(m_stats - stats, 0);
}

ZTEST(hio_spool, test_load_cb_one_lookup)
{
	static struct chunks c;
	hio_spool_id id;
	int opens;
	int stats;

	memset(&c, 0, sizeof(c));
	zassert_ok(save_big(OPEN_LEN, 7, &id));

	opens = m_opens;
	stats = m_stats;
	zassert_ok(hio_spool_load_cb(id, collect_chunk, &c));
	zassert_equal(m_opens - opens, 1);
	zassert_equal(m_stats - stats, 0);
	zassert_equal(c.len, OPEN_LEN);
	zassert_mem_equal(c.data, m_big, OPEN_LEN);
}

/* hio_spool_msg_read() with a NULL argument, in the callback */
static int args_open_cb(struct hio_spool_msg *msg, int64_t stored_at, void *user_data)
{
	int *rets = user_data;
	int calls = 0;

	ARG_UNUSED(stored_at);

	rets[0] = hio_spool_msg_read(NULL, count_chunk, &calls);
	rets[1] = hio_spool_msg_read(msg, NULL, &calls);

	return calls;
}

ZTEST(hio_spool, test_open_args)
{
	hio_spool_id id;
	int rets[2] = {0};

	save("message", &id);

	zassert_equal(hio_spool_open_msg(id, NULL, NULL), -EINVAL);

	zassert_ok(hio_spool_open_msg(id, args_open_cb, rets));
	zassert_equal(rets[0], -EINVAL);
	zassert_equal(rets[1], -EINVAL);
	zassert_equal(count(), 1);
}

/* The callback of hio_spool_open_msg() that keeps its message */
static int keep_open_cb(struct hio_spool_msg *msg, int64_t stored_at, void *user_data)
{
	struct hio_spool_msg **kept = user_data;

	ARG_UNUSED(stored_at);

	*kept = msg;

	return 0;
}

/* A read of the message kept from a callback that returned, which an empty
 * message would otherwise answer with -ENODATA */
static int read_kept(struct hio_spool_msg *kept, int *calls)
{
	int ret;

	ztest_set_assert_valid(true);
	ret = hio_spool_msg_read(kept, count_chunk, calls);
	ztest_set_assert_valid(false);

	return ret;
}

/* A message is open only in its callback: a read after it fails, no storage
 * error */
ZTEST(hio_spool, test_msg_read_after_cb_einval)
{
	struct hio_spool_msg *kept;
	hio_spool_id id;
	int calls = 0;

	create_raw_file("2026-01-01T00-00-00-000Z", NULL, 0);
	zassert_ok(save_big(OPEN_LEN, 7, &id));
	zassert_equal(count(), 2);
	m_asserts = 0;

	zassert_ok(hio_spool_open_msg(id, keep_open_cb, &kept));
	zassert_equal(read_kept(kept, &calls), -EINVAL);
	zassert_equal(m_asserts, 1);

	/* Empty */
	zassert_ok(hio_spool_open_msg(ID_BASE, keep_open_cb, &kept));
	zassert_equal(read_kept(kept, &calls), -EINVAL);
	zassert_equal(m_asserts, 2);

	zassert_equal(calls, 0);
	zassert_equal(count_scans(2), 0);
}

/* A read of the message of a running callback from another thread */
struct other_read {
	struct hio_spool_msg *msg;
	int ret;
	int calls;
	volatile bool done;
	bool done_in_cb;
};

static void other_read_thread(void *p1, void *p2, void *p3)
{
	struct other_read *r = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	ztest_set_assert_valid(true);
	r->ret = hio_spool_msg_read(r->msg, count_chunk, &r->calls);
	ztest_set_assert_valid(false);

	r->done = true;
}

/* No assertions here - a failure would end the test with the lock held */
static int other_read_open_cb(struct hio_spool_msg *msg, int64_t stored_at, void *user_data)
{
	struct other_read *r = user_data;

	ARG_UNUSED(stored_at);

	r->msg = msg;

	/* A higher priority thread */
	k_thread_create(&m_helper_thread, m_helper_stack, K_THREAD_STACK_SIZEOF(m_helper_stack),
			other_read_thread, r, NULL, NULL, k_thread_priority_get(k_current_get()) - 1,
			0, K_NO_WAIT);

	k_msleep(50);

	r->done_in_cb = r->done;

	return 0;
}

/* Another thread waits for the end of the callback, after which the message
 * is no longer open */
ZTEST(hio_spool, test_msg_read_other_thread_waits)
{
	static struct other_read r;
	hio_spool_id id;

	memset(&r, 0, sizeof(r));
	zassert_ok(save_big(OPEN_LEN, 7, &id));
	zassert_equal(count(), 1);
	m_asserts = 0;

	zassert_ok(hio_spool_open_msg(id, other_read_open_cb, &r));
	zassert_ok(k_thread_join(&m_helper_thread, K_SECONDS(1)));
	zassert_false(r.done_in_cb, "the read ran during the callback");
	zassert_true(r.done);
	zassert_equal(r.ret, -EINVAL);
	zassert_equal(r.calls, 0);
	zassert_equal(m_asserts, 1);
	zassert_equal(count_scans(1), 0);
}

/* Commit record ---------------------------------------------------------------*/

/* Size of the record file, bypassing the spool API; -1 when there is none */
static int mark_file_size(void)
{
	struct fs_dirent entry;
	int ret = fs_stat(MARK_PATH, &entry);

	if (ret == -ENOENT) {
		return -1;
	}

	zassert_ok(ret);
	zassert_equal(entry.type, FS_DIR_ENTRY_FILE);

	return entry.size;
}

/* Replace the record file with `len` bytes of `data`, bypassing the spool
 * API */
static void write_mark_file(const void *data, size_t len)
{
	(void)fs_unlink(MARK_PATH);
	write_raw_path(MARK_PATH, data, len);
}

/* Read the record file into `buf`, bypassing the spool API; its length */
static size_t read_mark_file(uint8_t *buf, size_t size)
{
	struct fs_file_t file;

	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, MARK_PATH, FS_O_READ));
	ssize_t len = fs_read(&file, buf, size);
	zassert_true(len >= 0, "read: %d", (int)len);
	zassert_ok(fs_close(&file));

	return len;
}

static void assert_mark(hio_spool_id from, hio_spool_id to, uint32_t count)
{
	hio_spool_id f, t;
	uint32_t c;

	zassert_ok(hio_spool_mark_get(&f, &t, &c));
	zassert_equal(f, from);
	zassert_equal(t, to);
	zassert_equal(c, count);
}

static void assert_no_mark(void)
{
	hio_spool_id f, t;
	uint32_t c;

	zassert_equal(hio_spool_mark_get(&f, &t, &c), -ENOENT);
}

ZTEST(hio_spool, test_mark_roundtrip)
{
	zassert_ok(hio_spool_mark_set(ID_BASE + 1000, ID_BASE + 5000, 4));
	assert_mark(ID_BASE + 1000, ID_BASE + 5000, 4);

	/* A set replaces the record */
	zassert_ok(hio_spool_mark_set(ID_BASE + 2000, ID_BASE + 2000, 1));
	assert_mark(ID_BASE + 2000, ID_BASE + 2000, 1);

	/* All 64 and 32 bits */
	zassert_ok(hio_spool_mark_set(ID_MISSING - 1, UINT64_MAX, UINT32_MAX));
	assert_mark(ID_MISSING - 1, UINT64_MAX, UINT32_MAX);

	/* 0 is a start like any other */
	zassert_ok(hio_spool_mark_set(0, ID_BASE, 0));
	assert_mark(0, ID_BASE, 0);
}

ZTEST(hio_spool, test_mark_clear_enoent)
{
	zassert_ok(hio_spool_mark_set(ID_BASE + 1000, ID_BASE + 5000, 4));
	int size = mark_file_size();

	zassert_ok(hio_spool_mark_clear());
	assert_no_mark();

	/* The file stays, rewritten at the same size */
	zassert_equal(mark_file_size(), size);

	/* Also without a record */
	zassert_ok(hio_spool_mark_clear());
	assert_no_mark();
	zassert_equal(mark_file_size(), size);
}

ZTEST(hio_spool, test_mark_args_einval)
{
	hio_spool_id f, t;
	uint32_t c;

	zassert_ok(hio_spool_mark_set(ID_BASE + 1000, ID_BASE + 5000, 4));

	zassert_equal(hio_spool_mark_set(ID_BASE + 2, ID_BASE + 1, 1), -EINVAL);
	zassert_equal(hio_spool_mark_set(0, 0, 1), -EINVAL);
	assert_mark(ID_BASE + 1000, ID_BASE + 5000, 4);

	zassert_equal(hio_spool_mark_get(NULL, &t, &c), -EINVAL);
	zassert_equal(hio_spool_mark_get(&f, NULL, &c), -EINVAL);
	zassert_equal(hio_spool_mark_get(&f, &t, NULL), -EINVAL);
}

/* The first get creates the empty record, which every later set and clear
 * rewrites at the same size */
ZTEST(hio_spool, test_mark_created_by_get)
{
	zassert_equal(mark_file_size(), -1);

	assert_no_mark();
	int size = mark_file_size();
	zassert_true(size > 0, "no record created");

	zassert_ok(hio_spool_mark_set(ID_BASE + 1000, ID_BASE + 5000, 4));
	zassert_equal(mark_file_size(), size);
	zassert_ok(hio_spool_mark_clear());
	zassert_equal(mark_file_size(), size);

	/* A set creates a missing record too */
	zassert_ok(fs_unlink(MARK_PATH));
	zassert_ok(hio_spool_mark_set(ID_BASE + 1000, ID_BASE + 5000, 4));
	assert_mark(ID_BASE + 1000, ID_BASE + 5000, 4);
	zassert_equal(mark_file_size(), size);
}

/* The record is in the storage: it survives a reboot and a remount */
ZTEST(hio_spool, test_mark_persists)
{
	zassert_ok(hio_spool_mark_set(ID_BASE + 1000, ID_BASE + 5000, 4));

	hio_spool_test_reboot();
	zassert_ok(fs_unmount(&m_mnt));
	zassert_ok(fs_mount(&m_mnt));
	assert_mark(ID_BASE + 1000, ID_BASE + 5000, 4);

	zassert_ok(hio_spool_mark_clear());

	hio_spool_test_reboot();
	zassert_ok(fs_unmount(&m_mnt));
	zassert_ok(fs_mount(&m_mnt));
	assert_no_mark();
}

/* Recompute the CRC of a record of `len` bytes (its last 4 bytes, over all
 * before them) */
static void mark_recrc(uint8_t *rec, size_t len)
{
	sys_put_le32(crc32_ieee(rec, len - 4), &rec[len - 4]);
}

/* A record file that is short, of another format or version, with a CRC
 * mismatch or with a range no set writes is no record; a set over it writes a
 * whole record. Layout (hio_spool_littlefs.c): the magic at 0, the version at
 * 4, `from` at 8, `to` at 16, `count` at 24, the CRC-32 (IEEE) of all before
 * it last. */
ZTEST(hio_spool, test_mark_not_valid_enoent)
{
	uint8_t rec[64];
	uint8_t bad[64];

	zassert_ok(hio_spool_mark_set(ID_BASE + 1000, ID_BASE + 3000, 3));
	size_t len = read_mark_file(rec, sizeof(rec));
	zassert_equal(len, 32, "record of %u B", (unsigned int)len);

	/* Short by the last byte only, of a record whose CRC ends with 0: the
	 * read buffer starts zeroed, so a read that ignores the length would
	 * take it for whole */
	memcpy(bad, rec, len);
	do {
		sys_put_le32(sys_get_le32(&bad[24]) + 1, &bad[24]);
		mark_recrc(bad, len);
	} while (bad[len - 1]);
	write_mark_file(bad, len);
	assert_mark(ID_BASE + 1000, ID_BASE + 3000, sys_get_le32(&bad[24]));
	write_mark_file(bad, len - 1);
	assert_no_mark();

	/* Empty (a reset during the create) */
	write_mark_file(rec, 0);
	assert_no_mark();

	/* Another magic, with a matching CRC */
	memcpy(bad, rec, len);
	bad[0] ^= 0xff;
	mark_recrc(bad, len);
	write_mark_file(bad, len);
	assert_no_mark();

	/* Another version, with a matching CRC */
	memcpy(bad, rec, len);
	bad[4]++;
	mark_recrc(bad, len);
	write_mark_file(bad, len);
	assert_no_mark();

	/* A corrupt `count`: the CRC does not match */
	memcpy(bad, rec, len);
	bad[24] ^= 0x01;
	write_mark_file(bad, len);
	assert_no_mark();

	/* `from` above `to`, with a matching CRC */
	memcpy(bad, rec, len);
	memcpy(&bad[8], &rec[16], 8);
	memcpy(&bad[16], &rec[8], 8);
	mark_recrc(bad, len);
	write_mark_file(bad, len);
	assert_no_mark();

	/* The original bytes are a record again */
	write_mark_file(rec, len);
	assert_mark(ID_BASE + 1000, ID_BASE + 3000, 3);

	/* A set over a short file */
	write_mark_file(rec, 3);
	zassert_ok(hio_spool_mark_set(ID_BASE + 2000, ID_BASE + 4000, 2));
	assert_mark(ID_BASE + 2000, ID_BASE + 4000, 2);
	zassert_equal(mark_file_size(), len);
}

/* The record is not a message: the spool does not list, count or clear it,
 * and the record does not depend on the messages or the size */
ZTEST(hio_spool, test_mark_apart_from_messages)
{
	hio_spool_id ids[3], id;

	save_abc(ids);
	zassert_ok(hio_spool_mark_set(ids[0], ids[2], 3));

	zassert_equal(count(), 3);
	zassert_equal(peek(), ids[0]);
	assert_listed(NULL, LIST_MAX, ids, 3);
	zassert_equal(hio_spool_read_after(ids[2], &id), -ENOENT);
	zassert_equal(count_files(), 3, "the record is in the spool directory");

	/* Read from the storage */
	forget_cache();
	zassert_equal(count(), 3);
	assert_listed(NULL, LIST_MAX, ids, 3);

	/* A clear of the messages leaves the record */
	zassert_ok(hio_spool_clear());
	zassert_equal(count(), 0);
	assert_mark(ids[0], ids[2], 3);

	/* A clear of the record leaves the messages */
	save_abc(ids);
	zassert_ok(hio_spool_mark_clear());
	zassert_equal(count(), 3);
	assert_listed(NULL, LIST_MAX, ids, 3);

	/* With the spool disabled */
	g_hio_spool_config.size = 0;
	zassert_ok(hio_spool_mark_set(ids[1], ids[2], 2));
	assert_mark(ids[1], ids[2], 2);
}

/* A set or a clear succeeds only when the record is written and closed; a
 * failed write keeps the previous record; a failed read is no -ENOENT */
ZTEST(hio_spool, test_mark_storage_errors)
{
	hio_spool_id f, t;
	uint32_t c;

	zassert_ok(hio_spool_mark_set(ID_BASE + 1000, ID_BASE + 5000, 4));

	m_close_ret = -EIO;
	zassert_equal(hio_spool_mark_set(ID_BASE + 2000, ID_BASE + 6000, 5), -EIO);
	m_close_ret = -EIO;
	zassert_equal(hio_spool_mark_clear(), -EIO);

	/* The failed close of the test wrapper did close: the record is the
	 * last one written */
	zassert_ok(hio_spool_mark_set(ID_BASE + 2000, ID_BASE + 6000, 5));

	m_write_ret = -EIO;
	zassert_equal(hio_spool_mark_set(ID_BASE + 3000, ID_BASE + 7000, 6), -EIO);
	assert_mark(ID_BASE + 2000, ID_BASE + 6000, 5);

	m_write_ret = -EIO;
	zassert_equal(hio_spool_mark_clear(), -EIO);
	assert_mark(ID_BASE + 2000, ID_BASE + 6000, 5);

	m_read_ret = -EIO;
	zassert_equal(hio_spool_mark_get(&f, &t, &c), -EIO);
	assert_mark(ID_BASE + 2000, ID_BASE + 6000, 5);

	/* A write that fails after its data reached the file: the previous
	 * record or the new one */
	m_write_after_ret = -EIO;
	zassert_equal(hio_spool_mark_set(ID_BASE + 3000, ID_BASE + 7000, 6), -EIO);
	zassert_ok(hio_spool_mark_get(&f, &t, &c));
	zassert_true((f == ID_BASE + 2000 && t == ID_BASE + 6000 && c == 5) ||
			     (f == ID_BASE + 3000 && t == ID_BASE + 7000 && c == 6),
		     "mixed record %llu..%llu (%u)", (unsigned long long)f,
		     (unsigned long long)t, c);
}

/* Without a file system at the path, a get does not tell "no record" */
ZTEST(hio_spool, test_mark_no_fs_not_enoent)
{
	hio_spool_id f, t;
	uint32_t c;

	zassert_ok(fs_unmount(&m_mnt));
	int ret = hio_spool_mark_get(&f, &t, &c);
	zassert_ok(fs_mount(&m_mnt));

	zassert_equal(ret, -ENODEV, "get: %d", ret);
}

/* A missing record whose create fails: the error, not "no record" */
ZTEST(hio_spool, test_mark_create_error_not_enoent)
{
	hio_spool_id f, t;
	uint32_t c;

	m_write_ret = -EIO;
	zassert_equal(hio_spool_mark_get(&f, &t, &c), -EIO);

	zassert_ok(fs_unlink(MARK_PATH));
	m_close_ret = -EIO;
	zassert_equal(hio_spool_mark_get(&f, &t, &c), -EIO);

	/* Then created */
	zassert_ok(fs_unlink(MARK_PATH));
	assert_no_mark();
	zassert_true(mark_file_size() > 0);
}

/* A reset during a set: the flash simulator writes only the first bytes of
 * the k-th write of the set and ignores every one after it, as after a power
 * loss (LittleFS goes on with a flash that no longer changes); a remount then
 * reads the old record or the new one, never anything else. Each round cuts
 * the set in every write it makes, every MARK_CUT_STEP bytes; the failed
 * commits make LittleFS compact, so the cuts hit compactions too. */
#define MARK_CUT_ROUNDS 3
#define MARK_CUT_WRITES 16
#define MARK_CUT_STEP   4
#define MARK_CUT_LEN    64

ZTEST(hio_spool, test_mark_set_cut)
{
	hio_spool_id f, t;
	uint32_t c;
	int olds = 0;
	int news = 0;
	/* Cut sets that erased a block (a compaction) */
	int compactions = 0;
	/* Identifiers of the records, new in every set */
	int n = 0;

	assert_no_mark();

	for (int round = 0; round < MARK_CUT_ROUNDS; round++) {
		bool done = false;

		for (uint32_t k = 1; !done; k++) {
			zassert_true(k <= MARK_CUT_WRITES, "round %d: a set of more than %d writes",
				     round, MARK_CUT_WRITES);

			for (uint32_t len = 0; len <= MARK_CUT_LEN; len += MARK_CUT_STEP) {
				hio_spool_id old = ID_BASE + 20 * n++;
				hio_spool_id new = old + 10;

				zassert_ok(hio_spool_mark_set(old, old + 1, 1));

				uint32_t writes = flash_writes();
				uint32_t erases = flash_erases();
				flash_cut_writes(writes + k, len);
				(void)hio_spool_mark_set(new, new + 1, 2);
				/* The set made fewer writes: nothing cut */
				done = flash_writes() - writes < k;
				flash_cut_writes(0, 0);
				if (!done && flash_erases() > erases) {
					compactions++;
				}

				hio_spool_test_reboot();
				zassert_ok(fs_unmount(&m_mnt));
				zassert_ok(fs_mount(&m_mnt), "round %d cut %u/%u", round, k, len);

				zassert_ok(hio_spool_mark_get(&f, &t, &c), "round %d cut %u/%u",
					   round, k, len);
				if (f == old && t == old + 1 && c == 1) {
					zassert_false(done, "round %d: an uncut set lost", round);
					olds++;
				} else {
					zassert_true(f == new && t == new + 1 && c == 2,
						     "round %d cut %u/%u", round, k, len);
					news++;
				}

				if (done) {
					break;
				}
			}
		}
	}

	TC_PRINT("%d cut sets: %d left the old record, %d the new one, %d compacted\n",
		 olds + news, olds, news, compactions);
	zassert_true(olds > 0 && news > MARK_CUT_ROUNDS, "the cuts did not hit the commit");
	zassert_true(compactions > 0, "no cut hit a compaction");
}

/* After fill_fs(), take the blocks it leaves free (an append after a sync
 * needs one to copy the last block to) with files of one block each, so that
 * not a single block is free */
static void fill_fs_blocks(void)
{
	struct fs_statvfs st;
	char path[32];

	memset(m_big, 0x55, BLOCK_LEN);

	for (int i = 0;; i++) {
		zassert_ok(fs_statvfs("/lfs1", &st));
		if (!st.f_bfree) {
			return;
		}

		zassert_true(i < FILLER_BLOCKS_MAX, "%lu blocks free", (unsigned long)st.f_bfree);
		snprintf(path, sizeof(path), FILLER_BLOCK_PATH, i);
		write_raw_path(path, m_big, BLOCK_LEN);
	}
}

/* With the record created, a set and a clear work on a file system without a
 * free block, also when the metadata of the directory of the record compacts
 * (every rewrite is a commit there) */
ZTEST(hio_spool, test_mark_set_fs_full)
{
	assert_no_mark();

	fill_fs();
	fill_fs_blocks();

	uint32_t erases = flash_erases();
	int sets = 2 * BLOCK_SIZE / 32;

	for (int i = 0; i < sets; i++) {
		zassert_ok(hio_spool_mark_set(ID_BASE + i, ID_BASE + 2 * i + 1, i), "set %d", i);
	}

	assert_mark(ID_BASE + sets - 1, ID_BASE + 2 * sets - 1, sets - 1);
	zassert_true(flash_erases() > erases, "the metadata did not compact");

	zassert_ok(hio_spool_mark_clear());
	assert_no_mark();

	unfill_fs_blocks();
	zassert_ok(fs_unlink(FILLER_PATH));
}

ZTEST_SUITE(hio_spool, NULL, setup, before, NULL, NULL);
