/*
 * Copyright (c) 2026 HARDWARIO a.s.
 *
 * SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
 */

#ifndef HIO_SUBSYS_HIO_SPOOL_LITTLEFS_H_
#define HIO_SUBSYS_HIO_SPOOL_LITTLEFS_H_

/* Zephyr includes */
#include <zephyr/devicetree.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Messages of the spool directory one metadata pair of LittleFS holds at
 * least, with blocks of `block_size` bytes. LittleFS compacts a metadata block
 * to at most half of it and 254 entries (lfs_dir_splittingcompact()); a
 * message takes 40 B there (the tag and the 24 B of its name, the tag and the
 * 8 B of its CTZ reference). A pair that outgrows it splits in two, each with
 * more than half of that, and new messages go to the last pair: 25 messages
 * with 4 KiB blocks, 127 with 64 KiB blocks.
 */
#define HIO_SPOOL_LITTLEFS_DIR_PAIR_MSGS(block_size) MAX(MIN((block_size) / 80, 254) / 2, 1)

/*
 * Blocks of LittleFS that `n` messages of one block each take, with blocks of
 * `block_size` bytes:
 * - `n` data blocks;
 * - 2: the superblock pair, which holds the root directory;
 * - 2 per metadata pair of the spool directory: one per
 *   HIO_SPOOL_LITTLEFS_DIR_PAIR_MSGS messages, plus two that may hold fewer -
 *   the first pair, which LittleFS keeps even when the oldest messages left it
 *   empty, and the next one, which the drops of the oldest messages drain.
 *
 * Exact enough while messages leave the spool oldest first; deletes in the
 * middle (hio_spool_delete()) can leave pairs emptier. A message LittleFS
 * keeps inline in the directory metadata (up to the cache size) takes no data
 * block, a message bigger than a block takes more.
 */
#define HIO_SPOOL_LITTLEFS_BLOCKS(n, block_size)                                                   \
	((n) + 2 + 2 * ((n) / HIO_SPOOL_LITTLEFS_DIR_PAIR_MSGS(block_size) + 2))

/*
 * The file system of the spool, for the build check of the default size in
 * hio_spool_littlefs.c: HIO_SPOOL_LITTLEFS_FS_SIZE (partition size [B]) and
 * HIO_SPOOL_LITTLEFS_FS_BLOCK_SIZE (block size [B]), defined only when both
 * are known at build time.
 *
 * The partition is the one of the only zephyr,fstab,littlefs node with status
 * okay; with none or several, the spool may be on any file system. Under the
 * NCS partition manager the fstab mount (littlefs_fs.c) takes the partition
 * littlefs_storage, or storage without it, whatever the `partition` property
 * says - and so does this.
 *
 * LittleFS takes the largest erase page of the partition as its block size,
 * from the flash driver at runtime. That is known at build time for SPI NOR
 * flash (jedec,spi-nor: CONFIG_SPI_NOR_FLASH_LAYOUT_PAGE_SIZE) and for flash
 * described by its erase-block-size property (soc-nv-flash, e.g. the flash
 * simulator); not for other flash devices, nor for a partition manager
 * partition in the internal flash (its device is the flash controller).
 */
#if DT_NUM_INST_STATUS_OKAY(zephyr_fstab_littlefs) == 1

#if defined(USE_PARTITION_MANAGER) && USE_PARTITION_MANAGER
#if PARTITION_EXISTS(littlefs_storage)
#define HIO_SPOOL_LITTLEFS_PM_LABEL littlefs_storage
#else
#define HIO_SPOOL_LITTLEFS_PM_LABEL storage
#endif
#define HIO_SPOOL_LITTLEFS_PART_SIZE PARTITION_SIZE(HIO_SPOOL_LITTLEFS_PM_LABEL)
#define HIO_SPOOL_LITTLEFS_FLASH     PARTITION_MTD(HIO_SPOOL_LITTLEFS_PM_LABEL)
#else
#define HIO_SPOOL_LITTLEFS_PART DT_PHANDLE(DT_INST(0, zephyr_fstab_littlefs), partition)
/* A partition of a fixed-partitions node right under the flash node */
#if DT_NODE_HAS_COMPAT(DT_PARENT(HIO_SPOOL_LITTLEFS_PART), fixed_partitions)
#define HIO_SPOOL_LITTLEFS_PART_SIZE DT_REG_SIZE(HIO_SPOOL_LITTLEFS_PART)
#define HIO_SPOOL_LITTLEFS_FLASH     DT_GPARENT(HIO_SPOOL_LITTLEFS_PART)
#endif
#endif

#if defined(HIO_SPOOL_LITTLEFS_FLASH)
#if DT_NODE_HAS_COMPAT(HIO_SPOOL_LITTLEFS_FLASH, jedec_spi_nor) &&                                 \
	defined(CONFIG_SPI_NOR_FLASH_LAYOUT_PAGE_SIZE)
#define HIO_SPOOL_LITTLEFS_FS_SIZE       HIO_SPOOL_LITTLEFS_PART_SIZE
#define HIO_SPOOL_LITTLEFS_FS_BLOCK_SIZE CONFIG_SPI_NOR_FLASH_LAYOUT_PAGE_SIZE
#elif DT_NODE_HAS_COMPAT(HIO_SPOOL_LITTLEFS_FLASH, soc_nv_flash) &&                                \
	DT_NODE_HAS_PROP(HIO_SPOOL_LITTLEFS_FLASH, erase_block_size)
#define HIO_SPOOL_LITTLEFS_FS_SIZE       HIO_SPOOL_LITTLEFS_PART_SIZE
#define HIO_SPOOL_LITTLEFS_FS_BLOCK_SIZE DT_PROP(HIO_SPOOL_LITTLEFS_FLASH, erase_block_size)
#endif
#endif

#endif /* DT_NUM_INST_STATUS_OKAY(zephyr_fstab_littlefs) == 1 */

#ifdef __cplusplus
}
#endif

#endif /* HIO_SUBSYS_HIO_SPOOL_LITTLEFS_H_ */
