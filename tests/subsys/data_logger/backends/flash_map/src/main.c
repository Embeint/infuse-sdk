/**
 * @file
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <string.h>

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/flash/flash_simulator.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>

#include <infuse/data_logger/logger.h>
#include <infuse/identifiers.h>
#include <zephyr/sys/crc.h>

#define NODE DT_NODELABEL(data_logger_flash)

static uint8_t input_buffer[3 * DT_PROP(NODE, block_size)] = {0};
static uint8_t output_buffer[3 * DT_PROP(NODE, block_size)];
static uint8_t *flash_buffer;
static size_t flash_buffer_size;

int logger_flash_map_init(const struct device *dev);

/* Simulate a reboot of the logger */
static int logger_reinit(const struct device *logger)
{
	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		/* Complete any pending asynchronous release before resetting the PM state */
		zassert_equal(0, pm_device_runtime_get(logger));
		zassert_equal(0, pm_device_runtime_put(logger));
	}
	return logger_flash_map_init(logger);
}

ZTEST(data_logger_flash_map, test_init_constants)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;

	data_logger_get_state(logger, &state);
	zassert_equal(DT_PROP(NODE, block_size), state.block_size);
	zassert_not_equal(0, state.erase_unit);
	zassert_equal(sizeof(struct data_logger_persistent_block_header), state.block_overhead);
	zassert_equal(flash_buffer_size / state.block_size, state.physical_blocks);
	zassert_equal((UINT32_MAX / state.physical_blocks) * state.physical_blocks,
		      state.logical_blocks);
	zassert_equal(0, flash_buffer_size % state.erase_unit);
	zassert_equal(0, state.erase_unit % state.block_size);
	zassert_equal(DT_PROP(NODE, full_block_write), state.requires_full_block_write);
}

ZTEST(data_logger_flash_map, test_init_erased)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;

	/* Init all 0x00 */
	memset(flash_buffer, 0x00, flash_buffer_size);
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(0, state.bytes_logged);
	zassert_equal(0, state.boot_block);
	zassert_equal(0, state.current_block);
	zassert_equal(0, state.earliest_block);

	/* Init all 0xFF */
	memset(flash_buffer, 0xFF, flash_buffer_size);
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(0, state.bytes_logged);
	zassert_equal(0, state.boot_block);
	zassert_equal(0, state.current_block);
	zassert_equal(0, state.earliest_block);
	zassert_not_equal(0, state.physical_blocks);
}

ZTEST(data_logger_flash_map, test_init_erased_invalid_start)
{
	const struct device *logger = DEVICE_DT_GET(NODE);

	/* Init all 0x00, set the first byte to a valid wrap count */
	memset(flash_buffer, 0x00, flash_buffer_size);
	flash_buffer[0] = 0x04;
	zassert_equal(-EINVAL, logger_reinit(logger));
}

ZTEST(data_logger_flash_map, test_init_part_written)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;

	data_logger_get_state(logger, &state);
	zassert_not_equal(0, state.block_size);

	memset(flash_buffer, 0x00, flash_buffer_size);

	for (int i = 1; i < flash_buffer_size / state.block_size; i++) {
		memset(flash_buffer, 0x01, i * state.block_size);
		zassert_equal(0, logger_reinit(logger));
		data_logger_get_state(logger, &state);
		zassert_equal(0, state.bytes_logged);
		zassert_equal(i, state.boot_block);
		zassert_equal(i, state.current_block);
		zassert_equal(0, state.earliest_block);
	}
}

ZTEST(data_logger_flash_map, test_init_all_written)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;

	/* Init all 0x01 */
	memset(flash_buffer, 0x01, flash_buffer_size);
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(0x01 * state.physical_blocks, state.current_block);
	zassert_equal(0, state.earliest_block);
	zassert_not_equal(0, state.physical_blocks);

	/* Init all 0x20 */
	memset(flash_buffer, 0x20, flash_buffer_size);
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(0x20 * state.physical_blocks, state.current_block);
	zassert_equal(0x1F * state.physical_blocks, state.earliest_block);
	zassert_not_equal(0, state.physical_blocks);
}

