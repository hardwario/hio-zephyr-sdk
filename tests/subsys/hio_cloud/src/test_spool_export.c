/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

/* The export of the spool (hio_cloud_spool_read/pop/delete/clear/read_page
 * and hio_cloud_spool_fake) over the RAM fake of the hio_spool library: the
 * line of a stored message, the message in flight and the one sent but not
 * deleted, empty messages, the locks and the pages. Only with TEST_SPOOL. */

#include "fake_backend.h"
#include "fake_spool.h"

#include "hio_cloud_config.h"
#include "hio_cloud_msg.h"
#include "hio_cloud_spool.h"

/* HIO includes */
#include <hio/hio_cloud.h>
#include <hio/hio_spool.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

/* Standard includes */
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Test vector of the export format, see test_spool_line.c */
#define VEC_SN        2159017985U
#define VEC_TOKEN     "98a8856ba6534bd5212176b22f3acbb3"
#define VEC_STORED_AT 1763461760LL
#define VEC_LINE      "0180b0000100000000691c4a800102030405060708a101025c2d4ffbec07c65d"

/* Message type, decoder hash, CBOR */
static const uint8_t VEC_FRAME[] = {
	UL_UPLOAD_DATA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0xa1, 0x01, 0x02,
};

/* Wait for the spool lock of the calls that must not wait for a transfer */
#define WAIT K_MSEC(100)

/* hio_cloud_spool.c, CONFIG_ZTEST only: drops the identifiers of the last
 * listing of a page, as a reboot does */
void hio_cloud_spool_test_reset(void);

/* Output of the line callback */
struct out {
	char buf[256];
	size_t len;
	int calls;
	/* The call (1-based) returning fail_ret, 0 for none */
	int fail_at;
	int fail_ret;
	/* Length of the log of the fake spool at the last call */
	size_t log_len;
};

static struct out m_out;

/* No zassert here: the callback runs with the spool locks held */
static int out_cb(const char *hex, void *user_data)
{
	struct out *out = user_data;
	size_t n = strlen(hex);

	out->calls++;
	out->log_len = strlen(g_fake_spool.log);

	if (out->calls == out->fail_at) {
		return out->fail_ret;
	}

	if (out->len + n >= sizeof(out->buf)) {
		return -ENOMEM;
	}

	memcpy(&out->buf[out->len], hex, n + 1);
	out->len += n;

	return 0;
}

static void out_reset(void)
{
	memset(&m_out, 0, sizeof(m_out));
}

static int read_line(const hio_spool_id *after, hio_spool_id *id)
{
	return hio_cloud_spool_read(after, id, out_cb, &m_out, WAIT);
}

static int pop_line(hio_spool_id *id)
{
	return hio_cloud_spool_pop(id, out_cb, &m_out, WAIT);
}

/* Stores the frame of the test vector behind the API */
static hio_spool_id add_vec(void)
{
	hio_spool_id id = 0;

	zassert_ok(fake_spool_add(VEC_FRAME, sizeof(VEC_FRAME), VEC_STORED_AT, &id));

	return id;
}

/* Stores an empty message behind the API (-ENODATA on load) */
static hio_spool_id add_empty(void)
{
	hio_spool_id id = 0;

	zassert_ok(fake_spool_add(VEC_FRAME, 0, VEC_STORED_AT, &id));

	return id;
}

static void set_inflight(const hio_spool_id *id)
{
	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT), "spool lock held");
	hio_cloud_spool_set_inflight(id);
	hio_cloud_spool_unlock();
}

static void set_sent(const hio_spool_id *id)
{
	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT), "spool lock held");
	hio_cloud_spool_set_sent(id);
	hio_cloud_spool_unlock();
}

static bool get_inflight(hio_spool_id *id)
{
	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT), "spool lock held");

	bool inflight = hio_cloud_spool_get_inflight(id);

	hio_cloud_spool_unlock();

	return inflight;
}

static bool get_sent(hio_spool_id *id)
{
	zassert_ok(hio_cloud_spool_lock(K_NO_WAIT), "spool lock held");

	bool sent = hio_cloud_spool_get_sent(id);

	hio_cloud_spool_unlock();

	return sent;
}

/* ---- Helper 0: a send or a firmware update blocked in its transfer ---- */

static bool m_sending;

static int send_10s(void *arg)
{
	ARG_UNUSED(arg);

	return hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10));
}

static int send_60s(void *arg)
{
	ARG_UNUSED(arg);

	return hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(60));
}

/* Holds the cloud lock (m_lock) for its transfer */
static int firmware_update(void *arg)
{
	ARG_UNUSED(arg);

	return hio_cloud_firmware_update("x");
}

/* Starts @p fn in helper 0 with its first @p blocked uplinks blocked and waits
 * until the first one is */
static void start_blocked(int (*fn)(void *arg), int blocked)
{
	g_fake.uplink_block = blocked;
	m_sending = true;
	helper_start(0, fn, NULL);
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));
}

/* Releases the blocked uplink and joins helper 0, which must succeed */
static void release_and_join(void)
{
	int ret = INT_MIN;

	fake_release();
	zassert_ok(helper_join(0, K_SECONDS(15), &ret));
	m_sending = false;
	zassert_ok(ret);
}

/* Starts a send (write-ahead) of g_payload whose first uplink blocks: the
 * current message is stored and in flight; its identifier into @p id */
static void start_send_blocked(int (*fn)(void *arg), int blocked, hio_spool_id *id)
{
	start_blocked(fn, blocked);
	zassert_true(get_inflight(id));
}

/* Starts a send of g_payload with F1, F2 stored before: the send goes out,
 * then the drain blocks in the uplink of F1, which is in flight */
static void start_drain_blocked(hio_spool_id f1)
{
	hio_spool_id id = 0;

	start_blocked(send_10s, 2);
	fake_release();
	zassert_ok(fake_wait_uplink_blocked(K_SECONDS(1)));
	zassert_equal(g_fake.uplink_count, 2);
	zassert_true(get_inflight(&id));
	zassert_equal(id, f1);
}

/* ---- Helper 1: the spool lock held by another thread ---- */

static K_SEM_DEFINE(m_held, 0, 1);
static K_SEM_DEFINE(m_unlock, 0, 1);

static bool m_holding;
/* Wait of hold_spool_lock() for the lock, and its longest hold */
static k_timeout_t m_hold_wait;
static k_timeout_t m_hold_time;

/* Holds the spool lock from m_held until m_unlock, at most m_hold_time */
static int hold_spool_lock(void *arg)
{
	ARG_UNUSED(arg);

	int ret = hio_cloud_spool_lock(m_hold_wait);

	if (ret) {
		return ret;
	}

	k_sem_give(&m_held);
	k_sem_take(&m_unlock, m_hold_time);
	hio_cloud_spool_unlock();

	return 0;
}

/* Starts hold_spool_lock() in helper 1 and waits until it holds the lock;
 * the result of the wait (no zassert: it may run in a page) */
static int hold_spool_lock_begin(void)
{
	m_holding = true;
	helper_start(1, hold_spool_lock, NULL);

	return k_sem_take(&m_held, K_SECONDS(1));
}

static void hold_spool_lock_start(void)
{
	zassert_ok(hold_spool_lock_begin());
}

static void hold_spool_lock_end(void)
{
	int ret = INT_MIN;

	k_sem_give(&m_unlock);
	zassert_ok(helper_join(1, K_SECONDS(1), &ret));
	m_holding = false;
	zassert_ok(ret);
}

/* ---- Pages: the collector of hio_cloud_spool_read_page() ---- */

/* Calls of the end callback before it stops the page with -ECANCELED, so that
 * a page that never ends fails instead of hanging */
#define PAGE_ENDS_MAX 32

/* One end callback: a whole line (err 0) or a marker */
struct page_end {
	hio_spool_id id;
	int err;
	/* *id of the page at the call */
	hio_spool_id page_id;
	char line[sizeof(VEC_LINE)];
};

struct page {
	/* *id of hio_cloud_spool_read_page() */
	hio_spool_id id;
	/* The line being written out */
	struct out line;
	/* *id at the first piece of each line, which must name its message */
	bool bad_first_id;
	/* The first piece of the line (0-based) returning fail_ret, -1 for none */
	int fail_line;
	int fail_ret;
	int ends;
	struct page_end end[PAGE_ENDS_MAX];
	/* Called by the first end callback, its return value is returned */
	int (*first_end)(void);
	/* Sleep of the end callback */
	k_timeout_t end_sleep;
};

static struct page m_page;

static void page_reset(struct page *page)
{
	memset(page, 0, sizeof(*page));
	page->fail_line = -1;
	page->end_sleep = K_NO_WAIT;
}

/* No zassert here: the callback runs with the spool locks held */
static int page_line_cb(const char *hex, void *user_data)
{
	struct page *page = user_data;

	if (!page->line.len) {
		if (page->id == HIO_CLOUD_SPOOL_ID_NONE) {
			page->bad_first_id = true;
		}

		if (page->ends == page->fail_line) {
			return page->fail_ret;
		}
	}

	return out_cb(hex, &page->line);
}

static int page_end_cb(hio_spool_id id, int err, void *user_data)
{
	struct page *page = user_data;
	int idx = page->ends;

	if (idx >= PAGE_ENDS_MAX) {
		return -ECANCELED;
	}

	struct page_end *end = &page->end[page->ends++];

	end->id = id;
	end->err = err;
	end->page_id = page->id;
	strncpy(end->line, page->line.buf, sizeof(end->line) - 1);
	memset(&page->line, 0, sizeof(page->line));

	k_sleep(page->end_sleep);

	return !idx && page->first_end ? page->first_end() : 0;
}

static int page_run_ex(struct page *page, const hio_spool_id *after, int count,
		       k_timeout_t lock_timeout, k_timeout_t page_time)
{
	return hio_cloud_spool_read_page(after, count, lock_timeout, page_time, &page->id,
					 page_line_cb, page_end_cb, page);
}

