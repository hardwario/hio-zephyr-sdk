/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* RAM fake of the hio_spool library, see fake_spool.h */

#include "fake_spool.h"

/* HIO includes */
#include <hio/hio_buf.h>
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

/* Standard includes */
#include <errno.h>
#include <stdbool.h>
#include <string.h>

#define CHUNK_SIZE 128

struct slot {
	bool used;
	bool truncated; /* Longer than FAKE_SPOOL_SLOT_SIZE: only len and crc are valid */
	struct fake_spool_msg msg;
	uint8_t data[FAKE_SPOOL_SLOT_SIZE];
};

struct hio_spool_msg {
	const struct slot *s;
};

struct fake_spool g_fake_spool;
int g_fake_spool_preload_at_init;
int g_fake_spool_in_open;

static K_MUTEX_DEFINE(m_lock);
static struct slot m_slots[FAKE_SPOOL_SLOTS];
static hio_spool_id m_next_id = 1;
static int m_fail[FAKE_SPOOL_FN_COUNT];
/* The message of the callback of hio_spool_open_msg() that runs, NULL when
 * none does; the lock is held */
static struct hio_spool_msg *m_msg;

static const char m_log_letter[FAKE_SPOOL_FN_COUNT] = {
	[FAKE_SPOOL_SAVE] = 'S',          [FAKE_SPOOL_PEEK] = 'P',
	[FAKE_SPOOL_READ_AFTER] = 'R',    [FAKE_SPOOL_LIST_AFTER] = 'A',
	[FAKE_SPOOL_LOAD] = 'L',          [FAKE_SPOOL_OPEN] = 'U',
	[FAKE_SPOOL_MSG_READ] = 'M',      [FAKE_SPOOL_POP] = 'O',
	[FAKE_SPOOL_DELETE] = 'D',        [FAKE_SPOOL_COUNT] = 'N',
	[FAKE_SPOOL_CLEAR] = 'C',         [FAKE_SPOOL_CLEAR_KEEP] = 'K',
	[FAKE_SPOOL_PRELOAD] = 'I',       [FAKE_SPOOL_MARK_SET] = 'W',
	[FAKE_SPOOL_MARK_GET] = 'G',      [FAKE_SPOOL_MARK_CLEAR] = 'X',
};

void fake_spool_reset(void)
{
	k_mutex_lock(&m_lock, K_FOREVER);

	memset(m_slots, 0, sizeof(m_slots));
	memset(m_fail, 0, sizeof(m_fail));
	memset(&g_fake_spool, 0, sizeof(g_fake_spool));
	g_fake_spool.save_ts = FAKE_SPOOL_TS;

	k_mutex_unlock(&m_lock);
}

void fake_spool_fail_next(enum fake_spool_fn fn, int err)
{
	m_fail[fn] = err;
}

/* Counts and logs a call and takes the injected error; the lock must be held.
 * In the callback of hio_spool_open_msg(), any call but hio_spool_msg_read()
 * fails with -EBUSY (see g_fake_spool_in_open). */
static int enter(enum fake_spool_fn fn)
{
	int len = strlen(g_fake_spool.log);
	int err = m_fail[fn];

	g_fake_spool.calls[fn]++;

	if (m_log_letter[fn] && len < FAKE_SPOOL_LOG_MAX) {
		g_fake_spool.log[len] = m_log_letter[fn];
	}

	m_fail[fn] = 0;

	if (m_msg && fn != FAKE_SPOOL_MSG_READ) {
		g_fake_spool_in_open++;
		return -EBUSY;
	}

	return err;
}

static struct slot *find(hio_spool_id id)
{
	for (int i = 0; i < FAKE_SPOOL_SLOTS; i++) {
		if (m_slots[i].used && m_slots[i].msg.id == id) {
			return &m_slots[i];
		}
	}

	return NULL;
}

/* The oldest message newer than @p after (0: the oldest one) */
static struct slot *first_after(hio_spool_id after)
{
	struct slot *found = NULL;

	for (int i = 0; i < FAKE_SPOOL_SLOTS; i++) {
		struct slot *s = &m_slots[i];

		if (s->used && s->msg.id > after && (!found || s->msg.id < found->msg.id)) {
			found = s;
		}
	}

