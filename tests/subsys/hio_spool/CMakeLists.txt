#
# Copyright (c) 2026 HARDWARIO a.s.
#
# SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
#

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(test)

# Kconfig of the hio_spool subsystem is not enabled here (sources are compiled
# manually), so the symbols the sources need are defined on the command line.
add_compile_definitions(
	CONFIG_HIO_SPOOL_LOG_LEVEL=4
	CONFIG_HIO_SPOOL_LITTLEFS_DIR="/lfs1/spool"
	CONFIG_HIO_SPOOL_INIT_PRIORITY=1
	CONFIG_HIO_CONFIG_INIT_PRIORITY=0
)

# The config defaults of the second configuration (kconfig_defaults), checked
# by test_config_items
if(NOT DEFINED TEST_DEFAULTS)
  set(TEST_DEFAULTS 0)
endif()
add_compile_definitions(TEST_DEFAULTS=${TEST_DEFAULTS})
if(TEST_DEFAULTS)
  add_compile_definitions(
	CONFIG_HIO_SPOOL_DEFAULT_SIZE=5
	CONFIG_HIO_SPOOL_DEFAULT_ON_FULL_DROP_NEW=1
  )
else()
  add_compile_definitions(
	CONFIG_HIO_SPOOL_DEFAULT_SIZE=10
	CONFIG_HIO_SPOOL_DEFAULT_ON_FULL_DROP_OLDEST=1
  )
endif()

set(HIO_SPOOL_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../subsys/hio_spool)

# The real spool over a real LittleFS on the flash simulator; only the RTC and
# the config registration are stubbed (src/stubs.c)
include_directories(${HIO_SPOOL_DIR})
target_sources(app PRIVATE
	${HIO_SPOOL_DIR}/hio_spool.c
	${HIO_SPOOL_DIR}/hio_spool_config.c
	${HIO_SPOOL_DIR}/hio_spool_littlefs.c
	src/stubs.c
	src/test_spool.c
)

# The front-end calls the directory scan through test_backend_scan() in
# src/test_spool.c, which counts the scans
set_source_files_properties(${HIO_SPOOL_DIR}/hio_spool.c PROPERTIES
	COMPILE_OPTIONS "-Dhio_spool_backend_scan(scan)=test_backend_scan(scan)"
)

# The backend reads the directory through test_fs_readdir() in
# src/test_spool.c, which counts the entries read, deletes through
# test_fs_unlink(), which can fail a delete, opens and stats files through
# test_fs_open() and test_fs_stat(), which count them, and reads, seeks and
# closes through test_fs_read(), test_fs_seek() and test_fs_close(), which
# can fail, and writes through test_fs_write(), which can fail
set_source_files_properties(${HIO_SPOOL_DIR}/hio_spool_littlefs.c PROPERTIES
	COMPILE_OPTIONS "-Dfs_readdir(dir,entry)=test_fs_readdir(dir,entry);-Dfs_unlink(path)=test_fs_unlink(path);-Dfs_open(zfp,name,flags)=test_fs_open(zfp,name,flags);-Dfs_stat(path,entry)=test_fs_stat(path,entry);-Dfs_read(zfp,ptr,size)=test_fs_read(zfp,ptr,size);-Dfs_seek(zfp,offset,whence)=test_fs_seek(zfp,offset,whence);-Dfs_close(zfp)=test_fs_close(zfp);-Dfs_write(zfp,ptr,size)=test_fs_write(zfp,ptr,size)"
)