static int page_run(const hio_spool_id *after, int count)
{
	return page_run_ex(&m_page, after, count, WAIT, HIO_CLOUD_SPOOL_EXPORT_PAGE_TIME);
}

/* The end callback @p idx gave the whole line of @p id */
static void assert_page_line(int idx, hio_spool_id id)
{
	struct page_end *end = &m_page.end[idx];

	zassert_true(idx < m_page.ends, "no end %d of %d", idx, m_page.ends);
	zassert_false(m_page.bad_first_id, "a line without its identifier");
	zassert_equal(end->id, id, "end %d: id %llu, not %llu", idx, end->id, id);
	zassert_ok(end->err, "end %d: error %d", idx, end->err);
	zassert_equal(end->page_id, id, "end %d", idx);
	zassert_str_equal(end->line, VEC_LINE, "end %d: %s", idx, end->line);
}

/* The end callback @p idx gave the marker of @p id with @p err */
static void assert_page_marker(int idx, hio_spool_id id, int err)
{
	struct page_end *end = &m_page.end[idx];

	zassert_true(idx < m_page.ends, "no end %d of %d", idx, m_page.ends);
	zassert_equal(end->id, id, "end %d: id %llu, not %llu", idx, end->id, id);
	zassert_equal(end->err, err, "end %d: error %d, not %d", idx, end->err, err);
	/* Nothing went out: *id stayed unset */
	zassert_equal(end->page_id, HIO_CLOUD_SPOOL_ID_NONE, "end %d", idx);
	zassert_str_equal(end->line, "", "end %d: %s", idx, end->line);
}

/* A message whose first byte is not a data message (-EBADMSG) */
static hio_spool_id add_bad(void)
{
	uint8_t frame[sizeof(VEC_FRAME)];
	hio_spool_id id = 0;

	memcpy(frame, VEC_FRAME, sizeof(frame));
	frame[0] = 0x07;
	zassert_ok(fake_spool_add(frame, sizeof(frame), VEC_STORED_AT, &id));

	return id;
}

/* A message whose line goes to the callback in more than one piece, the
 * first one during the first chunk of its read (hio_spool_msg_read()) */
static hio_spool_id add_long(void)
{
	uint8_t frame[64] = {0};
	hio_spool_id id = 0;

	memcpy(frame, VEC_FRAME, sizeof(VEC_FRAME));
	zassert_ok(fake_spool_add(frame, sizeof(frame), VEC_STORED_AT, &id));

	return id;
}

/* ---- Pages: the identifier hook of the fake spool ---- */

/* Fails the first m_hook_fails opens of m_hook_id with m_hook_err */
static hio_spool_id m_hook_id;
static int m_hook_fails;
static int m_hook_err;
/* Calls of list_after seen by the hook */
static int m_hook_lists;
/* The list_after call (1-based) failing with m_hook_err, 0 for none */
static int m_hook_list_fail;
/* The list_after call (1-based) in which the hook sleeps m_hook_list_sleep,
 * then runs m_hook_list_fn */
static int m_hook_list_at;
static k_timeout_t m_hook_list_sleep;
static void (*m_hook_list_fn)(void);

static int page_id_hook(enum fake_spool_fn fn, hio_spool_id id)
{
	if (fn == FAKE_SPOOL_LIST_AFTER) {
		if (++m_hook_lists == m_hook_list_at) {
			k_sleep(m_hook_list_sleep);

			if (m_hook_list_fn) {
				m_hook_list_fn();
			}
		}

		/* Against a page that lists without end */
		if (m_hook_lists > 4) {
			return -ECANCELED;
		}

		return m_hook_lists == m_hook_list_fail ? m_hook_err : 0;
	}

	if (fn == FAKE_SPOOL_OPEN && id == m_hook_id && m_hook_fails > 0) {
		m_hook_fails--;

		return m_hook_err;
	}

	return 0;
}

/* ---- Pages: other threads ---- */

/* Result of probe_spool_lock_now() */
static int m_probe_ret;

/* Takes and releases the spool lock without waiting */
static int probe_spool_lock_now(void *arg)
{
	ARG_UNUSED(arg);

	int ret = hio_cloud_spool_lock(K_NO_WAIT);

	if (!ret) {
		hio_cloud_spool_unlock();
	}

	return ret;
}

/* Runs probe_spool_lock_now() in helper 1 into m_probe_ret */
static void probe_spool_lock_in_helper(void)
{
	m_probe_ret = INT_MIN;
	helper_start(1, probe_spool_lock_now, NULL);

	if (helper_join(1, K_SECONDS(1), &m_probe_ret)) {
		m_probe_ret = -ETIMEDOUT;
	}
}

/* A page of helper 0 whose first end callback waits for m_page_go */
static K_SEM_DEFINE(m_page_in, 0, 1);
static K_SEM_DEFINE(m_page_go, 0, 1);

static struct page m_page2;
static bool m_paging;

static int page2_first_end(void)
{
	k_sem_give(&m_page_in);
	k_sem_take(&m_page_go, K_SECONDS(10));

	return 0;
}

static int page2_run(void *arg)
{
	ARG_UNUSED(arg);

	return page_run_ex(&m_page2, NULL, INT_MAX, WAIT, HIO_CLOUD_SPOOL_EXPORT_PAGE_TIME);
}

/* ---- Suite ---- */

static enum hio_cloud_spool_mode m_mode;

static void before(void *fixture)
{
	fake_before(fixture);

	/* A send stores its message before the transfer, which marks it in flight */
	m_mode = g_hio_cloud_config.spool_mode;
	g_hio_cloud_config.spool_mode = HIO_CLOUD_SPOOL_MODE_WRITE_AHEAD;
	g_fake_spool.size = 10;
	g_fake_spool_in_open = 0;
	g_stub_serial_number = VEC_SN;
	g_stub_claim_token = VEC_TOKEN;

	out_reset();
	m_sending = false;
	m_holding = false;
	m_hold_wait = K_NO_WAIT;
	m_hold_time = K_MINUTES(2);
	k_sem_reset(&m_held);
	k_sem_reset(&m_unlock);

	page_reset(&m_page);
	page_reset(&m_page2);
	hio_cloud_spool_test_reset();
	m_paging = false;
	k_sem_reset(&m_page_in);
	k_sem_reset(&m_page_go);
	m_hook_id = 0;
	m_hook_fails = 0;
	m_hook_err = 0;
	m_hook_lists = 0;
	m_hook_list_fail = 0;
	m_hook_list_at = 1;
	m_hook_list_sleep = K_NO_WAIT;
	m_hook_list_fn = NULL;
	m_probe_ret = INT_MIN;

	set_inflight(NULL);
	set_sent(NULL);
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	/* A failed test must not leave a helper blocked */
	if (m_paging) {
		k_sem_give(&m_page_go);
		helper_join(0, K_SECONDS(5), NULL);
	}

	if (m_holding) {
		k_sem_give(&m_unlock);
		helper_join(1, K_SECONDS(1), NULL);
	}

	if (m_sending) {
		for (int i = 0; i < 4; i++) {
			fake_release();
		}

		helper_join(0, K_SECONDS(15), NULL);
	}

	g_hio_cloud_config.spool_mode = m_mode;
	g_stub_serial_number = STUB_SERIAL_NUMBER;
	g_stub_claim_token = STUB_CLAIM_TOKEN;
	g_stub_info_state = 0;
	g_stub_claim_token_ret = 0;

	/* No other call of the library from the callback of an open (which
	 * bails out of the suite here) */
	zassert_equal(g_fake_spool_in_open, 0, "spool calls in the callback of an open");
}

ZTEST_SUITE(hio_cloud_spool_export, phase_started, NULL, before, after, NULL);

/* ---- The line ---- */

ZTEST(hio_cloud_spool_export, test_read_oldest_line)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	add_vec();

	zassert_ok(read_line(NULL, &id));
	zassert_str_equal(m_out.buf, VEC_LINE);
	zassert_equal(id, id1);
	zassert_equal(fake_spool_stored(), 2);
}

ZTEST(hio_cloud_spool_export, test_read_after)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();
	hio_spool_id id = 0;

	zassert_ok(read_line(&id1, &id));
	zassert_equal(id, id2);
	zassert_str_equal(m_out.buf, VEC_LINE);

	out_reset();
	zassert_equal(read_line(&id2, &id), -ENOENT);
	zassert_equal(m_out.calls, 0);
	zassert_equal(fake_spool_stored(), 2);
}

ZTEST(hio_cloud_spool_export, test_read_empty_enoent)
{
	hio_spool_id id = 0;

	zassert_equal(read_line(NULL, &id), -ENOENT);
	zassert_equal(pop_line(&id), -ENOENT);
	zassert_equal(m_out.calls, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_OPEN], 0);
}

ZTEST(hio_cloud_spool_export, test_pop_deletes_after_output)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();
	hio_spool_id id = 0;

	zassert_ok(pop_line(&id));
	zassert_equal(id, id1);
	zassert_str_equal(m_out.buf, VEC_LINE);
	zassert_false(fake_spool_has(id1));
	zassert_true(fake_spool_has(id2));

	/* The delete follows the last piece of the line */
	const char *del = strchr(g_fake_spool.log, 'D');

	zassert_not_null(del, "no delete: %s", g_fake_spool.log);
	zassert_true(del - g_fake_spool.log >= m_out.log_len, "delete before the output: %s",
		     g_fake_spool.log);
}

ZTEST(hio_cloud_spool_export, test_pop_cb_error_keeps_item)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	m_out.fail_at = 1;
	m_out.fail_ret = -EIO;

	zassert_equal(pop_line(&id), -EIO);
	zassert_equal(id, id1);
	zassert_equal(m_out.calls, 1);
	zassert_true(fake_spool_has(id1));
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 0);
}

/* The delete after the whole line fails: the error, the message stays */
ZTEST(hio_cloud_spool_export, test_pop_final_delete_error)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	fake_spool_fail_next(FAKE_SPOOL_DELETE, -EIO);

	zassert_equal(pop_line(&id), -EIO);
	zassert_equal(id, id1);
	zassert_str_equal(m_out.buf, VEC_LINE);
	zassert_true(fake_spool_has(id1));
}

