/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#if defined(CONFIG_HIO_CLOUD_SPOOL)
#include "hio_cloud_spool.h"
#endif

/* HIO includes */
#include <hio/hio_atci.h>
#include <hio/hio_cloud.h>
#if defined(CONFIG_HIO_CLOUD_SPOOL)
#include <hio/hio_spool.h>
#include <hio/hio_tok.h>
#endif

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

/* Standard includes */
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

LOG_MODULE_REGISTER(hio_cloud_atci, CONFIG_HIO_CLOUD_LOG_LEVEL);

static int at_confighash_read(const struct hio_atci *atci)
{
	int ret;
	uint64_t saved, cloud;

	/* Get all hashes first so that a failure does not leave a partial response */
	ret = hio_cloud_get_config_hash(&saved);
	if (ret) {
		LOG_ERR("Call `hio_cloud_get_config_hash` failed: %d", ret);
		return ret;
	}

	/* Empty until the first session with the cloud */
	bool has_cloud = true;

	ret = hio_cloud_get_session_config_hash(&cloud);
	if (ret == -ENODATA) {
		has_cloud = false;
	} else if (ret) {
		LOG_ERR("Call `hio_cloud_get_session_config_hash` failed: %d", ret);
		return ret;
	}

	hio_atci_printfln(atci, "$CONFIGHASH: \"saved\",\"%016llx\"", saved);
	if (has_cloud) {
		hio_atci_printfln(atci, "$CONFIGHASH: \"cloud\",\"%016llx\"", cloud);
	} else {
		hio_atci_printfln(atci, "$CONFIGHASH: \"cloud\",\"\"");
	}

	return 0;
}

HIO_ATCI_CMD_REGISTER(confighash, "$CONFIGHASH", CONFIG_HIO_CLOUD_ATCI_CMD_AUTH_FLAGS, NULL, NULL,
		      at_confighash_read, NULL,
		      "Config hashes: saved (uploaded to the cloud) and known by the cloud.");

#if defined(CONFIG_HIO_CLOUD_SPOOL)

/* The export runs in the ATCI thread, see HIO_CLOUD_SPOOL_CMD_STACK_SIZE */
BUILD_ASSERT(CONFIG_HIO_ATCI_STACK_SIZE >= HIO_CLOUD_SPOOL_CMD_STACK_SIZE,
	     "CONFIG_HIO_ATCI_STACK_SIZE too small for AT$SPOOL (CONFIG_HIO_CLOUD_SPOOL)");

/* Ends AT$SPOOL with OK (@p ret 0) or with the error number in decimal, which
 * the ATCI core would print as a text for some errors */
static int spool_result(const struct hio_atci *atci, int ret)
{
	if (ret) {
		hio_atci_errorf(atci, "\"%d\"", ret);
	}

	return ret;
}

struct spool_line {
	const struct hio_atci *atci;
	const hio_spool_id *id;
	bool open;
};

/* The line of a message that cannot be exported now, to skip (read after it);
 * not to delete but after an error of its content */
static int spool_marker(const struct hio_atci *atci, hio_spool_id id)
{
	return hio_atci_printfln(atci, "$SPOOL: %llu,\"\"", (unsigned long long)id);
}

/* The prefix goes with the first piece, so nothing is printed before the
 * export writes the line out (the export sets the identifier before it) */
static int spool_line_cb(const char *hex, void *user_data)
{
	struct spool_line *line = user_data;

	if (!line->open) {
		line->open = true;

		return hio_atci_printf(line->atci, "$SPOOL: %llu,\"%s",
				       (unsigned long long)*line->id, hex);
	}

	return hio_atci_print(line->atci, hex);
}

/* AT$SPOOL="read"[,<id>] (@p after) and AT$SPOOL="pop" (@p pop) */
static int spool_export(const struct hio_atci *atci, const hio_spool_id *after, bool pop)
{
	hio_spool_id id = HIO_CLOUD_SPOOL_ID_NONE;
	struct spool_line line = {.atci = atci, .id = &id};
	int ret;

	if (pop) {
		ret = hio_cloud_spool_pop(&id, spool_line_cb, &line,
					  HIO_CLOUD_SPOOL_CMD_LOCK_TIMEOUT);
	} else {
		ret = hio_cloud_spool_read(after, &id, spool_line_cb, &line,
					   HIO_CLOUD_SPOOL_CMD_LOCK_TIMEOUT);
	}

	if (line.open) {
		/* Also a line cut short by an error: only a line followed by OK
		 * is whole */
		hio_atci_println(atci, "\"");
	} else if (ret && id != HIO_CLOUD_SPOOL_ID_NONE && hio_cloud_spool_msg_err(ret)) {
		spool_marker(atci, id);
	}

	/* Empty spool, nothing newer than <id> */
	if (ret == -ENOENT && id == HIO_CLOUD_SPOOL_ID_NONE) {
		return 0;
	}

	return spool_result(atci, ret);
}

/* Closes the line of a page, or writes the marker of a message that cannot
 * be exported now */
