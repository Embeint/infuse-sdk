/**
 * @file
 * @copyright 2025 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/kernel.h>

#include <zephyr/bluetooth/conn.h>

#include <infuse/states.h>
#include <infuse/types.h>
#include <infuse/drivers/watchdog.h>
#include <infuse/epacket/interface.h>
#include <infuse/epacket/packet.h>
#include <infuse/epacket/interface/epacket_bt_central.h>
#include <infuse/fs/kv_store.h>
#include <infuse/fs/kv_types.h>
#include <infuse/rpc/server.h>

LOG_MODULE_DECLARE(epacket, CONFIG_EPACKET_LOG_LEVEL);

#define FORWARDING_INTERFACE_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(embeint_epacket_bt_central)
#define FORWARDING_BUFFER_SIZE                                                                     \
	ROUND_UP(EPACKET_INTERFACE_MAX_PACKET(FORWARDING_INTERFACE_NODE), sizeof(void *))
#define FORWARDING_MAX_CONN CONFIG_EPACKET_FORWARDING_MAX_CONNECTIONS

struct conn_state {
	atomic_t flags;
	atomic_t gateway_initiated;
};

NET_BUF_POOL_DEFINE(epacket_forwarding_pool, CONFIG_EPACKET_FORWARDING_BUFFERS,
		    FORWARDING_BUFFER_SIZE, sizeof(struct epacket_tx_metadata), NULL);

static K_FIFO_DEFINE(packet_queue);
static K_FIFO_DEFINE(deferred_packet_queue);
static K_SEM_DEFINE(gateway_connection_slots, FORWARDING_MAX_CONN, FORWARDING_MAX_CONN);
static K_SEM_DEFINE(processor_wakeup, 0, 1);
static atomic_t deferred_packet_count;
static const struct device *epacket_backhaul;
static struct conn_state forwarding_state[CONFIG_BT_MAX_CONN];

INFUSE_WATCHDOG_REGISTER_SYS_INIT(forwarding_wdog, CONFIG_EPACKET_INFUSE_WATCHDOG, wdog_channel,
				  loop_period);

static struct net_buf *forwarding_buffer_alloc(void)
{
	return net_buf_alloc(&epacket_forwarding_pool, K_MSEC(10));
}

static void gateway_connection_slot_release(struct conn_state *state)
{
	if (atomic_cas(&state->gateway_initiated, true, false)) {
		k_sem_give(&gateway_connection_slots);
		k_sem_give(&processor_wakeup);
	}
}

static void epacket_forward_direct(struct net_buf *buf)
{
	struct epacket_forward_header *hdr;
	const struct device *forward_interface;
	struct epacket_interface_address_bt_le *dest_encoded;
	union epacket_interface_address dest;
	uint16_t forward_payload, forward_max_size;
	struct net_buf *tx;

	if (buf->len < (sizeof(*hdr) + sizeof(*dest_encoded))) {
		LOG_WRN("Invalid forwarding header");
		goto cleanup;
	}
	hdr = net_buf_pull_mem(buf, sizeof(*hdr));
	if (hdr->length < (sizeof(*hdr) + sizeof(*dest_encoded))) {
		LOG_WRN("Invalid forwarding header");
		goto cleanup;
	}

	/* Only Bluetooth addresses are currently handled */
	dest_encoded = net_buf_pull_mem(buf, sizeof(*dest_encoded));
	dest.bluetooth.type = dest_encoded->type;
	memcpy(dest.bluetooth.a.val, dest_encoded->addr, 6);

	/* Validate requested payload exists in the buffer */
	forward_payload = hdr->length - sizeof(*hdr) - sizeof(*dest_encoded);
	if (buf->len < forward_payload) {
		LOG_WRN("Insufficient payload bytes (%d < %d)", buf->len, forward_payload);
		goto cleanup;
	}

	switch (hdr->interface) {
	case EPACKET_INTERFACE_BT_CENTRAL:
		forward_interface = DEVICE_DT_GET_ONE(embeint_epacket_bt_central);
		break;
	default:
		LOG_WRN("Unknown interface ID: %d", hdr->interface);
		goto cleanup;
	}

	/* Validate that forwarding interface can support required packet size */
	forward_max_size = epacket_interface_max_packet_size(forward_interface);
	if (forward_max_size < forward_payload) {
		LOG_WRN("Insufficient packet size (%d < %d)", forward_max_size, forward_payload);
		goto cleanup;
	}

	/* Allocate buffer for forwarded message */
	tx = forwarding_buffer_alloc();
	if (tx == NULL) {
		LOG_WRN("Unable to allocate buffer");
		goto cleanup;
	}

	epacket_set_tx_metadata(tx, EPACKET_AUTH_REMOTE_ENCRYPTED, 0, 0, dest);
	net_buf_add_mem(tx, buf->data, forward_payload);

	epacket_queue(forward_interface, tx);

