/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#include "hio_spool_backend.h"
#include "hio_spool_littlefs.h"

/* HIO includes */
#include <hio/hio_buf.h>
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/fs/fs.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>

/* Standard includes */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

LOG_MODULE_REGISTER(hio_spool_littlefs, CONFIG_HIO_SPOOL_LOG_LEVEL);

/*
 * LittleFS spool backend (port of the CHESTER ctr_cloud_spool_littlefs.c).
 * One file per message, the file holds the message as is. The message
 * identifier is the UTC timestamp in milliseconds; the file name is derived
 * from it deterministically (YYYY-MM-DDTHH-MM-SS-mmmZ), so id <-> file name
 * conversion needs no lookup table and the files of a CHESTER spool stay
 * readable. Only a name that converts to an identifier and back to itself is
 * a message; other files in the directory are foreign and skipped.
 */

#define DIR_SPOOL CONFIG_HIO_SPOOL_LITTLEFS_DIR

/* The default size must fit the file system, with messages of one block each
 * (see hio_spool_littlefs.h, which also tells when the check is skipped) */
#if defined(HIO_SPOOL_LITTLEFS_FS_SIZE)
BUILD_ASSERT(CONFIG_HIO_SPOOL_DEFAULT_SIZE == 0 ||
		     HIO_SPOOL_LITTLEFS_BLOCKS(CONFIG_HIO_SPOOL_DEFAULT_SIZE,
					       HIO_SPOOL_LITTLEFS_FS_BLOCK_SIZE) <=
			     HIO_SPOOL_LITTLEFS_FS_SIZE / HIO_SPOOL_LITTLEFS_FS_BLOCK_SIZE,
	     "CONFIG_HIO_SPOOL_DEFAULT_SIZE messages do not fit the LittleFS partition: lower "
	     "CONFIG_HIO_SPOOL_DEFAULT_SIZE, enlarge the partition, or use smaller blocks "
	     "(CONFIG_SPI_NOR_FLASH_LAYOUT_PAGE_SIZE)");
#endif

/* Chunk of hio_spool_backend_load_cb() and _read_cb() on the stack */
#define LOAD_CB_CHUNK_SIZE 128

/* "YYYY-MM-DDTHH-MM-SS-mmmZ" with the terminating NUL */
#define FILENAME_SIZE 32

/* DIR_SPOOL, '/' and the file name (the NUL of DIR_SPOOL makes room for '/') */
#define FILEPATH_SIZE (sizeof(DIR_SPOOL) + FILENAME_SIZE)

#define SECONDS_PER_DAY 86400

/* The commit record: a file next to the spool directory, not in it, so that
 * the walk and the clear of the directory never see it */
#define MARK_PATH DIR_SPOOL ".mark"

/* Layout of the record: the magic, the version (32 bits), `from`, `to` (64
 * bits), `count` and the CRC-32 (IEEE) of all before it (32 bits), little
 * endian. 32 B: LittleFS keeps a file up
 * to its inline limit (inline_max: by default the cache size, at most an
 * eighth of a block; an application may lower it, wimber sets 64 B) inline in
 * the directory metadata, so a rewrite needs no free block. */
#define MARK_MAGIC       "HSMK"
#define MARK_MAGIC_LEN   (sizeof(MARK_MAGIC) - 1)
#define MARK_VERSION     1
#define MARK_OFF_VERSION MARK_MAGIC_LEN
#define MARK_OFF_FROM    (MARK_OFF_VERSION + 4)
#define MARK_OFF_TO      (MARK_OFF_FROM + 8)
#define MARK_OFF_COUNT   (MARK_OFF_TO + 8)
#define MARK_OFF_CRC     (MARK_OFF_COUNT + 4)
#define MARK_SIZE        (MARK_OFF_CRC + 4)

/* The record stays inline only up to inline_max of LittleFS, which is at most
 * the cache size; an application that sets inline_max below MARK_SIZE makes a
 * rewrite need a free block, so hio_spool_mark_set() can fail on a full file
 * system */
BUILD_ASSERT(CONFIG_FS_LITTLEFS_CACHE_SIZE >= MARK_SIZE,
	     "the commit record does not fit the LittleFS cache (not inline)");