static int spool_page_end_cb(hio_spool_id id, int err, void *user_data)
{
	struct spool_line *line = user_data;

	if (!err) {
		line->open = false;

		return hio_atci_println(line->atci, "\"");
	}

	return spool_marker(line->atci, id);
}

/* AT$SPOOL="export"[,<count>[,<id>]]; not inlined, so that its frame is not
 * under the other subcommands (see HIO_CLOUD_SPOOL_CMD_STACK_SIZE) */
static __noinline int spool_page(const struct hio_atci *atci, const hio_spool_id *after,
				 int count)
{
	hio_spool_id id = HIO_CLOUD_SPOOL_ID_NONE;
	struct spool_line line = {.atci = atci, .id = &id};
	int ret;

	ret = hio_cloud_spool_read_page(after, count, HIO_CLOUD_SPOOL_CMD_LOCK_TIMEOUT,
					HIO_CLOUD_SPOOL_EXPORT_PAGE_TIME, &id, spool_line_cb,
					spool_page_end_cb, &line);

	/* A line cut short by an error; the page stops without a marker */
	if (line.open) {
		hio_atci_println(atci, "\"");
	}

	return spool_result(atci, ret);
}

static int at_spool_set(const struct hio_atci *atci, char *argv)
{
	char cmd[sizeof("delete")];
	const char *p = argv;
	hio_spool_id id;
	bool def;

	if (!(p = hio_tok_str(p, &def, cmd, sizeof(cmd))) || !def) {
		return spool_result(atci, -EINVAL);
	}

	if (!strcmp(cmd, "read")) {
		if (hio_tok_end(p)) {
			return spool_export(atci, NULL, false);
		}

		if (!hio_cloud_spool_parse_id(hio_tok_sep(p), &id)) {
			return spool_result(atci, -EINVAL);
		}

		return spool_export(atci, &id, false);
	}

	if (!strcmp(cmd, "export")) {
		const hio_spool_id *after = NULL;
		long count = INT_MAX;

		if (!hio_tok_end(p)) {
			p = hio_tok_num(hio_tok_sep(p), &def, &count);
			if (!p || !def || count < 1) {
				return spool_result(atci, -EINVAL);
			}
		}

		if (!hio_tok_end(p)) {
			if (!hio_cloud_spool_parse_id(hio_tok_sep(p), &id)) {
				return spool_result(atci, -EINVAL);
			}

			after = &id;
		}

		return spool_page(atci, after, (int)MIN(count, INT_MAX));
	}

	if (!strcmp(cmd, "pop")) {
		if (!hio_tok_end(p)) {
			return spool_result(atci, -EINVAL);
		}

		return spool_export(atci, NULL, true);
	}

	if (!strcmp(cmd, "delete")) {
		if (!hio_cloud_spool_parse_id(hio_tok_sep(p), &id)) {
			return spool_result(atci, -EINVAL);
		}

		return spool_result(atci,
				    hio_cloud_spool_delete(id, HIO_CLOUD_SPOOL_CMD_LOCK_TIMEOUT));
	}

	if (!strcmp(cmd, "clear")) {
		if (!hio_tok_end(p)) {
			return spool_result(atci, -EINVAL);
		}

		return spool_result(atci, hio_cloud_spool_clear(HIO_CLOUD_SPOOL_CMD_LOCK_TIMEOUT));
	}

	if (!strcmp(cmd, "fake")) {
		long count = 1;

		if (!hio_tok_end(p)) {
			if (!(p = hio_tok_num(hio_tok_sep(p), &def, &count)) || !def ||
			    !hio_tok_end(p)) {
				return spool_result(atci, -EINVAL);
			}
		}

		if (count < 1 || count > HIO_CLOUD_SPOOL_FAKE_MAX) {
			return spool_result(atci, -EINVAL);
		}

		return spool_result(atci,
				    hio_cloud_spool_fake(count, HIO_CLOUD_SPOOL_CMD_LOCK_TIMEOUT));
	}

	return spool_result(atci, -EINVAL);
}

static int at_spool_read(const struct hio_atci *atci)
{
	int count;
	int ret;

	ret = hio_spool_count(&count);
	if (ret) {
		LOG_ERR("Call `hio_spool_count` failed: %d", ret);
		return spool_result(atci, ret);
	}

	hio_atci_printfln(atci, "$SPOOL: %d,%d", count, hio_spool_get_size());

	return 0;
}

static int at_spool_test(const struct hio_atci *atci)
{
	hio_atci_println(atci,
			 "$SPOOL: (\"read\",\"export\",\"pop\",\"delete\",\"clear\",\"fake\")");

	return 0;
}

HIO_ATCI_CMD_REGISTER(spool, "$SPOOL", CONFIG_HIO_CLOUD_ATCI_CMD_AUTH_FLAGS, NULL, at_spool_set,
		      at_spool_read, at_spool_test,
		      "Spool of unsent messages: ?=count,size; \"read\"[,<id>], "
		      "\"export\"[,<count>[,<id>]], \"pop\", \"delete\",<id>, \"clear\", "
		      "\"fake\"[,<count>]. Upload a line without a duplicate only after the "
		      "delete of its message succeeded.");

#endif /* CONFIG_HIO_CLOUD_SPOOL */