ZTEST(data_logger_flash_map, test_init_all_written_with_start_erase)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;
	uint16_t blocks_in_erase;

	data_logger_get_state(logger, &state);
	zassert_not_equal(0, state.block_size);
	blocks_in_erase = state.erase_unit / state.block_size;

	/* Init all 0x04, pre-erase next block */
	memset(flash_buffer, 0x04, flash_buffer_size);
	memset(flash_buffer, 0x00, state.erase_unit);
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(0x04 * state.physical_blocks, state.current_block);
	zassert_equal(0x03 * state.physical_blocks + blocks_in_erase, state.earliest_block);

	/* Start writing next blocks */
	for (int i = 1; i <= blocks_in_erase; i++) {
		memset(flash_buffer, 0x05, state.block_size * i);
		zassert_equal(0, logger_reinit(logger));
		data_logger_get_state(logger, &state);
		zassert_equal(0x04 * state.physical_blocks + i, state.current_block);
		zassert_equal(0x03 * state.physical_blocks + blocks_in_erase, state.earliest_block);
	}
}

ZTEST(data_logger_flash_map, test_init_all_written_with_end_erase)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	uint8_t *flash_buffer_end = flash_buffer + flash_buffer_size;
	struct data_logger_state state;
	uint16_t blocks_in_erase;

	data_logger_get_state(logger, &state);
	zassert_not_equal(0, state.block_size);
	blocks_in_erase = state.erase_unit / state.block_size;

	/* Init all 0x04, pre-erase last block */
	memset(flash_buffer, 0x04, flash_buffer_size);
	memset(flash_buffer_end - state.erase_unit, 0x00, state.erase_unit);
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(0x04 * state.physical_blocks - blocks_in_erase, state.current_block);
	zassert_equal(0x03 * state.physical_blocks, state.earliest_block);

	/* Start writing next blocks */
	for (int i = 1; i <= blocks_in_erase; i++) {
		memset(flash_buffer_end - state.erase_unit, 0x04, state.block_size * i);
		zassert_equal(0, logger_reinit(logger));
		data_logger_get_state(logger, &state);
		zassert_equal(0x04 * state.physical_blocks - blocks_in_erase + i,
			      state.current_block);
		zassert_equal(0x03 * state.physical_blocks, state.earliest_block);
	}
}

ZTEST(data_logger_flash_map, test_init_all_written_with_mid_erase)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;
	uint32_t half_flash = flash_buffer_size / 2;
	uint16_t blocks_in_erase;

	data_logger_get_state(logger, &state);
	zassert_not_equal(0, state.block_size);
	blocks_in_erase = state.erase_unit / state.block_size;

	/* Init first half to 0x03, second half to 0x02 */
	memset(flash_buffer, 0x03, half_flash);
	memset(flash_buffer + half_flash, 0x04, half_flash);

	/* Erase to the midpoint */
	memset(flash_buffer + half_flash - state.erase_unit, 0x00, state.erase_unit);

	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(0x02 * state.physical_blocks + (state.physical_blocks / 2) - blocks_in_erase,
		      state.current_block);
	zassert_equal(0x01 * state.physical_blocks + (state.physical_blocks / 2),
		      state.earliest_block);

	/* Init first half to 0x03, second half to 0x02 */
	memset(flash_buffer, 0x03, half_flash);
	memset(flash_buffer + half_flash, 0x04, half_flash);

	/* Erase from the midpoint */
	memset(flash_buffer + half_flash, 0x00, state.erase_unit);

	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(0x02 * state.physical_blocks + (state.physical_blocks / 2),
		      state.current_block);
	zassert_equal(0x01 * state.physical_blocks + (state.physical_blocks / 2) + blocks_in_erase,
		      state.earliest_block);
}

static uint8_t hdr_wrap(uint32_t wrap)
{
	return ((wrap - 1) % 254) + 1;
}

static uint32_t erase_blocks(void)
{
	struct data_logger_state state;

	data_logger_get_state(DEVICE_DT_GET(NODE), &state);
	return state.erase_unit / state.block_size;
}

/* Logical block is a pass marker location */
static bool marker_location(uint32_t logical_block)
{
	uint32_t phy = logical_block % (flash_buffer_size / DT_PROP(NODE, block_size));

	return ((phy == 0) || (phy == erase_blocks()));
}

/* Current block after a number of writes starting at a given block */
static uint32_t blocks_after_writes(uint32_t start, uint32_t writes)
{
	uint32_t block = start;

	for (int i = 0; i < writes; i++) {
		block += marker_location(block) ? 2 : 1;
	}
	return block;
}