/* Days since 1970-01-01 of a proleptic Gregorian date, year >= 1970 (Howard
 * Hinnant's days_from_civil) */
static uint64_t days_from_civil(unsigned int y, unsigned int m, unsigned int d)
{
	y -= m <= 2;
	unsigned int era = y / 400;
	unsigned int yoe = y - era * 400;
	unsigned int doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
	unsigned int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;

	return (uint64_t)era * 146097 + doe - 719468;
}

/* Proleptic Gregorian date of a day since 1970-01-01 (Howard Hinnant's
 * civil_from_days); no time_t, so the target and native_sim (32-bit time_t
 * with the host libc) convert the same */
static void civil_from_days(uint64_t days, uint64_t *y, unsigned int *m, unsigned int *d)
{
	days += 719468;
	uint64_t era = days / 146097;
	unsigned int doe = days - era * 146097;
	unsigned int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	unsigned int doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	unsigned int mp = (5 * doy + 2) / 153;

	*d = doy - (153 * mp + 2) / 5 + 1;
	*m = mp < 10 ? mp + 3 : mp - 9;
	*y = era * 400 + yoe + (*m <= 2);
}

static void make_filename(hio_spool_id id, char *name, size_t name_size)
{
	uint64_t ts = id / 1000;
	unsigned int sec = ts % SECONDS_PER_DAY;
	uint64_t y;
	unsigned int m, d;
	civil_from_days(ts / SECONDS_PER_DAY, &y, &m, &d);

	/* ISO-8601-like name (dashes instead of colons), milliseconds avoid
	 * same-second collisions; the modulo operations bound the field widths
	 * for -Wformat-truncation (a year beyond 9999 does not convert back) */
	snprintf(name, name_size, "%04u-%02u-%02uT%02u-%02u-%02u-%03uZ", (unsigned int)(y % 10000),
		 m % 100, d % 100, (sec / 3600) % 100, (sec / 60) % 60, sec % 60,
		 (unsigned int)(id % 1000));
}

/* Identifier of a message file name; a name that does not convert back to
 * itself (e.g. a missing 'Z', a suffix, a field without leading zeros, an
 * invalid date) is a foreign file */
static __noinline int name_to_id(const char *name, hio_spool_id *id)
{
	int y, m, d, hh, mm, ss, ms;

	if (sscanf(name, "%4d-%2d-%2dT%2d-%2d-%2d-%3dZ", &y, &m, &d, &hh, &mm, &ss, &ms) != 7) {
		return -EINVAL;
	}

	/* Keeps the arithmetic below in range; the back-check rejects the rest */
	if (y < 1970 || m < 1 || m > 12 || d < 1 || d > 31 || hh < 0 || hh > 23 || mm < 0 ||
	    mm > 59 || ss < 0 || ss > 59 || ms < 0) {
		return -EINVAL;
	}

	uint64_t ts = days_from_civil(y, m, d) * SECONDS_PER_DAY + hh * 3600 + mm * 60 + ss;
	hio_spool_id parsed = ts * 1000 + ms;

	char canonical[FILENAME_SIZE];
	make_filename(parsed, canonical, sizeof(canonical));
	if (strcmp(name, canonical)) {
		return -EINVAL;
	}

	*id = parsed;

	return 0;
}

/* Path of the message file; an identifier whose name does not convert back
 * to it (it would alias another identifier) names no message. Out of line
 * (like the helpers below), so its buffers are off the stack while LittleFS
 * runs. */
static __noinline int make_filepath(hio_spool_id id, char *path, size_t path_size)
{
	char name[FILENAME_SIZE];
	make_filename(id, name, sizeof(name));

	hio_spool_id back;
	if (name_to_id(name, &back) || back != id) {
		LOG_WRN("Invalid identifier: %llu", (unsigned long long)id);
		return -ENOENT;
	}

	snprintf(path, path_size, DIR_SPOOL "/%s", name);

	return 0;
}

