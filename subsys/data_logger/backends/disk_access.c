/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#define DT_DRV_COMPAT embeint_data_logger_disk_access

#include <zephyr/device.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/logging/log.h>

#include <infuse/data_logger/logger.h>

#include "common.h"

struct dl_disk_access_config {
	struct data_logger_common_config common;
	const char *disk;
};
struct dl_disk_access_data {
	struct data_logger_common_data common;
	uint8_t block_buffer[CONFIG_DATA_LOGGER_DISK_ACCESS_MAX_SECTOR_SIZE] __aligned(4);
};

LOG_MODULE_REGISTER(data_logger_disk, CONFIG_DATA_LOGGER_DISK_ACCESS_LOG_LEVEL);

static int logger_disk_access_write(const struct device *dev, uint32_t phy_block,
				    enum infuse_type data_type, const void *mem, uint16_t mem_len)
{
	const struct dl_disk_access_config *config = dev->config;
	struct dl_disk_access_data *data = dev->data;

	LOG_DBG("Writing block: %08X", phy_block);

	if (mem_len < data->common.block_size) {
		/* Only pass markers are written short, pad to the sector size with the
		 * erase value. Buffer use is serialised by the common lock.
		 */
		__ASSERT(data_type == INFUSE_DATA_LOGGER_PASS_MARKER, "Not full block");
		memcpy(data->block_buffer, mem, mem_len);
		memset(data->block_buffer + mem_len, data->common.erase_val,
		       data->common.block_size - mem_len);
		mem = data->block_buffer;
	}

	return disk_access_write(config->disk, mem, phy_block, 1);
}

static int logger_disk_access_read(const struct device *dev, uint32_t phy_block,
				   uint16_t block_offset, void *mem, uint16_t mem_len)
{
	const struct dl_disk_access_config *config = dev->config;
	struct dl_disk_access_data *data = dev->data;
	bool aligned = ((uintptr_t)mem % sizeof(uint32_t)) == 0;
	const uint16_t block_size = data->common.block_size;
	uint8_t *out = mem;
	uint16_t chunk;
	int rc;

	/* Reads can span multiple blocks */
	while (mem_len) {
		chunk = MIN(mem_len, block_size - block_offset);

		LOG_DBG("Reading from logger block: %08X", phy_block);

		if (aligned && (block_offset == 0) && (chunk == block_size)) {
			/* Read directly into provided buffer */
			rc = disk_access_read(config->disk, out, phy_block, 1);
		} else {
			/* Read complete block from file */
			rc = disk_access_read(config->disk, data->block_buffer, phy_block, 1);
			/* Memcpy required data out */
			memcpy(out, data->block_buffer + block_offset, chunk);
		}
		if (rc < 0) {
			return rc;
		}
		out += chunk;
		mem_len -= chunk;
		phy_block += 1;
		block_offset = 0;
	}
	return 0;
}

static int logger_disk_access_erase(const struct device *dev, uint32_t phy_block, uint32_t num)
{
	const struct dl_disk_access_config *config = dev->config;

	return disk_access_erase(config->disk, phy_block, num, DISK_ACCESS_ERASE_PHYSICAL);
}

static int logger_disk_access_reset(const struct device *dev, uint32_t block_hint,
				    void (*erase_progress)(uint32_t blocks_erased))
{
	const uint16_t sector_chunks = CONFIG_DATA_LOGGER_DISK_ACCESS_ERASE_SECTOR_CHUNKS;
	const struct dl_disk_access_config *config = dev->config;
	struct dl_disk_access_data *data = dev->data;
	uint32_t erase_sectors = data->common.erase_size / data->common.block_size;
	uint32_t sectors_to_erase;
	uint32_t sector = 0;
	uint32_t chunk;
	int rc;

	/* Erases must cover complete erase units */
	sectors_to_erase = MIN(ROUND_UP(block_hint, erase_sectors), data->common.physical_blocks);

	while (sector < sectors_to_erase) {
		/* Erase the chunk, limited to the requested sectors */
		chunk = MIN(sector_chunks, sectors_to_erase - sector);
		rc = disk_access_erase(config->disk, sector, chunk, DISK_ACCESS_ERASE_PHYSICAL);
		if (rc < 0) {
			return rc;
		}

		/* Update state */
		sector += chunk;

		/* Run user callback */
		if (erase_progress) {
			erase_progress(sector);
		}
	}

	return 0;
}

