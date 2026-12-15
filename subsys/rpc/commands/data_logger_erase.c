/**
 * @file
 * @copyright 2025 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <zephyr/net_buf.h>
#include <zephyr/sys/crc.h>

#include <infuse/data_logger/logger.h>
#include <infuse/epacket/packet.h>
#include <infuse/rpc/commands.h>
#include <infuse/rpc/command_runner.h>
#include <infuse/rpc/types.h>

static void erase_progress(uint32_t blocks_erased)
{
	ARG_UNUSED(blocks_erased);

	rpc_server_watchdog_feed();
}

struct net_buf *rpc_command_data_logger_erase(struct net_buf *request)
{
	struct epacket_rx_metadata *req_meta = net_buf_user_data(request);
	const struct device *interface = req_meta->interface;
	enum epacket_auth auth = req_meta->auth;
	struct rpc_data_logger_erase_request *req = (void *)request->data;
	struct rpc_data_logger_erase_response rsp = {0};
	const struct device *logger;
	bool init_override = req->erase_empty == 0xAA;
	bool erase_all = req->erase_empty;
	int rc = 0;

	switch (req->logger) {
#ifdef CONFIG_DATA_LOGGER_FLASH_MAP
	case RPC_ENUM_DATA_LOGGER_FLASH_ONBOARD:
		logger = DEVICE_DT_GET_ONE(embeint_data_logger_flash_map);
		break;
#endif /* CONFIG_DATA_LOGGER_FLASH_MAP */
#ifdef CONFIG_DATA_LOGGER_EXFAT
	case RPC_ENUM_DATA_LOGGER_FLASH_REMOVABLE:
		logger = DEVICE_DT_GET_ONE(embeint_data_logger_exfat);
		break;
#endif /* CONFIG_DATA_LOGGER_EXFAT */
#ifdef CONFIG_DATA_LOGGER_SHIM
	case RPC_ENUM_DATA_LOGGER_FLASH_ONBOARD:
	case RPC_ENUM_DATA_LOGGER_FLASH_REMOVABLE:
		/* Reroute to the shim logger if enabled */
		logger = DEVICE_DT_GET_ONE(embeint_data_logger_shim);
		break;
#endif /* CONFIG_DATA_LOGGER_SHIM */
	default:
		rc = INFUSE_RPC_ERROR_DEVICE_NOT_FOUND;
		goto end;
	}

	/* Free command as we no longer need it and this command can take a while */
	rpc_command_runner_request_unref(request);
	req = NULL;
	req_meta = NULL;

	/* Ensure device initialised properly */
	if (!device_is_ready(logger) && !init_override) {
		rc = INFUSE_RPC_ERROR_DEVICE_NOT_READY;
		goto end;
	}

	/* Run the erase */
	rc = data_logger_erase(logger, erase_all, erase_progress);
	if (rc < 0) {
		rc = INFUSE_RPC_ERROR_DATA_ERASE_FAILED;
	}
end:
	return rpc_response_simple_if(interface, auth, rc, &rsp, sizeof(rsp));
}