static int ensure_dir(struct fs_dirent *entry)
{
	int ret;

	ret = fs_stat(DIR_SPOOL, entry);
	if (!ret && entry->type == FS_DIR_ENTRY_DIR) {
		return 0;
	}

	ret = fs_mkdir(DIR_SPOOL);
	if (ret) {
		LOG_ERR("Call `fs_mkdir` failed: %d", ret);
		return ret;
	}

	LOG_INF("Created directory " DIR_SPOOL);

	return 0;
}

/*
 * LittleFS keeps the entries of a directory sorted by name, within a metadata
 * pair and across the pairs of the directory (littlefs SPEC.md: the entries
 * of a pair are "ordered alphabetically by filename", line ~305, and "the
 * next metadata pair should only contain filenames greater than any filename
 * in the current pair", line ~697; lfs_dir_fetchmatch() in lfs.c, ~1315,
 * keeps a new name at its sorted place), and fs_readdir() lists them in that
 * order. A message name has fixed-width fields (make_filename(), checked by
 * name_to_id()), so the messages come in the order of their identifiers: the
 * oldest one is the first message in the directory and the walk can stop
 * there - it reads the entries before it, not the whole directory (about
 * 20 ms per entry on SPI NOR flash). Foreign names sort anywhere (e.g.
 * "1969-..." before the messages, "readme.txt" after them); they are skipped
 * and do not stop the walk. test_readdir_sorted pins the order.
 */

/* Call `cb` for the messages in the directory in the order of their
 * identifiers until it returns true */
static int walk(bool (*cb)(hio_spool_id id, void *user_data), void *user_data)
{
	int ret;
	struct fs_dir_t dir;
	struct fs_dirent entry;

	fs_dir_t_init(&dir);

	/* A missing directory is an empty spool */
	ret = fs_opendir(&dir, DIR_SPOOL);
	if (ret == -ENOENT) {
		return 0;
	} else if (ret < 0) {
		LOG_ERR("Call `fs_opendir` failed: %d", ret);
		return ret;
	}

	for (;;) {
		ret = fs_readdir(&dir, &entry);
		if (ret < 0) {
			LOG_ERR("Call `fs_readdir` failed: %d", ret);
			break;
		}

		if (!entry.name[0]) {
			break;
		}

		if (entry.type != FS_DIR_ENTRY_FILE) {
			continue;
		}

		hio_spool_id id;
		if (name_to_id(entry.name, &id)) {
			LOG_WRN("Skipping foreign file: %s", entry.name);
			continue;
		}

		if (cb(id, user_data)) {
			break;
		}
	}

	fs_closedir(&dir);

	return ret;
}

static bool scan_cb(hio_spool_id id, void *user_data)
{
	struct hio_spool_backend_scan *scan = user_data;

	if (!scan->count || id < scan->oldest) {
		scan->oldest = id;
	}

	if (!scan->count || id > scan->newest) {
		scan->newest = id;
	}

	scan->count++;

	return false;
}

int hio_spool_backend_scan(struct hio_spool_backend_scan *scan)
{
	memset(scan, 0, sizeof(*scan));

	return walk(scan_cb, scan);
}

struct list_ctx {
	/* NULL: any message */
	const hio_spool_id *after;
	hio_spool_id *ids;
	size_t max;
	size_t n;
};

static bool list_cb(hio_spool_id id, void *user_data)
{
	struct list_ctx *ctx = user_data;

	/* Compare the identifiers, not the names: a bound need not name a
	 * message */
	if (ctx->after && id <= *ctx->after) {
		return false;
	}

	ctx->ids[ctx->n++] = id;

	/* The walk stops at the last message listed */
	return ctx->n == ctx->max;
}

int hio_spool_backend_list(const hio_spool_id *after, hio_spool_id *ids, size_t max, size_t *n)
{
	int ret;
	struct list_ctx ctx = {.after = after, .ids = ids, .max = max};

	ret = walk(list_cb, &ctx);
	if (ret) {
		return ret;
	}

	if (!ctx.n) {
		return -ENOENT;
	}

	*n = ctx.n;

	return 0;
}