ZTEST(hio_cloud_spool_export, test_pop_bad_item_kept_id_reported)
{
	uint8_t frame[sizeof(VEC_FRAME)];
	hio_spool_id bad;
	hio_spool_id old;
	hio_spool_id id = 0;

	/* Not a data message */
	memcpy(frame, VEC_FRAME, sizeof(frame));
	frame[0] = 0x07;
	zassert_ok(fake_spool_add(frame, sizeof(frame), VEC_STORED_AT, &bad));

	zassert_equal(pop_line(&id), -EBADMSG);
	zassert_true(hio_cloud_spool_msg_err(-EBADMSG));
	zassert_equal(id, bad);
	id = 0;
	zassert_equal(read_line(NULL, &id), -EBADMSG);
	zassert_equal(id, bad);
	zassert_true(fake_spool_has(bad));

	/* Stored with the RTC not set */
	zassert_ok(fake_spool_add(VEC_FRAME, sizeof(VEC_FRAME), 946684799, &old));

	id = 0;
	zassert_equal(read_line(&bad, &id), -ERANGE);
	zassert_true(hio_cloud_spool_msg_err(-ERANGE));
	zassert_equal(id, old);
	zassert_true(fake_spool_has(old));

	zassert_equal(m_out.calls, 0);
	zassert_equal(fake_spool_stored(), 2);
}

/* H1: hio_info_get_serial_number_uint32() fails for the serial number 0
 * (-EINVAL), as the stub does */
ZTEST(hio_cloud_spool_export, test_read_sn_zero_enodev)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	g_stub_serial_number = 0;

	zassert_equal(read_line(NULL, &id), -ENODEV);
	zassert_equal(id, id1);
	/* Set, but no marker: every message would get it */
	zassert_false(hio_cloud_spool_msg_err(-ENODEV));
	zassert_equal(pop_line(&id), -ENODEV);
	zassert_equal(m_out.calls, 0);
	zassert_true(fake_spool_has(id1));
}

/* H1: hio_info fails with the state of the PIB until it is loaded */
ZTEST(hio_cloud_spool_export, test_read_pib_not_loaded_enodev)
{
	static const int states[] = {-EAGAIN, -EINVAL, -EIO, -ENOTSUP};
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	for (int i = 0; i < ARRAY_SIZE(states); i++) {
		g_stub_info_state = states[i];

		zassert_equal(read_line(NULL, &id), -ENODEV, "state %d", states[i]);
		zassert_equal(id, id1);
		zassert_equal(pop_line(&id), -ENODEV, "state %d", states[i]);
	}

	zassert_equal(m_out.calls, 0);
	zassert_true(fake_spool_has(id1));
}

/* H1: an error of the claim token getter */
ZTEST(hio_cloud_spool_export, test_read_token_error_eacces)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	g_stub_claim_token_ret = -EIO;

	zassert_equal(read_line(NULL, &id), -EACCES);
	zassert_false(hio_cloud_spool_msg_err(-EACCES));
	zassert_equal(pop_line(&id), -EACCES);
	zassert_equal(m_out.calls, 0);
	zassert_true(fake_spool_has(id1));
}

ZTEST(hio_cloud_spool_export, test_read_token_unset_eacces)
{
	static const char *const tokens[] = {
		/* The default of hio_info */
		"(unset)",
		"98a8856ba6534bd5212176b22f3acbb",
		"98a8856ba6534bd5212176b22f3acbb3a",
		"98a8856ba6534bd5212176b22f3acbbz",
		"",
	};
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	for (int i = 0; i < ARRAY_SIZE(tokens); i++) {
		g_stub_claim_token = tokens[i];

		zassert_equal(read_line(NULL, &id), -EACCES, "token %s", tokens[i]);
		zassert_equal(pop_line(&id), -EACCES, "token %s", tokens[i]);
	}

	zassert_equal(m_out.calls, 0);
	zassert_true(fake_spool_has(id1));
}

/* ---- Empty messages ---- */

ZTEST(hio_cloud_spool_export, test_export_deletes_empty_item)
{
	hio_spool_id empty = add_empty();
	hio_spool_id id2 = add_vec();
	hio_spool_id id = 0;

	zassert_ok(pop_line(&id));
	zassert_equal(id, id2);
	zassert_str_equal(m_out.buf, VEC_LINE);
	zassert_equal(fake_spool_stored(), 0);

	empty = add_empty();
	id2 = add_vec();
	out_reset();

	zassert_ok(read_line(NULL, &id));
	zassert_equal(id, id2);
	zassert_str_equal(m_out.buf, VEC_LINE);
	zassert_false(fake_spool_has(empty));
	zassert_true(fake_spool_has(id2));
}

/* L1: -ENOENT of the walk leaves *id untouched, also after an empty message
 * was deleted on the way */
ZTEST(hio_cloud_spool_export, test_id_untouched_when_nothing_left)
{
	hio_spool_id id = 777;

	add_empty();
	zassert_equal(read_line(NULL, &id), -ENOENT);
	zassert_equal(id, 777);

	add_empty();
	zassert_equal(pop_line(&id), -ENOENT);
	zassert_equal(id, 777);

	zassert_equal(fake_spool_stored(), 0);
	zassert_equal(m_out.calls, 0);
}

/* L1: an unreadable head is reported with its identifier, so that it can be
 * skipped and tried again later */
ZTEST(hio_cloud_spool_export, test_pop_unreadable_head_id_set)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	fake_spool_fail_next(FAKE_SPOOL_MSG_READ, -EIO);
	zassert_equal(pop_line(&id), -EIO);
	zassert_true(hio_cloud_spool_msg_err(-EIO));
	zassert_equal(id, id1);

	id = 0;
	fake_spool_fail_next(FAKE_SPOOL_OPEN, -EIO);
	zassert_equal(read_line(NULL, &id), -EIO);
	zassert_equal(id, id1);

	zassert_equal(m_out.calls, 0);
	zassert_true(fake_spool_has(id1));
}

/* L2: -ENODATA from elsewhere than the read of the message is no empty message */
ZTEST(hio_cloud_spool_export, test_enodata_outside_load_keeps_item)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	fake_spool_fail_next(FAKE_SPOOL_OPEN, -ENODATA);
	zassert_equal(pop_line(&id), -ENODATA);
	zassert_equal(id, id1);

	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 0);
	zassert_true(fake_spool_has(id1));
}

/* -ENODATA of the line callback is its error, not an empty message */
ZTEST(hio_cloud_spool_export, test_cb_enodata_keeps_item)
{
	/* The first piece after the read of the message, and during it */
	hio_spool_id (*const adds[])(void) = {add_vec, add_long};

	for (int i = 0; i < ARRAY_SIZE(adds); i++) {
		fake_spool_reset();
		g_fake_spool.size = 10;
		out_reset();

		hio_spool_id id1 = adds[i]();
		hio_spool_id id = 0;

		m_out.fail_at = 1;
		m_out.fail_ret = -ENODATA;
		zassert_equal(pop_line(&id), -ENODATA, "message %d", i);
		zassert_equal(id, id1);

		out_reset();
		m_out.fail_at = 1;
		m_out.fail_ret = -ENODATA;
		zassert_equal(read_line(NULL, &id), -ENODATA, "message %d", i);
		zassert_equal(id, id1);

		zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 0, "message %d", i);
		zassert_true(fake_spool_has(id1), "message %d", i);
	}
}

/* BM6: an empty message that cannot be deleted stops pop with its error, and
 * read goes past it; each message is visited once */
ZTEST(hio_cloud_spool_export, test_export_empty_item_delete_error)
{
	hio_spool_id empty = add_empty();
	hio_spool_id id2 = add_vec();
	hio_spool_id id = 0;

	fake_spool_fail_next(FAKE_SPOOL_DELETE, -EIO);

	zassert_equal(pop_line(&id), -EIO);
	zassert_equal(id, empty);
	zassert_equal(m_out.calls, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 1);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_OPEN], 1);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_MSG_READ], 1);
	zassert_equal(fake_spool_stored(), 2);

	fake_spool_fail_next(FAKE_SPOOL_DELETE, -EIO);
	id = 0;

	zassert_ok(read_line(NULL, &id));
	zassert_equal(id, id2);
	zassert_str_equal(m_out.buf, VEC_LINE);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 2);
	/* The empty message once, the line in two reads of one open */
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_OPEN], 3);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_MSG_READ], 4);
	zassert_true(fake_spool_has(empty));
	zassert_equal(fake_spool_stored(), 2);
}

/* ---- The message in flight (C1, H4, R25) ---- */

ZTEST(hio_cloud_spool_export, test_export_other_items_while_send_blocked)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id cur = 0;
	hio_spool_id id = 0;

	start_send_blocked(send_60s, 1, &cur);

	/* The send holds the cloud lock for its transfer, not the spool lock */
	zassert_ok(read_line(NULL, &id));
	zassert_equal(id, id1);
	zassert_str_equal(m_out.buf, VEC_LINE);

	out_reset();
	id = 0;
	zassert_ok(pop_line(&id));
	zassert_equal(id, id1);
	zassert_str_equal(m_out.buf, VEC_LINE);

	/* Only the message in flight */
	zassert_equal(fake_spool_stored(), 1);
	zassert_true(fake_spool_has(cur));

	release_and_join();
	zassert_equal(fake_spool_stored(), 0);
}

ZTEST(hio_cloud_spool_export, test_export_skips_inflight_item)
{
	hio_spool_id cur = 0;
	hio_spool_id id = 0;

	start_send_blocked(send_10s, 1, &cur);

	zassert_equal(read_line(NULL, &id), -ENOENT);
	zassert_equal(id, 0);
	zassert_equal(m_out.calls, 0);
	zassert_true(fake_spool_has(cur));

	release_and_join();
}