/* Place a pass marker in flash, with optional extra payload from a future version */
static void place_marker_ext(uint32_t phy_block, uint32_t wrap, uint32_t generation,
			     uint16_t extra)
{
	uint16_t block_size = DT_PROP(NODE, block_size);
	uint8_t *block = flash_buffer + (phy_block * block_size);
	struct data_logger_persistent_block_header *header = (void *)block;
	struct data_logger_pass_marker *marker = (void *)(block + sizeof(*header));
	uint8_t *raw = (uint8_t *)marker;
	uint32_t crc;

	memset(block, 0xFF, block_size);
	header->block_wrap = hdr_wrap(wrap);
	header->block_type = INFUSE_DATA_LOGGER_PASS_MARKER;
	marker->length = sizeof(*marker) + extra;
	marker->version = DATA_LOGGER_PASS_MARKER_VERSION;
	marker->reserved = 0;
	marker->wrap = wrap;
	marker->generation = generation;
	marker->device_id = infuse_device_id();
	marker->physical_blocks = flash_buffer_size / block_size;
	marker->erase_size = erase_blocks() * block_size;
	marker->block_size = block_size;
	marker->reserved2 = 0;
	/* Future fields sit before the CRC */
	memset(raw + offsetof(struct data_logger_pass_marker, crc), 0xA5, extra);
	crc = crc32_ieee(raw, marker->length - sizeof(crc));
	memcpy(raw + marker->length - sizeof(crc), &crc, sizeof(crc));
}

static void place_marker(uint32_t phy_block, uint32_t wrap, uint32_t generation)
{
	place_marker_ext(phy_block, wrap, generation, 0);
}

/* Flash contents after the logger has completed a pass with a given wrap count */
static void fill_wrap(uint32_t wrap, uint32_t generation)
{
	memset(flash_buffer, hdr_wrap(wrap), flash_buffer_size);
	place_marker(0, wrap, generation);
	place_marker(erase_blocks(), wrap, generation);
}

ZTEST(data_logger_flash_map, test_write_errors)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;

	/* Init full */
	data_logger_get_state(logger, &state);
	fill_wrap(state.logical_blocks / state.physical_blocks, 0x1234);
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(state.logical_blocks, state.current_block);

	zassert_equal(-EINVAL,
		      data_logger_block_write(logger, 0x10, input_buffer, state.block_size + 1));
	zassert_equal(-ENOMEM,
		      data_logger_block_write(logger, 0x10, input_buffer, state.block_size));
}

ZTEST(data_logger_flash_map, test_read_errors)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;

	/* Init part full */
	memset(flash_buffer, 0x04, flash_buffer_size);
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);

	/* Start of logger */
	zassert_equal(-ENOENT,
		      data_logger_block_read(logger, 0, 0, output_buffer, state.block_size));
	/* Just before start of data */
	zassert_equal(-ENOENT, data_logger_block_read(logger, 0x03 * state.physical_blocks - 1, 0,
						      output_buffer, state.block_size));
	/* Just after end of data */
	zassert_equal(-ENOENT, data_logger_block_read(logger, 0x04 * state.physical_blocks, 0,
						      output_buffer, state.block_size));
	/* Reading from valid data into invalid data */
	zassert_equal(-ENOENT, data_logger_block_read(logger, 0x05 * state.physical_blocks - 1, 0,
						      output_buffer, 2 * state.block_size));
	/* Invalid block offset */
	zassert_equal(-ENOENT,
		      data_logger_block_read(logger, 0x03 * state.physical_blocks, state.block_size,
					     output_buffer, state.block_size));
}