/* Identifier and path of a new message */
static __noinline int new_filepath(int64_t ts, const hio_spool_id *newest, hio_spool_id *id,
				   char *path, size_t path_size)
{
	int ret;
	struct fs_dirent entry;

	ret = ensure_dir(&entry);
	if (ret) {
		return ret;
	}

	hio_spool_id next = (hio_spool_id)ts * 1000;

	/* The RTC has a 1 s resolution and steps back on a time sync - the new
	 * message must still sort after every stored one (the oldest message
	 * stays the one to drop) */
	if (newest && *newest + 1 > next) {
		next = *newest + 1;
	}

	ret = make_filepath(next, path, path_size);
	if (ret) {
		return -ERANGE;
	}

	/* Cannot exist (the identifier is above the newest one) unless the
	 * directory changed behind the spool - never overwrite a message */
	ret = fs_stat(path, &entry);
	if (!ret) {
		LOG_ERR("File %s already exists", path);
		return -EEXIST;
	} else if (ret != -ENOENT) {
		LOG_ERR("Call `fs_stat` failed: %d", ret);
		return ret;
	}

	*id = next;

	return 0;
}

/* LittleFS fails a create with LFS_ERR_NAMETOOLONG (-EIO in Zephyr) when the
 * directory cannot grow for the lack of free blocks - the storage is full */
static __noinline int create_error(int err)
{
	struct fs_statvfs stat;

	if (err != -EIO && err != -ENAMETOOLONG) {
		return err;
	}

	/* A directory grows by a pair of blocks */
	if (fs_statvfs(DIR_SPOOL, &stat) || stat.f_bfree >= 2) {
		return err;
	}

	return -ENOSPC;
}

/* Write `buf` to the open `file` and close it; the first error wins. LittleFS
 * commits the data on close (and keeps the previous content when a write
 * failed), so its result matters too. */
static int write_close(struct fs_file_t *file, const void *buf, size_t len)
{
	int ret = 0;

	ssize_t written = fs_write(file, buf, len);
	if (written < 0) {
		LOG_ERR("Call `fs_write` failed: %d", (int)written);
		ret = written;
	} else if ((size_t)written < len) {
		LOG_ERR("Incomplete write (%d of %u bytes)", (int)written, (unsigned int)len);
		ret = -ENOSPC;
	}

	int res = fs_close(file);
	if (res < 0) {
		LOG_ERR("Call `fs_close` failed: %d", res);
		if (!ret) {
			ret = res;
		}
	}

	return ret;
}

int hio_spool_backend_save(const void *buf, size_t len, int64_t ts, const hio_spool_id *newest,
			   hio_spool_id *id)
{
	int ret;
	struct fs_file_t file;

	hio_spool_id next;
	char filepath[FILEPATH_SIZE];
	ret = new_filepath(ts, newest, &next, filepath, sizeof(filepath));
	if (ret) {
		return ret;
	}

	fs_file_t_init(&file);

	ret = fs_open(&file, filepath, FS_O_CREATE | FS_O_WRITE);
	if (ret < 0) {
		LOG_ERR("Call `fs_open` failed: %d", ret);
		return create_error(ret);
	}

	ret = write_close(&file, buf, len);
	if (ret) {
		/* Do not leave a partial message behind - it would be sent as a
		 * corrupted frame (or, when empty, dropped only on the next drain) */
		int res = fs_unlink(filepath);
		if (res < 0) {
			/* It stays - not the clean -ENOSPC the front-end retries */
			LOG_ERR("Call `fs_unlink` failed: %d", res);
			return -EIO;
		}

		return ret;
	}

	if (id) {
		*id = next;
	}

	LOG_INF("Stored %u bytes to %s", (unsigned int)len, filepath);

	return 0;
}

static __noinline int stat_file(const char *path)
{
	int ret;
	struct fs_dirent entry;

	ret = fs_stat(path, &entry);
	if (ret < 0) {
		LOG_ERR("Call `fs_stat` failed: %d", ret);
		return ret;
	}

	return 0;
}

/* Opens the message file of @p id for reading; -ENOENT without a log of its
 * own (fs_open() logs it). The path is only in this frame. */
