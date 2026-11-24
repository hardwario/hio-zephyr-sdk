/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/*
 * Spool tests - run against a real LittleFS mounted on the flash simulator;
 * only the RTC and the config registration are stubbed (src/stubs.c).
 */

#include "hio_spool_config.h"

/* HIO includes */
#include <hio/hio_buf.h>
#include <hio/hio_config.h>
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/fs/fs.h>
#include <zephyr/fs/littlefs.h>
#include <zephyr/kernel.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/ztest.h>

/* Standard includes */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define DIR_SPOOL "/lfs1/spool"

/* Base timestamp [s]: 2026-01-01T00:00:00Z */
#define TS_BASE_S 1767225600LL
#define ID_BASE   ((hio_spool_id)TS_BASE_S * 1000)

/* Stubs (src/stubs.c) --------------------------------------------------------*/

extern int64_t g_stub_rtc_ts;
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

FS_LITTLEFS_DECLARE_DEFAULT_CONFIG(m_lfs_data);

static struct fs_mount_t m_mnt = {
	.type = FS_LITTLEFS,
	.fs_data = &m_lfs_data,
	/* No MCUboot in the test - reuse the largest native_sim partition */
	.storage_dev = (void *)PARTITION_ID(slot1_partition),
	.mnt_point = "/lfs1",
};

static void *setup(void)
{
	const struct flash_area *fa;

	/* The flash simulator persists in flash.bin - start from scratch */
	zassert_ok(flash_area_open(PARTITION_ID(slot1_partition), &fa));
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

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	m_unlink_ret = 0;

	remove_spool_dir();

	g_hio_spool_config.size = 10;
	g_hio_spool_config.on_full = HIO_SPOOL_ON_FULL_DROP_OLDEST;
	g_stub_rtc_ts = TS_BASE_S;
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

/* Create a file in the spool directory bypassing the spool API */
static void create_raw_file(const char *name, const void *data, size_t len)
{
	char path[64];
	struct fs_file_t file;
	struct fs_dirent entry;

	if (fs_stat(DIR_SPOOL, &entry)) {
		zassert_ok(fs_mkdir(DIR_SPOOL));
	}

	snprintf(path, sizeof(path), DIR_SPOOL "/%s", name);

	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, path, FS_O_CREATE | FS_O_WRITE));
	if (len) {
		zassert_equal(fs_write(&file, data, len), len);
	}
	zassert_ok(fs_close(&file));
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
	/* Bigger than the whole partition - the write must fail */
	static uint8_t big[512 * 1024];

	memset(big, 0xaa, sizeof(big));

	zassert_true(hio_spool_save(big, sizeof(big), NULL) < 0);
	zassert_equal(count(), 0, "a partially written message must be removed");
}

ZTEST(hio_spool, test_failed_cleanup_keeps_file)
{
	static uint8_t big[512 * 1024];

	memset(big, 0xaa, sizeof(big));

	/* The delete of the partial message fails - it stays and the error
	 * says so */
	m_unlink_ret = -EIO;
	zassert_equal(hio_spool_save(big, sizeof(big), NULL), -EIO);
	zassert_equal(m_unlink_ret, 0, "the backend did not delete the partial message");
	zassert_equal(count_files(), 1);
	zassert_equal(count(), 1);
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

ZTEST(hio_spool, test_rtc_unset_id)
{
	hio_spool_id id;

	/* Empty spool and the RTC not set yet - the id comes from 1970 */
	g_stub_rtc_ts = 5;
	save("early", &id);
	zassert_equal(id, 5000);

	zassert_ok(hio_spool_clear());

	g_stub_rtc_ts = TS_BASE_S;
	save("synced", NULL);

	/* The RTC lost after a reset - the message follows the newest one */
	g_stub_rtc_ts = 5;
	save("lost", &id);
	zassert_equal(id, ID_BASE + 1);
	zassert_equal(peek(), ID_BASE);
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
	hio_spool_id id;
	HIO_BUF_DEFINE(buf, 64);

	save("msg", &id);

	for (size_t i = 0; i < ARRAY_SIZE(offsets); i++) {
		zassert_equal(hio_spool_load(id + offsets[i], &buf), -ENOENT, "offset %zu", i);
		zassert_equal(hio_buf_get_used(&buf), 0);
		zassert_equal(hio_spool_delete(id + offsets[i]), -ENOENT, "offset %zu", i);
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
	zassert_equal(item->min, 0);
	zassert_equal(item->max, 100);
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

ZTEST_SUITE(hio_spool, NULL, setup, before, NULL, NULL);