ZTEST(data_logger_flash_map, test_read_wrap)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;
	uint16_t block_size = DT_PROP(NODE, block_size);
	uint16_t block_short = block_size - 12;

	/* Init half 0x02, half 0x01 */
	memset(flash_buffer, 0x01, flash_buffer_size);
	memset(flash_buffer, 0x02, flash_buffer_size / 2);
	flash_buffer[block_size + 1] = 0xAA;
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(3 * state.physical_blocks / 2, state.current_block);
	zassert_equal(state.physical_blocks / 2, state.earliest_block);

	/* Read across block boundary */
	zassert_equal(0, data_logger_block_read(logger, state.physical_blocks, 200, output_buffer,
						state.block_size));
	memset(input_buffer, 0x02, state.block_size);
	input_buffer[state.block_size - 200 + 1] = 0xAA;
	zassert_mem_equal(input_buffer, output_buffer, state.block_size);

	/* Read across wrap around boundary */
	zassert_equal(0, data_logger_block_read(logger, state.physical_blocks - 1, 0, output_buffer,
						2 * state.block_size));
	memset(input_buffer, 0x01, state.block_size);
	memset(input_buffer + state.block_size, 0x02, state.block_size);
	zassert_mem_equal(input_buffer, output_buffer, 2 * state.block_size);

	/* Read across wrap around boundary multiple trailing blocks */
	zassert_equal(0, data_logger_block_read(logger, state.physical_blocks - 1, 0, output_buffer,
						3 * state.block_size));
	memset(input_buffer, 0x01, state.block_size);
	memset(input_buffer + state.block_size, 0x02, 2 * state.block_size);
	input_buffer[(2 * state.block_size) + 1] = 0xAA;
	zassert_mem_equal(input_buffer, output_buffer, 3 * state.block_size);

	/* Read across wrap around boundary with offset */
	zassert_equal(0, data_logger_block_read(logger, state.physical_blocks - 1, block_short,
						output_buffer, 20));
	memset(input_buffer, 0x01, state.block_size - block_short);
	memset(input_buffer + state.block_size - block_short, 0x02,
	       20 - (state.block_size - block_short));
	zassert_mem_equal(input_buffer, output_buffer, 20);
}

static void test_sequence(bool reinit)
{
	const struct flash_parameters *params =
		flash_get_parameters(DEVICE_DT_GET(DT_NODELABEL(sim_flash)));
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_persistent_block_header *header = (void *)output_buffer;
	struct data_logger_state state;
	uint32_t block;
	uint8_t type;

	/* Init to erase value */
	memset(flash_buffer, params->erase_value, flash_buffer_size);
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(0, state.boot_block);

	for (int i = 0; state.current_block < 254 * state.physical_blocks; i++) {
		/* Predicatable block data per page */
		type = (i % 10) + 1;
		memset(input_buffer, i, sizeof(input_buffer));
		/* Write block to logger */
		block = state.current_block;
		zassert_equal(
			0, data_logger_block_write(logger, type, input_buffer, state.block_size));
		if (marker_location(block)) {
			/* Pass marker precedes the block */
			block += 1;
		}
		data_logger_get_state(logger, &state);
		zassert_equal(block + 1, state.current_block);
		/* Read block back from logger and check against input */
		zassert_equal(
			0, data_logger_block_read(logger, block, 0, output_buffer, state.block_size));
		zassert_equal(type, header->block_type);
		zassert_equal((block / state.physical_blocks) + 1, header->block_wrap);
		zassert_mem_equal(input_buffer + sizeof(*header), output_buffer + sizeof(*header),
				  sizeof(*header));

		/* Reinit logger and validate state not lost */
		if (reinit) {
			zassert_equal(0, logger_reinit(logger));
			data_logger_get_state(logger, &state);
			zassert_equal(block + 1, state.boot_block);
			zassert_equal(block + 1, state.current_block);
		}
	}
}

ZTEST(data_logger_flash_map, test_standard_operation)
{
	/* Test without rebooting each write */
	test_sequence(false);
	/* Test with rebooting each write */
	test_sequence(true);
}

static int erase_progress_calls;

static void erase_progress(uint32_t blocks_erased)
{
	erase_progress_calls += 1;
}

static void test_erase_blocks(uint32_t logged_blocks, bool erase_all)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	uint16_t block_size = DT_PROP(NODE, block_size);
	struct data_logger_state state;
	uint8_t type = 3;
	int rc;

	erase_progress_calls = 0;

	/* Init to erase value */
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);

	/* Write requested blocks */
	for (int i = 0; i < logged_blocks; i++) {
		zassert_equal(
			0, data_logger_block_write(logger, type, input_buffer, state.block_size));
	}

	/* Erase the logger */
	rc = data_logger_erase(logger, erase_all, erase_progress);
	zassert_equal(0, rc);

	/* Expected number of callbacks */
	zassert_true(erase_progress_calls > 0);

	/* Blocks should be reset, not the bytes logged count */
	data_logger_get_state(logger, &state);
	zassert_equal(0, state.boot_block);
	zassert_equal(0, state.current_block);
	zassert_equal(logged_blocks * block_size, state.bytes_logged);

	/* Re-initialise the logger, no data should exist */
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(0, state.boot_block);
	zassert_equal(0, state.current_block);
}

