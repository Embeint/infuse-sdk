/**
 * @file
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#define DT_DRV_COMPAT embeint_data_logger_epacket

#include <zephyr/device.h>

#include <infuse/epacket/interface.h>
#include <infuse/epacket/packet.h>
#include <infuse/data_logger/logger.h>

#include "common.h"

struct dl_epacket_config {
	struct data_logger_common_config common;
	const struct device *backend;
	/* Overhead of a packet on the interface, including any network signature */
	uint16_t interface_overhead;
	/* Authentication of sent packets */
	enum epacket_auth auth;
	/* Network signature size on sent packets */
	uint8_t signature_size;
};
struct dl_epacket_data {
	struct data_logger_common_data common;
	struct epacket_interface_cb interface_cb;
	uint16_t flags;
};

void logger_epacket_flags_set(const struct device *dev, uint16_t flags)
{
	struct dl_epacket_data *data = dev->data;

	data->flags = flags;
}

static int logger_epacket_write(const struct device *dev, uint32_t phy_block,
				enum infuse_type data_type, const void *mem, uint16_t mem_len)
{
	const struct dl_epacket_config *config = dev->config;
	struct dl_epacket_data *data = dev->data;
	struct net_buf *buf =
		epacket_alloc_tx_for_interface(config->backend, config->auth, K_FOREVER);

	if (net_buf_tailroom(buf) < mem_len) {
		net_buf_unref(buf);
		return -ENOSPC;
	}
	epacket_set_tx_metadata(buf, config->auth, data->flags, data_type, EPACKET_ADDR_ALL);
	net_buf_add_mem(buf, mem, mem_len);
	epacket_queue(config->backend, buf);
	return 0;
}

static void epacket_interface_state(uint16_t current_max_payload, void *user_ctx)
{
	const struct device *dev = user_ctx;
	const struct dl_epacket_config *config = dev->config;
	uint16_t block_size = 0;

	/* Payload reported by the interface does not include the network signature */
	if (current_max_payload > config->signature_size) {
		block_size = current_max_payload - config->signature_size;
	}
	data_logger_common_block_size_changed(dev, block_size);
}

/* Need to hook into this function when testing */
IF_DISABLED(CONFIG_ZTEST, (static))
int logger_epacket_init(const struct device *dev)
{
	const struct dl_epacket_config *config = dev->config;
	struct dl_epacket_data *data = dev->data;
	uint16_t packet_size = epacket_interface_max_packet_size(config->backend);

	/* Setup common data structure */
	data->common.physical_blocks = UINT32_MAX;
	data->common.logical_blocks = UINT32_MAX;
	if (packet_size > config->interface_overhead) {
		data->common.block_size = packet_size - config->interface_overhead;
	} else {
		data->common.block_size = 0;
	}

	/* Register for callbacks on state changes */
	data->interface_cb.interface_state = epacket_interface_state;
	data->interface_cb.user_ctx = (void *)dev;
	epacket_register_callback(config->backend, &data->interface_cb);

	return data_logger_common_init(dev);
}

const struct data_logger_api data_logger_epacket_api = {
	.write = logger_epacket_write,
};

/* Network signature size on packets sent by the logger */
#define DL_SIGNATURE_SIZE(inst)                                                                    \
	(DT_INST_PROP(inst, device_auth)                                                           \
		 ? 0                                                                               \
		 : EPACKET_INTERFACE_NETWORK_SIGNATURE_SIZE(DT_INST_PROP(inst, epacket)))

#define DATA_LOGGER_DEFINE(inst)                                                                   \
	COMMON_CONFIG_PRE(inst);                                                                   \
	static struct dl_epacket_config config##inst = {                                           \
		.common = COMMON_CONFIG_INIT(inst, false, true, 1),                                \
		.backend = DEVICE_DT_GET(DT_INST_PROP(inst, epacket)),                             \
		.interface_overhead =                                                              \
			EPACKET_INTERFACE_PACKET_OVERHEAD(DT_INST_PROP(inst, epacket)) +           \
			DL_SIGNATURE_SIZE(inst),                                                   \
		.auth = DT_INST_PROP(inst, device_auth) ? EPACKET_AUTH_DEVICE                      \
							: EPACKET_AUTH_NETWORK,                    \
		.signature_size = DL_SIGNATURE_SIZE(inst),                                         \
	};                                                                                         \
	static struct dl_epacket_data data##inst;                                                  \
	DEVICE_DT_INST_DEFINE(inst, logger_epacket_init, NULL, &data##inst, &config##inst,         \
			      POST_KERNEL, 80, &data_logger_epacket_api);

#define DATA_LOGGER_DEFINE_WRAPPER(inst)                                                           \
	IF_ENABLED(DATA_LOGGER_DEPENDENCIES_MET(DT_DRV_INST(inst)), (DATA_LOGGER_DEFINE(inst)))

DT_INST_FOREACH_STATUS_OKAY(DATA_LOGGER_DEFINE_WRAPPER)