static __noinline int open_file(hio_spool_id id, struct fs_file_t *file)
{
	int ret;
	char filepath[FILEPATH_SIZE];

	ret = make_filepath(id, filepath, sizeof(filepath));
	if (ret) {
		return ret;
	}

	/* Also when it was used before: a failed fs_close() leaves it in use,
	 * and fs_open() refuses a handle in use */
	fs_file_t_init(file);

	ret = fs_open(file, filepath, FS_O_READ);
	if (ret < 0) {
		if (ret != -ENOENT) {
			LOG_ERR("Call `fs_open` failed: %d", ret);
		}

		return ret;
	}

	return 0;
}

/* Size of the open @p file of message @p id, left at its start; reads no
 * flash. An empty file (power loss between create and close) holds no
 * frame. */
static __noinline int file_size(hio_spool_id id, struct fs_file_t *file, size_t *size)
{
	int ret;

	ret = fs_seek(file, 0, FS_SEEK_END);
	if (ret) {
		LOG_ERR("Call `fs_seek` failed: %d", ret);
		return ret;
	}

	off_t end = fs_tell(file);
	if (end < 0) {
		LOG_ERR("Call `fs_tell` failed: %d", (int)end);
		return end;
	}

	ret = fs_seek(file, 0, FS_SEEK_SET);
	if (ret) {
		LOG_ERR("Call `fs_seek` failed: %d", ret);
		return ret;
	}

	if (!end) {
		LOG_ERR("Empty message %llu", (unsigned long long)id);
	}

	*size = end;

	return 0;
}

/* LittleFS frees the file also when the close fails */
static __noinline void close_file(struct fs_file_t *file)
{
	int ret = fs_close(file);
	if (ret) {
		LOG_ERR("Call `fs_close` failed: %d", ret);
	}
}

/* Appends the open @p file of message @p id to @p buf; out of line, so that
 * its frame is not under the open */
static __noinline int load_file(hio_spool_id id, struct fs_file_t *file, struct hio_buf *buf)
{
	int ret;
	size_t size;

	ret = file_size(id, file, &size);
	if (ret) {
		return ret;
	}

	if (!size) {
		return -ENODATA;
	}

	/* It would be sent truncated */
	if (size > hio_buf_get_free(buf)) {
		LOG_ERR("Message %llu does not fit the buffer (%u > %u bytes)",
			(unsigned long long)id, (unsigned int)size,
			(unsigned int)hio_buf_get_free(buf));
		return -EFBIG;
	}

	size_t used = hio_buf_get_used(buf);

	ssize_t len = fs_read(file, hio_buf_get_mem(buf) + used, size);
	if (len < 0) {
		LOG_ERR("Call `fs_read` failed: %d", (int)len);
		return len;
	} else if ((size_t)len != size) {
		LOG_ERR("Incomplete read (%d of %u bytes)", (int)len, (unsigned int)size);
		return -EIO;
	}

	ret = hio_buf_seek(buf, used + len);
	if (ret) {
		LOG_ERR("Call `hio_buf_seek` failed: %d", ret);
		return ret;
	}

	LOG_INF("Loaded %u bytes of message %llu", (unsigned int)len, (unsigned long long)id);

	return 0;
}

int hio_spool_backend_load(hio_spool_id id, struct hio_buf *buf)
{
	int ret;
	struct fs_file_t file;

	ret = open_file(id, &file);
	if (ret) {
		return ret;
	}

	ret = load_file(id, &file, buf);

	close_file(&file);

	return ret;
}

/* Reads the @p size bytes of the open @p file from its position in chunks */
static __noinline int read_chunks(struct fs_file_t *file, size_t size, hio_spool_chunk_cb cb,
				  void *user_data)
{
	uint8_t chunk[LOAD_CB_CHUNK_SIZE];

	while (size) {
		ssize_t len = fs_read(file, chunk, MIN(size, sizeof(chunk)));
		if (len <= 0) {
			/* 0: the file ended early */
			LOG_ERR("Call `fs_read` failed: %d", (int)len);
			return len ? len : -EIO;
		}

		int ret = cb(chunk, len, user_data);
		if (ret < 0) {
			return ret;
		}

		size -= len;
	}

	return 0;
}

/* Reads the open @p file of message @p id in chunks; out of line, as
 * load_file() */
