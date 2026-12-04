#
# Copyright (c) 2025 HARDWARIO a.s.
#
# SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
#

zephyr_library()

zephyr_library_sources(hio_cloud_cbor.c)
zephyr_library_sources(hio_cloud_config.c)
zephyr_library_sources(hio_cloud_hash.c)
zephyr_library_sources(hio_cloud_msg_data.c)
zephyr_library_sources(hio_cloud_msg.c)
zephyr_library_sources(hio_cloud_packet.c)
zephyr_library_sources(hio_cloud_process.c)
zephyr_library_sources(hio_cloud_shell.c)
zephyr_library_sources(hio_cloud_transfer.c)
zephyr_library_sources(hio_cloud_util.c)
zephyr_library_sources(hio_cloud.c)
zephyr_library_sources_ifdef(CONFIG_HIO_CLOUD_SPOOL hio_cloud_spool.c)
zephyr_library_sources_ifdef(CONFIG_HIO_CLOUD_ATCI hio_cloud_atci.c)
