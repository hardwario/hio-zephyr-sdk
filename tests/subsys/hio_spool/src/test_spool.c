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

/* A file outside the spool directory that fills the file system */
#define FILLER_PATH "/lfs1/filler"

/* Base timestamp [s]: 2026-01-01T00:00:00Z */
#define TS_BASE_S 1767225600LL
#define ID_BASE   ((hio_spool_id)TS_BASE_S * 1000)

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

	/* Left behind by a failed test that fills the file system */
	(void)fs_unlink(FILLER_PATH);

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

/* Bigger than the whole test partition (0x69000) - its save always fails */
static uint8_t m_huge[512 * 1024];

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
	HIO_BUF_DEFINE(buf, 8);

	zassert_equal(hio_spool_read_after(0, NULL), -EINVAL);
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

/* Big messages: 16000 B take 4 blocks of the 4 KiB test file system */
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

/* Messages of BIG_LEN bytes that fit the empty test file system (measured) */
#define FS_FULL_BIG_COUNT 25

ZTEST(hio_spool, test_fs_full_drops_oldest)
{
	hio_spool_id ids[40];
	struct hio_buf buf;
	int prev = 0;
	bool full = false;

	g_hio_spool_config.size = 100;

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

ZTEST(hio_spool, test_fs_full_drop_new_enospc)
{
	hio_spool_id first;
	int saved = 0;
	int ret;

	g_hio_spool_config.size = 100;
	g_hio_spool_config.on_full = HIO_SPOOL_ON_FULL_DROP_NEW;

	for (int i = 0; i < 40; i++) {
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

/* Messages of 300 bytes take a block each (above the inline limit) */
#define BLOCK_LEN 300

ZTEST(hio_spool, test_fs_full_multi_drop)
{
	static hio_spool_id ids[100];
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
	zassert_ok(save_big(BIG_LEN, saved, NULL));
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
	zassert_true(st.f_bfree < BIG_LEN / 4096, "%lu blocks free", (unsigned long)st.f_bfree);

	zassert_equal(save_big(BIG_LEN, 10, NULL), -ENOSPC);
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

ZTEST(hio_spool, test_hundred_items)
{
	static hio_spool_id ids[100];
	hio_spool_id id;
	char msg[32];

	g_hio_spool_config.size = ARRAY_SIZE(ids);

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		g_stub_rtc_ts = TS_BASE_S + i;
		snprintf(msg, sizeof(msg), "message %d", i);
		save(msg, &ids[i]);
	}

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

ZTEST_SUITE(hio_spool, NULL, setup, before, NULL, NULL);