static __noinline int load_file_cb(hio_spool_id id, struct fs_file_t *file,
				   hio_spool_chunk_cb cb, void *user_data)
{
	int ret;
	size_t size;

	ret = file_size(id, file, &size);
	if (ret) {
		return ret;
	}

	if (!size) {
		return -ENODATA;
	}

	ret = read_chunks(file, size, cb, user_data);
	if (ret) {
		return ret;
	}

	LOG_INF("Loaded %u bytes of message %llu in chunks", (unsigned int)size,
		(unsigned long long)id);

	return 0;
}

int hio_spool_backend_load_cb(hio_spool_id id, hio_spool_chunk_cb cb, void *user_data)
{
	int ret;
	struct fs_file_t file;

	ret = open_file(id, &file);
	if (ret) {
		return ret;
	}

	ret = load_file_cb(id, &file, cb, user_data);

	close_file(&file);

	return ret;
}

/* The open message of hio_spool_backend_open() (see hio_spool_backend.h);
 * static, so that its reads have neither its handle nor its path on the
 * stack */
static struct fs_file_t m_file;
static size_t m_size;

int hio_spool_backend_open(hio_spool_id id, int64_t *stored_at)
{
	int ret;

	ret = open_file(id, &m_file);
	if (ret) {
		return ret;
	}

	ret = file_size(id, &m_file, &m_size);
	if (ret) {
		close_file(&m_file);
		return ret;
	}

	/* The identifier is the time of the save in ms */
	*stored_at = id / 1000;

	return 0;
}

int hio_spool_backend_read_cb(hio_spool_chunk_cb cb, void *user_data)
{
	int ret;

	/* By its size: a read that found no data would not tell an empty
	 * message from one not read from its start */
	if (!m_size) {
		return -ENODATA;
	}

	/* From the start, also after an earlier read */
	ret = fs_seek(&m_file, 0, FS_SEEK_SET);
	if (ret) {
		LOG_ERR("Call `fs_seek` failed: %d", ret);
		return ret;
	}

	return read_chunks(&m_file, m_size, cb, user_data);
}

void hio_spool_backend_close(void)
{
	close_file(&m_file);
}

int hio_spool_backend_stored_at(hio_spool_id id, int64_t *stored_at)
{
	int ret;

	char filepath[FILEPATH_SIZE];
	ret = make_filepath(id, filepath, sizeof(filepath));
	if (ret) {
		return ret;
	}

	ret = stat_file(filepath);
	if (ret) {
		return ret;
	}

	/* The identifier is the time of the save in ms */
	*stored_at = id / 1000;

	return 0;
}

int hio_spool_backend_delete(hio_spool_id id)
{
	int ret;

	char filepath[FILEPATH_SIZE];
	ret = make_filepath(id, filepath, sizeof(filepath));
	if (ret) {
		return ret;
	}

	ret = fs_unlink(filepath);
	if (ret < 0) {
		LOG_ERR("Call `fs_unlink` failed: %d", ret);
		return ret;
	}

	LOG_INF("Deleted %s", filepath);

	return 0;
}

int hio_spool_backend_clear(const hio_spool_id *keep, bool *kept)
{
	int ret;
	struct fs_dir_t dir;
	struct fs_dirent entry;
	char filepath[sizeof(DIR_SPOOL) + sizeof(entry.name)];

	*kept = false;

	fs_dir_t_init(&dir);

	ret = fs_opendir(&dir, DIR_SPOOL);
	if (ret == -ENOENT) {
		return 0;
	} else if (ret < 0) {
		LOG_ERR("Call `fs_opendir` failed: %d", ret);
		return ret;
	}

	/* Delete directly by directory listing so that foreign files are
	 * removed as well */
	for (;;) {
		ret = fs_readdir(&dir, &entry);
		if (ret < 0) {
			LOG_ERR("Call `fs_readdir` failed: %d", ret);
			break;
		}

		if (!entry.name[0]) {
			break;
		}

		if (entry.type != FS_DIR_ENTRY_FILE) {
			continue;
		}

		hio_spool_id id;
		if (keep && !name_to_id(entry.name, &id) && id == *keep) {
			*kept = true;
			continue;
		}

		snprintf(filepath, sizeof(filepath), DIR_SPOOL "/%s", entry.name);

		ret = fs_unlink(filepath);
		if (ret < 0) {
			LOG_ERR("Call `fs_unlink` failed: %d", ret);
			break;
		}

		LOG_INF("Deleted %s", filepath);
	}

	fs_closedir(&dir);

	return ret;
}

