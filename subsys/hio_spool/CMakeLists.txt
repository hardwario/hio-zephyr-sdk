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

# With a trailing slash the commit record (the directory path with ".mark"
# appended) would be a file inside the spool directory, which its clear deletes
if(CONFIG_HIO_SPOOL_LITTLEFS_DIR MATCHES "/$")
  message(FATAL_ERROR "CONFIG_HIO_SPOOL_LITTLEFS_DIR must not end with a slash")
endif()

zephyr_library_sources(hio_spool_littlefs.c)