cleanup:
	net_buf_unref(buf);
}

void epacket_packet_forward(struct net_buf *buf)
{
	struct epacket_rx_metadata *meta = net_buf_user_data(buf);

	if ((meta->auth != EPACKET_AUTH_DEVICE) && (meta->auth != EPACKET_AUTH_NETWORK)) {
		LOG_WRN("Cannot handle forwarding packet with failed auth (%d)", meta->auth);
		net_buf_unref(buf);
		return;
	}

	epacket_backhaul = meta->interface;
	if (meta->type == INFUSE_EPACKET_FORWARD) {
		epacket_forward_direct(buf);
	} else if (meta->type == INFUSE_EPACKET_FORWARD_AUTO_CONN) {
		/* Push the buffer into the FIFO for the thread to handle */
		k_fifo_put(&packet_queue, buf);
		k_sem_give(&processor_wakeup);
	}
}

static int ensure_bt_connection(const struct device *backhaul,
				union epacket_interface_address *address, uint8_t flags,
				uint32_t conn_timeout_ms, k_timeout_t idle_timeout,
				k_timeout_t absolute_timeout, bool *connection_deferred)
{
	struct epacket_bt_gatt_connect_params params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.peer = address->bluetooth,
		.inactivity_timeout = idle_timeout,
		.absolute_timeout = absolute_timeout,
		.conn_timeout_ms = conn_timeout_ms,
		.preferred_phy = BT_GAP_LE_PHY_2M,
		.subscribe_commands = true,
		.subscribe_data = flags & EPACKET_FORWARD_AUTO_CONN_SUB_DATA,
		.subscribe_logging = false,
		.existing_only = true,
		/* Packets from the device must fit within the backhaul */
		.att_mtu_limit = epacket_bt_gatt_forward_mtu(backhaul),
	};
	struct epacket_read_response security_info;
	struct bt_conn_info conn_info;
	struct bt_conn *conn = NULL;
	struct conn_state *state;
	uint8_t state_flags;
	bool throughput_limit = false;
	bool slot_claimed;
	bool already;
	int conn_idx;
	int rc;

	*connection_deferred = false;

	/* First try to reuse a connection without consuming a gateway slot. The connect
	 * helper must not create one during this attempt, otherwise an external connection
	 * disappearing here could bypass the gateway limit.
	 */
	slot_claimed = false;

#ifdef CONFIG_KV_STORE_KEY_BLUETOOTH_THROUGHPUT_LIMIT
	struct kv_bluetooth_throughput_limit limit = {0};

	if (KV_STORE_READ(KV_KEY_BLUETOOTH_THROUGHPUT_LIMIT, &limit) != sizeof(limit)) {
		limit.limit_kbps = 0;
	}
	throughput_limit = limit.limit_kbps > 0;

	if (throughput_limit && (limit.limit_kbps < 500) &&
	    (flags & EPACKET_FORWARD_AUTO_CONN_PRIORITISE_UPLINK)) {
		/* A low throughput limit is requested together with uplink prioritisation.
		 * Based on this we want to request the 1 Mbit PHY to provide a more stable
		 * connection, since the throughput from the 2 Mbit PHY doesn't matter.
		 */
		LOG_INF("Requesting 1 Mbit PHY");
		params.preferred_phy = BT_GAP_LE_PHY_1M;
	}