int hio_spool_backend_get_free(uint64_t *free_units)
{
	int ret;
	struct fs_statvfs stat;

	ret = fs_statvfs(DIR_SPOOL, &stat);
	if (ret) {
		LOG_ERR("Call `fs_statvfs` failed: %d", ret);
		return ret;
	}

	*free_units = stat.f_bfree;

	return 0;
}

/* Rewrite the record in place: no truncation, the whole record from the start
 * of the file, so its size stays (a short file left by a reset during the
 * create grows to it) */
static __noinline int mark_write(const uint8_t *buf)
{
	int ret;
	struct fs_file_t file;

	fs_file_t_init(&file);

	ret = fs_open(&file, MARK_PATH, FS_O_CREATE | FS_O_WRITE);
	if (ret < 0) {
		LOG_ERR("Call `fs_open` failed: %d", ret);
		return ret;
	}

	return write_close(&file, buf, MARK_SIZE);
}

static void mark_encode(const struct hio_spool_backend_mark *mark, uint8_t *buf)
{
	memcpy(buf, MARK_MAGIC, MARK_MAGIC_LEN);
	sys_put_le32(MARK_VERSION, &buf[MARK_OFF_VERSION]);
	sys_put_le64(mark->from, &buf[MARK_OFF_FROM]);
	sys_put_le64(mark->to, &buf[MARK_OFF_TO]);
	sys_put_le32(mark->count, &buf[MARK_OFF_COUNT]);
	sys_put_le32(crc32_ieee(buf, MARK_OFF_CRC), &buf[MARK_OFF_CRC]);
}

int hio_spool_backend_mark_write(const struct hio_spool_backend_mark *mark)
{
	uint8_t buf[MARK_SIZE];

	mark_encode(mark, buf);

	return mark_write(buf);
}

int hio_spool_backend_mark_read(struct hio_spool_backend_mark *mark)
{
	int ret;
	struct fs_file_t file;
	/* Zeroed: a short read leaves no stack bytes in it to check */
	uint8_t buf[MARK_SIZE] = {0};

	fs_file_t_init(&file);

	ret = fs_open(&file, MARK_PATH, FS_O_READ);
	if (ret == -ENOENT) {
		/* Create it while the file system has room, so that a write
		 * on a full one later only rewrites it; there is no record
		 * either way */
		mark_encode(&(const struct hio_spool_backend_mark){0}, buf);
		ret = mark_write(buf);
		if (ret) {
			/* -ENOENT of fs_open() also means no file system
			 * mounted there: no answer about the record */
			return ret == -ENOENT ? -ENODEV : ret;
		}

		LOG_INF("Created " MARK_PATH);

		return -ENOENT;
	} else if (ret < 0) {
		LOG_ERR("Call `fs_open` failed: %d", ret);
		return ret;
	}

	ssize_t len = fs_read(&file, buf, sizeof(buf));
	close_file(&file);

	if (len < 0) {
		LOG_ERR("Call `fs_read` failed: %d", (int)len);
		return len;
	}

	/* Short (a reset during the create), of another format or version, or
	 * corrupt */
	if ((size_t)len < MARK_SIZE || memcmp(buf, MARK_MAGIC, MARK_MAGIC_LEN) ||
	    sys_get_le32(&buf[MARK_OFF_VERSION]) != MARK_VERSION) {
		LOG_WRN("Record " MARK_PATH " not valid (%d B)", (int)len);
		return -ENOENT;
	}

	if (sys_get_le32(&buf[MARK_OFF_CRC]) != crc32_ieee(buf, MARK_OFF_CRC)) {
		LOG_WRN("Record " MARK_PATH " CRC mismatch");
		return -ENOENT;
	}

	mark->from = sys_get_le64(&buf[MARK_OFF_FROM]);
	mark->to = sys_get_le64(&buf[MARK_OFF_TO]);
	mark->count = sys_get_le32(&buf[MARK_OFF_COUNT]);

	return 0;
}
