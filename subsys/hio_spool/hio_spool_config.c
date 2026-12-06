/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#include "hio_spool_config.h"

/* HIO includes */
#include <hio/hio_config.h>

/* Zephyr includes */
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(hio_spool_config, CONFIG_HIO_SPOOL_LOG_LEVEL);

#define SETTINGS_PFX "spool"

#if defined(CONFIG_HIO_SPOOL_DEFAULT_ON_FULL_DROP_NEW)
#define DEFAULT_ON_FULL HIO_SPOOL_ON_FULL_DROP_NEW
#else
#define DEFAULT_ON_FULL HIO_SPOOL_ON_FULL_DROP_OLDEST
#endif

struct hio_spool_config g_hio_spool_config;
static struct hio_spool_config m_config_interim;

/* clang-format off */
static const char *m_enum_on_full_items[] = {
	[HIO_SPOOL_ON_FULL_DROP_OLDEST] = "drop-oldest",
	[HIO_SPOOL_ON_FULL_DROP_NEW] = "drop-new",
};
/* clang-format on */

static struct hio_config_item m_config_items[] = {
	HIO_CONFIG_ITEM_INT("size", m_config_interim.size, -1, 10000,
			    "maximum number of stored messages (0 = disabled, -1 = as many as fit)",
			    CONFIG_HIO_SPOOL_DEFAULT_SIZE),
	HIO_CONFIG_ITEM_ENUM("on-full", m_config_interim.on_full, m_enum_on_full_items,
			     "what to drop when the spool is full", DEFAULT_ON_FULL),
};

static int init(void)
{
	int ret;

	LOG_INF("System initialization");

	static struct hio_config config = {
		.name = SETTINGS_PFX,
		.items = m_config_items,
		.nitems = ARRAY_SIZE(m_config_items),

		.interim = &m_config_interim,
		.final = &g_hio_spool_config,
		.size = sizeof(g_hio_spool_config),
	};

	/* Loads the stored values - they are valid before the first save */
	ret = hio_config_register(&config);
	if (ret) {
		LOG_ERR("Call `hio_config_register` failed: %d", ret);
		return ret;
	}

	return 0;
}

/* Register after the config subsystem is up */
BUILD_ASSERT(CONFIG_HIO_SPOOL_INIT_PRIORITY > CONFIG_HIO_CONFIG_INIT_PRIORITY);

SYS_INIT(init, APPLICATION, CONFIG_HIO_SPOOL_INIT_PRIORITY);
