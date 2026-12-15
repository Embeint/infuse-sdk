/**
 * @file
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <stdint.h>

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>

#include <infuse/epacket/interface.h>
#include <infuse/epacket/packet.h>
#include <infuse/data_logger/logger.h>
#include <infuse/data_logger/backend/epacket.h>
#include <infuse/epacket/interface/epacket_dummy.h>

int logger_epacket_init(const struct device *dev);

#define LOGGER_NODE DT_NODELABEL(data_logger_epacket)
#define DUMMY_NODE  DT_NODELABEL(epacket_dummy)

/* Authentication the logger sends packets with */
#define EXPECTED_AUTH                                                                              \
	(DT_PROP(LOGGER_NODE, device_auth) ? EPACKET_AUTH_DEVICE : EPACKET_AUTH_NETWORK)
/* Network signature on packets sent by the logger */
#define EXPECTED_SIGNATURE                                                                         \
	(DT_PROP(LOGGER_NODE, device_auth) ? 0                                                     \
					   : EPACKET_INTERFACE_NETWORK_SIGNATURE_SIZE(DUMMY_NODE))
/* Maximum payload of packets sent by the logger */
#define EXPECTED_PAYLOAD (EPACKET_INTERFACE_MAX_PAYLOAD(DUMMY_NODE) - EXPECTED_SIGNATURE)

ZTEST(data_logger_epacket, test_init_constants)
{
	const struct device *logger = DEVICE_DT_GET(DT_NODELABEL(data_logger_epacket));
	struct data_logger_state state;

	data_logger_get_state(logger, &state);
	zassert_not_equal(0, state.block_size);
	zassert_equal(0, state.erase_unit);
	zassert_equal(0, state.block_overhead);
	zassert_equal(0, state.boot_block);
	zassert_equal(UINT32_MAX, state.physical_blocks);
	zassert_equal(UINT32_MAX, state.logical_blocks);
	zassert_false(state.requires_full_block_write);
}

ZTEST(data_logger_epacket, test_block_size)
{
	const struct device *logger = DEVICE_DT_GET(LOGGER_NODE);
	const struct device *dummy = DEVICE_DT_GET(DUMMY_NODE);
	const uint16_t overhead =
		EPACKET_INTERFACE_PACKET_OVERHEAD(DUMMY_NODE) + EXPECTED_SIGNATURE;
	struct data_logger_state state;

	/* Block size only excludes the network signature for network packets */
	if (DT_PROP(LOGGER_NODE, device_auth)) {
		zassert_equal(EPACKET_INTERFACE_MAX_PAYLOAD(DUMMY_NODE), EXPECTED_PAYLOAD);
	} else {
		zassert_equal(EPACKET_INTERFACE_MAX_NETWORK_PAYLOAD(DUMMY_NODE), EXPECTED_PAYLOAD);
	}
	zassert_equal(EXPECTED_PAYLOAD, DATA_LOGGER_MAX_SIZE(LOGGER_NODE));
	data_logger_get_state(logger, &state);
	zassert_equal(EXPECTED_PAYLOAD, state.block_size);

	/* Block size follows the interface state */
	epacket_dummy_set_max_packet(CONFIG_EPACKET_PACKET_SIZE_MAX - 20);
	epacket_dummy_set_interface_state(dummy, true);
	data_logger_get_state(logger, &state);
	zassert_equal(CONFIG_EPACKET_PACKET_SIZE_MAX - 20 - overhead, state.block_size);

	/* Disconnected */
	epacket_dummy_set_interface_state(dummy, false);
	data_logger_get_state(logger, &state);
	zassert_equal(0, state.block_size);

	/* Reconnected */
	epacket_dummy_set_max_packet(CONFIG_EPACKET_PACKET_SIZE_MAX);
	epacket_dummy_set_interface_state(dummy, true);
	data_logger_get_state(logger, &state);
	zassert_equal(EXPECTED_PAYLOAD, state.block_size);
}

ZTEST(data_logger_epacket, test_init_disconnected)
{
	const struct device *logger = DEVICE_DT_GET(DT_NODELABEL(data_logger_epacket));
	struct data_logger_state state;

	epacket_dummy_set_max_packet(0);
	zassert_equal(0, logger_epacket_init(logger));

	data_logger_get_state(logger, &state);
	zassert_equal(0, state.block_size);
	zassert_equal(0, state.erase_unit);
	zassert_equal(0, state.block_overhead);
	zassert_equal(0, state.boot_block);
	zassert_equal(UINT32_MAX, state.physical_blocks);
	zassert_equal(UINT32_MAX, state.logical_blocks);
	zassert_false(state.requires_full_block_write);
}