ZTEST(hio_cloud_spool_export, test_pop_inflight_oldest_busy)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();
	hio_spool_id id = 0;

	start_drain_blocked(id1);

	zassert_equal(pop_line(&id), -EBUSY);
	zassert_true(hio_cloud_spool_msg_err(-EBUSY));
	zassert_equal(id, id1);
	zassert_equal(m_out.calls, 0);
	zassert_true(fake_spool_has(id1));
	zassert_true(fake_spool_has(id2));

	release_and_join();
}

ZTEST(hio_cloud_spool_export, test_delete_inflight_item_busy)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();

	start_drain_blocked(id1);

	zassert_equal(hio_cloud_spool_delete(id1, WAIT), -EBUSY);
	zassert_true(fake_spool_has(id1));
	zassert_ok(hio_cloud_spool_delete(id2, WAIT));
	zassert_false(fake_spool_has(id2));
	zassert_equal(hio_cloud_spool_delete(id2, WAIT), -ENOENT);

	release_and_join();
	zassert_equal(fake_spool_stored(), 0);
}

ZTEST(hio_cloud_spool_export, test_clear_keeps_inflight_item)
{
	hio_spool_id cur = 0;

	add_vec();
	add_vec();
	start_send_blocked(send_10s, 1, &cur);

	zassert_ok(hio_cloud_spool_clear(WAIT));
	zassert_equal(fake_spool_stored(), 1);
	zassert_true(fake_spool_has(cur));

	/* The send deletes it */
	release_and_join();
	zassert_equal(fake_spool_stored(), 0);
}

/* ---- The message sent but not deleted (BH2) ---- */

ZTEST(hio_cloud_spool_export, test_read_skips_sent_item)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();
	hio_spool_id id = 0;

	set_sent(&id1);

	zassert_ok(read_line(NULL, &id));
	zassert_equal(id, id2);
	zassert_str_equal(m_out.buf, VEC_LINE);

	out_reset();
	zassert_equal(read_line(&id2, &id), -ENOENT);

	zassert_equal(fake_spool_stored(), 2);
	zassert_true(get_sent(&id));
	zassert_equal(id, id1);
}

ZTEST(hio_cloud_spool_export, test_pop_sent_item_deleted_and_next_returned)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();
	hio_spool_id id = 0;

	set_sent(&id1);

	zassert_ok(pop_line(&id));
	zassert_equal(id, id2);
	zassert_str_equal(m_out.buf, VEC_LINE);
	zassert_equal(fake_spool_stored(), 0);
	zassert_false(get_sent(NULL));

	/* -ENOENT of its delete: deleted already */
	id1 = add_vec();
	id2 = add_vec();
	set_sent(&id1);
	fake_spool_fail_next(FAKE_SPOOL_DELETE, -ENOENT);
	out_reset();

	zassert_ok(pop_line(&id));
	zassert_equal(id, id2);
	zassert_false(get_sent(NULL));
	zassert_false(fake_spool_has(id2));
}

ZTEST(hio_cloud_spool_export, test_pop_sent_item_delete_error_busy)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	add_vec();
	set_sent(&id1);
	fake_spool_fail_next(FAKE_SPOOL_DELETE, -EIO);

	zassert_equal(pop_line(&id), -EBUSY);
	zassert_equal(id, id1);
	zassert_equal(m_out.calls, 0);
	zassert_equal(fake_spool_stored(), 2);
	zassert_true(get_sent(&id));
	zassert_equal(id, id1);
}

ZTEST(hio_cloud_spool_export, test_delete_sent_item_clears_slot)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	set_sent(&id1);

	/* A failed delete keeps the mark */
	fake_spool_fail_next(FAKE_SPOOL_DELETE, -EIO);
	zassert_equal(hio_cloud_spool_delete(id1, WAIT), -EIO);
	zassert_true(get_sent(&id));
	zassert_equal(id, id1);

	/* Deleted, but the cloud has it: its line must not be uploaded */
	zassert_equal(hio_cloud_spool_delete(id1, WAIT), -ENOENT);
	zassert_false(get_sent(NULL));
	zassert_equal(fake_spool_stored(), 0);
}

/* M1: the integrator reads X, then a drain sends X and fails to delete it: the
 * delete of the integrator must not report a message to upload */
ZTEST(hio_cloud_spool_export, test_read_drain_delete_sent_enoent)
{
	hio_spool_id x = add_vec();
	hio_spool_id id = 0;

	zassert_ok(read_line(NULL, &id));
	zassert_equal(id, x);

	/* on-failure: the only delete of the send is the one of the drain */
	g_hio_cloud_config.spool_mode = HIO_CLOUD_SPOOL_MODE_ON_FAILURE;
	fake_spool_fail_next(FAKE_SPOOL_DELETE, -EIO);
	zassert_ok(hio_cloud_send_data(g_payload, sizeof(g_payload), K_SECONDS(10)));
	zassert_equal(g_fake.uplink_count, 2);
	zassert_true(get_sent(&id));
	zassert_equal(id, x);

	zassert_equal(hio_cloud_spool_delete(x, WAIT), -ENOENT);
	zassert_false(fake_spool_has(x));
	zassert_false(get_sent(NULL));
}

/* The integrator reads X while a drain sends it: -EBUSY during the transfer,
 * -ENOENT once the drain deleted it */
ZTEST(hio_cloud_spool_export, test_read_drain_delete_sequence)
{
	hio_spool_id x = add_vec();
	hio_spool_id y = add_vec();
	hio_spool_id id = 0;

	zassert_ok(read_line(NULL, &id));
	zassert_equal(id, x);

	start_drain_blocked(x);
	zassert_equal(hio_cloud_spool_delete(x, WAIT), -EBUSY);
	release_and_join();

	zassert_equal(hio_cloud_spool_delete(x, WAIT), -ENOENT);
	zassert_false(fake_spool_has(y), "the drain sent the next one too");
}

ZTEST(hio_cloud_spool_export, test_clear_clears_sent_slot)
{
	hio_spool_id id1 = add_vec();

	add_vec();
	set_sent(&id1);

	zassert_ok(hio_cloud_spool_clear(WAIT));
	zassert_false(get_sent(NULL));
	zassert_equal(fake_spool_stored(), 0);
}

ZTEST(hio_cloud_spool_export, test_clear_error_keeps_sent_slot)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	add_vec();
	set_sent(&id1);
	fake_spool_fail_next(FAKE_SPOOL_CLEAR_KEEP, -EIO);

	zassert_equal(hio_cloud_spool_clear(WAIT), -EIO);
	zassert_true(get_sent(&id));
	zassert_equal(id, id1);
	zassert_equal(fake_spool_stored(), 2);
}

/* ---- Locks ---- */

ZTEST(hio_cloud_spool_export, test_export_while_cloud_lock_held)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	/* The firmware update holds the cloud lock for its transfer */
	start_blocked(firmware_update, 1);

	zassert_ok(read_line(NULL, &id));
	zassert_equal(id, id1);
	zassert_str_equal(m_out.buf, VEC_LINE);

	zassert_ok(hio_cloud_spool_fake(1, WAIT));
	zassert_equal(fake_spool_stored(), 2);

	out_reset();
	zassert_ok(pop_line(&id));
	zassert_equal(id, id1);
	zassert_ok(hio_cloud_spool_delete(fake_spool_msg(0)->id, WAIT));
	zassert_equal(fake_spool_stored(), 0);

	add_vec();
	zassert_ok(hio_cloud_spool_clear(WAIT));
	zassert_equal(fake_spool_stored(), 0);

	release_and_join();
}

/* BL11: the spool lock held by another thread (it is recursive) */
ZTEST(hio_cloud_spool_export, test_export_spool_lock_timeout)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id = 0;

	hold_spool_lock_start();

	zassert_equal(read_line(NULL, &id), -EAGAIN);
	zassert_equal(pop_line(&id), -EAGAIN);
	zassert_equal(hio_cloud_spool_delete(id1, WAIT), -EAGAIN);
	zassert_equal(hio_cloud_spool_clear(WAIT), -EAGAIN);
	zassert_equal(hio_cloud_spool_fake(1, WAIT), -EAGAIN);

	zassert_equal(id, 0);
	zassert_equal(m_out.calls, 0);
	zassert_equal(g_fake_spool.log[0], '\0', "spool called: %s", g_fake_spool.log);

	hold_spool_lock_end();
	zassert_equal(fake_spool_stored(), 1);
}

/* ---- Test messages ---- */

ZTEST(hio_cloud_spool_export, test_fake_saves_frames)
{
	zassert_ok(hio_cloud_spool_fake(3, WAIT));
	zassert_equal(fake_spool_stored(), 3);

	for (int i = 0; i < 3; i++) {
		const struct fake_spool_msg *msg = fake_spool_msg(i);
		uint8_t frame[HDR_LEN + 16] = {UL_UPLOAD_DATA};

		memset(&frame[HDR_LEN], i, 16);

		zassert_not_null(msg);
		zassert_equal(msg->len, sizeof(frame), "message %d of %zu B", i, msg->len);
		zassert_equal(msg->crc, crc32_ieee(frame, sizeof(frame)), "message %d differs", i);
	}

	zassert_equal(hio_cloud_spool_fake(0, WAIT), -EINVAL);
	zassert_equal(hio_cloud_spool_fake(-1, WAIT), -EINVAL);
	zassert_equal(hio_cloud_spool_fake(101, WAIT), -EINVAL);
	zassert_equal(fake_spool_stored(), 3);
	zassert_str_equal(g_fake_spool.log, "SSS");
}

/* BL4: a thread waiting for the spool lock gets it between the messages */

static int m_fake_saves;
static int m_fake_seen;

/* Takes the spool lock and notes how many messages are stored by then */
static int probe_spool_lock(void *arg)
{
	ARG_UNUSED(arg);

	int ret = hio_cloud_spool_lock(K_SECONDS(5));

	if (ret) {
		return ret;
	}

	m_fake_seen = fake_spool_stored();
	hio_cloud_spool_unlock();

	return 0;
}

/* At the end of the first save, with the spool lock held by
 * hio_cloud_spool_fake(): starts probe_spool_lock(), which waits for it */