/* Need to hook into this function when testing */
IF_DISABLED(CONFIG_ZTEST, (static))
int logger_disk_access_init(const struct device *dev)
{
	const struct dl_disk_access_config *config = dev->config;
	struct dl_disk_access_data *data = dev->data;
	uint32_t sector_count;
	uint32_t sector_size;
	uint32_t erase_blocks;
	int rc;

	rc = disk_access_ioctl(config->disk, DISK_IOCTL_CTRL_INIT, NULL);
	if (rc != 0) {
		LOG_ERR("Failed to init disk (%d)", rc);
		return rc;
	}
	rc = disk_access_ioctl(config->disk, DISK_IOCTL_GET_SECTOR_COUNT, &sector_count);
	if (rc != 0) {
		LOG_ERR("Failed to query %s (%d)", "sector count", rc);
		return rc;
	}
	rc = disk_access_ioctl(config->disk, DISK_IOCTL_GET_SECTOR_SIZE, &sector_size);
	if (rc != 0) {
		LOG_ERR("Failed to query %s (%d)", "sector size", rc);
		return rc;
	}
	if (sector_size > CONFIG_DATA_LOGGER_DISK_ACCESS_MAX_SECTOR_SIZE) {
		LOG_ERR("Insufficient block size (%d > %d)", sector_size,
			CONFIG_DATA_LOGGER_DISK_ACCESS_MAX_SECTOR_SIZE);
		return -ENOSPC;
	}
	rc = disk_access_ioctl(config->disk, DISK_IOCTL_GET_ERASE_BLOCK_SZ, &erase_blocks);
	if (rc != 0) {
		LOG_ERR("Failed to query %s (%d)", "erase block count", rc);
		return rc;
	}

	if (sector_count < 2 * erase_blocks) {
		LOG_ERR("Pass markers require at least two erase units");
		return -EINVAL;
	}
	if (sector_size <
	    sizeof(struct data_logger_persistent_block_header) + DATA_LOGGER_PASS_MARKER_MAX_LEN) {
		LOG_ERR("Sector size too small for pass markers");
		return -EINVAL;
	}
	data->common.pass_markers = true;

	/* Setup common data structure */
	data->common.physical_blocks = sector_count;
	/* Full wrap count recorded in pass markers, limited by the logical block counter */
	data->common.logical_blocks = sector_count * (UINT32_MAX / sector_count);
	data->common.block_size = sector_size;
	data->common.erase_size = erase_blocks * sector_size;
	data->common.erase_val = 0xFF;

	/* Common init function */
	return data_logger_common_init(dev);
}

const struct data_logger_api data_logger_disk_access_api = {
	.write = logger_disk_access_write,
	.read = logger_disk_access_read,
	.erase = logger_disk_access_erase,
	.reset = logger_disk_access_reset,
};

#define DATA_LOGGER_DEFINE(inst)                                                                   \
	COMMON_CONFIG_PRE(inst);                                                                   \
	static struct dl_disk_access_config config##inst = {                                       \
		.common = COMMON_CONFIG_INIT(inst, true, false, 1),                                \
		.disk = DT_PROP(DT_INST_PROP(inst, disk), disk_name),                              \
	};                                                                                         \
	static struct dl_disk_access_data data##inst;                                              \
	DEVICE_DT_INST_DEFINE(inst, logger_disk_access_init, NULL, &data##inst, &config##inst,     \
			      POST_KERNEL, 80, &data_logger_disk_access_api);

#define DATA_LOGGER_DEFINE_WRAPPER(inst)                                                           \
	IF_ENABLED(DATA_LOGGER_DEPENDENCIES_MET(DT_DRV_INST(inst)), (DATA_LOGGER_DEFINE(inst)))

DT_INST_FOREACH_STATUS_OKAY(DATA_LOGGER_DEFINE_WRAPPER)
