/**
 * @file
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <zephyr/net_buf.h>
#include <zephyr/sys/crc.h>
#include <zephyr/logging/log.h>

#include <infuse/data_logger/logger.h>
#include <infuse/epacket/packet.h>
#include <infuse/rpc/commands.h>
#include <infuse/rpc/command_runner.h>
#include <infuse/rpc/types.h>

LOG_MODULE_DECLARE(rpc_server, CONFIG_INFUSE_RPC_LOG_LEVEL);

/* Maximum number of bytes read by a single RPC, keeping data offsets and lengths in range */
#define DATA_LOGGER_READ_MAX_BYTES (64 * 1024 * 1024)

struct common_state {
	const struct device *interface;
	const struct device *logger;
	struct data_logger_state logger_state;
	union epacket_interface_address addr;
	enum epacket_auth auth;
	uint32_t request_id;
	uint32_t block_num;
	uint32_t blocks_remaining;
	uint32_t bytes_remaining;
	uint32_t sent_len;
	uint32_t sent_crc;
	uint16_t first_offset;
};

static int do_read(struct common_state *state)
{
	struct net_buf *data_buf = NULL;
	struct infuse_rpc_data *data = NULL;
	uint16_t block_remaining, block_offset;
	k_ticks_t limit_tx = k_uptime_ticks();
	uint32_t start_sent = state->sent_len;
	uint32_t throughput;
	uint32_t milliseconds;
	uint16_t tx_count = 0;
	size_t work_mem_size;
	uint8_t *work_mem;
	size_t tail;
	int rc = 0;

	work_mem = rpc_server_command_working_mem(&work_mem_size);
	if (work_mem_size < state->logger_state.block_size) {
		return INFUSE_RPC_ERROR_RESPONSE_BUFFER_TOO_SMALL;
	}

	LOG_INF("Reading blocks %d-%d from %s", state->block_num,
		state->block_num + state->blocks_remaining - 1, state->logger->name);
	milliseconds = k_uptime_get_32();

	/* Auto populate byte count if not provided */
	if (state->bytes_remaining == 0) {
		state->bytes_remaining = state->blocks_remaining * state->logger_state.block_size;
	}

	while (state->bytes_remaining) {
		/* Feed watchdog as this can be a long running process if the block count is high */
		rpc_server_watchdog_feed();

		/* Read the complete block */
		rc = data_logger_block_read(state->logger, state->block_num, 0, work_mem,
					    state->logger_state.block_size);
		if (rc < 0) {
			rc = INFUSE_RPC_ERROR_DATA_READ_FAILED;
			break;
		}
		block_remaining = state->logger_state.block_size - state->first_offset;
		block_remaining = MIN(block_remaining, state->bytes_remaining);
		block_offset = state->first_offset;
		state->block_num += 1;
		/* Only very first block can have non-zero offset */
		state->first_offset = 0;

		/* Push all block data into messages */
		while (block_remaining) {
			if (data_buf == NULL) {
				/* Respect any rate-limiting requests from the receiving device */
				epacket_rate_limit_tx(&limit_tx, tx_count);

				/* Allocate new data message */
				data_buf = epacket_alloc_tx_for_interface(state->interface,
									  state->auth, K_FOREVER);
				if (net_buf_tailroom(data_buf) <= sizeof(*data)) {
					/* Backend connection has been lost, or no payload space */
					net_buf_unref(data_buf);
					data_buf = NULL;
					state->bytes_remaining = 0;
					break;
				}

				epacket_set_tx_metadata(data_buf, state->auth, 0x00,
							INFUSE_RPC_DATA, state->addr);

				/* Allocate header and calculate packets on first iteration */
				data = net_buf_add(data_buf, sizeof(*data));
				data->request_id = state->request_id;
				data->offset = state->sent_len;
			}

			/* Add as much payload as we can to buffer (aligned to 4 byte chunks until
			 * the last block)
			 */
			tail = MIN(block_remaining, net_buf_tailroom(data_buf));
			if (block_remaining > state->logger_state.block_size) {
				tail = ROUND_DOWN(tail, 4);
			}
			net_buf_add_mem(data_buf, work_mem + block_offset, tail);
			state->bytes_remaining -= tail;
			block_remaining -= tail;
			block_offset += tail;

			if (net_buf_tailroom(data_buf) < sizeof(uint32_t)) {
				/* Update sent data CRC (payload only, not the header) */
				state->sent_crc = crc32_ieee_update(state->sent_crc,
								    data_buf->data + sizeof(*data),
								    data_buf->len - sizeof(*data));
				state->sent_len += data_buf->len - sizeof(*data);
				tx_count = data_buf->len;

				/* Send full buffer */
				epacket_queue(state->interface, data_buf);
				data_buf = NULL;
			}
		}
	}
	/* Flush final buffers */
	if (data_buf != NULL) {
		/* Update sent data CRC (payload only, not the header )*/
		state->sent_crc = crc32_ieee_update(state->sent_crc, data_buf->data + sizeof(*data),
						    data_buf->len - sizeof(*data));
		state->sent_len += data_buf->len - sizeof(*data);

		/* Send full buffer */
		epacket_queue(state->interface, data_buf);
	}

	/* Log read throughput */
	uint32_t iter_sent = state->sent_len - start_sent;

	milliseconds = k_uptime_get_32() - milliseconds;
	if (milliseconds > 0) {
		throughput = (8 * 1000 * iter_sent) / milliseconds / 1024;
	} else {
		throughput = 0;
	}
	LOG_INF("Read %u bytes in %u ms (%u kbps)", iter_sent, milliseconds, throughput);
	return rc;
}