ZTEST(data_logger_flash_map, test_erase)
{
	/* Test erasing all data */
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;

	data_logger_get_state(logger, &state);

	/* Erasing entire flash space */
	test_erase_blocks(5, true);
	test_erase_blocks(state.physical_blocks / 2, true);
	test_erase_blocks(3 * state.physical_blocks / 2, true);

	/* Erasing only logged data */
	test_erase_blocks(5, false);
	test_erase_blocks(state.physical_blocks / 2, false);
	test_erase_blocks(3 * state.physical_blocks / 2, false);

	/* Progress callback is optional */
	zassert_equal(0, data_logger_block_write(logger, 3, input_buffer, state.block_size));
	zassert_equal(0, data_logger_erase(logger, true, NULL));
	data_logger_get_state(logger, &state);
	zassert_equal(0, state.current_block);
}

ZTEST(data_logger_flash_map, test_erase_exclusion)
{
	/* Test read/write while erasing */
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;

	data_logger_get_state(logger, &state);
	zassert_equal(0, state.current_block);

	/* Write some blocks to start */
	for (int i = 0; i < 3; i++) {
		zassert_equal(0,
			      data_logger_block_write(logger, 1, input_buffer, state.block_size));
	}
	/* Nothing actually written */
	data_logger_get_state(logger, &state);
	zassert_equal(blocks_after_writes(0, 3), state.current_block);

	data_logger_set_erase_state(logger, true);

	/* Try to write some blocks */
	zassert_equal(0, data_logger_block_write(logger, 1, input_buffer, state.block_size));
	zassert_equal(0, data_logger_block_write(logger, 1, input_buffer, state.block_size));
	zassert_equal(0, data_logger_block_write(logger, 1, input_buffer, state.block_size));

	/* Extra blocks not actually written */
	data_logger_get_state(logger, &state);
	zassert_equal(blocks_after_writes(0, 3), state.current_block);

	/* Reading returns errors */
	zassert_equal(-EBUSY,
		      data_logger_block_read(logger, 0, 0, output_buffer, state.block_size));
	zassert_equal(-EBUSY,
		      data_logger_block_read(logger, 1, 0, output_buffer, state.block_size));

	/* Clear the erasing state*/
	data_logger_set_erase_state(logger, false);

	/* Reading works again */
	zassert_equal(0, data_logger_block_read(logger, 0, 0, output_buffer, state.block_size));
	zassert_equal(0, data_logger_block_read(logger, 1, 0, output_buffer, state.block_size));

	/* So does writing (not actually reset because we simulated the flag) */
	zassert_equal(0, data_logger_block_write(logger, 1, input_buffer, state.block_size));
	data_logger_get_state(logger, &state);
	zassert_equal(blocks_after_writes(0, 4), state.current_block);
}

ZTEST(data_logger_flash_map, test_pm)
{
	const struct device *sim_flash = DEVICE_DT_GET(DT_NODELABEL(sim_flash));
	const struct device *logger = DEVICE_DT_GET(NODE);
	enum pm_device_state state;

	if (!IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		ztest_test_skip();
		return;
	}

	/* Suspended by default */
	zassert_equal(0, pm_device_state_get(logger, &state));
	zassert_equal(PM_DEVICE_STATE_SUSPENDED, state);
	zassert_equal(0, pm_device_state_get(sim_flash, &state));
	zassert_equal(PM_DEVICE_STATE_SUSPENDED, state);

	/* Logger PM control defers to */
	zassert_equal(0, pm_device_runtime_get(logger));
	zassert_equal(0, pm_device_state_get(sim_flash, &state));
	zassert_equal(PM_DEVICE_STATE_ACTIVE, state);
	zassert_equal(0, pm_device_runtime_put(logger));
	zassert_equal(0, pm_device_state_get(sim_flash, &state));
	zassert_equal(PM_DEVICE_STATE_SUSPENDED, state);
}