#endif /* CONFIG_KV_STORE_KEY_BLUETOOTH_THROUGHPUT_LIMIT */

	state_flags = flags & (EPACKET_FORWARD_AUTO_CONN_SINGLE_RPC |
			       EPACKET_FORWARD_AUTO_CONN_DC_NOTIFICATION);
	if (throughput_limit && (flags & EPACKET_FORWARD_AUTO_CONN_PRIORITISE_UPLINK)) {
		state_flags |= EPACKET_FORWARD_AUTO_CONN_PRIORITISE_UPLINK;
	}

retry:
	/* Reuse an existing connection, or create one after reserving a gateway slot. */
	rc = epacket_bt_gatt_connect(&conn, &params, &security_info, &already);
	if (rc != 0) {
		if (params.existing_only && !already && (rc == -ENOTCONN)) {
			if (k_sem_take(&gateway_connection_slots, K_NO_WAIT) != 0) {
				*connection_deferred = true;
				return 0;
			}
			slot_claimed = true;
			params.existing_only = false;
			goto retry;
		}
		/* Connection failed */
		if (slot_claimed) {
			k_sem_give(&gateway_connection_slots);
		}
		return rc;
	}
	if (already && slot_claimed) {
		/* Existing connections do not consume a gateway connection slot. */
		k_sem_give(&gateway_connection_slots);
		slot_claimed = false;
	}
	__ASSERT(already || slot_claimed, "Created connection without a gateway slot");

	/* Record ownership before doing any further GATT operations so a concurrent
	 * disconnect can return the slot. If the disconnect completed before the
	 * ownership flag was stored, detect that state and return the slot here.
	 */
	conn_idx = bt_conn_index(conn);
	state = &forwarding_state[conn_idx];
	atomic_set(&state->flags, state_flags);
	if (!already) {
		atomic_set(&state->gateway_initiated, true);
	}
	if ((bt_conn_get_info(conn, &conn_info) != 0) ||
	    (conn_info.state != BT_CONN_STATE_CONNECTED)) {
		gateway_connection_slot_release(state);
		atomic_set(&state->flags, 0);
		bt_conn_unref(conn);
		return -ENOTCONN;
	}

#ifdef CONFIG_KV_STORE_KEY_BLUETOOTH_THROUGHPUT_LIMIT
	if (limit.limit_kbps > 0) {
		LOG_INF("Requesting throughput limit of %d kbps", limit.limit_kbps);
		/* Throughput limit has been set */
		rc = epacket_bt_gatt_rate_throughput_request(conn, limit.limit_kbps);
		if (rc != 0) {
			LOG_WRN("Failed to request throughput limit (%d)", rc);
		}
	}
#endif /* CONFIG_KV_STORE_KEY_BLUETOOTH_THROUGHPUT_LIMIT */

	if (throughput_limit && (flags & EPACKET_FORWARD_AUTO_CONN_PRIORITISE_UPLINK)) {
		infuse_state_set_timeout(INFUSE_STATE_HIGH_PRIORITY_UPLINK, 2);
	}

	/* Unreference the connection for the idle timeout */
	bt_conn_unref(conn);
	return 0;
}

