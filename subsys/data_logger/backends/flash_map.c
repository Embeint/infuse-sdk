/**
 * @file
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#define DT_DRV_COMPAT embeint_data_logger_flash_map

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>

#include <infuse/data_logger/logger.h>

#include "common.h"

struct dl_flash_map_config {
	struct data_logger_common_config common;
	uint32_t physical_blocks;
	uint32_t erase_size;
	uint16_t max_block_size;
	uint8_t block_addr_shift;
	uint8_t flash_area_id;
	/* Buffer for padding short writes, only for loggers requiring full block writes */
	uint8_t *pad_buffer;
};
struct dl_flash_map_data {
	struct data_logger_common_data common;
	const struct flash_area *area;
};

static int logger_flash_map_write(const struct device *dev, uint32_t phy_block,
				  enum infuse_type data_type, const void *mem, uint16_t mem_len)
{
	const struct dl_flash_map_config *config = dev->config;
	struct dl_flash_map_data *data = dev->data;
	off_t offset = phy_block << config->block_addr_shift;

	/* Data type already encoded into the mem buffer */
	ARG_UNUSED(data_type);

	if ((config->pad_buffer != NULL) && (mem_len < config->max_block_size)) {
		/* Only pass markers are written short, pad to the block size with the
		 * erase value. Buffer use is serialised by the common lock.
		 */
		memcpy(config->pad_buffer, mem, mem_len);
		memset(config->pad_buffer + mem_len, data->common.erase_val,
		       config->max_block_size - mem_len);
		mem = config->pad_buffer;
		mem_len = config->max_block_size;
	}

	return flash_area_write(data->area, offset, mem, mem_len);
}

static int logger_flash_map_read(const struct device *dev, uint32_t phy_block,
				 uint16_t block_offset, void *mem, uint16_t mem_len)
{
	const struct dl_flash_map_config *config = dev->config;
	struct dl_flash_map_data *data = dev->data;
	off_t offset = (phy_block << config->block_addr_shift) + block_offset;

	return flash_area_read(data->area, offset, mem, mem_len);
}

static int logger_flash_map_erase(const struct device *dev, uint32_t phy_block, uint32_t num)
{
	const struct dl_flash_map_config *config = dev->config;
	struct dl_flash_map_data *data = dev->data;
	off_t offset = phy_block << config->block_addr_shift;
	size_t len = num << config->block_addr_shift;

	return flash_area_erase(data->area, offset, len);
}

static int logger_flash_map_reset(const struct device *dev, uint32_t block_hint,
				  void (*erase_progress)(uint32_t blocks_erased))
{
	const struct dl_flash_map_config *config = dev->config;
	struct dl_flash_map_data *data = dev->data;
	size_t remaining = block_hint << config->block_addr_shift;
	uint32_t chunk_size;
	size_t complete = 0;
	off_t offset = 0;
	size_t to_erase;
	int rc;

	if (config->erase_size == KB(4)) {
		/* Standard SPI-NOR size and it has more efficient 64kB erases */
		chunk_size = KB(64);
	} else {
		/* Erase block by block */
		chunk_size = config->erase_size;
	}

	/* Ensure overall erase is aligned to requirements */
	remaining = ROUND_UP(remaining, config->erase_size);

	while (remaining) {
		/* Limit potentially larger chunks to the amount requested */
		to_erase = MIN(remaining, chunk_size);

		/* Erase the chunk */
		rc = flash_area_erase(data->area, offset, to_erase);
		if (rc < 0) {
			return rc;
		}

		/* Update state */
		complete += to_erase >> config->block_addr_shift;
		offset += to_erase;
		remaining -= to_erase;

		/* Run user callback */
		if (erase_progress) {
			erase_progress(complete);
		}
	}
	return 0;
}

#ifdef CONFIG_PM_DEVICE
static int flash_map_pm_control(const struct device *dev, enum pm_device_action action)
{
	struct dl_flash_map_data *data = dev->data;
	int rc = 0;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		rc = pm_device_runtime_put(data->area->fa_dev);
		break;
	case PM_DEVICE_ACTION_RESUME:
		rc = pm_device_runtime_get(data->area->fa_dev);
		break;
	default:
		return -ENOTSUP;
	}
	return rc;
}
#endif /* CONFIG_PM_DEVICE */

