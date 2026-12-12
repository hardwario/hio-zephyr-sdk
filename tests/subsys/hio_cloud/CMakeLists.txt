#
# Copyright (c) 2026 HARDWARIO a.s.
#
# SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
#

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(test)

# Kconfig of the hio_cloud subsystem is not enabled here (sources are compiled
# manually), so the symbols the sources need are defined on the command line.
add_compile_definitions(
	CONFIG_HIO_CLOUD_LOG_LEVEL=3
	CONFIG_HIO_CLOUD_HASH_PSA=1
	CONFIG_HIO_CLOUD_ENCODE_ZCBOR_STATES=2
	CONFIG_HIO_CLOUD_TRANSFER_BUF_SIZE=16384
	CONFIG_HIO_LTE_SCAN_MAX_ENTRIES=10
	CONFIG_HIO_LTE_SCAN_MAX_CELLS=14
)

set(HIO_CLOUD_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../subsys/hio_cloud)

# Firmware update confirmed by the init work, see src/mock_fw.c
if(NOT DEFINED TEST_FW)
  set(TEST_FW 1)
endif()
add_compile_definitions(TEST_FW=${TEST_FW})
# The config cannot be packed, see src/stubs.c
if(NOT DEFINED TEST_CONFIG_PACK_FAIL)
  set(TEST_CONFIG_PACK_FAIL 0)
endif()
add_compile_definitions(TEST_CONFIG_PACK_FAIL=${TEST_CONFIG_PACK_FAIL})
# Only hio_cloud.c: MCUboot itself is mocked (src/mock_fw.c)
set_source_files_properties(${HIO_CLOUD_DIR}/hio_cloud.c PROPERTIES COMPILE_DEFINITIONS
                            CONFIG_MCUBOOT_IMG_MANAGER=1)

# The real hio_cloud.c with a fake transport behind the backend seam
# (hio_cloud_backend_udp_lte), so sends go the real way into m_transfer_buf.
include_directories(${HIO_CLOUD_DIR})
target_sources(app PRIVATE
	${HIO_CLOUD_DIR}/hio_cloud.c
	${HIO_CLOUD_DIR}/hio_cloud_msg_data.c
	${HIO_CLOUD_DIR}/hio_cloud_cbor.c
	src/main.c
	src/fake_backend.c
	src/stubs.c
	src/mock_fw.c
	src/test_firmware.c
	src/test_poll.c
	src/test_send_data.c
	src/test_send_data_cb.c
)

# The spool of the cloud (CONFIG_HIO_CLOUD_SPOOL) over a RAM fake of the
# hio_spool library (src/fake_spool.c). The fake has size 0 unless a test sets
# it, so the suites above also run against the runtime switch.
if(NOT DEFINED TEST_SPOOL)
  set(TEST_SPOOL 0)
endif()
add_compile_definitions(TEST_SPOOL=${TEST_SPOOL})
# With TEST_SPOOL: the real hio_spool library instead of the fake, see below
if(NOT DEFINED TEST_SPOOL_LFS)
  set(TEST_SPOOL_LFS 0)
endif()
add_compile_definitions(TEST_SPOOL_LFS=${TEST_SPOOL_LFS})
if(TEST_SPOOL)
  # Default of the spool-mode item: on-failure instead of write-ahead
  if(NOT DEFINED TEST_SPOOL_ON_FAILURE)
    set(TEST_SPOOL_ON_FAILURE 0)
  endif()
  # Spool size at hio_cloud_init(), for the preload of the init work
  if(NOT DEFINED TEST_SPOOL_INIT_SIZE)
    set(TEST_SPOOL_INIT_SIZE 10)
  endif()
  add_compile_definitions(
	TEST_SPOOL_ON_FAILURE=${TEST_SPOOL_ON_FAILURE}
	TEST_SPOOL_INIT_SIZE=${TEST_SPOOL_INIT_SIZE}
	CONFIG_HIO_CLOUD_SPOOL=1
	CONFIG_HIO_CLOUD_SPOOL_SEND_TIMEOUT=300
	CONFIG_HIO_CLOUD_SPOOL_DRAIN_MAX=60
	# Short, so that a test waits it out
	CONFIG_HIO_CLOUD_SPOOL_EXPORT_HOLD_TIMEOUT=2
	# For the real hio_cloud_config.c
	CONFIG_HIO_CLOUD_DEFAULT_ADDR="192.0.2.1"
	CONFIG_HIO_CLOUD_DEFAULT_ADDR2=""
	CONFIG_HIO_CLOUD_DEFAULT_ADDR3=""
	CONFIG_HIO_CLOUD_DEFAULT_PORT_HASH=5002
	CONFIG_HIO_CLOUD_DEFAULT_PORT_DTLS=5005
	CONFIG_HIO_CLOUD_DEFAULT_FAILOVER=3
  )
  if(TEST_SPOOL_ON_FAILURE)
    add_compile_definitions(CONFIG_HIO_CLOUD_SPOOL_DEFAULT_MODE_ON_FAILURE=1)
  else()
    add_compile_definitions(CONFIG_HIO_CLOUD_SPOOL_DEFAULT_MODE_WRITE_AHEAD=1)
  endif()
  target_sources(app PRIVATE
	${HIO_CLOUD_DIR}/hio_cloud_config.c
	${HIO_CLOUD_DIR}/hio_cloud_hash.c
	${HIO_CLOUD_DIR}/hio_cloud_spool.c
  )
  if(TEST_SPOOL_LFS)
    # The real hio_spool library over LittleFS on the flash simulator
    # (extra_configs of the scenario) instead of the RAM fake; only the spool
    # suite of src/test_spool_lfs.c. The suites above run with its size 0.
    set(HIO_SPOOL_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../subsys/hio_spool)
    add_compile_definitions(
	CONFIG_HIO_SPOOL_LOG_LEVEL=3
	CONFIG_HIO_SPOOL_LITTLEFS_DIR="/lfs1/spool"
	CONFIG_HIO_SPOOL_INIT_PRIORITY=1
	CONFIG_HIO_CONFIG_INIT_PRIORITY=0
	CONFIG_HIO_SPOOL_DEFAULT_SIZE=10
	CONFIG_HIO_SPOOL_DEFAULT_ON_FULL_DROP_OLDEST=1
    )
    include_directories(${HIO_SPOOL_DIR})
    target_sources(app PRIVATE
	${HIO_SPOOL_DIR}/hio_spool.c
	${HIO_SPOOL_DIR}/hio_spool_config.c
	${HIO_SPOOL_DIR}/hio_spool_littlefs.c
	src/test_spool_lfs.c
    )
    # Counts the listings of the pages and the opens and stats of files by
    # the export, see src/test_spool_lfs.c
    target_link_options(app PUBLIC
	-Wl,--wrap=hio_spool_list_after
	-Wl,--wrap=fs_open
	-Wl,--wrap=fs_stat
    )
  else()
    target_sources(app PRIVATE
	src/fake_spool.c
	src/test_spool_cb.c
	src/test_spool_drain.c
	src/test_spool_export.c
	src/test_spool_line.c
	src/test_spool_send.c
	src/test_spool_state.c
	src/test_spool_store.c
	src/test_spool_tx.c
    )
    # Counts the hash calls of the export line, see src/test_spool_line.c
    target_link_options(app PUBLIC
	-Wl,--wrap=hio_cloud_hash_begin
	-Wl,--wrap=hio_cloud_hash_update
	-Wl,--wrap=hio_cloud_hash_finish
	-Wl,--wrap=hio_cloud_hash_abort
    )
  endif()
endif()