/* Validate the pass marker at a logical block, returning the logger generation */
static uint32_t validate_marker(uint32_t logical_block)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_persistent_block_header *header = (void *)output_buffer;
	struct data_logger_pass_marker *marker = (void *)(output_buffer + sizeof(*header));
	struct data_logger_state state;
	uint32_t wrap;

	data_logger_get_state(logger, &state);
	wrap = (logical_block / state.physical_blocks) + 1;

	zassert_true(marker_location(logical_block));
	zassert_equal(0, data_logger_block_read(logger, logical_block, 0, output_buffer,
						sizeof(*header) + sizeof(*marker)));
	zassert_equal(INFUSE_DATA_LOGGER_PASS_MARKER, header->block_type);
	zassert_equal(hdr_wrap(wrap), header->block_wrap);
	zassert_equal(sizeof(*marker), marker->length);
	zassert_equal(DATA_LOGGER_PASS_MARKER_VERSION, marker->version);
	zassert_equal(0, marker->reserved);
	zassert_equal(wrap, marker->wrap);
	zassert_equal(infuse_device_id(), marker->device_id);
	zassert_equal(state.physical_blocks, marker->physical_blocks);
	zassert_equal(state.erase_unit, marker->erase_size);
	zassert_equal(state.block_size, marker->block_size);
	zassert_equal(0, marker->reserved2);
	zassert_equal(crc32_ieee((void *)marker, offsetof(struct data_logger_pass_marker, crc)),
		      marker->crc);
	return marker->generation;
}

/* Write a block, validating any pass marker, returning the logical block written */
static uint32_t write_block(uint8_t type, uint32_t *generation)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;
	uint32_t block;

	data_logger_get_state(logger, &state);
	block = state.current_block;
	memset(input_buffer, block, sizeof(input_buffer));
	zassert_equal(0, data_logger_block_write(logger, type, input_buffer, state.block_size));
	if (marker_location(block)) {
		uint32_t marker_gen = validate_marker(block);

		if (generation) {
			zassert_equal(*generation, marker_gen, "Generation changed");
		}
		block += 1;
	}
	data_logger_get_state(logger, &state);
	zassert_equal(block + 1, state.current_block);
	zassert_equal(0, data_logger_block_read(logger, block, 0, output_buffer, state.block_size));
	zassert_equal(type, output_buffer[1]);
	zassert_mem_equal(input_buffer + 2, output_buffer + 2, state.block_size - 2);
	return block;
}

/* Generation from the first marker written by the logger */
static uint32_t write_until_marker(void)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;
	uint32_t block;

	data_logger_get_state(logger, &state);
	while (!marker_location(state.current_block)) {
		(void)write_block(1, NULL);
		data_logger_get_state(logger, &state);
	}
	block = state.current_block;
	(void)write_block(1, NULL);
	return validate_marker(block);
}

ZTEST(data_logger_flash_map, test_markers_operation)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;
	uint32_t block, generation, generation_new;

	/* Erased logger */
	memset(flash_buffer, 0xFF, flash_buffer_size);
	zassert_equal(0, logger_reinit(logger));

	/* First block is preceded by a marker */
	generation = write_until_marker();
	data_logger_get_state(logger, &state);
	zassert_equal(2, state.current_block);

	/* Three passes, rebooting after each write */
	while (state.current_block < 3 * state.physical_blocks) {
		block = write_block(2, &generation);

		/* State and generation restored after reboot */
		zassert_equal(0, logger_reinit(logger));
		data_logger_get_state(logger, &state);
		zassert_equal(block + 1, state.current_block);
	}

	/* Erasing the logger changes the generation */
	zassert_equal(0, data_logger_erase(logger, true, NULL));
	generation_new = write_until_marker();
	zassert_not_equal(generation, generation_new);
	data_logger_get_state(logger, &state);
	zassert_equal(2, state.current_block);

	/* New generation is restored after reboot */
	zassert_equal(0, logger_reinit(logger));
	while (state.current_block < state.physical_blocks + 2) {
		(void)write_block(3, &generation_new);
		data_logger_get_state(logger, &state);
	}
}