/* Need to hook into this function when testing */
IF_DISABLED(CONFIG_ZTEST, (static))
int logger_flash_map_init(const struct device *dev)
{
	const struct dl_flash_map_config *config = dev->config;
	struct dl_flash_map_data *data = dev->data;
	const struct flash_parameters *params;
	int rc;

	/* Setup common data structure */
	data->common.physical_blocks = config->physical_blocks;
	data->common.pass_markers = true;
	/* Full wrap count recorded in pass markers, limited by the logical block counter */
	data->common.logical_blocks =
		config->physical_blocks * (UINT32_MAX / config->physical_blocks);
	data->common.block_size = config->max_block_size;
	data->common.erase_size = config->erase_size;
	data->common.erase_val = 0xFF;

	/* Open flash area */
	rc = flash_area_open(config->flash_area_id, &data->area);
	if (rc == 0) {
		params = flash_get_parameters(data->area->fa_dev);
		data->common.erase_val = params->erase_value;
		flash_area_close(data->area);
	} else {
		return -ENODEV;
	}

	/* Common init function */
	rc = data_logger_common_init(dev);

	/* Always want PM enabled on this device */
	pm_device_init_suspended(dev);
	(void)pm_device_runtime_enable(dev);
	return rc;
}

const struct data_logger_api data_logger_flash_map_api = {
	.write = logger_flash_map_write,
	.read = logger_flash_map_read,
	.erase = logger_flash_map_erase,
	.reset = logger_flash_map_reset,
};

#define DL_ERASE_SIZE(inst)                                                                        \
	DT_PROP_OR(DT_GPARENT(DT_INST_PROP(inst, partition)), erase_block_size, 4096)

#define DATA_LOGGER_DEFINE(inst)                                                                   \
	BUILD_ASSERT(IS_POWER_OF_TWO(DT_INST_PROP(inst, block_size)));                             \
	BUILD_ASSERT(DT_REG_SIZE(DT_INST_PROP(inst, partition)) >= 2 * DL_ERASE_SIZE(inst),        \
		     "Pass markers require at least two erase units");                             \
	BUILD_ASSERT(DT_INST_PROP(inst, block_size) >=                                             \
			     sizeof(struct data_logger_persistent_block_header) +                      \
				     DATA_LOGGER_PASS_MARKER_MAX_LEN,                                  \
		     "Block size too small for pass markers");                                     \
	BUILD_ASSERT(DL_ERASE_SIZE(inst) % DT_INST_PROP(inst, block_size) == 0,                    \
		     "Erase size must be a multiple of the block size");                           \
	COMMON_CONFIG_PRE(inst);                                                                   \
	IF_ENABLED(DT_INST_PROP(inst, full_block_write),                                           \
		   (static uint8_t pad_buffer##inst[DT_INST_PROP(inst, block_size)] __aligned(4);)) \
	static struct dl_flash_map_config config##inst = {                                         \
		.common = COMMON_CONFIG_INIT(inst, DT_INST_PROP(inst, full_block_write), false,    \
					     sizeof(uint32_t)),                                    \
		.flash_area_id = DT_PARTITION_ID(DT_INST_PROP(inst, partition)),                   \
		.physical_blocks = (DT_REG_SIZE(DT_INST_PROP(inst, partition)) /                   \
				    DT_INST_PROP(inst, block_size)),                               \
		.erase_size = DL_ERASE_SIZE(inst),                                                 \
		.max_block_size = DT_INST_PROP(inst, block_size),                                  \
		.block_addr_shift = LOG2(DT_INST_PROP(inst, block_size)),                          \
		.pad_buffer = COND_CODE_1(DT_INST_PROP(inst, full_block_write),                    \
					  (pad_buffer##inst), (NULL)),                             \
	};                                                                                         \
	static struct dl_flash_map_data data##inst;                                                \
	PM_DEVICE_DT_INST_DEFINE(inst, flash_map_pm_control);                                      \
	DEVICE_DT_INST_DEFINE(inst, logger_flash_map_init, PM_DEVICE_DT_INST_GET(inst),            \
			      &data##inst, &config##inst, POST_KERNEL, 80,                         \
			      &data_logger_flash_map_api);

#define DATA_LOGGER_DEFINE_WRAPPER(inst)                                                           \
	IF_ENABLED(DATA_LOGGER_DEPENDENCIES_MET(DT_DRV_INST(inst)), (DATA_LOGGER_DEFINE(inst)))

DT_INST_FOREACH_STATUS_OKAY(DATA_LOGGER_DEFINE_WRAPPER)