static void send_conn_terminated(const struct device *backhaul, int16_t reason,
				 const bt_addr_le_t *dst)
{
	struct epacket_interface_address_bt_le if_address;
	struct epacket_conn_terminated terminated = {
		.interface = EPACKET_INTERFACE_BT_CENTRAL,
		.reason = reason,
	};
	struct net_buf *tx;

	/* Allocate the packet */
	tx = epacket_alloc_tx_for_interface(backhaul, EPACKET_AUTH_DEVICE, K_NO_WAIT);
	if (tx == NULL) {
		return;
	}

	if_address.type = dst->type;
	memcpy(if_address.addr, dst->a.val, sizeof(if_address.addr));

	/* Send the INFUSE_EPACKET_CONN_TERMINATED packet */
	epacket_set_tx_metadata(tx, EPACKET_AUTH_DEVICE, 0, INFUSE_EPACKET_CONN_TERMINATED,
				EPACKET_ADDR_ALL);
	net_buf_add_mem(tx, &terminated, sizeof(terminated));
	net_buf_add_mem(tx, &if_address, sizeof(if_address));
	epacket_queue(backhaul, tx);
	LOG_DBG("Queued CONN_TERMINATED");
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	int conn_id = bt_conn_index(conn);
	struct conn_state *state = &forwarding_state[conn_id];

	if (atomic_get(&state->flags) & EPACKET_FORWARD_AUTO_CONN_DC_NOTIFICATION) {
		send_conn_terminated(epacket_backhaul, reason, bt_conn_get_dst(conn));
	}
	gateway_connection_slot_release(state);

	/* Clear the masks */
	atomic_set(&state->flags, 0);
}

bool bt_central_packet_received(struct net_buf *buf, bool decrypted, void *user_ctx)
{
	struct epacket_rx_metadata *meta = net_buf_user_data(buf);
	struct bt_conn *conn = NULL;
	struct conn_state *state;
	int conn_id, rc;

	/* Find the associated connection object */
	conn = bt_conn_lookup_addr_le(BT_ID_DEFAULT, &meta->interface_address.bluetooth);
	if (conn == NULL) {
		/* Connection disconnected between RX and now */
		return true;
	}
	conn_id = bt_conn_index(conn);
	state = &forwarding_state[conn_id];

	if (atomic_get(&state->flags) & EPACKET_FORWARD_AUTO_CONN_PRIORITISE_UPLINK) {
		/* Data received on the link, continue prioritising it */
		infuse_state_set_timeout(INFUSE_STATE_HIGH_PRIORITY_UPLINK, 2);
	}

	/* Is this RPC_RSP received on a connection with EPACKET_FORWARD_AUTO_CONN_SINGLE_RPC */
	if ((meta->type == INFUSE_RPC_RSP) &&
	    (atomic_get(&state->flags) & EPACKET_FORWARD_AUTO_CONN_SINGLE_RPC)) {
		LOG_INF("Initiating disconnect due to RPC_RSP");
		rc = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		if (rc != 0) {
			LOG_ERR("Failed to initiate disconnection (%d)", rc);
		}
	}
	bt_conn_unref(conn);
	return true;
}