static void fake_save_hook(void)
{
	if (++m_fake_saves == 1) {
		helper_start(1, probe_spool_lock, NULL);
		k_sleep(K_MSEC(10));
	}
}

ZTEST(hio_cloud_spool_export, test_fake_lock_per_item)
{
	int ret = INT_MIN;

	m_fake_saves = 0;
	m_fake_seen = -1;
	g_fake_spool.save_hook = fake_save_hook;

	zassert_ok(hio_cloud_spool_fake(3, K_SECONDS(1)));

	zassert_ok(helper_join(1, K_SECONDS(1), &ret));
	zassert_ok(ret);
	/* The lock passed to the waiting thread after the first message */
	zassert_equal(m_fake_seen, 1, "the waiting thread got the lock after %d messages",
		      m_fake_seen);
	zassert_equal(fake_spool_stored(), 3);
}

/* ---- Pages ---- */

ZTEST(hio_cloud_spool_export, test_page_oldest_first)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();
	hio_spool_id id3 = add_vec();

	zassert_ok(page_run(NULL, INT_MAX));

	zassert_equal(m_page.ends, 3);
	assert_page_line(0, id1);
	assert_page_line(1, id2);
	assert_page_line(2, id3);
	zassert_equal(fake_spool_stored(), 3);
	/* One listing, no walk per message, nothing deleted */
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LIST_AFTER], 1);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_READ_AFTER], 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 0);
}

ZTEST(hio_cloud_spool_export, test_page_count_and_continue)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();
	hio_spool_id id3 = add_vec();

	zassert_ok(page_run(NULL, 2));
	zassert_equal(m_page.ends, 2);
	assert_page_line(0, id1);
	assert_page_line(1, id2);
	zassert_equal(g_fake_spool.list_max, 2);

	page_reset(&m_page);
	zassert_ok(page_run(&id2, 2));
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, id3);

	page_reset(&m_page);
	zassert_ok(page_run(&id3, 2));
	zassert_equal(m_page.ends, 0);

	/* At most one batch */
	page_reset(&m_page);
	zassert_ok(page_run(NULL, 100));
	zassert_equal(m_page.ends, 3);
	zassert_equal(g_fake_spool.list_max, HIO_CLOUD_SPOOL_PAGE_BATCH);
}

ZTEST(hio_cloud_spool_export, test_page_after_bound)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();
	hio_spool_id id3 = add_vec();
	hio_spool_id id4 = add_vec();

	zassert_ok(page_run(&id1, INT_MAX));
	zassert_equal(m_page.ends, 3);
	assert_page_line(0, id2);
	assert_page_line(1, id3);
	assert_page_line(2, id4);

	/* A bound that is no stored message */
	zassert_ok(hio_cloud_spool_delete(id2, WAIT));

	page_reset(&m_page);
	zassert_ok(page_run(&id2, INT_MAX));
	zassert_equal(m_page.ends, 2);
	assert_page_line(0, id3);
	assert_page_line(1, id4);
}

ZTEST(hio_cloud_spool_export, test_page_empty_and_after_max)
{
	hio_spool_id max = UINT64_MAX;
	hio_spool_id id;

	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, 0);

	id = add_vec();

	zassert_ok(page_run(&max, INT_MAX));
	zassert_equal(m_page.ends, 0);

	zassert_ok(page_run(&id, INT_MAX));
	zassert_equal(m_page.ends, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_OPEN], 0);
}

ZTEST(hio_cloud_spool_export, test_page_bad_messages_continue)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id bad = add_bad();
	hio_spool_id old;
	hio_spool_id io;
	hio_spool_id id5;

	/* Stored with the RTC not set */
	zassert_ok(fake_spool_add(VEC_FRAME, sizeof(VEC_FRAME), 946684799, &old));
	io = add_vec();
	id5 = add_vec();

	g_fake_spool.id_hook = page_id_hook;
	m_hook_id = io;
	m_hook_fails = 1;
	m_hook_err = -EIO;

	zassert_ok(page_run(NULL, INT_MAX));

	zassert_equal(m_page.ends, 5);
	assert_page_line(0, id1);
	assert_page_marker(1, bad, -EBADMSG);
	assert_page_marker(2, old, -ERANGE);
	assert_page_marker(3, io, -EIO);
	assert_page_line(4, id5);
	zassert_equal(fake_spool_stored(), 5);
}

ZTEST(hio_cloud_spool_export, test_page_efault_retried)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();
	hio_spool_id id3 = add_vec();

	g_fake_spool.id_hook = page_id_hook;
	m_hook_id = id2;
	m_hook_err = -EFAULT;

	/* One bad read of the flash: id2 opened again */
	m_hook_fails = 1;

	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, 3);
	assert_page_line(0, id1);
	assert_page_line(1, id2);
	assert_page_line(2, id3);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_OPEN], 4);

	/* Corrupt: the retry fails too */
	page_reset(&m_page);
	m_hook_fails = 2;

	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, 3);
	assert_page_line(0, id1);
	assert_page_marker(1, id2, -EFAULT);
	assert_page_line(2, id3);
	zassert_equal(m_hook_fails, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_OPEN], 8);
	zassert_true(fake_spool_has(id2));
}

/* One open per message, which its line reads twice: a page, read and pop */
ZTEST(hio_cloud_spool_export, test_export_one_open_per_message)
{
	hio_spool_id ids[3];
	hio_spool_id id = 0;

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_vec();
	}

	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, 3);
	assert_page_line(2, ids[2]);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_OPEN], 3);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_MSG_READ], 6);

	zassert_ok(read_line(NULL, &id));
	zassert_equal(id, ids[0]);
	zassert_str_equal(m_out.buf, VEC_LINE);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_OPEN], 4);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_MSG_READ], 8);

	out_reset();
	zassert_ok(pop_line(&id));
	zassert_equal(id, ids[0]);
	zassert_str_equal(m_out.buf, VEC_LINE);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_OPEN], 5);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_MSG_READ], 10);

	zassert_false(fake_spool_has(ids[0]));
}

ZTEST(hio_cloud_spool_export, test_page_marker_counts)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id bad = add_bad();
	hio_spool_id id3 = add_vec();

	zassert_ok(page_run(NULL, 2));
	zassert_equal(m_page.ends, 2);
	assert_page_line(0, id1);
	assert_page_marker(1, bad, -EBADMSG);

	/* A page of the marker alone */
	page_reset(&m_page);
	zassert_ok(page_run(&id1, 1));
	zassert_equal(m_page.ends, 1);
	assert_page_marker(0, bad, -EBADMSG);

	/* The marker is a cursor */
	page_reset(&m_page);
	zassert_ok(page_run(&bad, 2));
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, id3);
}

static hio_spool_id m_end_id;

static int delete_first_end(void)
{
	return hio_cloud_spool_delete(m_end_id, WAIT);
}

/* The call of the fake spool that fails after the first message */
static enum fake_spool_fn m_end_fail_fn;
static int m_end_fail_err;

static int fail_next_first_end(void)
{
	fake_spool_fail_next(m_end_fail_fn, m_end_fail_err);

	return 0;
}

ZTEST(hio_cloud_spool_export, test_page_vanished_silent)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();
	hio_spool_id id3 = add_vec();

	/* Deleted after the listing */
	m_end_id = id2;
	m_page.first_end = delete_first_end;

	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, 2);
	assert_page_line(0, id1);
	assert_page_line(1, id3);
	zassert_false(fake_spool_has(id2));

	/* Gone at its open */
	hio_spool_id id4 = add_vec();

	page_reset(&m_page);
	m_end_fail_fn = FAKE_SPOOL_OPEN;
	m_end_fail_err = -ENOENT;
	m_page.first_end = fail_next_first_end;

	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, 2);
	assert_page_line(0, id1);
	assert_page_line(1, id4);
	zassert_true(fake_spool_has(id3));
}

/* -EFAULT of a read before any output: the message is opened again */
ZTEST(hio_cloud_spool_export, test_page_efault_read_retried)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();

	m_end_fail_fn = FAKE_SPOOL_MSG_READ;
	m_end_fail_err = -EFAULT;
	m_page.first_end = fail_next_first_end;

	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, 2);
	assert_page_line(0, id1);
	assert_page_line(1, id2);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_OPEN], 3);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_MSG_READ], 5);
}

ZTEST(hio_cloud_spool_export, test_page_list_error_after_skipped_batch)
{
	hio_spool_id id1 = add_vec();

	add_vec();
	set_sent(&id1);

	/* The batch of 1 was skipped: the next listing fails */
	g_fake_spool.id_hook = page_id_hook;
	m_hook_list_fail = 2;
	m_hook_err = -EIO;

	zassert_equal(page_run(NULL, 1), -EIO);
	zassert_equal(m_page.ends, 0);
	zassert_equal(m_hook_lists, 2);

	/* The first listing fails */
	page_reset(&m_page);
	fake_spool_fail_next(FAKE_SPOOL_LIST_AFTER, -EIO);

	zassert_equal(page_run(NULL, INT_MAX), -EIO);
	zassert_equal(m_page.ends, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_OPEN], 0);
}

ZTEST(hio_cloud_spool_export, test_page_fatal_first)
{
	add_vec();

	g_stub_serial_number = 0;
	zassert_equal(page_run(NULL, INT_MAX), -ENODEV);
	zassert_equal(m_page.ends, 0);

	g_stub_serial_number = VEC_SN;
	g_stub_claim_token = "(unset)";
	zassert_equal(page_run(NULL, INT_MAX), -EACCES);
	zassert_equal(m_page.ends, 0);
	zassert_equal(m_page.line.len, 0);
}

/* A message gone since the listing is skipped before the serial number and
 * the claim token are read: no error of the device */
ZTEST(hio_cloud_spool_export, test_page_gone_before_device_error)
{
	add_vec();

	g_stub_serial_number = 0;
	g_stub_claim_token = "(unset)";
	fake_spool_fail_next(FAKE_SPOOL_OPEN, -ENOENT);
	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, 0);
	zassert_equal(m_page.line.len, 0);
}