	return found;
}

static int stored(void)
{
	int count = 0;

	for (int i = 0; i < FAKE_SPOOL_SLOTS; i++) {
		count += m_slots[i].used;
	}

	return count;
}

static struct slot *free_slot(void)
{
	for (int i = 0; i < FAKE_SPOOL_SLOTS; i++) {
		if (!m_slots[i].used) {
			return &m_slots[i];
		}
	}

	return NULL;
}

static hio_spool_id put(struct slot *s, const void *buf, size_t len, int64_t stored_at)
{
	memset(s, 0, sizeof(*s));
	s->used = true;
	s->truncated = len > sizeof(s->data);
	s->msg.id = m_next_id++;
	s->msg.len = len;
	s->msg.crc = crc32_ieee(buf, len);
	s->msg.stored_at = stored_at;
	memcpy(s->data, buf, MIN(len, sizeof(s->data)));

	return s->msg.id;
}

/* -ENODATA for an empty message, -EIO for one the slot could not keep */
static int check_readable(const struct slot *s)
{
	if (!s->msg.len) {
		return -ENODATA;
	}

	if (s->truncated) {
		return -EIO;
	}

	return 0;
}

int fake_spool_add(const void *buf, size_t len, int64_t stored_at, hio_spool_id *id)
{
	int ret = 0;

	k_mutex_lock(&m_lock, K_FOREVER);

	struct slot *s = free_slot();

	if (!s) {
		ret = -ENOSPC;
	} else {
		hio_spool_id new_id = put(s, buf, len, stored_at);

		if (id) {
			*id = new_id;
		}
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int fake_spool_stored(void)
{
	k_mutex_lock(&m_lock, K_FOREVER);
	int count = stored();
	k_mutex_unlock(&m_lock);

	return count;
}

const struct fake_spool_msg *fake_spool_msg(int index)
{
	const struct fake_spool_msg *msg = NULL;
	hio_spool_id after = 0;

	k_mutex_lock(&m_lock, K_FOREVER);

	for (int i = 0; i <= index; i++) {
		struct slot *s = first_after(after);

		if (!s) {
			msg = NULL;
			break;
		}

		msg = &s->msg;
		after = s->msg.id;
	}

	k_mutex_unlock(&m_lock);

	return msg;
}

bool fake_spool_has(hio_spool_id id)
{
	k_mutex_lock(&m_lock, K_FOREVER);
	bool has = find(id) != NULL;
	k_mutex_unlock(&m_lock);

	return has;
}

/* ---- The library API ---- */

static int drop_oldest(void)
{
	struct slot *s = first_after(0);

	if (!s) {
		return -ENOSPC;
	}

	s->used = false;

	return 0;
}

static int save_locked(const void *buf, size_t len, hio_spool_id *id)
{
	if (!buf || !len) {
		return -EINVAL;
	}

	if (!g_fake_spool.size) {
		return -ENOSPC;
	}

	if (g_fake_spool.rtc_unset) {
		return -EAGAIN;
	}

	/* The spool holds `size` messages; -1: no count limit, only the storage */
	while (g_fake_spool.size > 0 && stored() >= g_fake_spool.size) {
		if (g_fake_spool.drop_new || drop_oldest()) {
			return -ENOSPC;
		}
	}

	/* The storage is full */
	struct slot *s = free_slot();

	if (!s) {
		if (g_fake_spool.drop_new || drop_oldest()) {
			return -ENOSPC;
		}

		s = free_slot();
	}

	hio_spool_id new_id = put(s, buf, len, g_fake_spool.save_ts);

	if (id) {
		*id = new_id;
	}

	return 0;
}

int hio_spool_save(const void *buf, size_t len, hio_spool_id *id)
{
	k_mutex_lock(&m_lock, K_FOREVER);

	int ret = enter(FAKE_SPOOL_SAVE);

	if (!ret) {
		ret = save_locked(buf, len, id);
	}

	void (*hook)(void) = g_fake_spool.save_hook;

	k_mutex_unlock(&m_lock);

	if (hook) {
		hook();
	}

	return ret;
}

int hio_spool_peek(hio_spool_id *id)
{
	k_mutex_lock(&m_lock, K_FOREVER);

	int ret = enter(FAKE_SPOOL_PEEK);

	if (!ret) {
		struct slot *s = first_after(0);

		if (s) {
			*id = s->msg.id;
		} else {
			ret = -ENOENT;
		}
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

/* The error of g_fake_spool.id_hook for @p fn on @p id, 0 without one */
static int id_hook(enum fake_spool_fn fn, hio_spool_id id)
{
	int (*hook)(enum fake_spool_fn fn, hio_spool_id id) = g_fake_spool.id_hook;

	return hook ? hook(fn, id) : 0;
}

int hio_spool_read_after(hio_spool_id after, hio_spool_id *id)
{
	k_mutex_lock(&m_lock, K_FOREVER);

	int ret = enter(FAKE_SPOOL_READ_AFTER);

	if (!ret) {
		struct slot *s = first_after(after);

		if (s) {
			*id = s->msg.id;
		} else {
			ret = -ENOENT;
		}
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_list_after(const hio_spool_id *after, hio_spool_id *ids, size_t max, size_t *n)
{
	/* Before the hook and the listing: it may point into ids */
	hio_spool_id bound = after ? *after : 0;
	int err = id_hook(FAKE_SPOOL_LIST_AFTER, bound);

	if (n) {
		*n = 0;
	}

	if (!ids || !n || !max) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	int ret = enter(FAKE_SPOOL_LIST_AFTER);

	g_fake_spool.list_max = max;

	if (!ret) {
		ret = err;
	}

	if (ret) {
		ids[0] = FAKE_SPOOL_ID_JUNK;
	} else {
		size_t count = 0;

		for (struct slot *s = first_after(bound); s && count < max;
		     s = first_after(s->msg.id)) {
			ids[count++] = s->msg.id;
		}

		if (count) {
			*n = count;
		} else {
			ret = -ENOENT;
		}
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

/* Appends the message to @p buf, which is untouched on error */
static int load_locked(struct slot *s, struct hio_buf *buf)
{
	int ret = check_readable(s);

	if (ret) {
		return ret;
	}

	if (hio_buf_append_mem(buf, s->data, s->msg.len)) {
		return -EFBIG;
	}

	return 0;
}

int hio_spool_load(hio_spool_id id, struct hio_buf *buf)
{
	int err = id_hook(FAKE_SPOOL_LOAD, id);

	k_mutex_lock(&m_lock, K_FOREVER);

	int ret = enter(FAKE_SPOOL_LOAD);

	if (!ret) {
		ret = err;
	}

	if (!ret) {
		struct slot *s = find(id);

		ret = s ? load_locked(s, buf) : -ENOENT;
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_open_msg(hio_spool_id id, hio_spool_open_msg_cb cb, void *user_data)
{
	int err = id_hook(FAKE_SPOOL_OPEN, id);

	if (!cb) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	int ret = enter(FAKE_SPOOL_OPEN);

	if (!ret) {
		ret = err;
	}

	struct slot *s = ret ? NULL : find(id);

	if (!ret && !s) {
		ret = -ENOENT;
	}

	/* The callback runs with the lock held, as in the library */
	if (!ret) {
		struct hio_spool_msg msg = {.s = s};

		m_msg = &msg;
		ret = cb(&msg, s->msg.stored_at, user_data);
		m_msg = NULL;
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_msg_read(struct hio_spool_msg *msg, hio_spool_chunk_cb cb, void *user_data)
{
	if (!msg || !cb) {
		return -EINVAL;
	}

	k_mutex_lock(&m_lock, K_FOREVER);

	/* Only the message of the callback that runs, as in the library */
	if (msg != m_msg) {
		k_mutex_unlock(&m_lock);
		return -EINVAL;
	}

	const struct slot *s = msg->s;
	int ret = enter(FAKE_SPOOL_MSG_READ);

	if (!ret) {
		ret = check_readable(s);
	}

	/* The callback runs with the lock held, as in the library */
	for (size_t off = 0; !ret && off < s->msg.len; off += CHUNK_SIZE) {
		ret = cb(&s->data[off], MIN(CHUNK_SIZE, s->msg.len - off), user_data);
		if (ret > 0) {
			ret = 0;
		}

		/* E.g. a bad read of the flash in the middle of a message */
		if (!ret && g_fake_spool.calls[FAKE_SPOOL_MSG_READ] == g_fake_spool.late_read) {
			ret = g_fake_spool.late_err;
		}
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_pop(struct hio_buf *buf, hio_spool_id *id)
{
	k_mutex_lock(&m_lock, K_FOREVER);

	int ret = enter(FAKE_SPOOL_POP);
	struct slot *s = first_after(0);

	if (ret) {
		*id = s ? s->msg.id : 0;
	} else if (!s) {
		ret = -ENOENT;
	} else {
		*id = s->msg.id;
		ret = load_locked(s, buf);
		if (!ret) {
			s->used = false;
		}
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_delete(hio_spool_id id)
{
	int err = id_hook(FAKE_SPOOL_DELETE, id);

	k_mutex_lock(&m_lock, K_FOREVER);

	int ret = enter(FAKE_SPOOL_DELETE);

	if (!ret) {
		ret = err;
	}

	if (!ret) {
		struct slot *s = find(id);

		if (s) {
			s->used = false;
		} else {
			ret = -ENOENT;
		}
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_count(int *count)
{
	k_mutex_lock(&m_lock, K_FOREVER);

	int ret = enter(FAKE_SPOOL_COUNT);

	if (!ret) {
		*count = stored();
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

static void clear_locked(const hio_spool_id *keep)
{
	for (int i = 0; i < FAKE_SPOOL_SLOTS; i++) {
		if (!keep || m_slots[i].msg.id != *keep) {
			m_slots[i].used = false;
		}
	}
}

int hio_spool_clear(void)
{
	k_mutex_lock(&m_lock, K_FOREVER);

	int ret = enter(FAKE_SPOOL_CLEAR);

	if (!ret) {
		clear_locked(NULL);
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_clear_keep(const hio_spool_id *keep)
{
	k_mutex_lock(&m_lock, K_FOREVER);

	int ret = enter(FAKE_SPOOL_CLEAR_KEEP);

	if (!ret) {
		clear_locked(keep);
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_preload(void)
{
	k_mutex_lock(&m_lock, K_FOREVER);

	int ret = enter(FAKE_SPOOL_PRELOAD);

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_mark_set(hio_spool_id from, hio_spool_id to, uint32_t count)
{
	int err = id_hook(FAKE_SPOOL_MARK_SET, from);

	k_mutex_lock(&m_lock, K_FOREVER);

	int ret = enter(FAKE_SPOOL_MARK_SET);

	if (!ret) {
		ret = err;
	}

	if (!ret && (from > to || !to)) {
		ret = -EINVAL;
	}

	if (!ret) {
		g_fake_spool.mark.set = true;
		g_fake_spool.mark.from = from;
		g_fake_spool.mark.to = to;
		g_fake_spool.mark.count = count;
		ret = g_fake_spool.mark_set_stored_err;
		g_fake_spool.mark_set_stored_err = 0;
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_mark_get(hio_spool_id *from, hio_spool_id *to, uint32_t *count)
{
	k_mutex_lock(&m_lock, K_FOREVER);

	int ret = enter(FAKE_SPOOL_MARK_GET);

	if (!ret && (!from || !to || !count)) {
		ret = -EINVAL;
	}

	if (!ret && !g_fake_spool.mark.set) {
		ret = -ENOENT;
	}

	if (!ret) {
		*from = g_fake_spool.mark.from;
		*to = g_fake_spool.mark.to;
		*count = g_fake_spool.mark.count;
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_mark_clear(void)
{
	int err = id_hook(FAKE_SPOOL_MARK_CLEAR, 0);

	k_mutex_lock(&m_lock, K_FOREVER);

	int ret = enter(FAKE_SPOOL_MARK_CLEAR);

	if (!ret) {
		ret = err;
	}

	if (!ret) {
		g_fake_spool.mark.set = false;
	}

	k_mutex_unlock(&m_lock);

	return ret;
}

int hio_spool_get_size(void)
{
	/* Without the lock, as in the library */
	g_fake_spool.calls[FAKE_SPOOL_GET_SIZE]++;

	return g_fake_spool.size;
}