ZTEST(data_logger_flash_map, test_markers_legacy_data)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	uint32_t half_flash = flash_buffer_size / 2;
	struct data_logger_state state;
	uint32_t eb = erase_blocks();
	uint32_t phys, generation;

	data_logger_get_state(logger, &state);
	phys = state.physical_blocks;

	/* First pass written past the second marker location without markers */
	memset(flash_buffer, 0xFF, flash_buffer_size);
	memset(flash_buffer, 0x01, (eb + 1) * state.block_size);
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(eb + 1, state.current_block);
	zassert_equal(0, state.earliest_block);

	/* No markers written until the next pass */
	while (state.current_block < phys) {
		(void)write_block(1, NULL);
		data_logger_get_state(logger, &state);
	}
	generation = write_until_marker();
	data_logger_get_state(logger, &state);
	zassert_equal(phys + 2, state.current_block);

	/* State and generation restored after reboot */
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(phys + 2, state.current_block);
	zassert_equal(eb, state.earliest_block);
	while (state.current_block < 2 * phys + 2) {
		(void)write_block(2, &generation);
		data_logger_get_state(logger, &state);
	}

	/* First pass written before the second marker location without markers */
	memset(flash_buffer, 0xFF, flash_buffer_size);
	memset(flash_buffer, 0x01, state.block_size);
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(1, state.current_block);

	/* Marker written at the second location in the first pass */
	generation = write_until_marker();
	data_logger_get_state(logger, &state);
	zassert_equal(eb + 2, state.current_block);

	/* State and generation restored from the second marker after reboot */
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(eb + 2, state.current_block);
	while (state.current_block < phys + 2) {
		(void)write_block(3, &generation);
		data_logger_get_state(logger, &state);
	}

	/* Several passes written without markers, half way through a pass */
	memset(flash_buffer, 0x03, flash_buffer_size);
	memset(flash_buffer, 0x04, half_flash);
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(3 * phys + (phys / 2), state.current_block);
	zassert_equal(2 * phys + (phys / 2), state.earliest_block);

	/* Markers written from the next pass */
	while (state.current_block < 4 * phys) {
		(void)write_block(4, NULL);
		data_logger_get_state(logger, &state);
	}
	generation = write_until_marker();
	data_logger_get_state(logger, &state);
	zassert_equal(4 * phys + 2, state.current_block);
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(4 * phys + 2, state.current_block);
	zassert_equal(3 * phys + eb, state.earliest_block);
	(void)write_block(5, &generation);
}

ZTEST(data_logger_flash_map, test_markers_init)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	uint32_t test_wraps[] = {
		1, 2, 100, 253,
		254, 255, 300, 508, 509, 1000, 65535, 70000,
	};
	uint32_t half_flash = flash_buffer_size / 2;
	struct data_logger_state state;
	uint32_t eb = erase_blocks();
	uint32_t generation;
	uint32_t phys, w;

	data_logger_get_state(logger, &state);
	phys = state.physical_blocks;
	zassert_true(2 * eb <= phys / 2, "Test assumes markers in the first half");

	for (int i = 0; i < ARRAY_SIZE(test_wraps); i++) {
		w = test_wraps[i];
		generation = 0x1000 + i;

		/* All blocks written with the same wrap */
		fill_wrap(w, generation);
		zassert_equal(0, logger_reinit(logger));
		data_logger_get_state(logger, &state);
		zassert_equal(w * phys, state.current_block, "wrap %u", w);
		zassert_equal((w - 1) * phys, state.earliest_block, "wrap %u", w);

		/* Power lost after erasing the first erase unit, before the next marker */
		fill_wrap(w, generation);
		memset(flash_buffer, 0xFF, eb * state.block_size);
		zassert_equal(0, logger_reinit(logger));
		data_logger_get_state(logger, &state);
		zassert_equal(w * phys, state.current_block, "wrap %u", w);
		zassert_equal((w - 1) * phys + eb, state.earliest_block, "wrap %u", w);
		/* Generation restored from the second marker */
		(void)write_block(1, &generation);

		/* First erase unit of the next pass written */
		fill_wrap(w, generation);
		memset(flash_buffer, hdr_wrap(w + 1), eb * state.block_size);
		place_marker(0, w + 1, generation);
		zassert_equal(0, logger_reinit(logger));
		data_logger_get_state(logger, &state);
		zassert_equal(w * phys + eb, state.current_block, "wrap %u", w);
		zassert_equal((w - 1) * phys + eb, state.earliest_block, "wrap %u", w);

		/* Half way through the next pass */
		fill_wrap(w, generation);
		memset(flash_buffer, hdr_wrap(w + 1), half_flash);
		place_marker(0, w + 1, generation);
		place_marker(eb, w + 1, generation);
		zassert_equal(0, logger_reinit(logger));
		data_logger_get_state(logger, &state);
		zassert_equal(w * phys + (phys / 2), state.current_block, "wrap %u", w);
		zassert_equal((w - 1) * phys + (phys / 2), state.earliest_block, "wrap %u", w);
		(void)write_block(1, &generation);
	}
}