static int sn_zero_first_end(void)
{
	g_stub_serial_number = 0;

	return 0;
}

ZTEST(hio_cloud_spool_export, test_page_fatal_mid_page)
{
	static const int errs[] = {-EINVAL, -ENOMEM};
	hio_spool_id id1 = add_vec();

	add_vec();
	add_vec();

	m_page.first_end = sn_zero_first_end;

	zassert_equal(page_run(NULL, INT_MAX), -ENODEV);
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, id1);

	g_stub_serial_number = VEC_SN;

	for (int i = 0; i < ARRAY_SIZE(errs); i++) {
		page_reset(&m_page);
		m_end_fail_fn = FAKE_SPOOL_MSG_READ;
		m_end_fail_err = errs[i];
		m_page.first_end = fail_next_first_end;

		zassert_equal(page_run(NULL, INT_MAX), errs[i]);
		zassert_equal(m_page.ends, 1, "error %d", errs[i]);
		assert_page_line(0, id1);
	}
}

ZTEST(hio_cloud_spool_export, test_page_cb_error_fatal)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();

	add_vec();

	m_page.fail_line = 1;
	m_page.fail_ret = -EIO;

	zassert_equal(page_run(NULL, INT_MAX), -EIO);
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, id1);
	/* The line of the failed message had started */
	zassert_equal(m_page.id, id2);
	zassert_equal(fake_spool_stored(), 3);
}

static int end_error_first_end(void)
{
	return -EPIPE;
}

ZTEST(hio_cloud_spool_export, test_page_end_cb_error_stops)
{
	hio_spool_id id1 = add_vec();

	add_vec();

	m_page.first_end = end_error_first_end;

	zassert_equal(page_run(NULL, INT_MAX), -EPIPE);
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, id1);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_OPEN], 1);
}

ZTEST(hio_cloud_spool_export, test_page_time_limit)
{
	hio_spool_id id[6];

	for (int i = 0; i < ARRAY_SIZE(id); i++) {
		id[i] = add_vec();
	}

	m_page.end_sleep = K_MSEC(100);

	zassert_ok(page_run_ex(&m_page, NULL, 6, WAIT, K_MSEC(250)));
	zassert_equal(m_page.ends, 3);
	assert_page_line(2, id[2]);
}

ZTEST(hio_cloud_spool_export, test_page_clock_from_listing)
{
	hio_spool_id id[6];

	for (int i = 0; i < ARRAY_SIZE(id); i++) {
		id[i] = add_vec();
	}

	/* A long walk deep in the spool */
	g_fake_spool.id_hook = page_id_hook;
	m_hook_list_sleep = K_SECONDS(1);
	m_page.end_sleep = K_MSEC(100);

	zassert_ok(page_run_ex(&m_page, NULL, 6, WAIT, K_MSEC(250)));
	zassert_equal(m_page.ends, 3);
	assert_page_line(2, id[2]);
}

ZTEST(hio_cloud_spool_export, test_page_first_message_exempt)
{
	hio_spool_id id1 = add_vec();

	add_vec();

	zassert_ok(page_run_ex(&m_page, NULL, INT_MAX, WAIT, K_NO_WAIT));
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, id1);
}

ZTEST(hio_cloud_spool_export, test_page_exempt_until_first_line)
{
	hio_spool_id sent = add_vec();
	hio_spool_id empty = add_empty();
	hio_spool_id id3 = add_vec();

	add_vec();
	set_sent(&sent);

	zassert_ok(page_run_ex(&m_page, NULL, INT_MAX, WAIT, K_NO_WAIT));
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, id3);
	zassert_false(fake_spool_has(empty));
}

/* The page lock: test_page_serialized */
ZTEST(hio_cloud_spool_export, test_page_lock_timeout_first)
{
	add_vec();

	hold_spool_lock_start();

	zassert_equal(page_run(NULL, INT_MAX), -EAGAIN);
	zassert_equal(m_page.ends, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_OPEN], 0);

	hold_spool_lock_end();
}

/* In the first listing, after its sleep: the spool lock held 50 ms by
 * helper 1 */
static void hold_spool_lock_50ms(void)
{
	m_hold_time = K_MSEC(50);
	hold_spool_lock_begin();
}

ZTEST(hio_cloud_spool_export, test_page_lock_budget_rebased)
{
	hio_spool_id id1 = add_vec();

	g_fake_spool.id_hook = page_id_hook;
	m_hook_list_sleep = K_MSEC(300);
	m_hook_list_fn = hold_spool_lock_50ms;

	/* The wait for the lock gets its whole timeout after the listing */
	zassert_ok(page_run_ex(&m_page, NULL, INT_MAX, K_MSEC(100),
			       HIO_CLOUD_SPOOL_EXPORT_PAGE_TIME));
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, id1);

	hold_spool_lock_end();
}

ZTEST(hio_cloud_spool_export, test_page_list_without_spool_lock)
{
	hio_spool_id id1 = add_vec();

	g_fake_spool.id_hook = page_id_hook;
	m_hook_list_fn = probe_spool_lock_in_helper;

	zassert_ok(page_run(NULL, INT_MAX));
	zassert_ok(m_probe_ret, "spool lock held while listing: %d", m_probe_ret);
	assert_page_line(0, id1);
}

static int hold_lock_first_end(void)
{
	hold_spool_lock_begin();

	return 0;
}

ZTEST(hio_cloud_spool_export, test_page_lock_wait_bounded)
{
	hio_spool_id id1 = add_vec();

	add_vec();

	/* Held 2 s at most from the end of the first message */
	m_hold_time = K_SECONDS(2);
	m_page.first_end = hold_lock_first_end;

	int64_t start = k_uptime_get();

	zassert_ok(page_run_ex(&m_page, NULL, INT_MAX, HIO_CLOUD_SPOOL_CMD_LOCK_TIMEOUT,
			       K_MSEC(500)));

	int64_t elapsed = k_uptime_get() - start;

	zassert_equal(m_page.ends, 1);
	assert_page_line(0, id1);
	zassert_true(elapsed < 2000, "the page took %lld ms", elapsed);

	hold_spool_lock_end();
}

static int probe_lock_first_end(void)
{
	probe_spool_lock_in_helper();

	return 0;
}

ZTEST(hio_cloud_spool_export, test_page_lock_released_between)
{
	add_vec();
	add_vec();

	m_page.first_end = probe_lock_first_end;

	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, 2);
	zassert_ok(m_probe_ret, "spool lock held in the end callback: %d", m_probe_ret);
}

ZTEST(hio_cloud_spool_export, test_page_inflight_exported)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();
	hio_spool_id id = 0;

	set_inflight(&id2);

	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, 2);
	assert_page_line(0, id1);
	assert_page_line(1, id2);

	/* hio_cloud_spool_read() still skips it */
	zassert_equal(read_line(&id1, &id), -ENOENT);

	/* The message sent but not deleted is skipped */
	set_sent(&id1);

	page_reset(&m_page);
	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, id2);
	zassert_true(fake_spool_has(id1));
	zassert_true(fake_spool_has(id2));
}

ZTEST(hio_cloud_spool_export, test_page_inflight_empty_not_deleted)
{
	hio_spool_id empty = add_empty();
	hio_spool_id id2 = add_vec();

	set_inflight(&empty);

	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, id2);
	zassert_true(fake_spool_has(empty));
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 0);
}

ZTEST(hio_cloud_spool_export, test_page_deletes_empty)
{
	hio_spool_id empty = add_empty();
	hio_spool_id id2 = add_vec();

	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, id2);
	zassert_false(fake_spool_has(empty));
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_DELETE], 1);
}

static hio_spool_id m_saved_id;

static int save_first_end(void)
{
	return fake_spool_add(VEC_FRAME, sizeof(VEC_FRAME), VEC_STORED_AT, &m_saved_id);
}

ZTEST(hio_cloud_spool_export, test_page_new_save_next_page)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();

	m_page.first_end = save_first_end;

	/* A full batch, after which a second listing would find the new one */
	zassert_ok(page_run(NULL, 2));
	zassert_equal(m_page.ends, 2);
	assert_page_line(0, id1);
	assert_page_line(1, id2);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LIST_AFTER], 1);

	page_reset(&m_page);
	zassert_ok(page_run(&id2, INT_MAX));
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, m_saved_id);
}

ZTEST(hio_cloud_spool_export, test_page_all_skipped_empty)
{
	hio_spool_id id1 = add_vec();

	g_fake_spool.id_hook = page_id_hook;

	/* Only the message sent but not deleted */
	set_sent(&id1);

	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LIST_AFTER], 1);

	/* Only a message gone since the listing */
	set_sent(NULL);
	m_hook_lists = 0;
	g_fake_spool.calls[FAKE_SPOOL_LIST_AFTER] = 0;
	fake_spool_fail_next(FAKE_SPOOL_OPEN, -ENOENT);

	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LIST_AFTER], 1);
	zassert_true(fake_spool_has(id1));
}

ZTEST(hio_cloud_spool_export, test_page_full_batch_skipped_relists)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();

	add_vec();
	set_sent(&id1);

	zassert_ok(page_run(NULL, 1));
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, id2);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LIST_AFTER], 2);
}

static int clear_first_end(void)
{
	return hio_cloud_spool_clear(WAIT);
}

ZTEST(hio_cloud_spool_export, test_page_clear_mid_page)
{
	hio_spool_id id1 = add_vec();

	add_vec();
	add_vec();

	m_page.first_end = clear_first_end;

	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, id1);
	zassert_equal(fake_spool_stored(), 0);

	page_reset(&m_page);
	zassert_ok(page_run(&id1, INT_MAX));
	zassert_equal(m_page.ends, 0);
}

ZTEST(hio_cloud_spool_export, test_page_one_walk)
{
	for (int i = 0; i < FAKE_SPOOL_SLOTS; i++) {
		add_vec();
	}

	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, FAKE_SPOOL_SLOTS);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LIST_AFTER], 1);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_READ_AFTER], 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_PEEK], 0);
}