static int core_init(struct common_state *state, struct infuse_rpc_req_header *req_header,
		     struct epacket_rx_metadata *req_meta, uint8_t logger)
{
	*state = (struct common_state){
		.interface = req_meta->interface,
		.addr = req_meta->interface_address,
		.auth = req_meta->auth,
		.request_id = req_header->request_id,
		.bytes_remaining = 0,
		.first_offset = 0,
	};

	switch (logger) {
#ifdef CONFIG_DATA_LOGGER_FLASH_MAP
	case RPC_ENUM_DATA_LOGGER_FLASH_ONBOARD:
		state->logger = DEVICE_DT_GET_ONE(embeint_data_logger_flash_map);
		break;
#endif /* CONFIG_DATA_LOGGER_FLASH_MAP */
#ifdef CONFIG_DATA_LOGGER_EXFAT
	case RPC_ENUM_DATA_LOGGER_FLASH_REMOVABLE:
		state->logger = DEVICE_DT_GET_ONE(embeint_data_logger_exfat);
		break;
#endif /* CONFIG_DATA_LOGGER_EXFAT */
#ifdef CONFIG_DATA_LOGGER_SHIM
	case RPC_ENUM_DATA_LOGGER_FLASH_ONBOARD:
	case RPC_ENUM_DATA_LOGGER_FLASH_REMOVABLE:
		/* Reroute to the shim logger if enabled */
		state->logger = DEVICE_DT_GET_ONE(embeint_data_logger_shim);
		break;
#endif /* CONFIG_DATA_LOGGER_SHIM */
	default:
		return INFUSE_RPC_ERROR_DEVICE_NOT_FOUND;
	}

	/* Ensure device initialised properly */
	if (!device_is_ready(state->logger)) {
		return INFUSE_RPC_ERROR_DEVICE_NOT_READY;
	}

	/* Populate logger state */
	data_logger_get_state(state->logger, &state->logger_state);
	return 0;
}

static uint32_t max_read_blocks(const struct common_state *state)
{
	return DATA_LOGGER_READ_MAX_BYTES / state->logger_state.block_size;
}

struct net_buf *rpc_command_data_logger_read(struct net_buf *request)
{
	struct epacket_rx_metadata *req_meta = net_buf_user_data(request);
	struct rpc_data_logger_read_request *req = (void *)request->data;
	struct rpc_data_logger_read_response rsp = {0};
	struct common_state state;
	bool unbounded = false;
	int rc = 0;

	/* Common initialisation */
	rc = core_init(&state, &req->header, req_meta, req->logger);
	if (rc < 0) {
		goto end;
	}
	state.block_num = req->start_block;

	/* If last block is unbounded, limit it to the data currently present */
	if (req->last_block == UINT32_MAX) {
		req->last_block = state.logger_state.current_block - 1;
		unbounded = true;
	}

	/* Ensure requested data is in range */
	if ((req->start_block < state.logger_state.earliest_block) ||
	    (req->last_block >= state.logger_state.current_block) ||
	    (req->last_block < req->start_block)) {
		rc = INFUSE_RPC_ERROR_DATA_OUT_OF_RANGE;
		goto end;
	}
	state.blocks_remaining = req->last_block - req->start_block + 1;

	/* Enforce the maximum read size */
	if (state.blocks_remaining > max_read_blocks(&state)) {
		if (!unbounded) {
			rc = INFUSE_RPC_ERROR_INVALID_ARGUMENT;
			goto end;
		}
		/* Unbounded reads return the data up to the limit */
		state.blocks_remaining = max_read_blocks(&state);
	}

	/* Free command as we no longer need it and this command can take a while */
	rpc_command_runner_request_unref(request);

