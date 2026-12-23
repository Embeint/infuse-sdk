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
#include <zephyr/storage/disk_access.h>

#include <zephyr/sys/crc.h>

#include <infuse/data_logger/logger.h>
#include <infuse/identifiers.h>

#define DISK_NAME DT_PROP(DT_PROP(DT_NODELABEL(data_logger_disk_access), disk), disk_name)

#define NODE DT_NODELABEL(data_logger_disk_access)

static uint8_t input_buffer[1024] = {0};
static uint8_t output_buffer[1024];
static uint32_t sector_count;
static uint32_t sector_size;

int logger_disk_access_init(const struct device *dev);

ZTEST(data_logger_disk_access, test_read_across_blocks)
{
	const struct device *logger = DEVICE_DT_GET(DT_NODELABEL(data_logger_disk_access));
	static uint8_t expected[1024];
	struct data_logger_state state;
	uint32_t start;

	zassert_equal(0, logger_disk_access_init(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(512, state.block_size);
	start = state.current_block;

	/* Write blocks with distinct contents */
	for (int i = 0; i < 20; i++) {
		for (int j = 0; j < state.block_size; j++) {
			input_buffer[j] = (uint8_t)((7 * i) + j);
		}
		zassert_equal(0,
			      data_logger_block_write(logger, 4, input_buffer, state.block_size));
	}

	for (int i = 0; i < 19; i++) {
		/* Expected contents of two consecutive blocks */
		zassert_equal(0, data_logger_block_read(logger, start + i, 0, expected, 512));
		zassert_equal(
			0, data_logger_block_read(logger, start + i + 1, 0, expected + 512, 512));

		/* Single read across both blocks */
		memset(output_buffer, 0x00, sizeof(output_buffer));
		zassert_equal(0, data_logger_block_read(logger, start + i, 0, output_buffer, 1024));
		zassert_mem_equal(expected, output_buffer, 1024);

		/* Unaligned read across the block boundary */
		memset(output_buffer, 0x00, sizeof(output_buffer));
		zassert_equal(
			0, data_logger_block_read(logger, start + i, 100, output_buffer + 1, 600));
		zassert_mem_equal(expected + 100, output_buffer + 1, 600);
	}
}

ZTEST(data_logger_disk_access, test_init_constants)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;

	zassert_equal(DATA_LOGGER_MAX_SIZE(NODE), CONFIG_DATA_LOGGER_DISK_ACCESS_MAX_SECTOR_SIZE);

	data_logger_get_state(logger, &state);
	zassert_not_equal(0, state.block_size);
	zassert_not_equal(0, state.erase_unit);
	zassert_equal(sizeof(struct data_logger_persistent_block_header), state.block_overhead);
	zassert_equal((UINT32_MAX / state.physical_blocks) * state.physical_blocks,
		      state.logical_blocks);
	zassert_equal(0, state.erase_unit % state.block_size);
	zassert_equal(true, state.requires_full_block_write);
}

ZTEST(data_logger_disk_access, test_init_erased)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;

	/* Init all 0x00 */
	zassert_equal(0, logger_disk_access_init(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(0, state.current_block);
	zassert_equal(0, state.earliest_block);
	zassert_not_equal(0, state.physical_blocks);
}

static uint32_t erase_blocks(void)
{
	uint32_t erase_sectors;

	zassert_equal(0, disk_access_ioctl(DISK_NAME, DISK_IOCTL_GET_ERASE_BLOCK_SZ,
					   &erase_sectors));
	return erase_sectors;
}

/* Logical block is a pass marker location */
static bool marker_location(uint32_t logical_block)
{
	uint32_t phy = logical_block % sector_count;

	return ((phy == 0) || (phy == erase_blocks()));
}

static void test_sequence(bool reinit)
{
	const struct device *logger = DEVICE_DT_GET(DT_NODELABEL(data_logger_disk_access));
	struct data_logger_persistent_block_header *header = (void *)output_buffer;
	struct data_logger_state state;
	uint8_t type = 0;

	/* Init to erase value */
	zassert_equal(0, logger_disk_access_init(logger));
	data_logger_get_state(logger, &state);

#ifdef CONFIG_DISK_DRIVER_SDMMC
	uint32_t max_blocks = 50;
#else
	uint32_t max_blocks = 2 * state.physical_blocks;
#endif

	uint32_t block = 0;

	for (int i = 0; i < max_blocks; i++) {
		/* Predictable block data per page */
		type = (i % 10) + 1;
		memset(input_buffer, i, sizeof(input_buffer));
		/* Write block to logger, preceded by any pass marker */
		zassert_equal(
			0, data_logger_block_write(logger, type, input_buffer, state.block_size));
		block += marker_location(block) ? 2 : 1;
		data_logger_get_state(logger, &state);
		zassert_equal(block, state.current_block);
		/* Read block back from logger and check against input */
		zassert_equal(0, data_logger_block_read(logger, block - 1, 0, output_buffer,
							state.block_size));
		zassert_equal(type, header->block_type);
		zassert_equal(((block - 1) / state.physical_blocks) + 1, header->block_wrap);
		zassert_mem_equal(input_buffer + sizeof(*header), output_buffer + sizeof(*header),
				  state.block_size - sizeof(*header));

		/* Reinit logger and validate state not lost */
		if (reinit) {
			zassert_equal(0, logger_disk_access_init(logger));
			data_logger_get_state(logger, &state);
			zassert_equal(block, state.current_block);
		}
	}

	if (!reinit) {
		/* If we didn't re-init on every loop, do it once at the end */
		zassert_equal(0, logger_disk_access_init(logger));
		data_logger_get_state(logger, &state);
		zassert_equal(block, state.current_block);
	}
}

ZTEST(data_logger_disk_access, test_standard_operation)
{
	/* Test without rebooting each write */
	test_sequence(false);
}

ZTEST(data_logger_disk_access, test_standard_operation_reinit)
{
	/* Test with rebooting each write */
	test_sequence(true);
}

static int erase_progress_calls;

static uint32_t erase_progress_last;

static void erase_progress(uint32_t blocks_erased)
{
	erase_progress_calls += 1;
	erase_progress_last = blocks_erased;
}

static void test_erase_blocks(uint32_t logged_blocks)
{
	const struct device *logger = DEVICE_DT_GET(DT_NODELABEL(data_logger_disk_access));
	struct data_logger_state state;
	uint8_t type = 3;
	int rc;

	erase_progress_calls = 0;

	/* Init to erase value */
	zassert_equal(0, logger_disk_access_init(logger));
	data_logger_get_state(logger, &state);

	/* Write requested blocks */
	for (int i = 0; i < logged_blocks; i++) {
		zassert_equal(
			0, data_logger_block_write(logger, type, input_buffer, state.block_size));
	}

	/* Erase the logger */
	rc = data_logger_erase(logger, true, erase_progress);
	zassert_equal(0, rc);

	/* Expected number of callbacks */
	zassert_true(erase_progress_calls > 0);

	/* Blocks should be reset, not the bytes logged count */
	data_logger_get_state(logger, &state);
	zassert_equal(0, state.boot_block);
	zassert_equal(0, state.current_block);
	zassert_equal(logged_blocks * 512, state.bytes_logged);

	/* Re-initialise the logger, no data should exist */
	zassert_equal(0, logger_disk_access_init(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(0, state.boot_block);
	zassert_equal(0, state.current_block);

	/* Progress callback is optional */
	zassert_equal(0, data_logger_block_write(logger, type, input_buffer, state.block_size));
	zassert_equal(0, data_logger_erase(logger, true, NULL));
	data_logger_get_state(logger, &state);
	zassert_equal(0, state.current_block);
}

ZTEST(data_logger_disk_access, test_erase)
{
	/* Test erasing all data */
	const struct device *logger = DEVICE_DT_GET(DT_NODELABEL(data_logger_disk_access));
	struct data_logger_state state;

	data_logger_get_state(logger, &state);

	test_erase_blocks(5);
	test_erase_blocks(state.physical_blocks / 2);
}

ZTEST(data_logger_disk_access, test_erase_partial)
{
	const struct device *logger = DEVICE_DT_GET(DT_NODELABEL(data_logger_disk_access));
	struct data_logger_state state;

	zassert_equal(0, logger_disk_access_init(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(0, state.current_block);

	/* Write more blocks than a single erase chunk */
	for (int i = 0; i < CONFIG_DATA_LOGGER_DISK_ACCESS_ERASE_SECTOR_CHUNKS + 5; i++) {
		zassert_equal(0,
			      data_logger_block_write(logger, 3, input_buffer, state.block_size));
	}

	/* Only the logged blocks are erased */
	erase_progress_calls = 0;
	zassert_equal(0, data_logger_erase(logger, false, erase_progress));
	zassert_equal(2, erase_progress_calls);
	zassert_equal(ROUND_UP(CONFIG_DATA_LOGGER_DISK_ACCESS_ERASE_SECTOR_CHUNKS + 5,
			       state.erase_unit / state.block_size),
		      erase_progress_last);

	/* Erasing everything reports exactly the disk size */
	zassert_equal(0, data_logger_erase(logger, true, erase_progress));
	zassert_equal(state.physical_blocks, erase_progress_last);

	/* No data after re-initialising */
	zassert_equal(0, logger_disk_access_init(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(0, state.current_block);
}

static uint8_t hdr_wrap(uint32_t wrap)
{
	return ((wrap - 1) % 254) + 1;
}

/* Write a constant value to a range of sectors */
static void disk_fill(uint32_t start, uint32_t count, uint8_t val)
{
	static uint8_t chunk[8 * 512];
	uint32_t num;

	zassert_true(sector_size <= 512);
	memset(chunk, val, sizeof(chunk));
	while (count) {
		num = MIN(count, sizeof(chunk) / sector_size);
		zassert_equal(0, disk_access_write(DISK_NAME, chunk, start, num));
		start += num;
		count -= num;
	}
}

static void disk_erase(uint32_t start, uint32_t count)
{
	zassert_equal(0, disk_access_erase(DISK_NAME, start, count, DISK_ACCESS_ERASE_PHYSICAL));
}

/* Place a pass marker on the disk, with optional extra payload from a future version */
static void place_marker_ext(uint32_t phy_block, uint32_t wrap, uint32_t generation,
			     uint16_t extra)
{
	static uint8_t block[512];
	struct data_logger_persistent_block_header *header = (void *)block;
	struct data_logger_pass_marker *marker = (void *)(block + sizeof(*header));
	uint8_t *raw = (uint8_t *)marker;
	uint32_t crc;

	memset(block, 0xFF, sector_size);
	header->block_wrap = hdr_wrap(wrap);
	header->block_type = INFUSE_DATA_LOGGER_PASS_MARKER;
	marker->length = sizeof(*marker) + extra;
	marker->version = DATA_LOGGER_PASS_MARKER_VERSION;
	marker->reserved = 0;
	marker->wrap = wrap;
	marker->generation = generation;
	marker->device_id = infuse_device_id();
	marker->physical_blocks = sector_count;
	marker->erase_size = erase_blocks() * sector_size;
	marker->block_size = sector_size;
	marker->reserved2 = 0;
	/* Future fields sit before the CRC */
	memset(raw + offsetof(struct data_logger_pass_marker, crc), 0xA5, extra);
	crc = crc32_ieee(raw, marker->length - sizeof(crc));
	memcpy(raw + marker->length - sizeof(crc), &crc, sizeof(crc));
	zassert_equal(0, disk_access_write(DISK_NAME, block, phy_block, 1));
}

static void place_marker(uint32_t phy_block, uint32_t wrap, uint32_t generation)
{
	place_marker_ext(phy_block, wrap, generation, 0);
}

/* Modify the marker in a sector, optionally updating the CRC */
static void marker_modify(uint32_t phy_block, void (*modify)(struct data_logger_pass_marker *),
			  bool update_crc)
{
	static uint8_t block[512];
	struct data_logger_pass_marker *marker =
		(void *)(block + sizeof(struct data_logger_persistent_block_header));

	zassert_equal(0, disk_access_read(DISK_NAME, block, phy_block, 1));
	modify(marker);
	if (update_crc) {
		marker->crc =
			crc32_ieee((void *)marker, offsetof(struct data_logger_pass_marker, crc));
	}
	zassert_equal(0, disk_access_write(DISK_NAME, block, phy_block, 1));
}

/* Disk contents after the logger has completed a pass with a given wrap count */
static void fill_wrap(uint32_t wrap, uint32_t generation)
{
	disk_fill(0, sector_count, hdr_wrap(wrap));
	place_marker(0, wrap, generation);
	place_marker(erase_blocks(), wrap, generation);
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
						state.block_size));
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
	/* Remainder of the sector left erased */
	for (int i = sizeof(*header) + sizeof(*marker); i < state.block_size; i++) {
		zassert_equal(0xFF, output_buffer[i]);
	}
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

ZTEST(data_logger_disk_access, test_markers_operation)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;
	uint32_t block, generation, generation_new;

	/* Erased logger */
	zassert_equal(0, logger_disk_access_init(logger));

	/* First block is preceded by a marker */
	generation = write_until_marker();
	data_logger_get_state(logger, &state);
	zassert_equal(2, state.current_block);

	/* Three passes, rebooting after each write */
	while (state.current_block < 3 * state.physical_blocks) {
		block = write_block(2, &generation);

		/* State and generation restored after reboot */
		zassert_equal(0, logger_disk_access_init(logger));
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
	zassert_equal(0, logger_disk_access_init(logger));
	while (state.current_block < state.physical_blocks + 2) {
		(void)write_block(3, &generation_new);
		data_logger_get_state(logger, &state);
	}
}

ZTEST(data_logger_disk_access, test_markers_legacy_data)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	uint32_t phys = sector_count;
	uint32_t eb = erase_blocks();
	struct data_logger_state state;
	uint32_t generation;

	/* First pass written past the second marker location without markers */
	disk_fill(0, eb + 1, 0x01);
	zassert_equal(0, logger_disk_access_init(logger));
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
	zassert_equal(0, logger_disk_access_init(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(phys + 2, state.current_block);
	zassert_equal(eb, state.earliest_block);
	while (state.current_block < 2 * phys + 2) {
		(void)write_block(2, &generation);
		data_logger_get_state(logger, &state);
	}

	/* First pass written before the second marker location without markers */
	disk_erase(0, phys);
	disk_fill(0, 1, 0x01);
	zassert_equal(0, logger_disk_access_init(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(1, state.current_block);

	/* Marker written at the second location in the first pass */
	generation = write_until_marker();
	data_logger_get_state(logger, &state);
	zassert_equal(eb + 2, state.current_block);

	/* State and generation restored from the second marker after reboot */
	zassert_equal(0, logger_disk_access_init(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(eb + 2, state.current_block);
	while (state.current_block < phys + 2) {
		(void)write_block(3, &generation);
		data_logger_get_state(logger, &state);
	}

	/* Several passes written without markers, half way through a pass */
	disk_fill(0, phys / 2, 0x04);
	disk_fill(phys / 2, phys - (phys / 2), 0x03);
	zassert_equal(0, logger_disk_access_init(logger));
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
	zassert_equal(0, logger_disk_access_init(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(4 * phys + 2, state.current_block);
	zassert_equal(3 * phys + eb, state.earliest_block);
	(void)write_block(5, &generation);
}

ZTEST(data_logger_disk_access, test_markers_init)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	uint32_t test_wraps[] = {
		1, 2, 100, 253,
		254, 255, 300, 508, 509, 1000, 65535, 70000,
	};
	uint32_t phys = sector_count;
	uint32_t eb = erase_blocks();
	struct data_logger_state state;
	uint32_t generation;
	uint32_t w;

	zassert_true(2 * eb <= phys / 2, "Test assumes markers in the first half");

	for (int i = 0; i < ARRAY_SIZE(test_wraps); i++) {
		w = test_wraps[i];
		generation = 0x1000 + i;

		/* All blocks written with the same wrap */
		fill_wrap(w, generation);
		zassert_equal(0, logger_disk_access_init(logger));
		data_logger_get_state(logger, &state);
		zassert_equal(w * phys, state.current_block, "wrap %u", w);
		zassert_equal((w - 1) * phys, state.earliest_block, "wrap %u", w);

		/* Power lost after erasing the first erase unit, before the next marker */
		disk_erase(0, eb);
		zassert_equal(0, logger_disk_access_init(logger));
		data_logger_get_state(logger, &state);
		zassert_equal(w * phys, state.current_block, "wrap %u", w);
		zassert_equal((w - 1) * phys + eb, state.earliest_block, "wrap %u", w);
		/* Generation restored from the second marker */
		(void)write_block(1, &generation);

		/* First erase unit of the next pass written */
		fill_wrap(w, generation);
		disk_fill(0, eb, hdr_wrap(w + 1));
		place_marker(0, w + 1, generation);
		zassert_equal(0, logger_disk_access_init(logger));
		data_logger_get_state(logger, &state);
		zassert_equal(w * phys + eb, state.current_block, "wrap %u", w);
		zassert_equal((w - 1) * phys + eb, state.earliest_block, "wrap %u", w);

		/* Half way through the next pass */
		disk_fill(eb, (phys / 2) - eb, hdr_wrap(w + 1));
		place_marker(eb, w + 1, generation);
		zassert_equal(0, logger_disk_access_init(logger));
		data_logger_get_state(logger, &state);
		zassert_equal(w * phys + (phys / 2), state.current_block, "wrap %u", w);
		zassert_equal((w - 1) * phys + (phys / 2), state.earliest_block, "wrap %u", w);
		(void)write_block(1, &generation);
	}
}

static void marker_corrupt_crc(struct data_logger_pass_marker *marker)
{
	marker->crc ^= 0x01;
}

static void marker_bump_version(struct data_logger_pass_marker *marker)
{
	marker->version += 1;
}

static void marker_bump_blocks(struct data_logger_pass_marker *marker)
{
	marker->physical_blocks += 1;
}

ZTEST(data_logger_disk_access, test_markers_format)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;
	uint32_t generation = 0xABCD;
	uint32_t eb = erase_blocks();
	uint32_t w = 100;

	/* Marker from a future version with additional fields */
	fill_wrap(w, generation);
	place_marker_ext(0, w, generation, 16);
	place_marker_ext(eb, w, generation, 16);
	zassert_equal(0, logger_disk_access_init(logger));
	(void)write_block(1, &generation);

	/* Markers longer than supported are ignored, new generation generated */
	fill_wrap(w, generation);
	place_marker_ext(0, w, generation, 64);
	place_marker_ext(eb, w, generation, 64);
	zassert_equal(0, logger_disk_access_init(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(w * state.physical_blocks, state.current_block);
	zassert_not_equal(generation, write_until_marker());

	/* Corrupted CRC on one marker, other marker used */
	fill_wrap(w, generation);
	marker_modify(0, marker_corrupt_crc, false);
	zassert_equal(0, logger_disk_access_init(logger));
	(void)write_block(1, &generation);

	/* Incompatible version */
	fill_wrap(w, generation);
	marker_modify(0, marker_bump_version, true);
	marker_modify(eb, marker_bump_version, true);
	zassert_equal(0, logger_disk_access_init(logger));
	zassert_not_equal(generation, write_until_marker());

	/* Geometry mismatch */
	fill_wrap(w, generation);
	marker_modify(0, marker_bump_blocks, true);
	marker_modify(eb, marker_bump_blocks, true);
	zassert_equal(0, logger_disk_access_init(logger));
	zassert_not_equal(generation, write_until_marker());
}

ZTEST(data_logger_disk_access, test_markers_legacy_full)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;
	uint32_t start;

	/* Logger that was full under the 254 wrap limit can continue */
	disk_fill(0, sector_count, 0xFE);
	zassert_equal(0, logger_disk_access_init(logger));
	data_logger_get_state(logger, &state);
	start = 254 * state.physical_blocks;
	zassert_equal(start, state.current_block);

	/* Marker written before the first block of the next pass */
	zassert_equal(start + 1, write_block(0x10, NULL));
	data_logger_get_state(logger, &state);
	zassert_equal(state.block_size, state.bytes_logged);

	/* State recovered after reboot */
	zassert_equal(0, logger_disk_access_init(logger));
	data_logger_get_state(logger, &state);
	zassert_equal(start + 2, state.current_block);
	zassert_equal(start - state.physical_blocks + erase_blocks(), state.earliest_block);
}

ZTEST(data_logger_disk_access, test_markers_header_rollover)
{
	const struct device *logger = DEVICE_DT_GET(NODE);
	struct data_logger_state state;
	uint32_t generation = 0x5555;
	uint32_t start, block;

	/* Run through wraps 253 to 257 (header wrap 3), rebooting after each write */
	fill_wrap(253, generation);
	zassert_equal(0, logger_disk_access_init(logger));
	data_logger_get_state(logger, &state);
	start = 253 * state.physical_blocks;
	zassert_equal(start, state.current_block);

	while (state.current_block < start + 4 * state.physical_blocks) {
		block = write_block(1, &generation);
		zassert_equal(0, logger_disk_access_init(logger));
		data_logger_get_state(logger, &state);
		zassert_equal(block + 1, state.boot_block);
		zassert_equal(block + 1, state.current_block);
	}
}

static bool test_data_init(const void *global_state)
{
	disk_access_ioctl(DISK_NAME, DISK_IOCTL_GET_SECTOR_COUNT, &sector_count);
	disk_access_ioctl(DISK_NAME, DISK_IOCTL_GET_SECTOR_SIZE, &sector_size);
	return true;
}

static void partition_wipe(void *fixture)
{
	disk_access_erase(DISK_NAME, 0, sector_count, DISK_ACCESS_ERASE_PHYSICAL);
}

ZTEST_SUITE(data_logger_disk_access, test_data_init, NULL, partition_wipe, NULL, NULL);