ZTEST(hio_cloud_spool_export, test_page_args)
{
	hio_spool_id id;

	add_vec();

	zassert_equal(page_run(NULL, 0), -EINVAL);
	zassert_equal(page_run(NULL, -1), -EINVAL);
	zassert_equal(page_run(NULL, INT_MIN), -EINVAL);
	zassert_equal(hio_cloud_spool_read_page(NULL, 1, WAIT, K_NO_WAIT, NULL, page_line_cb,
						page_end_cb, &m_page),
		      -EINVAL);
	zassert_equal(hio_cloud_spool_read_page(NULL, 1, WAIT, K_NO_WAIT, &id, NULL,
						page_end_cb, &m_page),
		      -EINVAL);
	zassert_equal(hio_cloud_spool_read_page(NULL, 1, WAIT, K_NO_WAIT, &id, page_line_cb,
						NULL, &m_page),
		      -EINVAL);
	zassert_equal(m_page.ends, 0);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LIST_AFTER], 0);
}

ZTEST(hio_cloud_spool_export, test_page_serialized)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();
	int ret = INT_MIN;

	m_page2.first_end = page2_first_end;
	m_paging = true;
	helper_start(0, page2_run, NULL);
	zassert_ok(k_sem_take(&m_page_in, K_SECONDS(1)));

	/* The identifiers of the page in helper 0 stay its own */
	zassert_equal(page_run_ex(&m_page, NULL, INT_MAX, K_MSEC(100),
				  HIO_CLOUD_SPOOL_EXPORT_PAGE_TIME),
		      -EAGAIN);
	zassert_equal(m_page.ends, 0);

	k_sem_give(&m_page_go);
	zassert_ok(helper_join(0, K_SECONDS(1), &ret));
	m_paging = false;
	zassert_ok(ret);
	zassert_equal(m_page2.ends, 2);
	zassert_equal(m_page2.end[0].id, id1);
	zassert_equal(m_page2.end[1].id, id2);

	zassert_ok(page_run(NULL, INT_MAX));
	assert_page_line(0, id1);
	assert_page_line(1, id2);
}

/* A full batch of more than one message left out: the next listing starts
 * after its last identifier */
ZTEST(hio_cloud_spool_export, test_page_relist_after_last_of_batch)
{
	hio_spool_id sent = add_vec();
	hio_spool_id empty = add_empty();
	hio_spool_id id3 = add_vec();
	hio_spool_id id4 = add_vec();

	set_sent(&sent);
	/* Left out, but stays stored */
	set_inflight(&empty);

	zassert_ok(page_run(NULL, 2));
	zassert_equal(m_page.ends, 2, "%d lines", m_page.ends);
	assert_page_line(0, id3);
	assert_page_line(1, id4);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LIST_AFTER], 2);
	zassert_true(fake_spool_has(empty));
}

/* The page clock runs from the first listing, also across a relist */
ZTEST(hio_cloud_spool_export, test_page_clock_not_restarted_by_relist)
{
	hio_spool_id sent = add_vec();
	hio_spool_id empty = add_empty();
	hio_spool_id id3 = add_vec();

	add_vec();
	set_sent(&sent);
	set_inflight(&empty);

	/* A long walk at the relist */
	g_fake_spool.id_hook = page_id_hook;
	m_hook_list_at = 2;
	m_hook_list_sleep = K_SECONDS(1);

	zassert_ok(page_run_ex(&m_page, NULL, 2, WAIT, K_MSEC(500)));
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, id3);
	zassert_equal(g_fake_spool.calls[FAKE_SPOOL_LIST_AFTER], 2);
}

/* At the open of m_hook_id, with the spool lock held by the page: helper 1
 * starts to wait for the lock, which it gets when the page releases it */
static int hold_lock_at_open_hook(enum fake_spool_fn fn, hio_spool_id id)
{
	if (fn == FAKE_SPOOL_OPEN && id == m_hook_id && !m_holding) {
		m_hold_wait = K_SECONDS(1);
		m_holding = true;
		helper_start(1, hold_spool_lock, NULL);
		k_sleep(K_MSEC(10));
	}

	return 0;
}

/* The lock busy for the message after one left out: no empty page */
ZTEST(hio_cloud_spool_export, test_page_lock_timeout_after_skip)
{
	hio_spool_id empty = add_empty();

	add_vec();
	set_inflight(&empty);

	g_fake_spool.id_hook = hold_lock_at_open_hook;
	m_hook_id = empty;

	zassert_equal(page_run_ex(&m_page, NULL, INT_MAX, K_MSEC(100), K_NO_WAIT), -EAGAIN);
	zassert_equal(m_page.ends, 0);

	hold_spool_lock_end();
}

/* The message after one left out still gets the whole lock timeout */
ZTEST(hio_cloud_spool_export, test_page_lock_wait_after_skip_full_timeout)
{
	hio_spool_id empty = add_empty();
	hio_spool_id id2 = add_vec();

	set_inflight(&empty);

	g_fake_spool.id_hook = hold_lock_at_open_hook;
	m_hook_id = empty;
	m_hold_time = K_MSEC(50);

	zassert_ok(page_run_ex(&m_page, NULL, INT_MAX, K_MSEC(500), K_NO_WAIT));
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, id2);

	hold_spool_lock_end();
}

static int positive_first_end(void)
{
	return 1;
}

/* Only a negative return of the end callback stops the page */
ZTEST(hio_cloud_spool_export, test_page_end_cb_positive_continues)
{
	hio_spool_id id1 = add_vec();
	hio_spool_id id2 = add_vec();

	m_page.first_end = positive_first_end;

	zassert_ok(page_run(NULL, INT_MAX));
	zassert_equal(m_page.ends, 2);
	assert_page_line(0, id1);
	assert_page_line(1, id2);
}

/* A read that fails after part of the line went out ends the page with its
 * error: neither the retry of -EFAULT nor the silent skip of -ENOENT */
ZTEST(hio_cloud_spool_export, test_page_error_after_output_fatal)
{
	static const int errs[] = {-EFAULT, -ENOENT};

	for (int i = 0; i < ARRAY_SIZE(errs); i++) {
		fake_spool_reset();
		g_fake_spool.size = 10;
		page_reset(&m_page);

		hio_spool_id id1 = add_vec();
		hio_spool_id id2 = add_long();

		add_vec();

		/* The second read of id2, after the two of id1 */
		g_fake_spool.late_read = 4;
		g_fake_spool.late_err = errs[i];

		zassert_equal(page_run(NULL, INT_MAX), errs[i]);
		zassert_equal(m_page.ends, 1, "error %d", errs[i]);
		assert_page_line(0, id1);
		zassert_equal(m_page.id, id2, "error %d", errs[i]);
		zassert_true(m_page.line.len > 0, "error %d", errs[i]);
		zassert_equal(g_fake_spool.calls[FAKE_SPOOL_MSG_READ], 4, "error %d", errs[i]);
		zassert_true(fake_spool_has(id2));
	}
}

/* ---- Pages: going on with the last listing ---- */

/* Listings of the pages so far */
static int lists(void)
{
	return g_fake_spool.calls[FAKE_SPOOL_LIST_AFTER];
}

/* A page of one line: its time is up after its first message */
static int page_one(const hio_spool_id *after, int count)
{
	page_reset(&m_page);

	return page_run_ex(&m_page, after, count, WAIT, K_NO_WAIT);
}

/* The page gave the whole line of @p id only */
static void assert_one_line(hio_spool_id id)
{
	zassert_equal(m_page.ends, 1, "%d lines", m_page.ends);
	assert_page_line(0, id);
}

/* Stores @p n messages of the test vector and pages the first one, which
 * lists them */
static void first_page(hio_spool_id *ids, int n)
{
	for (int i = 0; i < n; i++) {
		ids[i] = add_vec();
	}

	zassert_ok(page_one(NULL, INT_MAX));
	assert_one_line(ids[0]);
}

/* Deletes all of @p ids but the first one and stores a new message */
static hio_spool_id replace_rest(const hio_spool_id *ids, int n)
{
	for (int i = 1; i < n; i++) {
		zassert_ok(hio_cloud_spool_delete(ids[i], WAIT));
	}

	return add_vec();
}

/* Pages cut short by their time go on with the identifiers of the first
 * listing; the batch used up, the next page lists again */
ZTEST(hio_cloud_spool_export, test_page_reuse_after_time_limit)
{
	hio_spool_id ids[6];

	first_page(ids, ARRAY_SIZE(ids));

	for (int i = 1; i < ARRAY_SIZE(ids); i++) {
		zassert_ok(page_one(&ids[i - 1], INT_MAX));
		assert_one_line(ids[i]);
	}

	zassert_equal(lists(), 1);

	zassert_ok(page_one(&ids[5], INT_MAX));
	zassert_equal(m_page.ends, 0);
	zassert_equal(lists(), 2);
}

/* A page that goes on stops at its count */
ZTEST(hio_cloud_spool_export, test_page_reuse_count)
{
	hio_spool_id ids[6];

	first_page(ids, ARRAY_SIZE(ids));

	page_reset(&m_page);
	zassert_ok(page_run(&ids[0], 2));
	zassert_equal(m_page.ends, 2);
	assert_page_line(0, ids[1]);
	assert_page_line(1, ids[2]);

	page_reset(&m_page);
	zassert_ok(page_run(&ids[2], 6));
	zassert_equal(m_page.ends, 3);
	assert_page_line(0, ids[3]);
	assert_page_line(1, ids[4]);
	assert_page_line(2, ids[5]);

	zassert_equal(lists(), 1);
}

/* A message deleted since the listing is left out silently */
ZTEST(hio_cloud_spool_export, test_page_reuse_skips_gone)
{
	hio_spool_id ids[5];

	first_page(ids, ARRAY_SIZE(ids));

	zassert_ok(hio_cloud_spool_delete(ids[1], WAIT));

	zassert_ok(page_one(&ids[0], INT_MAX));
	assert_one_line(ids[2]);
	zassert_equal(lists(), 1);
}