	/* Run the data logger read */
	rc = do_read(&state);

	/* Populate output parameters */
	rsp.sent_crc = state.sent_crc;
	rsp.sent_len = state.sent_len;
end:
	return rpc_response_simple_if(state.interface, state.auth, rc, &rsp, sizeof(rsp));
}

struct net_buf *rpc_command_data_logger_read_available(struct net_buf *request)
{
	struct epacket_rx_metadata *req_meta = net_buf_user_data(request);
	struct rpc_data_logger_read_available_request *req = (void *)request->data;
	struct rpc_data_logger_read_available_response rsp = {0};
	struct common_state state;
	uint32_t block_start = req->start_block;
	uint32_t blocks_to_end;
	int rc = 0;

	/* Common initialisation */
	rc = core_init(&state, &req->header, req_meta, req->logger);
	if (rc < 0) {
		goto end;
	}

	/* If blocks earlier than present were requested, jump to earliest data */
	block_start = MAX(req->start_block, state.logger_state.earliest_block);
	if (req->start_block >= state.logger_state.current_block) {
		/* No blocks to read */
		goto populate_rsp;
	}
	state.block_num = block_start;
	blocks_to_end = state.logger_state.current_block - state.block_num;
	state.blocks_remaining = MIN(req->num_blocks, blocks_to_end);
	/* Enforce the maximum read size */
	state.blocks_remaining = MIN(state.blocks_remaining, max_read_blocks(&state));

	/* Free command as we no longer need it and this command can take a while */
	rpc_command_runner_request_unref(request);

	/* Run the data logger read */
	rc = do_read(&state);

populate_rsp:
	/* Populate output parameters */
	data_logger_get_state(state.logger, &state.logger_state);
	rsp.sent_crc = state.sent_crc;
	rsp.sent_len = state.sent_len;
	rsp.current_block = state.logger_state.current_block;
	rsp.start_block_actual = block_start;
	rsp.block_size = state.logger_state.block_size;

end:
	return rpc_response_simple_if(state.interface, state.auth, rc, &rsp, sizeof(rsp));
}

struct net_buf *rpc_command_data_logger_read_chunks(struct net_buf *request)
{
	struct epacket_rx_metadata *req_meta = net_buf_user_data(request);
	struct rpc_data_logger_read_chunks_request *req = (void *)request->data;
	struct rpc_data_logger_read_chunks_response rsp = {0};
	struct rpc_struct_data_logger_chunk *info;
	size_t trailing_bytes = request->len - sizeof(*req);
	size_t chunk_req_size = sizeof(struct rpc_struct_data_logger_chunk);
	size_t full_requests = trailing_bytes / chunk_req_size;
	struct common_state state;
	uint64_t total_bytes = 0;
	int rc;

	if ((req->num_chunks != full_requests) || (trailing_bytes % chunk_req_size)) {
		state.interface = req_meta->interface;
		state.auth = req_meta->auth;
		rc = INFUSE_RPC_ERROR_MALFORMED_REQUEST;
		goto end;
	}

	/* Common initialisation */
	rc = core_init(&state, &req->header, req_meta, req->logger);
	if (rc < 0) {
		goto end;
	}

	/* Sanity check request */
	for (int i = 0; i < req->num_chunks; i++) {
		info = &req->chunks[i];
		if (info->start_offset >= state.logger_state.block_size) {
			rc = INFUSE_RPC_ERROR_MALFORMED_REQUEST;
			goto end;
		}
		total_bytes += info->num_bytes;
	}
	/* Enforce the maximum read size */
	if (total_bytes > DATA_LOGGER_READ_MAX_BYTES) {
		rc = INFUSE_RPC_ERROR_INVALID_ARGUMENT;
		goto end;
	}

	/* Read out the chunks */
	for (int i = 0; i < req->num_chunks; i++) {
		info = &req->chunks[i];

		state.block_num = info->start_block;
		state.first_offset = info->start_offset;
		state.blocks_remaining = ROUND_UP(info->num_bytes, state.logger_state.block_size) /
					 state.logger_state.block_size;
		state.bytes_remaining = info->num_bytes;

		/* Run the data logger read for the chunk */
		rc = do_read(&state);
		if (rc < 0) {
			break;
		}
	}

	/* Populate output parameters */
	data_logger_get_state(state.logger, &state.logger_state);
	rsp.sent_crc = state.sent_crc;
	rsp.sent_len = state.sent_len;
	rsp.current_block = state.logger_state.current_block;
	rsp.block_size = state.logger_state.block_size;

end:
	return rpc_response_simple_if(state.interface, state.auth, rc, &rsp, sizeof(rsp));
}