ZTEST(data_logger_epacket, test_block_read)
{
	const struct device *logger = DEVICE_DT_GET(DT_NODELABEL(data_logger_epacket));
	uint8_t buffer[16];

	/* Reading from ePacket should always fail */
	zassert_equal(-ENOTSUP, data_logger_block_read(logger, 0, 0, buffer, sizeof(buffer)));
	zassert_equal(-ENOTSUP, data_logger_block_read(logger, 10, 0, buffer, sizeof(buffer)));
	zassert_equal(-ENOTSUP,
		      data_logger_block_read(logger, UINT32_MAX, 0, buffer, sizeof(buffer)));
}

ZTEST(data_logger_epacket, test_erase)
{
	const struct device *logger = DEVICE_DT_GET(DT_NODELABEL(data_logger_epacket));

	/* Erasing ePacket should always fail */
	zassert_equal(-ENOTSUP, data_logger_erase(logger, true, NULL));
}

ZTEST(data_logger_epacket, test_block_write_error)
{
	const struct device *logger = DEVICE_DT_GET(DT_NODELABEL(data_logger_epacket));
	uint8_t payload[EXPECTED_PAYLOAD + 1];
	int rc;

	/* Write a block with too much data to ever fit */
	rc = data_logger_block_write(logger, 0, payload, sizeof(payload));
	zassert_equal(-EINVAL, rc);
}

ZTEST(data_logger_epacket, test_block_write)
{
	const struct device *logger = DEVICE_DT_GET(DT_NODELABEL(data_logger_epacket));
	struct epacket_dummy_frame *frame;
	struct data_logger_state state;
	struct k_fifo *sent_queue = epacket_dummmy_transmit_fifo_get();
	struct net_buf *sent;
	uint8_t payload[EXPECTED_PAYLOAD];
	uint64_t written = 0;
	int rc;

	for (int i = 0; i < 100; i++) {
		/* Write random block */
		rc = data_logger_block_write(logger, i, payload, sizeof(payload));
		zassert_equal(0, rc);
		written += sizeof(payload);

		/* Validate packet was sent */
		sent = k_fifo_get(sent_queue, K_MSEC(1));
		zassert_not_null(sent);
		zassert_equal(sizeof(payload) + sizeof(struct epacket_dummy_frame), sent->len);
		frame = (void *)sent->data;
		zassert_equal(i, frame->type);
		zassert_equal(0, frame->flags);
		zassert_equal(EXPECTED_AUTH, frame->auth);
		zassert_mem_equal(payload, frame->payload, sizeof(payload));
		net_buf_unref(sent);
		zassert_is_null(k_fifo_get(sent_queue, K_NO_WAIT));

		data_logger_get_state(logger, &state);
		zassert_equal(written, state.bytes_logged);
		zassert_equal(i + 1, state.current_block);
		zassert_equal(0, state.boot_block);
	}

	/* Reinitialise */
	logger_epacket_init(logger);
	data_logger_get_state(logger, &state);
	zassert_equal(0, state.current_block);
}

ZTEST(data_logger_epacket, test_block_write_flags)
{
	const struct device *logger = DEVICE_DT_GET(DT_NODELABEL(data_logger_epacket));
	struct k_fifo *sent_queue = epacket_dummmy_transmit_fifo_get();
	struct epacket_dummy_frame *frame;
	struct net_buf *sent;
	uint8_t payload[4];
	int rc;

	for (int i = 0; i < 100; i += 0x7) {
		/* Request arbitrary flags */
		logger_epacket_flags_set(logger, i);

		/* Write random block */
		rc = data_logger_block_write(logger, 0, payload, sizeof(payload));
		zassert_equal(0, rc);

		/* Validate packet was sent with requested flags */
		sent = k_fifo_get(sent_queue, K_MSEC(1));
		zassert_not_null(sent);
		zassert_equal(sizeof(payload) + sizeof(struct epacket_dummy_frame), sent->len);
		frame = (void *)sent->data;
		zassert_equal(0, frame->type);
		zassert_equal(i, frame->flags);
		net_buf_unref(sent);
	}

	/* Reset flags to 0 */
	logger_epacket_flags_set(logger, 0);
}

static void data_logger_setup(void *fixture)
{
	const struct device *dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));
	const struct device *logger = DEVICE_DT_GET(DT_NODELABEL(data_logger_epacket));

	epacket_dummy_set_max_packet(CONFIG_EPACKET_PACKET_SIZE_MAX);
	epacket_dummy_reset_callbacks(dummy);
	(void)logger_epacket_init(logger);
}

ZTEST_SUITE(data_logger_epacket, NULL, NULL, data_logger_setup, NULL, NULL);