/* The rest of a short batch all gone: the page lists again and finds the
 * message saved since, instead of taking the short batch for the end */
ZTEST(hio_cloud_spool_export, test_page_reuse_all_gone_relists)
{
	hio_spool_id ids[5];
	hio_spool_id id6;

	first_page(ids, ARRAY_SIZE(ids));
	id6 = replace_rest(ids, ARRAY_SIZE(ids));

	zassert_ok(page_one(&ids[0], INT_MAX));
	assert_one_line(id6);
	zassert_equal(lists(), 2);
}

/* One batch a page also when it goes on; a message saved since comes with the
 * next listing */
ZTEST(hio_cloud_spool_export, test_page_reuse_new_save_after_batch)
{
	hio_spool_id ids[3];
	hio_spool_id id4;

	first_page(ids, ARRAY_SIZE(ids));

	id4 = add_vec();

	page_reset(&m_page);
	zassert_ok(page_run(&ids[0], INT_MAX));
	zassert_equal(m_page.ends, 2);
	assert_page_line(0, ids[1]);
	assert_page_line(1, ids[2]);
	zassert_equal(lists(), 1);

	page_reset(&m_page);
	zassert_ok(page_run(&ids[2], INT_MAX));
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, id4);
	zassert_equal(lists(), 2);
}

/* A bound below that of the last listing: it does not hold the messages in
 * between */
ZTEST(hio_cloud_spool_export, test_page_reuse_below_bound_lists)
{
	hio_spool_id ids[5];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_vec();
	}

	zassert_ok(page_one(&ids[1], INT_MAX));
	assert_one_line(ids[2]);

	zassert_ok(page_one(&ids[0], INT_MAX));
	assert_one_line(ids[1]);
	zassert_equal(lists(), 2);
}

/* A page from the oldest message always lists */
ZTEST(hio_cloud_spool_export, test_page_null_lists)
{
	hio_spool_id ids[3];

	first_page(ids, ARRAY_SIZE(ids));

	zassert_ok(page_one(NULL, INT_MAX));
	assert_one_line(ids[0]);
	zassert_equal(lists(), 2);
}

/* A full batch skipped: the relist after its last identifier, which it
 * overwrites, is the listing the next page goes on with */
ZTEST(hio_cloud_spool_export, test_page_reuse_after_relist)
{
	hio_spool_id sent = add_vec();
	hio_spool_id empty = add_empty();
	hio_spool_id id3 = add_vec();
	hio_spool_id id4 = add_vec();

	set_sent(&sent);
	set_inflight(&empty);

	zassert_ok(page_one(NULL, 2));
	assert_one_line(id3);
	zassert_equal(lists(), 2);

	zassert_ok(page_one(&id3, 2));
	assert_one_line(id4);
	zassert_equal(lists(), 2);
}

/* The time of a page that goes on runs from its start */
ZTEST(hio_cloud_spool_export, test_page_reuse_time_from_start)
{
	hio_spool_id ids[6];

	first_page(ids, ARRAY_SIZE(ids));

	page_reset(&m_page);
	m_page.end_sleep = K_MSEC(100);
	zassert_ok(page_run_ex(&m_page, &ids[0], INT_MAX, WAIT, K_MSEC(250)));
	zassert_equal(m_page.ends, 3, "%d lines", m_page.ends);
	assert_page_line(0, ids[1]);
	assert_page_line(1, ids[2]);
	assert_page_line(2, ids[3]);
	zassert_equal(lists(), 1);
}

/* A failed listing leaves nothing to go on with */
ZTEST(hio_cloud_spool_export, test_page_list_error_drops_batch)
{
	hio_spool_id ids[5];

	first_page(ids, ARRAY_SIZE(ids));

	fake_spool_fail_next(FAKE_SPOOL_LIST_AFTER, -EIO);
	zassert_equal(page_one(NULL, INT_MAX), -EIO);
	zassert_equal(m_page.ends, 0);

	zassert_ok(page_one(&ids[0], INT_MAX));
	assert_one_line(ids[1]);
	zassert_equal(lists(), 3);
}

/* Two callers paging in turns from the same place: the listing is in the
 * device, so they differ only in their bounds */
ZTEST(hio_cloud_spool_export, test_page_reuse_two_callers)
{
	hio_spool_id ids[3];

	first_page(ids, ARRAY_SIZE(ids));

	zassert_ok(page_one(NULL, INT_MAX));
	assert_one_line(ids[0]);

	for (int i = 1; i < ARRAY_SIZE(ids); i++) {
		zassert_ok(page_one(&ids[i - 1], INT_MAX));
		assert_one_line(ids[i]);
		zassert_ok(page_one(&ids[i - 1], INT_MAX));
		assert_one_line(ids[i]);
	}

	zassert_equal(lists(), 2);
}

/* A page that ended with an error: the next one goes on after the last whole
 * line with the same listing */
ZTEST(hio_cloud_spool_export, test_page_reuse_after_page_error)
{
	hio_spool_id ids[5];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_vec();
	}

	/* An error of the line callback in the second line */
	m_page.fail_line = 1;
	m_page.fail_ret = -EIO;
	zassert_equal(page_run(NULL, INT_MAX), -EIO);
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, ids[0]);

	page_reset(&m_page);
	zassert_ok(page_run(&ids[0], INT_MAX));
	zassert_equal(m_page.ends, 4);

	for (int i = 0; i < 4; i++) {
		assert_page_line(i, ids[i + 1]);
	}

	zassert_equal(lists(), 1);

	/* An error of the device after the first line */
	page_reset(&m_page);
	m_page.first_end = sn_zero_first_end;
	zassert_equal(page_run(&ids[0], INT_MAX), -ENODEV);
	zassert_equal(m_page.ends, 1);
	assert_page_line(0, ids[1]);

	g_stub_serial_number = VEC_SN;

	page_reset(&m_page);
	zassert_ok(page_run(&ids[1], INT_MAX));
	zassert_equal(m_page.ends, 3);

	for (int i = 0; i < 3; i++) {
		assert_page_line(i, ids[i + 2]);
	}

	zassert_equal(lists(), 1);
}

/* The rest of the batch all gone and the relist fails: the error ends the
 * page, the next one lists again */
ZTEST(hio_cloud_spool_export, test_page_reuse_relist_error)
{
	hio_spool_id ids[5];
	hio_spool_id id6;

	first_page(ids, ARRAY_SIZE(ids));
	id6 = replace_rest(ids, ARRAY_SIZE(ids));

	fake_spool_fail_next(FAKE_SPOOL_LIST_AFTER, -EIO);
	zassert_equal(page_one(&ids[0], INT_MAX), -EIO);
	zassert_equal(m_page.ends, 0);
	zassert_equal(lists(), 2);

	zassert_ok(page_one(&ids[0], INT_MAX));
	assert_one_line(id6);
	zassert_equal(lists(), 3);
}

/* A page that goes on, skips the whole rest and lists: its time runs from the
 * end of that listing, as for a page that lists at its start */
ZTEST(hio_cloud_spool_export, test_page_reuse_clock_from_relist)
{
	hio_spool_id ids[5];
	hio_spool_id id6;
	hio_spool_id id7;

	first_page(ids, ARRAY_SIZE(ids));
	id6 = replace_rest(ids, ARRAY_SIZE(ids));
	id7 = add_vec();

	/* A long walk at the relist */
	g_fake_spool.id_hook = page_id_hook;
	m_hook_list_at = 1;
	m_hook_list_sleep = K_SECONDS(1);

	page_reset(&m_page);
	zassert_ok(page_run_ex(&m_page, &ids[0], INT_MAX, WAIT, K_MSEC(500)));
	zassert_equal(m_page.ends, 2, "%d lines", m_page.ends);
	assert_page_line(0, id6);
	assert_page_line(1, id7);
	zassert_equal(lists(), 2);
}

/* Two callers at different places: the listing for one is what the other goes
 * on with when it holds its place; below its bound, the other lists */
ZTEST(hio_cloud_spool_export, test_page_reuse_cursors_share_listing)
{
	hio_spool_id ids[6];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_vec();
	}

	/* A: a listing of 2 after ids[0] */
	zassert_ok(page_one(&ids[0], 2));
	assert_one_line(ids[1]);
	zassert_equal(lists(), 1);

	/* B at the last of them: a listing after ids[2] */
	zassert_ok(page_one(&ids[2], 2));
	assert_one_line(ids[3]);
	zassert_equal(lists(), 2);

	/* A below that bound */
	zassert_ok(page_one(&ids[1], INT_MAX));
	assert_one_line(ids[2]);
	zassert_equal(lists(), 3);

	/* B and A go on with the listing of A */
	zassert_ok(page_one(&ids[3], INT_MAX));
	assert_one_line(ids[4]);
	zassert_ok(page_one(&ids[2], INT_MAX));
	assert_one_line(ids[3]);
	zassert_equal(lists(), 3);
}

/* A page after the bound of the last listing itself goes on with its first
 * identifier */
ZTEST(hio_cloud_spool_export, test_page_reuse_at_bound)
{
	hio_spool_id ids[4];

	for (int i = 0; i < ARRAY_SIZE(ids); i++) {
		ids[i] = add_vec();
	}

	zassert_ok(page_one(&ids[1], INT_MAX));
	assert_one_line(ids[2]);
	zassert_equal(lists(), 1);

	zassert_ok(page_one(&ids[1], INT_MAX));
	assert_one_line(ids[2]);
	zassert_equal(lists(), 1);
}

/* The rest of the batch gone or sent and nothing after it: the page is
 * empty, the end of the spool */
ZTEST(hio_cloud_spool_export, test_page_reuse_relist_enoent)
{
	hio_spool_id ids[3];

	first_page(ids, ARRAY_SIZE(ids));
	zassert_ok(hio_cloud_spool_delete(ids[1], WAIT));
	set_sent(&ids[2]);

	zassert_ok(page_one(&ids[0], INT_MAX));
	zassert_equal(m_page.ends, 0);
	zassert_equal(lists(), 2);
}
