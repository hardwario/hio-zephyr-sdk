#
# Copyright (c) 2026 HARDWARIO a.s.
#
# SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
#

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(test)

# The AT$SPOOL command and the `cloud spool` shell commands with the export
# functions stubbed (src/stubs.c). Kconfig of the hio_cloud subsystem is not
# enabled here (its sources are compiled manually), so the symbols they need
# are defined on the command line. The hio_atci subsystem comes from the west
# module (CONFIG_HIO_ATCI=y in prj.conf) with its iterable-section linker
# snippet; its mock backend is shared with the hio_atci tests.
add_compile_definitions(
	CONFIG_HIO_CLOUD_LOG_LEVEL=3
	CONFIG_HIO_CLOUD_ATCI=1
	CONFIG_HIO_CLOUD_ATCI_CMD_AUTH_FLAGS=0
	CONFIG_HIO_CLOUD_SPOOL=1
	CONFIG_HIO_CLOUD_TRANSFER_BUF_SIZE=16384
	CONFIG_HIO_LTE_SCAN_MAX_ENTRIES=10
	CONFIG_HIO_LTE_SCAN_MAX_CELLS=14
)

set(HIO_CLOUD_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../subsys/hio_cloud)
set(HIO_ATCI_TEST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../hio_atci/src)

include_directories(${HIO_CLOUD_DIR} ${HIO_ATCI_TEST_DIR})
target_sources(app PRIVATE
	${HIO_CLOUD_DIR}/hio_cloud_atci.c
	${HIO_CLOUD_DIR}/hio_cloud_shell.c
	${HIO_ATCI_TEST_DIR}/mock_backend.c
	src/main.c
	src/stubs.c
	src/test_shell.c
)
