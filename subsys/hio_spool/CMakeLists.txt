#
# Copyright (c) 2026 HARDWARIO a.s.
#
# SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
#

zephyr_library()

zephyr_library_sources(
	hio_spool.c
	hio_spool_config.c
)

if(NOT CONFIG_HIO_SPOOL_BACKEND_LITTLEFS)
  message(FATAL_ERROR "HIO_SPOOL has no backend: enable CONFIG_FILE_SYSTEM_LITTLEFS")
endif()

zephyr_library_sources(hio_spool_littlefs.c)