static bool forward_auto_conn_process_one(struct net_buf *buf)
{
	struct epacket_forward_auto_conn_header *hdr;
	const struct device *forward_interface;
	struct epacket_interface_address_bt_le *dest_encoded;
	union epacket_interface_address dest;
	uint16_t forward_payload, forward_max_size;
	struct epacket_rx_metadata *meta;
	struct net_buf *tx;
	bool connection_deferred;
	int rc;

	meta = net_buf_user_data(buf);

	if (buf->len < (sizeof(*hdr) + sizeof(*dest_encoded))) {
		LOG_WRN("Invalid auto conn header");
		return false;
	}
	hdr = (void *)buf->data;
	if (hdr->length < (sizeof(*hdr) + sizeof(*dest_encoded))) {
		LOG_WRN("Invalid forwarding header");
		return false;
	}

	switch (hdr->interface) {
	case EPACKET_INTERFACE_BT_CENTRAL:
		forward_interface = DEVICE_DT_GET_ONE(embeint_epacket_bt_central);
		break;
	default:
		LOG_WRN("Unknown interface ID: %d", hdr->interface);
		return false;
	}

	/* Only Bluetooth addresses are currently handled */
	dest_encoded = (void *)(buf->data + sizeof(*hdr));
	dest.bluetooth.type = dest_encoded->type;
	memcpy(dest.bluetooth.a.val, dest_encoded->addr, 6);

	/* Validate requested payload exists in the buffer */
	forward_payload = hdr->length - sizeof(*hdr) - sizeof(*dest_encoded);
	if (buf->len < (sizeof(*hdr) + sizeof(*dest_encoded) + forward_payload)) {
		LOG_WRN("Insufficient payload bytes");
		return false;
	}

	/* Validate that forwarding interface can support required packet size */
	forward_max_size = epacket_interface_max_packet_size(forward_interface);
	if (forward_max_size < forward_payload) {
		LOG_WRN("Insufficient packet size (%d < %d)", forward_max_size, forward_payload);
		return false;
	}

	/* Ensure we have a valid Bluetooth connection before sending */
	rc = ensure_bt_connection(meta->interface, &dest, hdr->flags,
				  (uint32_t)hdr->conn_timeout * MSEC_PER_SEC,
				  K_SECONDS(hdr->conn_idle_timeout),
				  K_SECONDS(hdr->conn_absolute_timeout), &connection_deferred);
	if (connection_deferred) {
		return true;
	}
	if (rc != 0) {
		if (hdr->flags & EPACKET_FORWARD_AUTO_CONN_DC_NOTIFICATION) {
			send_conn_terminated(meta->interface, rc, &dest.bluetooth);
		}
		return false;
	}

	/* Allocate buffer for forwarded message */
	tx = forwarding_buffer_alloc();
	if (tx == NULL) {
		LOG_WRN("Unable to allocate buffer");
		return false;
	}

	/* Copy across to the TX message, push to transmit queue */
	epacket_set_tx_metadata(tx, EPACKET_AUTH_REMOTE_ENCRYPTED, 0, 0, dest);
	net_buf_add_mem(tx, buf->data + sizeof(*hdr) + sizeof(*dest_encoded), forward_payload);
	epacket_queue(forward_interface, tx);
	return false;
}

static void forward_auto_conn_processor(void *a, void *b, void *c)
{
	const struct device *bt_central = DEVICE_DT_GET_ONE(embeint_epacket_bt_central);
	static struct epacket_interface_cb bt_central_cb;
	static struct bt_conn_cb conn_cb;
	struct net_buf *buf;

	k_thread_name_set(NULL, "auto_conn_forward");

	/* Callback registration */
	conn_cb.disconnected = disconnected;
	bt_conn_cb_register(&conn_cb);
	bt_central_cb.packet_received = bt_central_packet_received;
	epacket_register_callback(bt_central, &bt_central_cb);

	/* Register watchdog */
	infuse_watchdog_thread_register(wdog_channel, _current);

	for (;;) {
		/* Wake for new packets, released connection slots, or watchdog servicing. */
		(void)k_sem_take(&processor_wakeup, loop_period);
		infuse_watchdog_feed(wdog_channel);

		/* Always process newly arrived packets first so traffic for existing
		 * connections is not blocked by packets waiting for a new connection.
		 */
		while ((buf = k_fifo_get(&packet_queue, K_NO_WAIT)) != NULL) {
			if (forward_auto_conn_process_one(buf)) {
				k_fifo_put(&deferred_packet_queue, buf);
				atomic_inc(&deferred_packet_count);
			} else {
				net_buf_unref(buf);
			}
			infuse_watchdog_feed(wdog_channel);
		}

		/* Retry each deferred packet at most once per wakeup. Packets that still
		 * cannot claim a slot go back to the tail without causing a busy loop.
		 */
		atomic_val_t deferred = atomic_get(&deferred_packet_count);

		for (atomic_val_t i = 0; i < deferred; i++) {
			buf = k_fifo_get(&deferred_packet_queue, K_NO_WAIT);
			if (buf == NULL) {
				break;
			}
			if (forward_auto_conn_process_one(buf)) {
				k_fifo_put(&deferred_packet_queue, buf);
			} else {
				atomic_dec(&deferred_packet_count);
				net_buf_unref(buf);
			}
			infuse_watchdog_feed(wdog_channel);
		}

		infuse_watchdog_feed(wdog_channel);
	}
}

K_THREAD_DEFINE(auto_conn_thread, 2048, forward_auto_conn_processor, NULL, NULL, NULL, 5, 0, 0);