ZTEST(data_logger_flash_map, test_markers_format)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_pass_marker *marker;
	struct data_logger_state state;
	uint32_t generation = 0xABCD;
	uint32_t eb = erase_blocks();
	uint32_t w = 100;

	data_logger_get_state(logger, &state);

	/* Marker from a future version with additional fields */
	fill_wrap(w, generation);
	place_marker_ext(0, w, generation, 16);
	place_marker_ext(eb, w, generation, 16);
	zassert_equal(0, logger_reinit(logger));
	(void)write_block(1, &generation);

	/* Markers longer than supported are ignored, new generation generated */
	fill_wrap(w, generation);
	place_marker_ext(0, w, generation, 64);
	place_marker_ext(eb, w, generation, 64);
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(w * state.physical_blocks, state.current_block);
	zassert_not_equal(generation, write_until_marker());

	/* Corrupted CRC on one marker, other marker used */
	fill_wrap(w, generation);
	marker = (void *)(flash_buffer + sizeof(struct data_logger_persistent_block_header));
	marker->crc ^= 0x01;
	zassert_equal(0, logger_reinit(logger));
	(void)write_block(1, &generation);

	/* Incompatible version */
	fill_wrap(w, generation);
	for (int i = 0; i < 2; i++) {
		marker = (void *)(flash_buffer + (i * eb * state.block_size) +
				  sizeof(struct data_logger_persistent_block_header));
		marker->version += 1;
	}
	zassert_equal(0, logger_reinit(logger));
	zassert_not_equal(generation, write_until_marker());

	/* Geometry mismatch */
	fill_wrap(w, generation);
	for (int i = 0; i < 2; i++) {
		marker = (void *)(flash_buffer + (i * eb * state.block_size) +
				  sizeof(struct data_logger_persistent_block_header));
		marker->physical_blocks += 1;
		marker->crc = crc32_ieee((void *)marker,
					 offsetof(struct data_logger_pass_marker, crc));
	}
	zassert_equal(0, logger_reinit(logger));
	zassert_not_equal(generation, write_until_marker());
}

ZTEST(data_logger_flash_map, test_markers_legacy_full)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;
	uint32_t start;

	/* Logger that was full under the 254 wrap limit can continue */
	memset(flash_buffer, 0xFE, flash_buffer_size);
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	start = 254 * state.physical_blocks;
	zassert_equal(start, state.current_block);

	/* Marker written before the first block of the next pass */
	zassert_equal(start + 1, write_block(0x10, NULL));
	data_logger_get_state(logger, &state);
	zassert_equal(state.block_size, state.bytes_logged);

	/* State recovered after reboot */
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(start + 2, state.current_block);
	zassert_equal(start - state.physical_blocks + erase_blocks(), state.earliest_block);
}

ZTEST(data_logger_flash_map, test_markers_header_rollover)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;
	uint32_t generation = 0x5555;
	uint32_t start, block;

	/* Run through wraps 253 to 257 (header wrap 3), rebooting after each write */
	fill_wrap(253, generation);
	zassert_equal(0, logger_reinit(logger));
	data_logger_get_state(logger, &state);
	start = 253 * state.physical_blocks;
	zassert_equal(start, state.current_block);

	while (state.current_block < start + 4 * state.physical_blocks) {
		block = write_block(1, &generation);
		zassert_equal(0, logger_reinit(logger));
		data_logger_get_state(logger, &state);
		zassert_equal(block + 1, state.boot_block);
		zassert_equal(block + 1, state.current_block);
	}
}

static bool test_data_init(const void *global_state)
{
	flash_buffer = flash_simulator_get_memory(DEVICE_DT_GET(DT_NODELABEL(sim_flash)),
						  &flash_buffer_size);
	/* Limit to the logger partition */
	flash_buffer += DT_REG_ADDR(DT_NODELABEL(data_logger_partition));
	flash_buffer_size = DT_REG_SIZE(DT_NODELABEL(data_logger_partition));
	return true;
}

static void after_fn(void *unused)
{
	/* Small delay to allow PM to release */
	k_sleep(K_MSEC(200));
}

ZTEST_SUITE(data_logger_flash_map, test_data_init, NULL, NULL, after_fn, NULL);
