/**
 * Copyright (c) 2024 Embeint Holdings Pty Ltd
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/random/random.h>
#include <zephyr/bluetooth/hci_types.h>

#include <string.h>

#include "bs_types.h"
#include "bs_tracing.h"
#include "time_machine.h"
#include "bstests.h"

#include <infuse/data_logger/high_level/tdf.h>
#include <infuse/tdf/definitions.h>
#include <infuse/epacket/interface.h>
#include <infuse/epacket/interface/common.h>
#include <infuse/epacket/interface/epacket_bt.h>
#include <infuse/epacket/interface/epacket_bt_adv.h>
#include <infuse/epacket/interface/epacket_bt_central.h>
#include <infuse/epacket/interface/epacket_dummy.h>
#include <infuse/epacket/packet.h>
#include <infuse/bluetooth/gatt.h>
#include <infuse/fs/kv_store.h>
#include <infuse/fs/kv_types.h>
#include <infuse/fs/littlefs.h>
#include <infuse/reboot.h>
#include <infuse/rpc/types.h>
#include <infuse/rpc/client.h>
#include <infuse/rpc/errors.h>
#include <infuse/security.h>
#include <infuse/states.h>

#define FAIL(...)                                                                                  \
	do {                                                                                       \
		bst_result = Failed;                                                               \
		bs_trace_error_time_line(__VA_ARGS__);                                             \
	} while (0)

#define PASS(...)                                                                                  \
	do {                                                                                       \
		bst_result = Passed;                                                               \
		bs_trace_info_time(1, "PASSED: " __VA_ARGS__);                                     \
	} while (0)

#define WAIT_SECONDS 30                            /* seconds */
#define WAIT_TIME    (WAIT_SECONDS * USEC_PER_SEC) /* microseconds*/

int epacket_bt_gatt_encrypt(struct net_buf *buf);

uint8_t mem_buffer[1024];
extern enum bst_result_t bst_result;
static K_SEM_DEFINE(epacket_adv_received, 0, 1);
static K_SEM_DEFINE(bt_connected, 0, 1);
static K_SEM_DEFINE(bt_disconnected, 0, 1);
static K_SEM_DEFINE(reboot_request, 0, 1);
static uint64_t adv_infuse_id;
static bt_addr_le_t adv_device;
static atomic_t received_packets;

LOG_MODULE_REGISTER(app, LOG_LEVEL_INF);

int infuse_reboot_state_query(struct infuse_reboot_state *state)
{
	return -ENOENT;
}

void infuse_reboot(enum infuse_reboot_reason reason, uint32_t info1, uint32_t info2)
{
	k_sem_give(&reboot_request);
}

void infuse_reboot_delayed(enum infuse_reboot_reason reason, uint32_t info1, uint32_t info2,
			   k_timeout_t delay)
{
	k_sem_give(&reboot_request);
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	k_sem_give(&bt_connected);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	k_sem_give(&bt_disconnected);
}

static struct bt_conn_cb conn_cb = {
	.connected = connected,
	.disconnected = disconnected,
};

#define CONCURRENT_CONNECT_THREADS 2

struct concurrent_connect_context {
	struct epacket_bt_gatt_connect_params params;
	struct epacket_read_response security;
	struct bt_conn *conn;
	struct k_sem done;
	bool already;
	int rc;
};

K_THREAD_STACK_ARRAY_DEFINE(concurrent_connect_stacks, CONCURRENT_CONNECT_THREADS, 2048);
static struct k_thread concurrent_connect_threads[CONCURRENT_CONNECT_THREADS];

static void concurrent_connect_thread(void *p1, void *p2, void *p3)
{
	struct concurrent_connect_context *context = p1;

	context->rc = epacket_bt_gatt_connect(&context->conn, &context->params, &context->security,
					      &context->already);
	k_sem_give(&context->done);
}

static void common_init(void)
{
	k_sem_reset(&epacket_adv_received);
	k_sem_reset(&bt_connected);
	k_sem_reset(&bt_disconnected);
	received_packets = 0;
}

static void epacket_bt_adv_receive_handler(struct net_buf *buf)
{
	struct epacket_rx_metadata *meta = net_buf_user_data(buf);

	LOG_INF("RX Type: %02X Flags: %04X Auth: %d Len: %d RSSI: %ddBm", meta->type, meta->flags,
		meta->auth, buf->len, meta->rssi);
	adv_infuse_id = meta->packet_device_id;
	adv_device = meta->interface_address.bluetooth;
	atomic_inc(&received_packets);

	net_buf_unref(buf);

	k_sem_give(&epacket_adv_received);
}

static void send_rpc(uint32_t request_id, uint16_t command_id, void *params, size_t params_len)
{
	const struct device *epacket_dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));
	struct epacket_dummy_frame header = {
		.type = INFUSE_RPC_CMD,
		.auth = EPACKET_AUTH_DEVICE,
		.flags = 0x0000,
	};
	struct infuse_rpc_req_header *h = params;

	h->command_id = command_id;
	h->request_id = request_id;

	/* Push command at RPC server */
	epacket_dummy_receive(epacket_dummy, &header, params, params_len);
}

static struct net_buf *expect_response(uint32_t request_id, uint16_t command_id, int rc)
{
	struct k_fifo *response_queue = epacket_dummmy_transmit_fifo_get();
	struct infuse_rpc_rsp_header *response;
	struct epacket_dummy_frame *frame;
	struct net_buf *rsp;

	/* Response was sent */
	rsp = k_fifo_get(response_queue, K_SECONDS(10));
	if (rsp == NULL) {
		LOG_ERR("No response");
		return NULL;
	}
	frame = net_buf_pull_mem(rsp, sizeof(struct epacket_dummy_frame));
	if (frame->type != INFUSE_RPC_RSP) {
		LOG_ERR("Unexpected response type (%d != %d)", INFUSE_RPC_RSP, frame->type);
		return NULL;
	}
	response = (void *)rsp->data;

	/* Parameters match what we expect */
	if (request_id != response->request_id) {
		LOG_ERR("Unexpected request ID (%08X != %08X)", response->request_id, request_id);
		return NULL;
	}
	if (rc != response->return_code) {
		LOG_ERR("Unexpected return code (%d != %d)", response->return_code, rc);
		return NULL;
	}

	/* Return the response */
	return rsp;
}

static void main_epacket_bt_basic_broadcast(void)
{
	struct tdf_announce_v2 announce = {0};

	LOG_INF("Starting send");

	/* Burst send some packets */
	for (int i = 0; i < 5; i++) {
		k_sleep(K_USEC(sys_rand32_get() % 10000));
		TDF_DATA_LOGGER_LOG(TDF_DATA_LOGGER_BT_ADV | TDF_DATA_LOGGER_BT_PERIPHERAL,
				    TDF_ANNOUNCE_V2, 0, &announce);
		tdf_data_logger_flush(TDF_DATA_LOGGER_BT_ADV | TDF_DATA_LOGGER_BT_PERIPHERAL);
	}
	k_sleep(K_MSEC(500));

	/* Send 5 packets with spacing */
	for (int i = 0; i < 8; i++) {
		k_sleep(K_MSEC(1000));
		k_sleep(K_USEC(sys_rand32_get() % 10000));
		LOG_INF("TX %d", i);
		announce.uptime = k_uptime_seconds();
		TDF_DATA_LOGGER_LOG(TDF_DATA_LOGGER_BT_ADV | TDF_DATA_LOGGER_BT_PERIPHERAL,
				    TDF_ANNOUNCE_V2, 0, &announce);
		tdf_data_logger_flush(TDF_DATA_LOGGER_BT_ADV | TDF_DATA_LOGGER_BT_PERIPHERAL);
	}
	k_sleep(K_MSEC(1000));

	PASS("Advertising gateway complete\n");
}

static void main_gateway_scan(void)
{
	const struct device *epacket_bt_adv = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_adv));
	int rc;

	common_init();
	epacket_set_receive_handler(epacket_bt_adv, epacket_bt_adv_receive_handler);
	rc = epacket_receive(epacket_bt_adv, K_FOREVER);
	if (rc < 0) {
		FAIL("Failed to start ePacket receive (%d)\n", rc);
		return;
	}

	LOG_INF("Waiting for packets");
	k_sleep(K_SECONDS(9));

	rc = epacket_receive(epacket_bt_adv, K_NO_WAIT);
	if (rc < 0) {
		FAIL("Failed to stop ePacket receive (%d)\n", rc);
		return;
	}

	if (atomic_get(&received_packets) < 10) {
		FAIL("Failed to receive expected packets\n");
	} else {
		PASS("Received %d packets from advertiser\n", atomic_get(&received_packets));
	}
}

static void main_gateway_scan_suspend(void)
{
	const struct device *epacket_bt_adv = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_adv));
	int rc;

	common_init();
	epacket_set_receive_handler(epacket_bt_adv, epacket_bt_adv_receive_handler);

	/* Suspend and resume while not scanning does nothing */
	epacket_bt_adv_scan_suspend();
	epacket_bt_adv_scan_resume();

	/* Start scanning while suspended */
	epacket_bt_adv_scan_suspend();
	rc = epacket_receive(epacket_bt_adv, K_FOREVER);
	if (rc < 0) {
		FAIL("Failed to start ePacket receive (%d)\n", rc);
		return;
	}

	/* No data received to start with */
	if (k_sem_take(&epacket_adv_received, K_MSEC(1100)) != -EAGAIN) {
		FAIL("Received ePacket while suspended\n");
		return;
	}

	/* Reference counted API, so the resume should not actually resume */
	epacket_bt_adv_scan_suspend();
	epacket_bt_adv_scan_resume();
	if (k_sem_take(&epacket_adv_received, K_MSEC(1100)) != -EAGAIN) {
		FAIL("Received ePacket while suspended\n");
		return;
	}

	/* Unblock the scanning, data received */
	epacket_bt_adv_scan_resume();
	if (k_sem_take(&epacket_adv_received, K_MSEC(1100)) != 0) {
		FAIL("Failed to receive ePacket after resume\n");
		return;
	}

	/* Suspend the scanning again */
	epacket_bt_adv_scan_suspend();
	if (k_sem_take(&epacket_adv_received, K_MSEC(1100)) != -EAGAIN) {
		FAIL("Received ePacket while suspended\n");
		return;
	}

	/* Halt scanning manually */
	rc = epacket_receive(epacket_bt_adv, K_NO_WAIT);
	if (rc < 0) {
		FAIL("Failed to stop ePacket receive (%d)\n", rc);
		return;
	}

	/* Unblock the scanning, but still no packets should be received */
	epacket_bt_adv_scan_resume();
	if (k_sem_take(&epacket_adv_received, K_MSEC(1100)) != -EAGAIN) {
		FAIL("Received ePacket after halt\n");
		return;
	}

	PASS("Scan suspend passed\n");
}

static void main_gateway_scan_suspend_wdog(void)
{
	const struct device *epacket_bt_adv = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_adv));
	int rc;

	common_init();
	epacket_set_receive_handler(epacket_bt_adv, epacket_bt_adv_receive_handler);
	rc = epacket_receive(epacket_bt_adv, K_FOREVER);
	if (rc < 0) {
		FAIL("Failed to start ePacket receive (%d)\n", rc);
		return;
	}
	if (k_sem_take(&epacket_adv_received, K_MSEC(1100)) != 0) {
		FAIL("Failed to receive ePacket\n");
		return;
	}

	/* Suspend for longer than the scan watchdog period */
	epacket_bt_adv_scan_suspend();
	k_sem_reset(&epacket_adv_received);
	if (k_sem_take(&epacket_adv_received,
		       K_SECONDS(2 * CONFIG_EPACKET_INTERFACE_BT_ADV_SCAN_WATCHDOG_SEC + 1)) !=
	    -EAGAIN) {
		FAIL("Scan watchdog restarted scanning while suspended\n");
		return;
	}

	/* Scanning restarts on resume */
	epacket_bt_adv_scan_resume();
	if (k_sem_take(&epacket_adv_received, K_MSEC(1100)) != 0) {
		FAIL("Failed to receive ePacket after resume\n");
		return;
	}

	rc = epacket_receive(epacket_bt_adv, K_NO_WAIT);
	if (rc < 0) {
		FAIL("Failed to stop ePacket receive (%d)\n", rc);
		return;
	}

	PASS("Scan watchdog respected suspension\n");
}

static void main_gateway_scan_wdog(void)
{
	const struct device *epacket_bt_adv = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_adv));
	int rc;

	common_init();
	epacket_set_receive_handler(epacket_bt_adv, epacket_bt_adv_receive_handler);
	rc = epacket_receive(epacket_bt_adv, K_FOREVER);
	if (rc < 0) {
		FAIL("Failed to start ePacket receive (%d)\n", rc);
		return;
	}

	/* Pretend the controller is broken by manually stopping the scanning */
	rc = bt_le_scan_stop();
	if (rc < 0) {
		FAIL("Failed to manually stop Bluetooth scanning (%d)\n", rc);
	}

	LOG_INF("Expect the watchdog to restart the scanning after %d seconds",
		CONFIG_EPACKET_INTERFACE_BT_ADV_SCAN_WATCHDOG_SEC);
	k_sleep(K_SECONDS(9));

	rc = epacket_receive(epacket_bt_adv, K_NO_WAIT);
	if (rc < 0) {
		FAIL("Failed to stop ePacket receive (%d)\n", rc);
		return;
	}

	if (atomic_get(&received_packets) < 3) {
		FAIL("Failed to receive expected packets\n");
	} else {
		PASS("Received %d packets despite 'broken' controller\n",
		     atomic_get(&received_packets));
	}
}

#ifdef CONFIG_EPACKET_INTERFACE_BT_ADV_FALLBACK_SCAN_CALLBACK
static int custom_callbacks_observed;

static void app_scan_cb(const bt_addr_le_t *addr, int8_t rssi, uint8_t adv_type,
			struct net_buf_simple *buf)
{
	LOG_HEXDUMP_INF(buf->data, buf->len, "PACKET");
	LOG_INF("TYPE: %d RSSI: %d dBm", adv_type, rssi);
	custom_callbacks_observed += 1;
}

#endif /* CONFIG_EPACKET_INTERFACE_BT_ADV_FALLBACK_SCAN_CALLBACK */

static void main_gateway_scan_app_cb(void)
{
#ifdef CONFIG_EPACKET_INTERFACE_BT_ADV_FALLBACK_SCAN_CALLBACK
	const struct device *epacket_bt_adv = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_adv));
	int rc;

	common_init();
	epacket_set_receive_handler(epacket_bt_adv, epacket_bt_adv_receive_handler);
	rc = epacket_receive(epacket_bt_adv, K_FOREVER);
	if (rc < 0) {
		FAIL("Failed to start ePacket receive (%d)\n", rc);
		return;
	}

	/* 2 seconds without the callback set */
	k_sleep(K_SECONDS(2));
	if (custom_callbacks_observed != 0) {
		FAIL("Callbacks observed without setting? (%d)\n", custom_callbacks_observed);
		return;
	}

	/* Set the callback, continue observing for 4 seconds */
	epacket_bt_adv_set_fallback_scan_callback(app_scan_cb);
	k_sleep(K_SECONDS(4));

	/* Disable the receiving */
	rc = epacket_receive(epacket_bt_adv, K_NO_WAIT);
	if (rc < 0) {
		FAIL("Failed to stop ePacket receive (%d)\n", rc);
		return;
	}

	/* Validate callback was run */
	if (custom_callbacks_observed == 0) {
		FAIL("No callbacks observed\n");
		return;
	}
	PASS("User callbacks observed\n");
#else
	FAIL("Application callbacks not supported\n");
#endif /* CONFIG_EPACKET_INTERFACE_BT_ADV_FALLBACK_SCAN_CALLBACK */
}

static int observe_peers(bt_addr_le_t *addr, uint8_t num)
{
	const struct device *epacket_bt_adv = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_adv));
	uint8_t observed = 0;

	epacket_set_receive_handler(epacket_bt_adv, epacket_bt_adv_receive_handler);
	LOG_INF("Starting Bluetooth peer observation");
	if (epacket_receive(epacket_bt_adv, K_FOREVER) < 0) {
		return -1;
	}

	while (observed < num) {
retry:
		/* Wait for packet so we know the peer address */
		if (k_sem_take(&epacket_adv_received, K_SECONDS(3)) < 0) {
			return -1;
		}
		/* Check if we already found this device */
		for (int i = 0; i < observed; i++) {
			if (bt_addr_le_cmp(&addr[i], &adv_device) == 0) {
				goto retry;
			}
		}
		addr[observed++] = adv_device;
	}

	/* Zephyr Bluetooth controller doesn't support simultaneous scan + conn */
	if (epacket_receive(epacket_bt_adv, K_NO_WAIT) < 0) {
		return -1;
	}
	k_sleep(K_MSEC(10));
	return 0;
}

static void main_gateway_connect(void)
{
	struct epacket_bt_gatt_connect_params params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_FOREVER,
		.absolute_timeout = K_FOREVER,
		.conn_timeout_ms = 3000,
		.preferred_phy = BT_GAP_LE_PHY_NONE,
		.subscribe_commands = false,
		.subscribe_data = false,
		.subscribe_logging = false,
	};
	struct epacket_read_response security_info;
	struct bt_conn *conn = NULL, *conn2 = NULL;
	bool already;
	int8_t rssi;
	int rc;

	common_init();
	if (observe_peers(&params.peer, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	for (int i = 0; i < 5; i++) {
		/* Initiate connection */
		params.subscribe_commands = i % 2;
		params.subscribe_data = i % 2;
		params.subscribe_logging = i % 2;
		rc = epacket_bt_gatt_connect(&conn, &params, &security_info, &already);
		if (rc != 0) {
			FAIL("Failed to connect to peer\n");
			return;
		}
		if (already) {
			FAIL("Thought connection already present\n");
			return;
		}

		/* Same connection again should pass with RC == 1 */
		rc = epacket_bt_gatt_connect(&conn2, &params, &security_info, &already);
		if (rc != 0) {
			FAIL("Failed to detect existing connection\n");
			return;
		}
		if (!already) {
			FAIL("Didn't detect already present connection\n");
			return;
		}
		bt_conn_unref(conn2);
		conn2 = NULL;

		/* Wait a little while */
		k_sleep(K_MSEC(200));
		/* Check the connection rssi */
		rssi = bt_conn_rssi(conn);
		if (rssi == 0) {
			FAIL("RSSI measurement not updated\n");
			return;
		}
		/* Terminate the connection */
		rc = bt_conn_disconnect_sync(conn);
		if (rc < 0) {
			FAIL("Failed to disconnect from peer\n");
			return;
		}
		bt_conn_unref(conn);
		conn = NULL;
	}

	k_sleep(K_SECONDS(1));

	PASS("Gateway connect passed\n");
}

static void main_gateway_connect_concurrent(void)
{
	struct epacket_bt_gatt_connect_params params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_FOREVER,
		.absolute_timeout = K_FOREVER,
		.conn_timeout_ms = 3000,
		.preferred_phy = BT_GAP_LE_PHY_NONE,
	};
	struct concurrent_connect_context contexts[CONCURRENT_CONNECT_THREADS];
	struct epacket_read_response expected_security;
	struct bt_conn *conn = NULL;
	bool high_priority_returned_early;
	bool already;
	int rc;

	common_init();
	if (observe_peers(&params.peer, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	/* Establish the connection before testing concurrent reuse of it. */
	rc = epacket_bt_gatt_connect(&conn, &params, &expected_security, &already);
	if (rc != 0) {
		FAIL("Failed to connect to peer (%d)\n", rc);
		return;
	}

	for (int i = 0; i < CONCURRENT_CONNECT_THREADS; i++) {
		contexts[i] = (struct concurrent_connect_context){
			.params = params,
		};
		memset(&contexts[i].security, 0xA5, sizeof(contexts[i].security));
		k_sem_init(&contexts[i].done, 0, 1);
	}

	/* Queue the lower-priority read first. Both reads used to wait on the same
	 * per-connection signal, which wakes the highest-priority waiter regardless
	 * of which read completed. The second caller could therefore return before
	 * its own callback and leave stack-based GATT parameters pending.
	 */
	k_thread_create(&concurrent_connect_threads[0], concurrent_connect_stacks[0],
			K_THREAD_STACK_SIZEOF(concurrent_connect_stacks[0]),
			concurrent_connect_thread, &contexts[0], NULL, NULL, K_PRIO_PREEMPT(6), 0,
			K_NO_WAIT);
	k_sleep(K_MSEC(1));
	k_thread_create(&concurrent_connect_threads[1], concurrent_connect_stacks[1],
			K_THREAD_STACK_SIZEOF(concurrent_connect_stacks[1]),
			concurrent_connect_thread, &contexts[1], NULL, NULL, K_PRIO_PREEMPT(5), 0,
			K_NO_WAIT);

	rc = k_sem_take(&contexts[1].done, K_SECONDS(5));
	if (rc != 0) {
		FAIL("High-priority concurrent connect timed out\n");
		high_priority_returned_early = false;
	} else {
		high_priority_returned_early = memcmp(&contexts[1].security, &expected_security,
						      sizeof(expected_security)) != 0;
	}
	if (k_sem_take(&contexts[0].done, K_SECONDS(5)) != 0) {
		FAIL("Low-priority concurrent connect timed out\n");
	}

	for (int i = 0; i < CONCURRENT_CONNECT_THREADS; i++) {
		(void)k_thread_join(&concurrent_connect_threads[i], K_SECONDS(1));
		if (contexts[i].rc != 0 || !contexts[i].already) {
			FAIL("Concurrent connect %d failed (%d, already %d)\n", i, contexts[i].rc,
			     contexts[i].already);
		}
		if (contexts[i].conn != NULL) {
			bt_conn_unref(contexts[i].conn);
		}
	}
	if (high_priority_returned_early) {
		FAIL("Concurrent connect returned before its GATT read completed\n");
	}

	rc = bt_conn_disconnect_sync(conn);
	bt_conn_unref(conn);
	if (rc < 0) {
		FAIL("Failed to disconnect from peer\n");
		return;
	}

	PASS("Concurrent gateway connects completed their own GATT reads\n");
}

static int connect_expect_duration(struct bt_conn **conn,
				   struct epacket_bt_gatt_connect_params *params,
				   struct epacket_read_response *security, bool expected_already,
				   int64_t max_duration_ms)
{
	int64_t start_time = k_uptime_get();
	bool already;
	int rc;

	rc = epacket_bt_gatt_connect(conn, params, security, &already);
	if (rc != 0) {
		FAIL("Failed to connect to peer (%d)\n", rc);
		return rc;
	}
	if (already != expected_already) {
		FAIL("Unexpected already status (%d != %d)\n", already, expected_already);
		return -EINVAL;
	}
	if (k_uptime_get() - start_time > max_duration_ms) {
		FAIL("Connection setup took too long (%lld ms)\n", k_uptime_get() - start_time);
		return -ETIMEDOUT;
	}
	return 0;
}

static void main_gateway_connect_subscribe_wait(void)
{
	struct epacket_bt_gatt_connect_params params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_FOREVER,
		.absolute_timeout = K_FOREVER,
		.conn_timeout_ms = 3000,
		.preferred_phy = BT_GAP_LE_PHY_NONE,
		.subscribe_commands = true,
		.subscribe_data = true,
		.subscribe_logging = true,
		.wait_subscriptions = true,
	};
	struct epacket_read_response security_info;
	struct bt_conn *conn = NULL, *conn2 = NULL;
	int rc;

	common_init();
	if (observe_peers(&params.peer, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	/* Blocking path: wait for the CCC writes to complete. */
	rc = connect_expect_duration(&conn, &params, &security_info, false, 5000);
	if (rc != 0) {
		return;
	}

	/* Fast path: subscription already exists, so no CCC write is pending. */
	rc = connect_expect_duration(&conn2, &params, &security_info, true, 1000);
	if (rc != 0) {
		return;
	}
	bt_conn_unref(conn2);
	conn2 = NULL;

	/* Blocking path for unsubscribe. */
	params.subscribe_commands = false;
	params.subscribe_data = false;
	params.subscribe_logging = false;
	rc = connect_expect_duration(&conn2, &params, &security_info, true, 5000);
	if (rc != 0) {
		return;
	}
	bt_conn_unref(conn2);
	conn2 = NULL;

	/* Fast path: already unsubscribed, so there is nothing to wait on. */
	rc = connect_expect_duration(&conn2, &params, &security_info, true, 1000);
	if (rc != 0) {
		return;
	}
	bt_conn_unref(conn2);
	conn2 = NULL;

	/* Non-blocking path still returns promptly when subscription work is requested. */
	params.subscribe_commands = true;
	params.subscribe_data = true;
	params.subscribe_logging = true;
	params.wait_subscriptions = false;
	rc = connect_expect_duration(&conn2, &params, &security_info, true, 1000);
	if (rc != 0) {
		return;
	}
	bt_conn_unref(conn2);

	rc = bt_conn_disconnect_sync(conn);
	if (rc < 0) {
		FAIL("Failed to disconnect from peer\n");
		return;
	}
	bt_conn_unref(conn);

	PASS("Gateway subscribe wait paths passed\n");
}

static void main_gateway_connect_multi(void)
{
	struct epacket_bt_gatt_connect_params params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_FOREVER,
		.absolute_timeout = K_FOREVER,
		.conn_timeout_ms = 3000,
		.preferred_phy = BT_GAP_LE_PHY_NONE,
		.subscribe_commands = false,
		.subscribe_data = false,
		.subscribe_logging = false,
	};
	struct epacket_read_response security_info;
	struct bt_conn *conn1 = NULL, *conn2 = NULL;
	struct rpc_bt_disconnect_request disconnect = {0};
	struct bt_conn_info info;
	bt_addr_le_t addr[2];
	struct net_buf *buf;
	bool already;
	int rc;

	common_init();
	if (observe_peers(addr, 2) < 0) {
		FAIL("Failed to observe peers\n");
		return;
	}

	for (int i = 0; i < 3; i++) {
		/* Connect to first device */
		params.peer = addr[0];
		rc = epacket_bt_gatt_connect(&conn1, &params, &security_info, &already);
		if (rc != 0) {
			FAIL("Failed to connect to first peer\n");
			return;
		}
		if (already) {
			FAIL("Thought connection already present\n");
			return;
		}

		/* Connect to the second device */
		params.peer = addr[1];
		rc = epacket_bt_gatt_connect(&conn2, &params, &security_info, &already);
		if (rc != 0) {
			FAIL("Failed to connect to second peer %d\n", rc);
			return;
		}
		if (already) {
			FAIL("Thought connection already present\n");
			return;
		}

		k_sleep(K_MSEC(500));

		/* Terminate both connections through the wildcard RPC */
		send_rpc(i + 1, RPC_ID_BT_DISCONNECT, &disconnect, sizeof(disconnect));
		buf = expect_response(i + 1, RPC_ID_BT_DISCONNECT, 0);
		if (buf == NULL) {
			FAIL("Failed to disconnect from peers\n");
			return;
		}
		net_buf_unref(buf);

		rc = bt_conn_get_info(conn1, &info);
		if (rc != 0 || info.state != BT_CONN_STATE_DISCONNECTED) {
			FAIL("First peer still connected\n");
			return;
		}
		rc = bt_conn_get_info(conn2, &info);
		if (rc != 0 || info.state != BT_CONN_STATE_DISCONNECTED) {
			FAIL("Second peer still connected\n");
			return;
		}

		bt_conn_unref(conn1);
		conn1 = NULL;
		bt_conn_unref(conn2);
		conn2 = NULL;
	}

	PASS("Multi-connection test passed\n");
}

static void main_gateway_connect_then_scan(void)
{
	const struct device *epacket_bt_adv = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_adv));
	struct epacket_bt_gatt_connect_params params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_FOREVER,
		.absolute_timeout = K_FOREVER,
		.conn_timeout_ms = 3000,
		.preferred_phy = BT_GAP_LE_PHY_NONE,
		.subscribe_commands = false,
		.subscribe_data = false,
		.subscribe_logging = false,
	};
	struct epacket_read_response security_info;
	struct bt_conn *conn = NULL;
	bool already;
	int rc;

	common_init();
	if (observe_peers(&params.peer, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	/* Initiate connection */
	rc = epacket_bt_gatt_connect(&conn, &params, &security_info, &already);
	if (rc != 0) {
		FAIL("Failed to connect to peer\n");
		return;
	}

	/* Start scanning again */
	if (epacket_receive(epacket_bt_adv, K_FOREVER) < 0) {
		FAIL("Failed to resume scanning\n");
	}
	k_sleep(K_SECONDS(6));
	if (epacket_receive(epacket_bt_adv, K_NO_WAIT) < 0) {
		FAIL("Failed to terminate scanning\n");
	}

	/* Terminate the connection */
	rc = bt_conn_disconnect_sync(conn);
	if (rc < 0) {
		FAIL("Failed to disconnect from peer\n");
		return;
	}
	bt_conn_unref(conn);

	/* Missed the initial burst due to the connection */
	if (atomic_get(&received_packets) < 4) {
		FAIL("Failed to receive expected packets\n");
	} else {
		PASS("Received %d packets from advertiser\n", atomic_get(&received_packets));
	}
}

static K_FIFO_DEFINE(central_fifo);
static const uint8_t cloud_uplink_payload[] = {0x63, 0x6C, 0x6F, 0x75, 0x64};

void central_handler(struct net_buf *buf)
{
	k_fifo_put(&central_fifo, buf);
}

static void central_fifo_flush(void)
{
	struct net_buf *buf;

	while ((buf = k_fifo_get(&central_fifo, K_NO_WAIT)) != NULL) {
		net_buf_unref(buf);
	}
}

static bool validate_cloud_uplink_buf(struct net_buf *buf)
{
	struct epacket_rx_metadata *meta = net_buf_user_data(buf);

	LOG_INF("Received %d bytes %d packet", buf->len, meta->type);
	if (meta->auth != EPACKET_AUTH_NETWORK) {
		LOG_ERR("Unexpected authorisation (%d != %d)", meta->auth, EPACKET_AUTH_NETWORK);
		return false;
	}
	if (meta->type != INFUSE_TDF) {
		LOG_ERR("Unexpected packet type (%d != %d)", meta->type, INFUSE_TDF);
		return false;
	}
	if (buf->len != sizeof(cloud_uplink_payload)) {
		LOG_ERR("Unexpected payload length (%d != %d)", buf->len,
			(int)sizeof(cloud_uplink_payload));
		return false;
	}
	if (memcmp(buf->data, cloud_uplink_payload, sizeof(cloud_uplink_payload)) != 0) {
		LOG_ERR("Unexpected payload");
		return false;
	}
	return true;
}

static void main_gateway_rpcs(void)
{
	struct rpc_bt_connect_infuse_response *connect_rsp;
	struct net_buf *buf;
	bt_addr_le_t addr;

	common_init();
	if (observe_peers(&addr, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	struct rpc_bt_connect_infuse_request connect = {
		.peer =
			{
				.type = addr.type,
				.val =
					{
						addr.a.val[0],
						addr.a.val[1],
						addr.a.val[2],
						addr.a.val[3],
						addr.a.val[4],
						addr.a.val[5],
					},
			},
		.conn_timeout_ms = 3000,
		.subscribe = 0,
		.inactivity_timeout_ms = 0,
	};
	struct rpc_bt_disconnect_request disconnect = {
		.peer = connect.peer,
	};

	/* Basic connect + disconnect cycle */
	send_rpc(1, RPC_ID_BT_CONNECT_INFUSE, &connect, sizeof(connect));
	buf = expect_response(1, RPC_ID_BT_CONNECT_INFUSE, 0);
	if (buf == NULL) {
		FAIL("Failed to connect via RPC\n");
		return;
	}
	connect_rsp = (void *)buf->data;
	net_buf_unref(buf);

	send_rpc(2, RPC_ID_BT_DISCONNECT, &disconnect, sizeof(disconnect));
	buf = expect_response(2, RPC_ID_BT_DISCONNECT, 0);
	if (buf == NULL) {
		FAIL("Unexpected disconnection result\n");
		return;
	}
	net_buf_unref(buf);

	/* Small delay to allow disconnect to complete */
	k_sleep(K_MSEC(10));

	/* Connect timeout to a peer that does not exist, disconnect should error.
	 * A short timeout to the real peer is not deterministic, as the connection
	 * can be established before the timeout expires.
	 */
	struct rpc_bt_connect_infuse_request connect_missing = connect;
	struct rpc_bt_disconnect_request disconnect_missing;

	connect_missing.peer.val[0] ^= 0x01;
	connect_missing.conn_timeout_ms = 100;
	disconnect_missing.peer = connect_missing.peer;

	send_rpc(3, RPC_ID_BT_CONNECT_INFUSE, &connect_missing, sizeof(connect_missing));
	buf = expect_response(3, RPC_ID_BT_CONNECT_INFUSE, INFUSE_RPC_ERROR_BT_CONNECTION_TIMEOUT);
	if (buf == NULL) {
		FAIL("Unexpected connection result\n");
		return;
	}
	connect_rsp = (void *)buf->data;
	net_buf_unref(buf);

	send_rpc(4, RPC_ID_BT_DISCONNECT, &disconnect_missing, sizeof(disconnect_missing));
	buf = expect_response(4, RPC_ID_BT_DISCONNECT, INFUSE_RPC_ERROR_BT_NOT_CONNECTED);
	if (buf == NULL) {
		FAIL("Unexpected disconnection result\n");
		return;
	}
	net_buf_unref(buf);

	/* Connect with subscribe */
	connect.conn_timeout_ms = 3000;
	connect.subscribe =
		RPC_ENUM_INFUSE_BT_CHARACTERISTIC_COMMAND | RPC_ENUM_INFUSE_BT_CHARACTERISTIC_DATA;
	send_rpc(5, RPC_ID_BT_CONNECT_INFUSE, &connect, sizeof(connect));
	buf = expect_response(5, RPC_ID_BT_CONNECT_INFUSE, 0);
	if (buf == NULL) {
		FAIL("Failed to connect via RPC\n");
		return;
	}
	connect_rsp = (void *)buf->data;
	net_buf_unref(buf);

	send_rpc(6, RPC_ID_BT_DISCONNECT, &disconnect, sizeof(disconnect));
	buf = expect_response(6, RPC_ID_BT_DISCONNECT, 0);
	if (buf == NULL) {
		FAIL("Unexpected disconnection result\n");
		return;
	}
	net_buf_unref(buf);

	PASS("RPC connecter passed\n");
}

static void main_gateway_rpcs_cloud_uplink(void)
{
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct net_buf *buf;
	bt_addr_le_t addr;

	common_init();
	central_fifo_flush();
	epacket_set_receive_handler(epacket_central, central_handler);

	if (observe_peers(&addr, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	struct rpc_bt_connect_infuse_request connect = {
		.peer =
			{
				.type = addr.type,
				.val =
					{
						addr.a.val[0],
						addr.a.val[1],
						addr.a.val[2],
						addr.a.val[3],
						addr.a.val[4],
						addr.a.val[5],
					},
			},
		.conn_timeout_ms = 3000,
		.subscribe = 0,
		.inactivity_timeout_ms = 0,
	};
	struct rpc_bt_disconnect_request disconnect = {
		.peer = connect.peer,
	};

	send_rpc(1, RPC_ID_BT_CONNECT_INFUSE, &connect, sizeof(connect));
	buf = expect_response(1, RPC_ID_BT_CONNECT_INFUSE, 0);
	if (buf == NULL) {
		FAIL("Failed to connect via RPC\n");
		return;
	}
	net_buf_unref(buf);

	buf = k_fifo_get(&central_fifo, K_MSEC(1500));
	if (buf != NULL) {
		FAIL("Unexpected packet received without cloud uplink subscription\n");
		return;
	}

	send_rpc(2, RPC_ID_BT_DISCONNECT, &disconnect, sizeof(disconnect));
	buf = expect_response(2, RPC_ID_BT_DISCONNECT, 0);
	if (buf == NULL) {
		FAIL("Unexpected disconnection result\n");
		return;
	}
	net_buf_unref(buf);
	k_sleep(K_MSEC(100));

	connect.subscribe = RPC_ENUM_INFUSE_BT_CHARACTERISTIC_CLOUD_UPLINK;
	send_rpc(3, RPC_ID_BT_CONNECT_INFUSE, &connect, sizeof(connect));
	buf = expect_response(3, RPC_ID_BT_CONNECT_INFUSE, 0);
	if (buf == NULL) {
		FAIL("Failed to connect via RPC with cloud uplink subscription\n");
		return;
	}
	net_buf_unref(buf);

	buf = k_fifo_get(&central_fifo, K_SECONDS(3));
	if (buf == NULL) {
		FAIL("No cloud uplink packet received\n");
		return;
	}
	if (!validate_cloud_uplink_buf(buf)) {
		FAIL("Invalid cloud uplink packet\n");
		return;
	}
	net_buf_unref(buf);
	central_fifo_flush();

	send_rpc(4, RPC_ID_BT_DISCONNECT, &disconnect, sizeof(disconnect));
	buf = expect_response(4, RPC_ID_BT_DISCONNECT, 0);
	if (buf == NULL) {
		FAIL("Unexpected disconnection result\n");
		return;
	}
	net_buf_unref(buf);

	PASS("RPC cloud uplink subscription passed\n");
}

static void main_gateway_connect_recv(void)
{
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct epacket_bt_gatt_connect_params params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_FOREVER,
		.absolute_timeout = K_FOREVER,
		.conn_timeout_ms = 3000,
		.preferred_phy = BT_GAP_LE_PHY_NONE,
		.subscribe_commands = false,
		.subscribe_data = false,
		.subscribe_logging = false,
	};
	struct epacket_read_response security_info;
	struct epacket_rx_metadata *meta;
	struct bt_conn *conn = NULL;
	struct net_buf *buf;
	bool already;
	int rc;

	common_init();
	epacket_set_receive_handler(epacket_central, central_handler);

	if (observe_peers(&params.peer, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	for (int i = 0; i < 4; i++) {
		params.subscribe_data = i % 2;

		/* Connect to peer device */
		rc = epacket_bt_gatt_connect(&conn, &params, &security_info, &already);
		if (rc != 0) {
			FAIL("Failed to connect to peer\n");
			return;
		}

		if (params.subscribe_data) {
			/* Wait for a payload */
			buf = k_fifo_get(&central_fifo, K_SECONDS(2));
			if (buf == NULL) {
				FAIL("No packet received\n");
				return;
			}

			/* Validate metadata */
			meta = net_buf_user_data(buf);
			LOG_INF("Received %d bytes %d packet", buf->len, meta->type);
			if (meta->auth != EPACKET_AUTH_NETWORK) {
				FAIL("Unexpected authorisation (%d != %d)\n", meta->auth,
				     EPACKET_AUTH_NETWORK);
				return;
			}
			if (meta->type != INFUSE_TDF) {
				FAIL("Unexpected packet type (%d != %d)\n", meta->type, INFUSE_TDF);
				return;
			}
			net_buf_unref(buf);
		} else {
			/* Wait for a payload */
			buf = k_fifo_get(&central_fifo, K_MSEC(1500));
			if (buf != NULL) {
				FAIL("Unexpected packet received\n");
				return;
			}
		}

		/* Terminate the connections */
		rc = bt_conn_disconnect_sync(conn);
		if (rc != 0) {
			FAIL("Failed to disconnect from peer\n");
			return;
		}
		bt_conn_unref(conn);
		conn = NULL;
	}

	PASS("Received TDF data from connected peer\n");
}

#if CONFIG_EPACKET_INTERFACE_BT_CENTRAL_BUFFERS_RX > 0
static void main_gateway_connect_rx_pool(void)
{
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct epacket_bt_gatt_connect_params params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_FOREVER,
		.absolute_timeout = K_FOREVER,
		.conn_timeout_ms = 3000,
		.preferred_phy = BT_GAP_LE_PHY_NONE,
		.subscribe_data = true,
	};
	struct net_buf *shared_rx[CONFIG_EPACKET_BUFFERS_RX];
	struct epacket_read_response security_info;
	struct epacket_rx_metadata *meta;
	struct bt_conn *conn = NULL;
	struct net_buf *buf;
	bool already;
	int rc;

	common_init();
	central_fifo_flush();
	epacket_set_receive_handler(epacket_central, central_handler);

	if (observe_peers(&params.peer, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	/* Hold every buffer in the shared RX pool. */
	for (int i = 0; i < ARRAY_SIZE(shared_rx); i++) {
		shared_rx[i] = epacket_alloc_rx(K_SECONDS(1));
		if (shared_rx[i] == NULL) {
			FAIL("Failed to claim shared RX buffer %d\n", i);
			return;
		}
	}
	if (epacket_num_buffers_free_rx() != 0) {
		FAIL("Shared RX pool was not exhausted\n");
		return;
	}

	rc = epacket_bt_gatt_connect(&conn, &params, &security_info, &already);
	if (rc != 0) {
		FAIL("Failed to connect to peer (%d)\n", rc);
		return;
	}

	/* The notification must use the RX pool dedicated to the central interface. */
	buf = k_fifo_get(&central_fifo, K_SECONDS(2));
	if (buf == NULL) {
		FAIL("No packet received while shared RX pool was exhausted\n");
		return;
	}
	meta = net_buf_user_data(buf);
	if (meta->auth != EPACKET_AUTH_NETWORK || meta->type != INFUSE_TDF) {
		FAIL("Unexpected packet metadata (auth %d, type %d)\n", meta->auth, meta->type);
		return;
	}
	if (epacket_num_buffers_free_rx() != 0) {
		FAIL("Received packet used the shared RX pool\n");
		return;
	}
	net_buf_unref(buf);

	rc = bt_conn_disconnect_sync(conn);
	bt_conn_unref(conn);
	if (rc != 0) {
		FAIL("Failed to disconnect from peer (%d)\n", rc);
		return;
	}
	for (int i = 0; i < ARRAY_SIZE(shared_rx); i++) {
		net_buf_unref(shared_rx[i]);
	}

	PASS("Received BT central packet with shared RX pool exhausted\n");
}
#endif /* CONFIG_EPACKET_INTERFACE_BT_CENTRAL_BUFFERS_RX > 0 */

static void main_gateway_connect_cloud_uplink(void)
{
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct epacket_bt_gatt_connect_params params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_FOREVER,
		.absolute_timeout = K_FOREVER,
		.conn_timeout_ms = 3000,
		.preferred_phy = BT_GAP_LE_PHY_NONE,
		.subscribe_commands = false,
		.subscribe_data = false,
		.subscribe_logging = false,
		.subscribe_cloud_uplink = false,
	};
	struct epacket_read_response security_info;
	struct bt_conn *conn = NULL;
	struct net_buf *buf;
	bool already;
	int rc;

	common_init();
	central_fifo_flush();
	epacket_set_receive_handler(epacket_central, central_handler);

	if (observe_peers(&params.peer, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	for (int i = 0; i < 2; i++) {
		params.subscribe_cloud_uplink = i == 1;

		rc = epacket_bt_gatt_connect(&conn, &params, &security_info, &already);
		if (rc != 0) {
			FAIL("Failed to connect to peer (%d)\n", rc);
			return;
		}

		buf = k_fifo_get(&central_fifo,
				 params.subscribe_cloud_uplink ? K_SECONDS(3) : K_MSEC(1500));
		if (!params.subscribe_cloud_uplink) {
			if (buf != NULL) {
				FAIL("Unexpected packet received without cloud uplink "
				     "subscription\n");
				return;
			}
		} else {
			if (buf == NULL) {
				FAIL("No cloud uplink packet received\n");
				return;
			}

			if (!validate_cloud_uplink_buf(buf)) {
				FAIL("Invalid cloud uplink packet\n");
				return;
			}
			net_buf_unref(buf);
			central_fifo_flush();
		}

		rc = bt_conn_disconnect_sync(conn);
		if (rc != 0) {
			FAIL("Failed to disconnect from peer\n");
			return;
		}
		bt_conn_unref(conn);
		conn = NULL;
		k_sleep(K_MSEC(100));
	}

	PASS("Received cloud uplink data from connected peer\n");
}

static void main_gateway_connect_idle_tx_timeout(void)
{
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct epacket_bt_gatt_connect_params params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_MSEC(1500),
		.absolute_timeout = K_FOREVER,
		.conn_timeout_ms = 3000,
		.preferred_phy = BT_GAP_LE_PHY_NONE,
		.subscribe_commands = false,
		.subscribe_data = false,
		.subscribe_logging = false,
	};
	struct epacket_read_response security_info;
	union epacket_interface_address if_address;
	struct bt_conn *conn = NULL;
	struct net_buf *buf;
	bool already;
	int rc;

	common_init();
	bt_conn_cb_register(&conn_cb);

	if (observe_peers(&params.peer, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	struct rpc_application_info_request req;
	struct rpc_client_ctx ctx;

	if_address.bluetooth = params.peer;
	rpc_client_init(&ctx, epacket_central, if_address);

	/* Connect to peer device with an idle timeout.
	 * Don't subscribe to cmd responses by default to test the TX path.
	 */
	rc = epacket_bt_gatt_connect(&conn, &params, &security_info, &already);
	if (rc != 0) {
		FAIL("Failed to connect to peer\n");
		return;
	}
	bt_conn_unref(conn);
	conn = NULL;

	/* Connection should stay active while we're sending data */
	for (int i = 0; i < 5; i++) {
		/* Command will fail due to no response subscription, we don't care */
		(void)rpc_client_command_sync(&ctx, RPC_ID_APPLICATION_INFO, &req, sizeof(req),
					      K_NO_WAIT, K_MSEC(50), &buf);

		rc = k_sem_take(&bt_disconnected, K_MSEC(1000));
		if (rc == 0) {
			FAIL("Inactivity timer terminated despite transmissions\n");
			return;
		}
	}

	/* Connection should terminate once we stop */
	rc = k_sem_take(&bt_disconnected, K_MSEC(2000));
	if (rc != 0) {
		FAIL("Inactivity timer did not terminate connection\n");
		return;
	}
	k_sleep(K_MSEC(500));

	PASS("TX Inactivity timeout behaved as expected\n");
}

static void main_gateway_connect_idle_rx_timeout(void)
{
	struct epacket_bt_gatt_connect_params params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_MSEC(500),
		.absolute_timeout = K_FOREVER,
		.conn_timeout_ms = 3000,
		.preferred_phy = BT_GAP_LE_PHY_NONE,
		.subscribe_commands = false,
		.subscribe_data = false,
		.subscribe_logging = false,
	};
	struct epacket_read_response security_info;
	struct bt_conn *conn = NULL;
	bool already;
	int rc;

	common_init();
	bt_conn_cb_register(&conn_cb);

	if (observe_peers(&params.peer, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	/* Connect to peer device with a timeout that we expect to expire */
	rc = epacket_bt_gatt_connect(&conn, &params, &security_info, &already);
	if (rc != 0) {
		FAIL("Failed to connect to peer\n");
		return;
	}
	bt_conn_unref(conn);
	conn = NULL;

	/* Expect the connection to disconnect within 1000 ms */
	rc = k_sem_take(&bt_disconnected, K_MSEC(1000));
	if (rc != 0) {
		FAIL("Inactivity timer did not terminate connection\n");
		return;
	}
	k_sleep(K_MSEC(500));

	/* Connect to peer device with a timeout that should not expire (peer sends at 1Hz) */
	params.inactivity_timeout = K_MSEC(1500);
	params.subscribe_data = true;
	rc = epacket_bt_gatt_connect(&conn, &params, &security_info, &already);

	if (rc != 0) {
		FAIL("Failed to connect to peer %d\n", rc);
		return;
	}

	/* Validate no disconnection */
	rc = k_sem_take(&bt_disconnected, K_MSEC(5000));
	if (rc != -EAGAIN) {
		FAIL("Inactivity timer terminated unexpectedly\n");
		return;
	}

	/* Cleanup connection */
	rc = bt_conn_disconnect_sync(conn);
	if (rc != 0) {
		FAIL("Failed to disconnect from peer\n");
		return;
	}
	bt_conn_unref(conn);

	PASS("RX Inactivity timeout behaved as expected\n");
}

static void main_gateway_connect_idle_rx_log_ignored(void)
{
	struct epacket_bt_gatt_connect_params params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_MSEC(2000),
		.absolute_timeout = K_FOREVER,
		.conn_timeout_ms = 3000,
		.preferred_phy = BT_GAP_LE_PHY_NONE,
		.subscribe_commands = false,
		.subscribe_data = false,
		.subscribe_logging = true,
	};
	struct epacket_read_response security_info;
	struct bt_conn *conn = NULL;
	bool already;
	int rc;

	common_init();
	bt_conn_cb_register(&conn_cb);

	if (observe_peers(&params.peer, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	/* Connect to peer device with a long timeout, subscribed to logging characteristic */
	rc = epacket_bt_gatt_connect(&conn, &params, &security_info, &already);
	if (rc != 0) {
		FAIL("Failed to connect to peer\n");
		return;
	}
	bt_conn_unref(conn);
	conn = NULL;

	/* Expect the connection to disconnect within 2500 ms, since logging should not refresh
	 * the inactivity timeout.
	 */
	rc = k_sem_take(&bt_disconnected, K_MSEC(2500));
	if (rc != 0) {
		FAIL("Inactivity timer did not ignore logging data\n");
		return;
	}
	k_sleep(K_MSEC(500));

	PASS("RX Inactivity timeout ignored logging data\n");
}

static void main_gateway_connect_absolute_timeout(void)
{
	struct epacket_bt_gatt_connect_params params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_FOREVER,
		.absolute_timeout = K_SECONDS(5),
		.conn_timeout_ms = 3000,
		.preferred_phy = BT_GAP_LE_PHY_NONE,
		.subscribe_commands = true,
		.subscribe_data = true,
		.subscribe_logging = true,
	};
	struct epacket_read_response security_info;
	struct bt_conn *conn = NULL;
	bool already;
	int rc;

	common_init();
	bt_conn_cb_register(&conn_cb);

	if (observe_peers(&params.peer, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	/* Connect to peer device with a long timeout, subscribed to all characteristics */
	rc = epacket_bt_gatt_connect(&conn, &params, &security_info, &already);
	if (rc != 0) {
		FAIL("Failed to connect to peer\n");
		return;
	}
	bt_conn_unref(conn);
	conn = NULL;

	/* Expect the connection to terminate after 5 seconds regardless of the activity */
	rc = k_sem_take(&bt_disconnected, K_MSEC(4800));
	if (rc != -EAGAIN) {
		FAIL("Absolute timeout terminated early\n");
		return;
	}
	rc = k_sem_take(&bt_disconnected, K_MSEC(400));
	if (rc != 0) {
		FAIL("Absolute timer did not terminate connection at expected time\n");
		return;
	}
	k_sleep(K_MSEC(500));

	PASS("Absolute connection timeout terminated connection\n");
}

static void main_gateway_connect_absolute_timeout_update(void)
{
	struct epacket_bt_gatt_connect_params params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_FOREVER,
		.absolute_timeout = K_SECONDS(1),
		.conn_timeout_ms = 3000,
		.preferred_phy = BT_GAP_LE_PHY_NONE,
		.subscribe_commands = true,
		.subscribe_data = true,
		.subscribe_logging = true,
	};
	struct epacket_read_response security_info;
	struct bt_conn *conn = NULL;
	bool already;
	int rc;

	common_init();
	bt_conn_cb_register(&conn_cb);

	if (observe_peers(&params.peer, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	/* Connect to peer device with a long timeout, subscribed to all characteristics */
	rc = epacket_bt_gatt_connect(&conn, &params, &security_info, &already);
	if (rc != 0) {
		FAIL("Failed to connect to peer\n");
		return;
	}
	bt_conn_unref(conn);
	conn = NULL;

	for (int i = 0; i < 6; i++) {
		rc = k_sem_take(&bt_disconnected, K_MSEC(500));
		if (rc != -EAGAIN) {
			FAIL("Connection terminated unexpectedly on iteration %d\n", i);
			return;
		}

		/* Refresh the connection */
		rc = epacket_bt_gatt_connect(&conn, &params, &security_info, &already);
		if (rc != 0) {
			FAIL("Failed to refresh peer connection\n");
			return;
		}
		bt_conn_unref(conn);
		conn = NULL;
	}

	/* Expect the connection to terminate after 5 seconds regardless of the activity */
	rc = k_sem_take(&bt_disconnected, K_MSEC(800));
	if (rc != -EAGAIN) {
		FAIL("Absolute timeout terminated early\n");
		return;
	}
	rc = k_sem_take(&bt_disconnected, K_MSEC(400));
	if (rc != 0) {
		FAIL("Absolute timer did not terminate connection at expected time\n");
		return;
	}
	k_sleep(K_MSEC(500));

	PASS("Absolute connection timeout updates each call\n");
}

static void main_gateway_connect_absolute_timeout_cancel(void)
{
	struct epacket_bt_gatt_connect_params params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_FOREVER,
		.absolute_timeout = K_SECONDS(3),
		.conn_timeout_ms = 3000,
		.preferred_phy = BT_GAP_LE_PHY_NONE,
		.subscribe_commands = true,
		.subscribe_data = true,
		.subscribe_logging = true,
	};
	struct epacket_read_response security_info;
	struct bt_conn *conn = NULL;
	bool already;
	int rc;

	common_init();
	bt_conn_cb_register(&conn_cb);

	if (observe_peers(&params.peer, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	/* Connect to peer device with a long timeout, subscribed to all characteristics*/
	rc = epacket_bt_gatt_connect(&conn, &params, &security_info, &already);
	if (rc != 0) {
		FAIL("Failed to connect to peer\n");
		return;
	}

	/* Sleep a short duration */
	k_sleep(K_MSEC(500));

	/* Terminate the connection */
	rc = bt_conn_disconnect_sync(conn);
	if (rc != 0) {
		FAIL("Failed to disconnect\n");
		return;
	}
	bt_conn_unref(conn);

	/* Wait until after the connection would normally terminate */
	k_sleep(K_SECONDS(3));

	PASS("Absolute connection timeout cleaned up\n");
}

static void main_gateway_remote_rpc_client(void)
{
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct epacket_bt_gatt_connect_params params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_FOREVER,
		.absolute_timeout = K_FOREVER,
		.conn_timeout_ms = 3000,
		.preferred_phy = BT_GAP_LE_PHY_NONE,
		.subscribe_commands = true,
		.subscribe_data = false,
		.subscribe_logging = false,
	};
	struct epacket_read_response security_info;
	union epacket_interface_address address, wrong;
	struct bt_conn *conn = NULL;
	bool already;
	struct net_buf *buf;
	int rc;

	struct rpc_application_info_request req;
	struct rpc_application_info_response *rsp;
	struct rpc_client_ctx ctx;

	common_init();

	if (observe_peers(&params.peer, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}
	address.bluetooth = params.peer;
	rpc_client_init(&ctx, epacket_central, address);

	for (int i = 0; i < 4; i++) {
		/* Connect to peer device */
		rc = epacket_bt_gatt_connect(&conn, &params, &security_info, &already);
		if (rc != 0) {
			FAIL("Failed to connect to peer\n");
			return;
		}

		/* Send to incorrect device */
		wrong.bluetooth = params.peer;
		wrong.bluetooth.a.val[0] += 1;
		for (int i = 0; i < 5; i++) {
			buf = epacket_alloc_tx_for_interface(epacket_central, EPACKET_AUTH_NETWORK,
							     K_MSEC(1));
			if (buf == NULL) {
				FAIL("Failed to allocate buffer\n");
				return;
			}
			epacket_set_tx_metadata(buf, EPACKET_AUTH_NETWORK, 0, INFUSE_KEY_IDS,
						wrong);
			epacket_queue(epacket_central, buf);
		}

		/* Run a command on the peer device */
		rc = rpc_client_command_sync(&ctx, RPC_ID_APPLICATION_INFO, &req, sizeof(req),
					     K_NO_WAIT, K_MSEC(200), &buf);
		if (rc < 0) {
			FAIL("Failed to query version (%d)\n", rc);
			return;
		}
		rsp = (void *)buf->data;
		LOG_INF("Application: %08X", rsp->application_id);
		LOG_INF("    Version: %d.%d.%d+%08x", rsp->version.major, rsp->version.minor,
			rsp->version.revision, rsp->version.build_num);
		LOG_INF("     Uptime: %d", rsp->uptime);
		net_buf_unref(buf);

		/* Terminate the connections */
		rc = bt_conn_disconnect_sync(conn);
		if (rc != 0) {
			FAIL("Failed to disconnect from peer\n");
			return;
		}
		bt_conn_unref(conn);
		conn = NULL;
	}

	/* Unregister from callbacks */
	rpc_client_cleanup(&ctx);

	PASS("Ran commands on peer\n");
}

static void dummy_gateway_handler(struct net_buf *buf)
{
	const struct device *epacket_dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));

	epacket_gateway_receive_handler(epacket_dummy, buf);
}

static struct net_buf *create_rpc_request(const struct device *interface, void *request,
					  size_t request_len)
{
	struct net_buf *buf;

	buf = epacket_alloc_tx_for_interface(interface, EPACKET_AUTH_NETWORK, K_FOREVER);
	epacket_set_tx_metadata(buf, EPACKET_AUTH_NETWORK, 0, INFUSE_RPC_CMD, EPACKET_ADDR_ALL);
	net_buf_add_mem(buf, request, request_len);
	if (epacket_bt_gatt_encrypt(buf) < 0) {
		FAIL("Failed to encrypt GATT RPC\n");
		net_buf_unref(buf);
		return NULL;
	}
	return buf;
}

static struct net_buf *create_info_request(const struct device *interface,
					   struct rpc_application_info_request *request)
{
	return create_rpc_request(interface, request, sizeof(*request));
}

static int queue_auto_conn_info_request(const bt_addr_le_t *addr, uint32_t request_id)
{
	const struct device *epacket_dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct rpc_application_info_request info_request = {
		.header.command_id = RPC_ID_APPLICATION_INFO,
		.header.request_id = request_id,
	};
	struct epacket_dummy_frame dummy_header = {
		.type = INFUSE_EPACKET_FORWARD_AUTO_CONN,
		.auth = EPACKET_AUTH_DEVICE,
	};
	struct forwarding_bt {
		struct epacket_forward_auto_conn_header forward_header;
		uint8_t bt_addr[7];
	} __packed hdr;
	struct net_buf *buf;

	buf = create_info_request(epacket_central, &info_request);
	if (buf == NULL) {
		return -ENOMEM;
	}

	hdr.forward_header.interface = EPACKET_INTERFACE_BT_CENTRAL;
	hdr.forward_header.length = sizeof(hdr) + buf->len;
	hdr.forward_header.flags = 0;
	hdr.forward_header.conn_timeout = 2;
	hdr.forward_header.conn_idle_timeout = 10;
	hdr.forward_header.conn_absolute_timeout = 10;
	hdr.bt_addr[0] = addr->type;
	memcpy(hdr.bt_addr + 1, addr->a.val, 6);

	epacket_dummy_receive_extra(epacket_dummy, &dummy_header, &hdr, sizeof(hdr), buf->data,
				    buf->len);
	net_buf_unref(buf);
	return 0;
}

static struct bt_conn *wait_for_connection(const bt_addr_le_t *addr, k_timeout_t timeout)
{
	k_timepoint_t end = sys_timepoint_calc(timeout);
	struct bt_conn_info info;
	struct bt_conn *conn;

	do {
		conn = bt_conn_lookup_addr_le(BT_ID_DEFAULT, addr);
		if (conn != NULL) {
			if ((bt_conn_get_info(conn, &info) == 0) &&
			    (info.state == BT_CONN_STATE_CONNECTED)) {
				return conn;
			}
			bt_conn_unref(conn);
		}
		k_sleep(K_MSEC(10));
	} while (!sys_timepoint_expired(end));
	return NULL;
}

static int check_info_response(struct net_buf *buf, struct rpc_application_info_request *request)
{
	struct epacket_dummy_frame *frame;
	struct epacket_received_common_header *common_header;
	struct epacket_received_decrypted_header *decr_header;
	struct rpc_application_info_response *info_rsp;
	uint32_t expected_uptime;

	frame = net_buf_pull_mem(buf, sizeof(struct epacket_dummy_frame));
	if (frame->type != INFUSE_RECEIVED_EPACKET) {
		FAIL("Unexpected packet type\n");
		return -1;
	}
	common_header = net_buf_pull_mem(buf, sizeof(struct epacket_received_common_header));
	if (common_header->interface != EPACKET_INTERFACE_BT_CENTRAL) {
		FAIL("Unexpected interface\n");
		return -1;
	}
	net_buf_pull_mem(buf, sizeof(struct epacket_interface_address_bt_le));
	decr_header = net_buf_pull_mem(buf, sizeof(struct epacket_received_decrypted_header));
	if (decr_header->type != INFUSE_RPC_RSP) {
		FAIL("Unexpected packet type\n");
		return -1;
	}

	info_rsp = (void *)buf->data;
	if (info_rsp->header.request_id != request->header.request_id) {
		FAIL("Unexpected request ID\n");
		return -1;
	}
	if (info_rsp->header.command_id != request->header.command_id) {
		FAIL("Unexpected command ID\n");
		return -1;
	}
	if (info_rsp->header.return_code != 0) {
		FAIL("Unexpected return code\n");
		return -1;
	}
	/* This only works because both devices have the same timebase due to the
	 * simulation. Still allow for the previous second in case we ran across a boundary.
	 */
	expected_uptime = k_uptime_seconds();
	if ((info_rsp->uptime != expected_uptime) && (info_rsp->uptime != (expected_uptime - 1))) {
		FAIL("Unexpected uptime (%d != [%d, %d])\n", info_rsp->uptime, expected_uptime,
		     expected_uptime - 1);
		return -1;
	}
	return 0;
}

static void main_gateway_remote_rpc_forward(void)
{
	const struct device *epacket_dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct k_fifo *response_queue = epacket_dummmy_transmit_fifo_get();
	struct rpc_bt_connect_infuse_response *connect_rsp;
	union epacket_interface_address address;
	struct net_buf *buf;
	bt_addr_le_t addr;

	common_init();
	if (observe_peers(&addr, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	struct rpc_bt_connect_infuse_request connect = {
		.peer =
			{
				.type = addr.type,
				.val =
					{
						addr.a.val[0],
						addr.a.val[1],
						addr.a.val[2],
						addr.a.val[3],
						addr.a.val[4],
						addr.a.val[5],
					},
			},
		.conn_timeout_ms = 3000,
		.subscribe = RPC_ENUM_INFUSE_BT_CHARACTERISTIC_COMMAND,
		.inactivity_timeout_ms = 0,
	};
	struct rpc_bt_disconnect_request disconnect = {
		.peer = connect.peer,
	};

	epacket_set_receive_handler(epacket_dummy, dummy_gateway_handler);
	epacket_set_receive_handler(epacket_central, dummy_gateway_handler);

	for (int i = 0; i < 3; i++) {
		/* Connect to the remote device */
		send_rpc(1, RPC_ID_BT_CONNECT_INFUSE, &connect, sizeof(connect));
		buf = expect_response(1, RPC_ID_BT_CONNECT_INFUSE, 0);
		if (buf == NULL) {
			FAIL("Failed to connect via RPC\n");
			return;
		}
		connect_rsp = (void *)buf->data;
		net_buf_unref(buf);

		/* Create and encrypt the GATT RPC */
		struct rpc_application_info_request info_request = {
			.header.command_id = RPC_ID_APPLICATION_INFO,
			.header.request_id = 0x12345678,
		};

		address.bluetooth = addr;
		buf = create_info_request(epacket_central, &info_request);
		if (buf == NULL) {
			return;
		}

		/* Construct ePacket forwarding packet */
		struct epacket_dummy_frame dummy_header = {
			.type = INFUSE_EPACKET_FORWARD,
			.auth = EPACKET_AUTH_DEVICE,
		};
		struct forwarding_bt {
			struct epacket_forward_header forward_header;
			uint8_t bt_addr[7];
		} __packed hdr;

		hdr.forward_header.interface = EPACKET_INTERFACE_BT_CENTRAL;
		hdr.forward_header.length = sizeof(hdr) + buf->len;
		hdr.bt_addr[0] = addr.type;
		memcpy(hdr.bt_addr + 1, addr.a.val, 6);

		/* Push packet at dummy interface */
		epacket_dummy_receive_extra(epacket_dummy, &dummy_header, &hdr, sizeof(hdr),
					    buf->data, buf->len);
		net_buf_unref(buf);

		/* Expect response to appear on the epacket output */
		buf = k_fifo_get(response_queue, K_SECONDS(1));
		if (buf == NULL) {
			FAIL("Failed to receive response\n");
			return;
		}
		if (check_info_response(buf, &info_request) < 0) {
			return;
		}
		net_buf_unref(buf);

		/* Disconnect from the remote device */
		send_rpc(2, RPC_ID_BT_DISCONNECT, &disconnect, sizeof(disconnect));
		buf = expect_response(2, RPC_ID_BT_DISCONNECT, 0);
		if (buf == NULL) {
			FAIL("Unexpected disconnection result\n");
			return;
		}
		net_buf_unref(buf);
	}

	PASS("RPC forwarder passed\n");
}

static void main_gateway_remote_rpc_forward_auto_conn(void)
{
	const struct device *epacket_dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct k_fifo *response_queue = epacket_dummmy_transmit_fifo_get();
	union epacket_interface_address address;
	struct bt_conn *conn = NULL;
	struct net_buf *buf;
	bt_addr_le_t addr;

	common_init();
	if (observe_peers(&addr, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	epacket_set_receive_handler(epacket_dummy, dummy_gateway_handler);
	epacket_set_receive_handler(epacket_central, dummy_gateway_handler);

	/* Run the process several times */
	for (int i = 0; i < 3; i++) {
		/* Create and encrypt the GATT RPC */
		struct rpc_application_info_request info_request = {
			.header.command_id = RPC_ID_APPLICATION_INFO,
			.header.request_id = 0xAA345678,
		};

		address.bluetooth = addr;
		buf = create_info_request(epacket_central, &info_request);
		if (buf == NULL) {
			return;
		}

		/* Construct ePacket forwarding packet */
		struct epacket_dummy_frame dummy_header = {
			.type = INFUSE_EPACKET_FORWARD_AUTO_CONN,
			.auth = EPACKET_AUTH_DEVICE,
		};
		struct forwarding_bt {
			struct epacket_forward_auto_conn_header forward_header;
			uint8_t bt_addr[7];
		} __packed hdr;

		hdr.forward_header.interface = EPACKET_INTERFACE_BT_CENTRAL;
		hdr.forward_header.length = sizeof(hdr) + buf->len;
		hdr.forward_header.flags = 0;
		hdr.forward_header.conn_timeout = 2;
		hdr.forward_header.conn_idle_timeout = 1;
		hdr.forward_header.conn_absolute_timeout = 5;
		hdr.bt_addr[0] = addr.type;
		memcpy(hdr.bt_addr + 1, addr.a.val, 6);

		/* Push packet at dummy interface */
		epacket_dummy_receive_extra(epacket_dummy, &dummy_header, &hdr, sizeof(hdr),
					    buf->data, buf->len);
		net_buf_unref(buf);

		/* Expect response to appear on the epacket output */
		buf = k_fifo_get(response_queue, K_SECONDS(2));
		if (buf == NULL) {
			FAIL("Failed to receive response\n");
			return;
		}
		if (check_info_response(buf, &info_request) < 0) {
			return;
		}
		net_buf_unref(buf);

		/* There should be a connection associated with the peer */
		conn = bt_conn_lookup_addr_le(BT_ID_DEFAULT, &addr);
		if (conn == NULL) {
			FAIL("Could not find associated connection\n");
			return;
		}

		/* Connection should disconnect due to idle timeout */
		if (bt_conn_disconnect_wait(conn, K_SECONDS(2)) < 0) {
			FAIL("Connection did not terminate\n");
			return;
		}
		bt_conn_unref(conn);

		/* Small delay before next iteration */
		k_sleep(K_MSEC(10));
	}
	PASS("RPC auto-conn forwarder passed\n");
}

/*
 * Bluetooth relay scenarios
 *
 *   Originator(s) --(GATT)--> Relay --(GATT, auto-conn)--> Device(s)
 *
 * The relay uses its Bluetooth peripheral interface as the ePacket backhaul. Each originator
 * connects to the relay and writes INFUSE_EPACKET_FORWARD_AUTO_CONN packets to it. The relay
 * connects to the requested device, forwards the (network encrypted) RPC and returns the RPC
 * response as an INFUSE_RECEIVED_EPACKET over the backhaul, which is sent to all clients.
 *
 * With multiple originators, each originator talks to a different device. The originator index
 * is encoded in the RPC request ID so that the relay can validate the routing.
 *
 * Since responses are only sent to the clients subscribed at the time, the relay sends a ready
 * packet over the backhaul once all clients are subscribed, until every client has started
 * sending requests. The originators wait for this packet before sending.
 */
#define RELAY_MAX_CLIENTS           2
#define RELAY_ITERATIONS            3
#define RELAY_ADV_TYPE              INFUSE_ECHO_RSP
#define RELAY_READY_TYPE            INFUSE_ECHO_RSP
#define RELAY_REQUEST_ID_BASE       0xCC000000
#define RELAY_REQUEST_ID(client, i) (RELAY_REQUEST_ID_BASE | ((client) << 8) | (i))
#define RELAY_REQUEST_CLIENT(id)    (((id) >> 8) & 0xFF)
#define RELAY_CHACHA_TAG_LEN        16

struct relay_device_stats {
	bt_addr_le_t addr;
	uint8_t client;
	uint8_t responses;
	bool client_mismatch;
};

static K_SEM_DEFINE(relay_peers_found, 0, 1);
static struct relay_device_stats relay_devices[RELAY_MAX_CLIENTS];
static uint8_t relay_num_devices;
static atomic_t relay_unexpected_rsp;
static atomic_t relay_backhaul_sent;
static bt_addr_le_t relay_requesters[RELAY_MAX_CLIENTS];
static atomic_t relay_num_requesters;
static atomic_t relay_originator_ready;
static atomic_t relay_responses_received;
static atomic_t relay_responses_invalid;
/* RPC responses from the relay itself, (request ID << 32) | (uint32_t)return code */
K_MSGQ_DEFINE(relay_rpc_responses, sizeof(uint64_t), 4, 8);
/* Expected length of the responses received by the originator (0 for any) */
static size_t relay_response_len;
static struct {
	bt_addr_le_t relay;
	bt_addr_le_t devices[RELAY_MAX_CLIENTS];
	uint64_t relay_id;
	uint8_t num_devices;
	uint8_t devices_expected;
	bool relay_found;
} relay_peers;

GATEWAY_HANDLER_DEFINE(relay_backhaul_handler, DEVICE_DT_GET(DT_NODELABEL(epacket_bt_peripheral)));

static void relay_backhaul_tx_result(const struct net_buf *buf, int result, void *user_ctx)
{
	struct epacket_tx_metadata *meta = net_buf_user_data(buf);

	if ((meta->type == INFUSE_RECEIVED_EPACKET) && (result == 0)) {
		atomic_inc(&relay_backhaul_sent);
	}
}

static bool relay_backhaul_received(struct net_buf *buf, bool decrypted, void *user_ctx)
{
	struct epacket_rx_metadata *meta = net_buf_user_data(buf);
	const bt_addr_le_t *client = &meta->interface_address.bluetooth;
	atomic_val_t num = atomic_get(&relay_num_requesters);

	if (!decrypted ||
	    ((meta->type != INFUSE_EPACKET_FORWARD_AUTO_CONN) &&
	     (meta->type != INFUSE_EPACKET_FORWARD) && (meta->type != INFUSE_RPC_CMD))) {
		return true;
	}
	/* Track the clients that have started sending requests */
	for (int i = 0; i < num; i++) {
		if (bt_addr_le_eq(&relay_requesters[i], client)) {
			return true;
		}
	}
	if (num < RELAY_MAX_CLIENTS) {
		relay_requesters[num] = *client;
		atomic_inc(&relay_num_requesters);
	}
	return true;
}

static bool relay_downstream_received(struct net_buf *buf, bool decrypted, void *user_ctx)
{
	struct epacket_rx_metadata *meta = net_buf_user_data(buf);
	struct infuse_rpc_rsp_header *rsp = (void *)buf->data;
	struct relay_device_stats *stats = NULL;
	uint8_t client;

	if (!decrypted || (meta->type != INFUSE_RPC_RSP) || (buf->len < sizeof(*rsp))) {
		/* Continue normal processing (forward to backhaul) */
		return true;
	}
	if ((rsp->command_id != RPC_ID_APPLICATION_INFO) || (rsp->return_code != 0) ||
	    ((rsp->request_id & 0xFFFF0000) != RELAY_REQUEST_ID_BASE)) {
		atomic_inc(&relay_unexpected_rsp);
		return true;
	}
	client = RELAY_REQUEST_CLIENT(rsp->request_id);

	/* Track which client each downstream device is responding to */
	for (int i = 0; i < relay_num_devices; i++) {
		if (bt_addr_le_eq(&relay_devices[i].addr, &meta->interface_address.bluetooth)) {
			stats = &relay_devices[i];
			break;
		}
	}
	if (stats == NULL) {
		if (relay_num_devices == RELAY_MAX_CLIENTS) {
			atomic_inc(&relay_unexpected_rsp);
			return true;
		}
		stats = &relay_devices[relay_num_devices++];
		stats->addr = meta->interface_address.bluetooth;
		stats->client = client;
	}
	if (stats->client != client) {
		stats->client_mismatch = true;
	}
	stats->responses += 1;
	return true;
}

struct relay_client_state {
	const struct bt_gatt_attr *data_attr;
	uint8_t connected;
	uint8_t subscribed;
};

static void relay_client_count(struct bt_conn *conn, void *user_data)
{
	struct relay_client_state *state = user_data;
	struct bt_conn_info info;

	if ((bt_conn_get_info(conn, &info) != 0) || (info.role != BT_CONN_ROLE_PERIPHERAL) ||
	    (info.state != BT_CONN_STATE_CONNECTED)) {
		return;
	}
	state->connected += 1;
	/* Responses are notified on the data characteristic */
	if (bt_gatt_is_subscribed(conn, state->data_attr, BT_GATT_CCC_NOTIFY)) {
		state->subscribed += 1;
	}
}

static struct relay_client_state relay_clients_query(void)
{
	struct relay_client_state state = {
		.data_attr = bt_gatt_find_by_uuid(NULL, 0, INFUSE_SERVICE_UUID_DATA),
	};

	__ASSERT_NO_MSG(state.data_attr != NULL);
	bt_conn_foreach(BT_CONN_TYPE_LE, relay_client_count, &state);
	return state;
}

static void relay_wait_originators(uint8_t clients)
{
	const struct device *epacket_bt_adv = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_adv));
	const struct device *epacket_periph = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_peripheral));
	static const uint8_t adv_payload[] = {'r', 'e', 'l', 'a', 'y'};
	static const uint8_t ready_payload[] = {'r', 'e', 'a', 'd', 'y'};
	struct relay_client_state state;
	k_timepoint_t timeout;
	struct net_buf *buf;

	/* Advertise (connectable) until all the originators have connected */
	LOG_INF("Relay advertising");
	while (true) {
		state = relay_clients_query();
		if (state.subscribed >= clients) {
			break;
		}
		if (state.connected < clients) {
			buf = epacket_alloc_tx_for_interface(epacket_bt_adv, EPACKET_AUTH_NETWORK,
							     K_FOREVER);
			epacket_set_tx_metadata(buf, EPACKET_AUTH_NETWORK, 0, RELAY_ADV_TYPE,
						EPACKET_ADDR_ALL);
			net_buf_add_mem(buf, adv_payload, sizeof(adv_payload));
			epacket_queue(epacket_bt_adv, buf);
		}
		k_sleep(K_MSEC(250));
	}
	LOG_INF("%d originator(s) subscribed to relay", clients);

	/* Notify the originators until they have all started sending requests */
	timeout = sys_timepoint_calc(K_SECONDS(5));
	while ((atomic_get(&relay_num_requesters) < clients) && !sys_timepoint_expired(timeout)) {
		buf = epacket_alloc_tx_for_interface(epacket_periph, EPACKET_AUTH_NETWORK,
						     K_FOREVER);
		epacket_set_tx_metadata(buf, EPACKET_AUTH_NETWORK, 0, RELAY_READY_TYPE,
					EPACKET_ADDR_ALL);
		net_buf_add_mem(buf, ready_payload, sizeof(ready_payload));
		epacket_queue(epacket_periph, buf);
		k_sleep(K_MSEC(200));
	}
}

static void relay_run(uint8_t clients, uint8_t iterations)
{
	const struct device *epacket_periph = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_peripheral));
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	static struct epacket_interface_cb periph_cb = {
		.tx_result = relay_backhaul_tx_result,
		.packet_received = relay_backhaul_received,
	};
	static struct epacket_interface_cb central_cb = {
		.packet_received = relay_downstream_received,
	};
	const uint32_t expected = clients * iterations;
	uint8_t clients_seen = 0;
	k_timepoint_t timeout;

	common_init();
	memset(relay_devices, 0, sizeof(relay_devices));
	relay_num_devices = 0;
	atomic_set(&relay_unexpected_rsp, 0);
	atomic_set(&relay_backhaul_sent, 0);
	atomic_set(&relay_num_requesters, 0);

	/* Peripheral interface is the backhaul for both the forwarding requests and
	 * the packets received from the downstream devices.
	 */
	epacket_register_callback(epacket_periph, &periph_cb);
	epacket_register_callback(epacket_central, &central_cb);
	epacket_set_receive_handler(epacket_periph, relay_backhaul_handler);
	epacket_set_receive_handler(epacket_central, relay_backhaul_handler);

	relay_wait_originators(clients);

	/* Wait for all the responses to be relayed back to the originators */
	timeout = sys_timepoint_calc(K_SECONDS(10));
	while ((atomic_get(&relay_backhaul_sent) < expected) && !sys_timepoint_expired(timeout)) {
		k_sleep(K_MSEC(50));
	}

	epacket_unregister_callback(epacket_periph, &periph_cb);
	epacket_unregister_callback(epacket_central, &central_cb);

	if (atomic_get(&relay_num_requesters) != clients) {
		FAIL("Unexpected requesting originators (%ld != %d)\n",
		     atomic_get(&relay_num_requesters), clients);
		return;
	}
	if (atomic_get(&relay_backhaul_sent) != expected) {
		FAIL("Unexpected backhaul packets (%ld != %d)\n", atomic_get(&relay_backhaul_sent),
		     expected);
		return;
	}
	if (atomic_get(&relay_unexpected_rsp) != 0) {
		FAIL("Unexpected downstream RPC responses (%ld)\n",
		     atomic_get(&relay_unexpected_rsp));
		return;
	}
	if (relay_num_devices != clients) {
		FAIL("Unexpected downstream devices (%d != %d)\n", relay_num_devices, clients);
		return;
	}
	for (int i = 0; i < relay_num_devices; i++) {
		struct relay_device_stats *stats = &relay_devices[i];

		if (stats->client_mismatch) {
			FAIL("Device %d responded to multiple originators\n", i);
			return;
		}
		if (stats->responses != iterations) {
			FAIL("Device %d unexpected responses (%d != %d)\n", i, stats->responses,
			     iterations);
			return;
		}
		if (BIT(stats->client) & clients_seen) {
			FAIL("Originator %d talked to multiple devices\n", stats->client);
			return;
		}
		clients_seen |= BIT(stats->client);
	}
	PASS("Bluetooth relay forwarded %d RPCs for %d originator(s)\n", expected, clients);
}

static void main_gateway_relay(void)
{
	relay_run(1, RELAY_ITERATIONS);
}

static void main_gateway_relay_dual(void)
{
	relay_run(2, RELAY_ITERATIONS);
}

static void relay_adv_receive_handler(struct net_buf *buf)
{
	struct epacket_rx_metadata *meta = net_buf_user_data(buf);
	const bt_addr_le_t *addr = &meta->interface_address.bluetooth;
	bool known = false;

	if (meta->auth == EPACKET_AUTH_NETWORK) {
		if (!relay_peers.relay_found && (meta->type == RELAY_ADV_TYPE)) {
			relay_peers.relay = *addr;
			relay_peers.relay_id = meta->packet_device_id;
			relay_peers.relay_found = true;
		} else if ((relay_peers.num_devices < relay_peers.devices_expected) &&
			   (meta->type == INFUSE_TDF)) {
			for (int i = 0; i < relay_peers.num_devices; i++) {
				known |= bt_addr_le_eq(&relay_peers.devices[i], addr);
			}
			if (!known) {
				relay_peers.devices[relay_peers.num_devices++] = *addr;
			}
		}
		if (relay_peers.relay_found &&
		    (relay_peers.num_devices == relay_peers.devices_expected)) {
			k_sem_give(&relay_peers_found);
		}
	}
	net_buf_unref(buf);
}

static bool relay_response_valid(struct net_buf *buf)
{
	/* The relay wraps the downstream response in an INFUSE_RECEIVED_EPACKET that is
	 * encrypted with the relay's device key. The originator does not have access to that
	 * key, so validate the unencrypted associated data and the ciphertext length.
	 * Responses are sent to all clients of the relay, so they may be for another originator.
	 */
	struct epacket_rx_metadata *meta = net_buf_user_data(buf);

	if (meta->interface_id != EPACKET_INTERFACE_BT_CENTRAL) {
		LOG_ERR("Unexpected interface (%d)", meta->interface_id);
		return false;
	}
	if (!bt_addr_le_eq(&meta->interface_address.bluetooth, &relay_peers.relay)) {
		LOG_ERR("Response not from relay");
		return false;
	}
	if (meta->packet_device_id != relay_peers.relay_id) {
		LOG_ERR("Unexpected device ID (%016llX != %016llX)", meta->packet_device_id,
			relay_peers.relay_id);
		return false;
	}
	if (!(meta->flags & EPACKET_FLAGS_ENCRYPTION_DEVICE)) {
		LOG_ERR("Backhaul packet not device encrypted");
		return false;
	}
	if ((relay_response_len != 0) && (buf->len != relay_response_len)) {
		LOG_ERR("Unexpected response length (%d != %d)", buf->len, relay_response_len);
		return false;
	}
	return true;
}

static void relay_originator_handler(struct net_buf *buf)
{
	struct epacket_rx_metadata *meta = net_buf_user_data(buf);

	/* Process in the receive context so that buffers are not held */
	if ((meta->type == RELAY_READY_TYPE) && (meta->auth == EPACKET_AUTH_NETWORK)) {
		atomic_set(&relay_originator_ready, true);
	} else if ((meta->type == INFUSE_RPC_RSP) && (meta->auth == EPACKET_AUTH_NETWORK) &&
		   (buf->len >= sizeof(struct infuse_rpc_rsp_header))) {
		struct infuse_rpc_rsp_header *rsp = (void *)buf->data;
		uint64_t result = ((uint64_t)rsp->request_id << 32) | (uint32_t)rsp->return_code;

		if (k_msgq_put(&relay_rpc_responses, &result, K_NO_WAIT) < 0) {
			atomic_inc(&relay_responses_invalid);
		}
	} else if (meta->type == INFUSE_RECEIVED_EPACKET) {
		if (relay_response_valid(buf)) {
			atomic_inc(&relay_responses_received);
		} else {
			atomic_inc(&relay_responses_invalid);
		}
	} else {
		LOG_INF("Ignoring packet type %d", meta->type);
	}
	net_buf_unref(buf);
}

static int relay_forward_rpc(const bt_addr_le_t *relay, const bt_addr_le_t *device, void *request,
			     size_t request_len)
{
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	union epacket_interface_address relay_address = {.bluetooth = *relay};
	struct forwarding_bt {
		struct epacket_forward_auto_conn_header forward_header;
		uint8_t bt_addr[7];
	} __packed hdr;
	struct net_buf *inner, *outer;

	/* RPC for the final device, network encrypted so the relay cannot inspect it */
	inner = create_rpc_request(epacket_central, request, request_len);
	if (inner == NULL) {
		return -ENOMEM;
	}

	hdr.forward_header.interface = EPACKET_INTERFACE_BT_CENTRAL;
	hdr.forward_header.length = sizeof(hdr) + inner->len;
	hdr.forward_header.flags = 0;
	hdr.forward_header.conn_timeout = 2;
	hdr.forward_header.conn_idle_timeout = 1;
	hdr.forward_header.conn_absolute_timeout = 5;
	hdr.bt_addr[0] = device->type;
	memcpy(hdr.bt_addr + 1, device->a.val, 6);

	/* Forwarding request to the relay */
	outer = epacket_alloc_tx_for_interface(epacket_central, EPACKET_AUTH_NETWORK, K_FOREVER);
	if (net_buf_tailroom(outer) < (sizeof(hdr) + inner->len)) {
		FAIL("Forwarding request too large (%d < %d)\n", net_buf_tailroom(outer),
		     sizeof(hdr) + inner->len);
		net_buf_unref(inner);
		net_buf_unref(outer);
		return -ENOMEM;
	}
	epacket_set_tx_metadata(outer, EPACKET_AUTH_NETWORK, 0, INFUSE_EPACKET_FORWARD_AUTO_CONN,
				relay_address);
	net_buf_add_mem(outer, &hdr, sizeof(hdr));
	net_buf_add_mem(outer, inner->data, inner->len);
	net_buf_unref(inner);

	epacket_queue(epacket_central, outer);
	return 0;
}

static int relay_forward_auto_conn(const bt_addr_le_t *relay, const bt_addr_le_t *device,
				   uint32_t request_id)
{
	struct rpc_application_info_request info_request = {
		.header.command_id = RPC_ID_APPLICATION_INFO,
		.header.request_id = request_id,
	};

	return relay_forward_rpc(relay, device, &info_request, sizeof(info_request));
}

static int relay_wait_ready(k_timeout_t timeout)
{
	k_timepoint_t end = sys_timepoint_calc(timeout);

	while (!atomic_get(&relay_originator_ready)) {
		if (sys_timepoint_expired(end)) {
			FAIL("Relay never reported ready\n");
			return -ETIMEDOUT;
		}
		k_sleep(K_MSEC(10));
	}
	return 0;
}

static int relay_wait_responses(uint32_t target, k_timeout_t timeout)
{
	k_timepoint_t end = sys_timepoint_calc(timeout);

	while (atomic_get(&relay_responses_received) < target) {
		if (atomic_get(&relay_responses_invalid) > 0) {
			FAIL("Invalid response from relay\n");
			return -EINVAL;
		}
		if (sys_timepoint_expired(end)) {
			FAIL("Missing responses from relay (%ld < %d)\n",
			     atomic_get(&relay_responses_received), target);
			return -ETIMEDOUT;
		}
		k_sleep(K_MSEC(10));
	}
	return 0;
}

static int relay_originator_connect(uint8_t client, uint8_t clients, bt_addr_le_t *device,
				    struct bt_conn **conn)
{
	const struct device *epacket_bt_adv = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_adv));
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct epacket_bt_gatt_connect_params params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_FOREVER,
		.absolute_timeout = K_FOREVER,
		.conn_timeout_ms = 3000,
		.preferred_phy = BT_GAP_LE_PHY_NONE,
		.subscribe_commands = true,
		.subscribe_data = true,
		.subscribe_logging = false,
		.wait_subscriptions = true,
	};
	struct epacket_read_response security_info;
	bt_addr_le_t tmp;
	bool already;
	int rc;

	common_init();
	memset(&relay_peers, 0, sizeof(relay_peers));
	relay_peers.devices_expected = clients;
	atomic_set(&relay_originator_ready, false);
	atomic_set(&relay_responses_received, 0);
	atomic_set(&relay_responses_invalid, 0);

	/* Find the relay and the final devices */
	epacket_set_receive_handler(epacket_bt_adv, relay_adv_receive_handler);
	if (epacket_receive(epacket_bt_adv, K_FOREVER) < 0) {
		FAIL("Failed to start scanning\n");
		return -1;
	}
	if (k_sem_take(&relay_peers_found, K_SECONDS(5)) < 0) {
		FAIL("Failed to observe relay and devices\n");
		return -1;
	}
	if (epacket_receive(epacket_bt_adv, K_NO_WAIT) < 0) {
		FAIL("Failed to stop scanning\n");
		return -1;
	}
	k_sleep(K_MSEC(10));

	/* Each originator talks to a different device, selected by address order */
	if ((clients == 2) &&
	    (bt_addr_le_cmp(&relay_peers.devices[0], &relay_peers.devices[1]) > 0)) {
		tmp = relay_peers.devices[0];
		relay_peers.devices[0] = relay_peers.devices[1];
		relay_peers.devices[1] = tmp;
	}
	*device = relay_peers.devices[client];

	/* Connect to the relay */
	epacket_set_receive_handler(epacket_central, relay_originator_handler);
	params.peer = relay_peers.relay;
	rc = epacket_bt_gatt_connect(conn, &params, &security_info, &already);
	if (rc != 0) {
		FAIL("Failed to connect to relay (%d)\n", rc);
		return -1;
	}

	/* Wait until all originators are connected to the relay */
	if (relay_wait_ready(K_SECONDS(5)) < 0) {
		return -1;
	}

	return 0;
}

static void relay_originator_run(uint8_t client, uint8_t clients, uint8_t iterations)
{
	struct bt_conn *conn = NULL;
	bt_addr_le_t device;
	int rc;

	/* Every response is an INFUSE_RPC_RSP to APPLICATION_INFO, encrypted by the relay */
	relay_response_len = sizeof(struct epacket_v0_versioned_frame_format) +
			     sizeof(struct epacket_received_common_header) +
			     sizeof(struct epacket_interface_address_bt_le) +
			     sizeof(struct epacket_received_decrypted_header) +
			     sizeof(struct rpc_application_info_response) + RELAY_CHACHA_TAG_LEN;
	if (relay_originator_connect(client, clients, &device, &conn) < 0) {
		return;
	}

	for (int i = 0; i < iterations; i++) {
		LOG_INF("Relay originator %d iteration %d", client, i);
		if (relay_forward_auto_conn(&relay_peers.relay, &device,
					    RELAY_REQUEST_ID(client, i)) < 0) {
			return;
		}
		/* Responses can't be attributed to an originator, so wait until the responses
		 * for this round from every originator have arrived (originators run in lockstep).
		 */
		if (relay_wait_responses((i + 1) * clients, K_SECONDS(4)) < 0) {
			return;
		}
		if (i < (iterations - 1)) {
			/* Allow the relay -> device connection to terminate on the idle timeout,
			 * so that each iteration requires the relay to create a new connection.
			 */
			k_sleep(K_MSEC(1500));
		}
	}

	/* Responses for every originator are sent to all clients */
	if (relay_wait_responses(clients * iterations, K_SECONDS(4)) < 0) {
		return;
	}

	rc = bt_conn_disconnect_sync(conn);
	bt_conn_unref(conn);
	if (rc < 0) {
		FAIL("Failed to disconnect from relay\n");
		return;
	}

	if (atomic_get(&relay_responses_received) != (clients * iterations)) {
		FAIL("Unexpected responses (%ld != %d)\n", atomic_get(&relay_responses_received),
		     clients * iterations);
		return;
	}
	PASS("Bluetooth relay originator %d received %ld responses\n", client,
	     atomic_get(&relay_responses_received));
}

/*
 * Bluetooth relay forwarding a data logger read, where the device streams INFUSE_RPC_DATA
 * packets sized to the maximum payload of its connection to the relay. The relay limits the
 * MTU of that connection so that every packet can be forwarded over its backhaul.
 */
#define RELAY_LOGGER_REQUEST_ID 0xDD000001
#define RELAY_LOGGER_BLOCKS     8
#define RELAY_LOGGER_SIZE       (RELAY_LOGGER_BLOCKS * 512)

static atomic_t relay_downstream_rx;
static atomic_t relay_logger_bytes;
/* 0 for no response, 1 for success, -1 for failure */
static atomic_t relay_logger_result;

static bool relay_logger_downstream_received(struct net_buf *buf, bool decrypted, void *user_ctx)
{
	struct epacket_rx_metadata *meta = net_buf_user_data(buf);
	struct infuse_rpc_rsp_header *rsp = (void *)buf->data;
	struct infuse_rpc_data *data = (void *)buf->data;

	atomic_inc(&relay_downstream_rx);
	if (!decrypted) {
		return true;
	}
	if ((meta->type == INFUSE_RPC_DATA) && (buf->len >= sizeof(*data)) &&
	    (data->request_id == RELAY_LOGGER_REQUEST_ID)) {
		atomic_add(&relay_logger_bytes, buf->len - sizeof(*data));
	} else if ((meta->type == INFUSE_RPC_RSP) && (buf->len >= sizeof(*rsp)) &&
		   (rsp->request_id == RELAY_LOGGER_REQUEST_ID)) {
		atomic_set(&relay_logger_result, rsp->return_code == 0 ? 1 : -1);
	}
	/* Continue normal processing (forward to backhaul) */
	return true;
}

static void main_gateway_relay_logger(void)
{
	const struct device *epacket_periph = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_peripheral));
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	static struct epacket_interface_cb periph_cb = {
		.tx_result = relay_backhaul_tx_result,
		.packet_received = relay_backhaul_received,
	};
	static struct epacket_interface_cb central_cb = {
		.packet_received = relay_logger_downstream_received,
	};
	k_timepoint_t timeout;

	common_init();
	atomic_set(&relay_backhaul_sent, 0);
	atomic_set(&relay_num_requesters, 0);
	atomic_set(&relay_downstream_rx, 0);
	atomic_set(&relay_logger_bytes, 0);
	atomic_set(&relay_logger_result, 0);

	epacket_register_callback(epacket_periph, &periph_cb);
	epacket_register_callback(epacket_central, &central_cb);
	epacket_set_receive_handler(epacket_periph, relay_backhaul_handler);
	epacket_set_receive_handler(epacket_central, relay_backhaul_handler);

	relay_wait_originators(1);

	/* Wait for the read to complete, and every packet from the device to be forwarded */
	timeout = sys_timepoint_calc(K_SECONDS(10));
	while (((atomic_get(&relay_logger_result) == 0) ||
		(atomic_get(&relay_backhaul_sent) < atomic_get(&relay_downstream_rx))) &&
	       !sys_timepoint_expired(timeout)) {
		k_sleep(K_MSEC(50));
	}

	epacket_unregister_callback(epacket_periph, &periph_cb);
	epacket_unregister_callback(epacket_central, &central_cb);

	if (atomic_get(&relay_logger_result) != 1) {
		FAIL("Data logger read failed (%ld)\n", atomic_get(&relay_logger_result));
		return;
	}
	if (atomic_get(&relay_logger_bytes) != RELAY_LOGGER_SIZE) {
		FAIL("Unexpected data logger bytes (%ld != %d)\n", atomic_get(&relay_logger_bytes),
		     RELAY_LOGGER_SIZE);
		return;
	}
	if (atomic_get(&relay_backhaul_sent) != atomic_get(&relay_downstream_rx)) {
		FAIL("Packets not forwarded to backhaul (%ld != %ld)\n",
		     atomic_get(&relay_backhaul_sent), atomic_get(&relay_downstream_rx));
		return;
	}
	PASS("Bluetooth relay forwarded %ld packets of data logger read\n",
	     atomic_get(&relay_backhaul_sent));
}

static void main_gateway_relay_originator_logger(void)
{
	struct rpc_data_logger_read_request request = {
		.header =
			{
				.command_id = RPC_ID_DATA_LOGGER_READ,
				.request_id = RELAY_LOGGER_REQUEST_ID,
			},
		.data_header =
			{
				.size = RELAY_LOGGER_SIZE,
				.rx_ack_period = 0,
			},
		.logger = RPC_ENUM_DATA_LOGGER_FLASH_ONBOARD,
		.start_block = 0,
		.last_block = RELAY_LOGGER_BLOCKS - 1,
	};
	struct bt_conn *conn = NULL;
	bt_addr_le_t device;
	atomic_val_t received;
	int rc;

	/* Data packets have varying lengths */
	relay_response_len = 0;
	if (relay_originator_connect(0, 1, &device, &conn) < 0) {
		return;
	}
	if (relay_forward_rpc(&relay_peers.relay, &device, &request, sizeof(request)) < 0) {
		return;
	}

	/* Wait for the forwarded packets to stop arriving */
	do {
		received = atomic_get(&relay_responses_received);
		k_sleep(K_MSEC(1500));
	} while (atomic_get(&relay_responses_received) != received);

	rc = bt_conn_disconnect_sync(conn);
	bt_conn_unref(conn);
	if (rc < 0) {
		FAIL("Failed to disconnect from relay\n");
		return;
	}
	if ((received < 2) || (atomic_get(&relay_responses_invalid) > 0)) {
		FAIL("Unexpected responses (%ld valid, %ld invalid)\n", received,
		     atomic_get(&relay_responses_invalid));
		return;
	}
	PASS("Bluetooth relay originator received %ld packets\n", received);
}

/* Run an RPC on the relay itself, `request` starts with a `struct infuse_rpc_req_header` */
static int relay_local_rpc(uint32_t request_id, uint16_t command_id, void *request,
			   size_t request_len)
{
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	union epacket_interface_address relay_address = {.bluetooth = relay_peers.relay};
	struct infuse_rpc_req_header *header = request;
	uint64_t result;
	struct net_buf *buf;

	header->request_id = request_id;
	header->command_id = command_id;

	buf = epacket_alloc_tx_for_interface(epacket_central, EPACKET_AUTH_NETWORK, K_FOREVER);
	epacket_set_tx_metadata(buf, EPACKET_AUTH_NETWORK, 0, INFUSE_RPC_CMD, relay_address);
	net_buf_add_mem(buf, request, request_len);
	epacket_queue(epacket_central, buf);

	if (k_msgq_get(&relay_rpc_responses, &result, K_SECONDS(5)) < 0) {
		FAIL("No response to relay RPC %d\n", command_id);
		return -ETIMEDOUT;
	}
	if ((uint32_t)(result >> 32) != request_id) {
		FAIL("Unexpected relay RPC response (%08X != %08X)\n", (uint32_t)(result >> 32),
		     request_id);
		return -EINVAL;
	}
	return (int32_t)(uint32_t)result;
}

/* Forward a network encrypted RPC to a device the relay is already connected to */
static int relay_forward_connected_rpc(const bt_addr_le_t *device, void *request,
				       size_t request_len)
{
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	union epacket_interface_address relay_address = {.bluetooth = relay_peers.relay};
	struct forwarding_bt {
		struct epacket_forward_header forward_header;
		uint8_t bt_addr[7];
	} __packed hdr;
	struct net_buf *inner, *outer;

	inner = create_rpc_request(epacket_central, request, request_len);
	if (inner == NULL) {
		return -ENOMEM;
	}

	hdr.forward_header.interface = EPACKET_INTERFACE_BT_CENTRAL;
	hdr.forward_header.length = sizeof(hdr) + inner->len;
	hdr.bt_addr[0] = device->type;
	memcpy(hdr.bt_addr + 1, device->a.val, 6);

	outer = epacket_alloc_tx_for_interface(epacket_central, EPACKET_AUTH_NETWORK, K_FOREVER);
	if (net_buf_tailroom(outer) < (sizeof(hdr) + inner->len)) {
		FAIL("Forwarding request too large (%d < %d)\n", net_buf_tailroom(outer),
		     sizeof(hdr) + inner->len);
		net_buf_unref(inner);
		net_buf_unref(outer);
		return -ENOMEM;
	}
	epacket_set_tx_metadata(outer, EPACKET_AUTH_NETWORK, 0, INFUSE_EPACKET_FORWARD,
				relay_address);
	net_buf_add_mem(outer, &hdr, sizeof(hdr));
	net_buf_add_mem(outer, inner->data, inner->len);
	net_buf_unref(inner);

	epacket_queue(epacket_central, outer);
	return 0;
}

/*
 * Data logger read through a relay, with the relay connection to the device created by the
 * `bt_connect_infuse` RPC run on the relay (as done by the Python gateway tools), rather than by
 * the auto-conn forwarder. The relay must limit the MTU of the connection to its backhaul.
 */
static void main_gateway_relay_originator_rpc_logger(void)
{
	struct rpc_data_logger_read_request request = {
		.header =
			{
				.command_id = RPC_ID_DATA_LOGGER_READ,
				.request_id = RELAY_LOGGER_REQUEST_ID,
			},
		.data_header =
			{
				.size = RELAY_LOGGER_SIZE,
				.rx_ack_period = 0,
			},
		.logger = RPC_ENUM_DATA_LOGGER_FLASH_ONBOARD,
		.start_block = 0,
		.last_block = RELAY_LOGGER_BLOCKS - 1,
	};
	struct rpc_bt_connect_infuse_request connect = {
		.conn_timeout_ms = 3000,
		.subscribe = RPC_ENUM_INFUSE_BT_CHARACTERISTIC_COMMAND |
			     RPC_ENUM_INFUSE_BT_CHARACTERISTIC_DATA,
		.inactivity_timeout_ms = 0,
	};
	struct rpc_bt_disconnect_request disconnect = {0};
	struct bt_conn *conn = NULL;
	bt_addr_le_t device;
	atomic_val_t received;
	int rc;

	/* Data packets have varying lengths */
	relay_response_len = 0;
	k_msgq_purge(&relay_rpc_responses);
	if (relay_originator_connect(0, 1, &device, &conn) < 0) {
		return;
	}

	/* Request the relay to connect to the device */
	connect.peer.type = device.type;
	memcpy(connect.peer.val, device.a.val, sizeof(connect.peer.val));
	rc = relay_local_rpc(0xEE000001, RPC_ID_BT_CONNECT_INFUSE, &connect, sizeof(connect));
	if (rc != 0) {
		FAIL("Relay failed to connect to device (%d)\n", rc);
		return;
	}

	/* Read the data logger of the device over the connection */
	if (relay_forward_connected_rpc(&device, &request, sizeof(request)) < 0) {
		return;
	}

	/* Wait for the forwarded packets to stop arriving */
	do {
		received = atomic_get(&relay_responses_received);
		k_sleep(K_MSEC(1500));
	} while (atomic_get(&relay_responses_received) != received);

	/* Release the connection from the relay to the device */
	disconnect.peer = connect.peer;
	rc = relay_local_rpc(0xEE000002, RPC_ID_BT_DISCONNECT, &disconnect, sizeof(disconnect));
	if (rc != 0) {
		FAIL("Relay failed to disconnect from device (%d)\n", rc);
		return;
	}

	rc = bt_conn_disconnect_sync(conn);
	bt_conn_unref(conn);
	if (rc < 0) {
		FAIL("Failed to disconnect from relay\n");
		return;
	}
	if ((received < 2) || (atomic_get(&relay_responses_invalid) > 0)) {
		FAIL("Unexpected responses (%ld valid, %ld invalid)\n", received,
		     atomic_get(&relay_responses_invalid));
		return;
	}
	PASS("Bluetooth relay originator received %ld packets over RPC connection\n", received);
}

static void main_gateway_relay_originator(void)
{
	relay_originator_run(0, 1, RELAY_ITERATIONS);
}

static void main_gateway_relay_originator_a(void)
{
	relay_originator_run(0, 2, RELAY_ITERATIONS);
}

static void main_gateway_relay_originator_b(void)
{
	relay_originator_run(1, 2, RELAY_ITERATIONS);
}

static void auto_conn_idle_race_request(const bt_addr_le_t *addr, uint32_t request_id,
					struct rpc_application_info_request *info_request)
{
	const struct device *epacket_dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct epacket_dummy_frame dummy_header = {
		.type = INFUSE_EPACKET_FORWARD_AUTO_CONN,
		.auth = EPACKET_AUTH_DEVICE,
	};
	struct forwarding_bt {
		struct epacket_forward_auto_conn_header forward_header;
		uint8_t bt_addr[7];
	} __packed hdr;
	struct net_buf *buf;

	info_request->header.command_id = RPC_ID_APPLICATION_INFO;
	info_request->header.request_id = request_id;
	buf = create_info_request(epacket_central, info_request);
	if (buf == NULL) {
		return;
	}

	hdr.forward_header.interface = EPACKET_INTERFACE_BT_CENTRAL;
	hdr.forward_header.length = sizeof(hdr) + buf->len;
	hdr.forward_header.flags = 0;
	hdr.forward_header.conn_timeout = 2;
	hdr.forward_header.conn_idle_timeout = 1;
	hdr.forward_header.conn_absolute_timeout = 5;
	hdr.bt_addr[0] = addr->type;
	memcpy(hdr.bt_addr + 1, addr->a.val, 6);

	epacket_dummy_receive_extra(epacket_dummy, &dummy_header, &hdr, sizeof(hdr), buf->data,
				    buf->len);
	net_buf_unref(buf);
}

static void main_gateway_remote_rpc_forward_auto_conn_idle_race(void)
{
	const struct device *epacket_dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct k_fifo *response_queue = epacket_dummmy_transmit_fifo_get();
	struct rpc_application_info_request info_request;
	struct bt_conn_info info;
	k_timepoint_t timeout;
	struct bt_conn *conn;
	struct net_buf *buf;
	bt_addr_le_t addr;

	common_init();
	if (observe_peers(&addr, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	epacket_set_receive_handler(epacket_dummy, dummy_gateway_handler);
	epacket_set_receive_handler(epacket_central, dummy_gateway_handler);

	/* Create the connection through the auto-conn forwarder */
	auto_conn_idle_race_request(&addr, 0xAA000001, &info_request);
	buf = k_fifo_get(response_queue, K_SECONDS(3));
	if (buf == NULL) {
		FAIL("Failed to receive first response\n");
		return;
	}
	if (check_info_response(buf, &info_request) < 0) {
		return;
	}
	net_buf_unref(buf);

	/* Wait until the connection starts terminating due to the idle timeout */
	conn = bt_conn_lookup_addr_le(BT_ID_DEFAULT, &addr);
	if (conn == NULL) {
		FAIL("Could not find associated connection\n");
		return;
	}
	timeout = sys_timepoint_calc(K_SECONDS(3));
	do {
		if (sys_timepoint_expired(timeout)) {
			FAIL("Connection did not start terminating\n");
			bt_conn_unref(conn);
			return;
		}
		k_sleep(K_USEC(500));
		(void)bt_conn_get_info(conn, &info);
	} while (info.state == BT_CONN_STATE_CONNECTED);
	/* Our reference would prevent the stack from releasing the connection */
	bt_conn_unref(conn);
	if (info.state != BT_CONN_STATE_DISCONNECTING) {
		FAIL("Missed the disconnecting window (%d)\n", info.state);
		return;
	}

	/* Forward a request while the previous connection is being torn down */
	LOG_INF("Forwarding during idle disconnect");
	auto_conn_idle_race_request(&addr, 0xAA000002, &info_request);
	buf = k_fifo_get(response_queue, K_SECONDS(3));
	if (buf == NULL) {
		FAIL("Request during idle disconnect was lost\n");
		return;
	}
	if (check_info_response(buf, &info_request) < 0) {
		return;
	}
	net_buf_unref(buf);

	/* Wait for the new connection to idle out */
	k_sleep(K_SECONDS(2));
	conn = bt_conn_lookup_addr_le(BT_ID_DEFAULT, &addr);
	if (conn != NULL) {
		bt_conn_unref(conn);
		FAIL("Connection did not idle out\n");
		return;
	}

	PASS("RPC auto-conn forwarder during idle disconnect passed\n");
}

static void main_gateway_remote_rpc_forward_auto_conn_limit(void)
{
	const struct device *epacket_dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct k_fifo *response_queue = epacket_dummmy_transmit_fifo_get();
	struct epacket_bt_gatt_connect_params external_params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_FOREVER,
		.absolute_timeout = K_FOREVER,
		.conn_timeout_ms = 2000,
		.preferred_phy = BT_GAP_LE_PHY_2M,
		.subscribe_commands = true,
	};
	struct epacket_read_response security_info;
	struct bt_conn *connections[4] = {0};
	struct net_buf *buf;
	bt_addr_le_t peers[4];
	bool already;
	int rc;

	common_init();
	if (observe_peers(peers, ARRAY_SIZE(peers)) < 0) {
		FAIL("Failed to observe peers\n");
		return;
	}

	epacket_set_receive_handler(epacket_dummy, dummy_gateway_handler);
	epacket_set_receive_handler(epacket_central, dummy_gateway_handler);

	/* This connection is deliberately created outside the forwarding subsystem. */
	external_params.peer = peers[0];
	rc = epacket_bt_gatt_connect(&connections[0], &external_params, &security_info, &already);
	if ((rc != 0) || already) {
		FAIL("Failed to create external connection (%d, already %d)\n", rc, already);
		goto cleanup;
	}

	for (int i = 1; i < 3; i++) {
		if (queue_auto_conn_info_request(&peers[i], 0xAA000000 + i) < 0) {
			FAIL("Failed to queue request %d\n", i);
			goto cleanup;
		}
	}

	connections[1] = wait_for_connection(&peers[1], K_SECONDS(3));
	connections[2] = wait_for_connection(&peers[2], K_SECONDS(3));
	if ((connections[1] == NULL) || (connections[2] == NULL)) {
		FAIL("First two gateway connections were not created\n");
		goto cleanup;
	}
	for (int i = 0; i < 2; i++) {
		buf = k_fifo_get(response_queue, K_SECONDS(2));
		if (buf == NULL) {
			FAIL("Missing initial forwarded RPC response %d\n", i);
			goto cleanup;
		}
		net_buf_unref(buf);
	}

	/* A request for the external connection must bypass the gateway slot wait. */
	if (queue_auto_conn_info_request(&peers[0], 0xAA000002) < 0) {
		FAIL("Failed to queue request for external peer\n");
		goto cleanup;
	}
	buf = k_fifo_get(response_queue, K_SECONDS(2));
	if (buf == NULL) {
		FAIL("Request for external peer was blocked by connection limit\n");
		goto cleanup;
	}
	net_buf_unref(buf);

	if (queue_auto_conn_info_request(&peers[3], 0xAA000003) < 0) {
		FAIL("Failed to queue request for third peer\n");
		goto cleanup;
	}

	/* The third request must remain queued while both gateway slots are occupied. */
	k_sleep(K_MSEC(500));
	connections[3] = bt_conn_lookup_addr_le(BT_ID_DEFAULT, &peers[3]);
	if (connections[3] != NULL) {
		FAIL("Third gateway connection was created before a slot was released\n");
		goto cleanup;
	}

	/* The deferred request must not block traffic for a gateway-connected peer. */
	if (queue_auto_conn_info_request(&peers[2], 0xAA000004) < 0) {
		FAIL("Failed to queue request for connected peer\n");
		goto cleanup;
	}
	buf = k_fifo_get(response_queue, K_SECONDS(2));
	if (buf == NULL) {
		FAIL("Request for connected peer was blocked by deferred connection\n");
		goto cleanup;
	}
	net_buf_unref(buf);

	rc = bt_conn_disconnect_sync(connections[1]);
	bt_conn_unref(connections[1]);
	connections[1] = NULL;
	if (rc != 0) {
		FAIL("Failed to disconnect first peer (%d)\n", rc);
		goto cleanup;
	}

	connections[3] = wait_for_connection(&peers[3], K_SECONDS(3));
	if (connections[3] == NULL) {
		FAIL("Third gateway connection was not created after slot release\n");
		goto cleanup;
	}
	buf = k_fifo_get(response_queue, K_SECONDS(2));
	if (buf == NULL) {
		FAIL("Missing forwarded RPC response from third peer\n");
		goto cleanup;
	}
	net_buf_unref(buf);

	PASS("Gateway auto-connect concurrency limit passed\n");

cleanup:
	for (int i = 0; i < ARRAY_SIZE(connections); i++) {
		if (connections[i] != NULL) {
			(void)bt_conn_disconnect_sync(connections[i]);
			bt_conn_unref(connections[i]);
		}
	}
}

static void main_gateway_remote_rpc_forward_auto_conn_single(void)
{
	const struct device *epacket_dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct k_fifo *response_queue = epacket_dummmy_transmit_fifo_get();
	union epacket_interface_address address;
	struct bt_conn *conn = NULL;
	struct net_buf *buf;
	bt_addr_le_t addr;

	common_init();
	if (observe_peers(&addr, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	epacket_set_receive_handler(epacket_dummy, dummy_gateway_handler);
	epacket_set_receive_handler(epacket_central, dummy_gateway_handler);

	/* Run the process several times */
	for (int i = 0; i < 3; i++) {
		/* Create and encrypt the GATT RPC */
		struct rpc_application_info_request info_request = {
			.header.command_id = RPC_ID_APPLICATION_INFO,
			.header.request_id = 0xAA345678,
		};

		address.bluetooth = addr;
		buf = create_info_request(epacket_central, &info_request);
		if (buf == NULL) {
			return;
		}

		/* Construct ePacket forwarding packet */
		struct epacket_dummy_frame dummy_header = {
			.type = INFUSE_EPACKET_FORWARD_AUTO_CONN,
			.auth = EPACKET_AUTH_DEVICE,
		};
		struct forwarding_bt {
			struct epacket_forward_auto_conn_header forward_header;
			uint8_t bt_addr[7];
		} __packed hdr;

		hdr.forward_header.interface = EPACKET_INTERFACE_BT_CENTRAL;
		hdr.forward_header.length = sizeof(hdr) + buf->len;
		hdr.forward_header.flags = EPACKET_FORWARD_AUTO_CONN_SINGLE_RPC;
		hdr.forward_header.conn_timeout = 2;
		hdr.forward_header.conn_idle_timeout = 5;
		hdr.forward_header.conn_absolute_timeout = 5;
		hdr.bt_addr[0] = addr.type;
		memcpy(hdr.bt_addr + 1, addr.a.val, 6);

		/* Push packet at dummy interface */
		epacket_dummy_receive_extra(epacket_dummy, &dummy_header, &hdr, sizeof(hdr),
					    buf->data, buf->len);
		net_buf_unref(buf);

		/* Expect response to appear on the epacket output */
		buf = k_fifo_get(response_queue, K_SECONDS(2));
		if (buf == NULL) {
			FAIL("Failed to receive response\n");
			return;
		}
		if (check_info_response(buf, &info_request) < 0) {
			return;
		}
		net_buf_unref(buf);

		/* Give a short duration to allow for connection cleanup*/
		k_sleep(K_MSEC(50));

		/* The connection should have been automatically terminated on the RPC_RSP */
		conn = bt_conn_lookup_addr_le(BT_ID_DEFAULT, &addr);
		if (conn != NULL) {
			FAIL("Connection associated with one-shot RPC still active\n");
			return;
		}
	}
	PASS("RPC auto-conn forwarder passed\n");
}

static void main_gateway_remote_rpc_forward_auto_conn_dc_notify(void)
{
	const struct device *epacket_dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct k_fifo *response_queue = epacket_dummmy_transmit_fifo_get();
	union epacket_interface_address address;
	struct bt_conn *conn = NULL;
	struct net_buf *buf;
	bt_addr_le_t addr;

	common_init();
	if (observe_peers(&addr, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	epacket_set_receive_handler(epacket_dummy, dummy_gateway_handler);
	epacket_set_receive_handler(epacket_central, dummy_gateway_handler);

	/* Run the process several times */
	for (int i = 0; i < 3; i++) {
		/* Create and encrypt the GATT RPC */
		struct rpc_application_info_request info_request = {
			.header.command_id = RPC_ID_APPLICATION_INFO,
			.header.request_id = 0xAA345678,
		};

		address.bluetooth = addr;
		buf = create_info_request(epacket_central, &info_request);
		if (buf == NULL) {
			return;
		}

		/* Construct ePacket forwarding packet */
		struct epacket_dummy_frame dummy_header = {
			.type = INFUSE_EPACKET_FORWARD_AUTO_CONN,
			.auth = EPACKET_AUTH_DEVICE,
		};
		struct forwarding_bt {
			struct epacket_forward_auto_conn_header forward_header;
			uint8_t bt_addr[7];
		} __packed hdr;

		hdr.forward_header.interface = EPACKET_INTERFACE_BT_CENTRAL;
		hdr.forward_header.length = sizeof(hdr) + buf->len;
		hdr.forward_header.flags = EPACKET_FORWARD_AUTO_CONN_SINGLE_RPC |
					   EPACKET_FORWARD_AUTO_CONN_DC_NOTIFICATION;
		hdr.forward_header.conn_timeout = 2;
		hdr.forward_header.conn_idle_timeout = 5;
		hdr.forward_header.conn_absolute_timeout = 5;
		hdr.bt_addr[0] = addr.type;
		memcpy(hdr.bt_addr + 1, addr.a.val, 6);

		/* Push packet at dummy interface */
		epacket_dummy_receive_extra(epacket_dummy, &dummy_header, &hdr, sizeof(hdr),
					    buf->data, buf->len);
		net_buf_unref(buf);

		/* Expect response to appear on the epacket output */
		buf = k_fifo_get(response_queue, K_SECONDS(2));
		if (buf == NULL) {
			FAIL("Failed to receive response\n");
			return;
		}
		if (check_info_response(buf, &info_request) < 0) {
			return;
		}
		net_buf_unref(buf);

		/* Give a short duration to allow for connection cleanup*/
		k_sleep(K_MSEC(50));

		/* The connection should have been automatically terminated on the RPC_RSP */
		conn = bt_conn_lookup_addr_le(BT_ID_DEFAULT, &addr);
		if (conn != NULL) {
			FAIL("Connection associated with one-shot RPC still active\n");
			return;
		}

		/* Expect a INFUSE_EPACKET_CONN_TERMINATED packet */
		struct epacket_dummy_frame *dummy_header_tx;
		struct epacket_conn_terminated *terminated;
		struct epacket_interface_address_bt_le *terminated_addr;

		buf = k_fifo_get(response_queue, K_SECONDS(1));
		if (buf == NULL) {
			FAIL("Failed to see INFUSE_EPACKET_CONN_TERMINATED\n");
			return;
		}

		dummy_header_tx = net_buf_pull_mem(buf, sizeof(*dummy_header_tx));
		terminated = net_buf_pull_mem(buf, sizeof(*terminated));
		terminated_addr = net_buf_pull_mem(buf, sizeof(*terminated_addr));
		if (dummy_header_tx->type != INFUSE_EPACKET_CONN_TERMINATED) {
			FAIL("Packet is not INFUSE_EPACKET_CONN_TERMINATED\n");
			return;
		}
		if (dummy_header_tx->auth != EPACKET_AUTH_DEVICE) {
			FAIL("Unexpected auth\n");
			return;
		}
		if (terminated->interface != EPACKET_INTERFACE_BT_CENTRAL) {
			FAIL("Unexpected interface\n");
			return;
		}
		if (terminated->reason != BT_HCI_ERR_LOCALHOST_TERM_CONN) {
			FAIL("Unexpected reason\n");
			return;
		}
		if (terminated_addr->type != addr.type) {
			FAIL("Unexpected interface address type\n");
			return;
		}
		if (memcmp(terminated_addr->addr, addr.a.val, 6) != 0) {
			FAIL("Unexpected interface address value\n");
			return;
		}
		net_buf_unref(buf);
	}
	PASS("RPC auto-conn forwarder INFUSE_EPACKET_CONN_TERMINATED passed\n");
}

static void main_gateway_remote_rpc_forward_auto_conn_fail(void)
{
	const struct device *epacket_dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct k_fifo *response_queue = epacket_dummmy_transmit_fifo_get();
	union epacket_interface_address address;
	struct net_buf *buf;
	bt_addr_le_t addr;

	common_init();
	if (observe_peers(&addr, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	epacket_set_receive_handler(epacket_dummy, dummy_gateway_handler);
	epacket_set_receive_handler(epacket_central, dummy_gateway_handler);

	/* Create and encrypt the GATT RPC */
	struct rpc_application_info_request info_request = {
		.header.command_id = RPC_ID_APPLICATION_INFO,
		.header.request_id = 0xAA345678,
	};

	address.bluetooth = addr;
	buf = create_info_request(epacket_central, &info_request);
	if (buf == NULL) {
		return;
	}

	/* Construct ePacket forwarding packet */
	struct epacket_dummy_frame dummy_header = {
		.type = INFUSE_EPACKET_FORWARD_AUTO_CONN,
		.auth = EPACKET_AUTH_DEVICE,
	};
	struct forwarding_bt {
		struct epacket_forward_auto_conn_header forward_header;
		uint8_t bt_addr[7];
	} __packed hdr;

	/* Change address to be incorrect */
	addr.a.val[0] += 1;

	hdr.forward_header.interface = EPACKET_INTERFACE_BT_CENTRAL;
	hdr.forward_header.length = sizeof(hdr) + buf->len;
	hdr.forward_header.flags = EPACKET_FORWARD_AUTO_CONN_DC_NOTIFICATION;
	hdr.forward_header.conn_timeout = 2;
	hdr.forward_header.conn_idle_timeout = 5;
	hdr.forward_header.conn_absolute_timeout = 5;
	hdr.bt_addr[0] = addr.type;
	memcpy(hdr.bt_addr + 1, addr.a.val, 6);

	/* Push packet at dummy interface */
	epacket_dummy_receive_extra(epacket_dummy, &dummy_header, &hdr, sizeof(hdr), buf->data,
				    buf->len);
	net_buf_unref(buf);

	/* Expect a INFUSE_EPACKET_CONN_TERMINATED packet */
	struct epacket_dummy_frame *dummy_header_tx;
	struct epacket_conn_terminated *terminated;
	struct epacket_interface_address_bt_le *terminated_addr;

	buf = k_fifo_get(response_queue, K_SECONDS(3));
	if (buf == NULL) {
		FAIL("Failed to see INFUSE_EPACKET_CONN_TERMINATED\n");
		return;
	}

	dummy_header_tx = net_buf_pull_mem(buf, sizeof(*dummy_header_tx));
	terminated = net_buf_pull_mem(buf, sizeof(*terminated));
	terminated_addr = net_buf_pull_mem(buf, sizeof(*terminated_addr));
	if (dummy_header_tx->type != INFUSE_EPACKET_CONN_TERMINATED) {
		FAIL("Packet is not INFUSE_EPACKET_CONN_TERMINATED %d\n", dummy_header_tx->type);
		return;
	}
	if (dummy_header_tx->auth != EPACKET_AUTH_DEVICE) {
		FAIL("Unexpected auth (%d)\n", dummy_header_tx->auth);
		return;
	}
	if (terminated->interface != EPACKET_INTERFACE_BT_CENTRAL) {
		FAIL("Unexpected interface (%d)\n", terminated->interface);
		return;
	}
	if (terminated->reason != BT_HCI_ERR_UNKNOWN_CONN_ID) {
		FAIL("Unexpected reason (%d)\n", terminated->reason);
		return;
	}
	if (terminated_addr->type != addr.type) {
		FAIL("Unexpected interface address type (%d != %d)\n", terminated_addr->type,
		     addr.type);
		return;
	}
	if (memcmp(terminated_addr->addr, addr.a.val, 6) != 0) {
		FAIL("Unexpected interface address value\n");
		return;
	}
	net_buf_unref(buf);
	PASS("RPC auto-conn forwarder INFUSE_EPACKET_CONN_TERMINATED passed\n");
}

static void main_gateway_remote_rpc_forward_auto_conn_auth_fail(void)
{
	const struct device *epacket_dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct k_fifo *response_queue = epacket_dummmy_transmit_fifo_get();
	union epacket_interface_address address;
	struct net_buf *buf;
	bt_addr_le_t addr;

	common_init();
	if (observe_peers(&addr, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	epacket_set_receive_handler(epacket_dummy, dummy_gateway_handler);
	epacket_set_receive_handler(epacket_central, dummy_gateway_handler);

	/* Create and encrypt the GATT RPC */
	struct rpc_application_info_request info_request = {
		.header.command_id = RPC_ID_APPLICATION_INFO,
		.header.request_id = 0xAA345678,
	};

	address.bluetooth = addr;
	buf = create_info_request(epacket_central, &info_request);
	if (buf == NULL) {
		return;
	}

	/* Construct ePacket forwarding packet */
	struct epacket_dummy_frame dummy_header = {
		.type = INFUSE_EPACKET_FORWARD_AUTO_CONN,
		.auth = EPACKET_AUTH_FAILURE,
	};
	struct forwarding_bt {
		struct epacket_forward_auto_conn_header forward_header;
		uint8_t bt_addr[7];
	} __packed hdr;

	hdr.forward_header.interface = EPACKET_INTERFACE_BT_CENTRAL;
	hdr.forward_header.length = sizeof(hdr) + buf->len;
	hdr.forward_header.flags = EPACKET_FORWARD_AUTO_CONN_DC_NOTIFICATION;
	hdr.forward_header.conn_timeout = 2;
	hdr.forward_header.conn_idle_timeout = 5;
	hdr.forward_header.conn_absolute_timeout = 5;
	hdr.bt_addr[0] = addr.type;
	memcpy(hdr.bt_addr + 1, addr.a.val, 6);

	/* Push this packet many times */
	for (int i = 0; i < 10; i++) {
		epacket_dummy_receive_extra(epacket_dummy, &dummy_header, &hdr, sizeof(hdr),
					    buf->data, buf->len);
	}
	net_buf_unref(buf);

	/* Expect no connection terminated because no connections should have been created */
	buf = k_fifo_get(response_queue, K_SECONDS(3));
	if (buf != NULL) {
		FAIL("Connection unexpectedly established\n");
		return;
	}

	PASS("RPC auto-conn forwarder with auth failures passed\n");
}

static void main_gateway_remote_rpc_forward_auto_conn_bad_key_id(void)
{
	const struct device *epacket_dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct k_fifo *response_queue = epacket_dummmy_transmit_fifo_get();
	struct epacket_received_common_header *common_header;
	struct epacket_received_decrypted_header *decr_header;
	union epacket_interface_address address;
	struct epacket_dummy_frame *dummy_frame;
	struct net_buf *buf;
	bt_addr_le_t addr;

	common_init();
	if (observe_peers(&addr, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	epacket_set_receive_handler(epacket_dummy, dummy_gateway_handler);
	epacket_set_receive_handler(epacket_central, dummy_gateway_handler);

	/* Create and encrypt the GATT RPC */
	struct rpc_application_info_request info_request = {
		.header.command_id = RPC_ID_APPLICATION_INFO,
		.header.request_id = 0xAA345678,
	};

	address.bluetooth = addr;
	buf = create_info_request(epacket_central, &info_request);
	if (buf == NULL) {
		return;
	}

	/* Manually override the auth info to DEVICE and the destination address.
	 * This will obviously not decrypt, but should be picked up by the remote as
	 * a request with a bad key identifier (our own key id).
	 */
	struct epacket_v0_versioned_frame_format *frame = (void *)buf->data;

	frame->associated_data.flags |= EPACKET_FLAGS_ENCRYPTION_DEVICE;
	frame->associated_data.device_id_upper = adv_infuse_id >> 32;
	frame->nonce.device_id_lower = adv_infuse_id & UINT32_MAX;

	/* Construct ePacket forwarding packet */
	struct epacket_dummy_frame dummy_header = {
		.type = INFUSE_EPACKET_FORWARD_AUTO_CONN,
		.auth = EPACKET_AUTH_DEVICE,
	};
	struct forwarding_bt {
		struct epacket_forward_auto_conn_header forward_header;
		uint8_t bt_addr[7];
	} __packed hdr;

	hdr.forward_header.interface = EPACKET_INTERFACE_BT_CENTRAL;
	hdr.forward_header.length = sizeof(hdr) + buf->len;
	hdr.forward_header.flags = EPACKET_FORWARD_AUTO_CONN_DC_NOTIFICATION;
	hdr.forward_header.conn_timeout = 2;
	hdr.forward_header.conn_idle_timeout = 5;
	hdr.forward_header.conn_absolute_timeout = 5;
	hdr.bt_addr[0] = addr.type;
	memcpy(hdr.bt_addr + 1, addr.a.val, 6);

	/* Push this packet many times */
	epacket_dummy_receive_extra(epacket_dummy, &dummy_header, &hdr, sizeof(hdr), buf->data,
				    buf->len);
	net_buf_unref(buf);

	/* Expect an INFUSE_KEY_IDS response */
	buf = k_fifo_get(response_queue, K_SECONDS(3));
	if (buf == NULL) {
		FAIL("Failed to receive INFUSE_KEY_IDS packet\n");
		return;
	}
	dummy_frame = net_buf_pull_mem(buf, sizeof(struct epacket_dummy_frame));
	if (dummy_frame->type != INFUSE_RECEIVED_EPACKET) {
		FAIL("Unexpected packet type (%d)\n", dummy_frame->type);
		return;
	}
	common_header = net_buf_pull_mem(buf, sizeof(struct epacket_received_common_header));
	if (common_header->interface != EPACKET_INTERFACE_BT_CENTRAL) {
		FAIL("Unexpected interface (%d)\n", common_header->interface);
		return;
	}
	net_buf_pull_mem(buf, sizeof(struct epacket_interface_address_bt_le));
	decr_header = net_buf_pull_mem(buf, sizeof(struct epacket_received_decrypted_header));
	if (decr_header->type != INFUSE_KEY_IDS) {
		FAIL("Unexpected packet type (%d)\n", decr_header->type);
		return;
	}

	net_buf_unref(buf);
	PASS("RPC auto-conn forwarder with bad key identifier passed\n");
}

static int run_data_sender(bt_addr_le_t *addr, uint16_t rpc, uint32_t size, bool slow_uplink,
			   bool prioritise)
{
	const struct device *epacket_dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct k_fifo *response_queue = epacket_dummmy_transmit_fifo_get();
	struct epacket_dummy_frame *frame;
	struct epacket_received_common_header *common_header;
	struct epacket_received_decrypted_header *decr_header;
	struct infuse_rpc_data *data_header;
	struct rpc_data_sender_response *sender_rsp;
	union epacket_interface_address address;
	struct bt_conn *conn = NULL;
	struct net_buf *buf;
	uint32_t expected_offset = 0;
	uint16_t data_len;
	int32_t start_time, duration;
	uint32_t request_id = 0xBB345678;
	uint32_t total_data_len;

	if (rpc == RPC_ID_DATA_SENDER) {
		/* Create and encrypt the GATT RPC */
		struct rpc_data_sender_request sender_request = {
			.header =
				{
					.command_id = RPC_ID_DATA_SENDER,
					.request_id = request_id,
				},
			.data_header =
				{
					.size = size,
					.rx_ack_period = 0,
				},

		};
		buf = create_rpc_request(epacket_central, &sender_request, sizeof(sender_request));
		total_data_len = sender_request.data_header.size;
	} else if (rpc == RPC_ID_DATA_LOGGER_READ) {
		/* Create and encrypt the GATT RPC */
		struct rpc_data_logger_read_request data_logger_read_request = {
			.header =
				{
					.command_id = RPC_ID_DATA_LOGGER_READ,
					.request_id = request_id,
				},
			.data_header =
				{
					.size = size,
					.rx_ack_period = 0,
				},
			.logger = RPC_ENUM_DATA_LOGGER_FLASH_ONBOARD,
			.start_block = 0,
			.last_block = (size / 512) - 1,

		};
		buf = create_rpc_request(epacket_central, &data_logger_read_request,
					 sizeof(data_logger_read_request));
		total_data_len = data_logger_read_request.data_header.size;
	} else {
		FAIL("Unimplemented RPC %d\n", rpc);
		return -1;
	}
	if (buf == NULL) {
		FAIL("Failed to allocate request\n");
		return -1;
	}

	epacket_set_receive_handler(epacket_dummy, dummy_gateway_handler);
	epacket_set_receive_handler(epacket_central, dummy_gateway_handler);

	address.bluetooth = *addr;

	/* Construct ePacket forwarding packet */
	struct epacket_dummy_frame dummy_header = {
		.type = INFUSE_EPACKET_FORWARD_AUTO_CONN,
		.auth = EPACKET_AUTH_DEVICE,
	};
	struct forwarding_bt {
		struct epacket_forward_auto_conn_header forward_header;
		uint8_t bt_addr[7];
	} __packed hdr;

	hdr.forward_header.interface = EPACKET_INTERFACE_BT_CENTRAL;
	hdr.forward_header.length = sizeof(hdr) + buf->len;
	hdr.forward_header.flags = EPACKET_FORWARD_AUTO_CONN_SINGLE_RPC |
				   (prioritise ? EPACKET_FORWARD_AUTO_CONN_PRIORITISE_UPLINK : 0);
	hdr.forward_header.conn_timeout = 2;
	hdr.forward_header.conn_idle_timeout = 5;
	hdr.forward_header.conn_absolute_timeout = 7;
	hdr.bt_addr[0] = addr->type;
	memcpy(hdr.bt_addr + 1, addr->a.val, 6);

	/* Push packet at dummy interface */
	epacket_dummy_receive_extra(epacket_dummy, &dummy_header, &hdr, sizeof(hdr), buf->data,
				    buf->len);
	net_buf_unref(buf);

	start_time = k_uptime_get_32();

	while (expected_offset != total_data_len) {
		if (slow_uplink) {
			/* Free transmit buffers very slowly.
			 * Without rate limiting, this would fail with dropped buffers.
			 */
#ifdef CONFIG_EPACKET_RECEIVE_GROUPING
			k_sleep(K_MSEC(100));
#else
			k_sleep(K_MSEC(50));
#endif
		}

		buf = k_fifo_get(response_queue, K_SECONDS(2));
		if (buf == NULL) {
			FAIL("Failed to receive response\n");
			return -1;
		}

		frame = net_buf_pull_mem(buf, sizeof(struct epacket_dummy_frame));
		if (frame->type != INFUSE_RECEIVED_EPACKET) {
			FAIL("Unexpected packet type\n");
			return -1;
		}
		/* Consume all grouped packets */
		while (buf->len) {
			if (prioritise != infuse_state_get(INFUSE_STATE_HIGH_PRIORITY_UPLINK)) {
				FAIL("Unexpected INFUSE_STATE_HIGH_PRIORITY_UPLINK state\n");
				return 1;
			}
			common_header = net_buf_pull_mem(
				buf, sizeof(struct epacket_received_common_header));
			if (common_header->interface != EPACKET_INTERFACE_BT_CENTRAL) {
				FAIL("Unexpected interface\n");
				return -1;
			}
			net_buf_pull_mem(buf, sizeof(struct epacket_interface_address_bt_le));
			decr_header = net_buf_pull_mem(
				buf, sizeof(struct epacket_received_decrypted_header));
			if (decr_header->type != INFUSE_RPC_DATA) {
				FAIL("Unexpected packet type (%d)\n", decr_header->type);
				return -1;
			}
			data_header = net_buf_pull_mem(buf, sizeof(struct infuse_rpc_data));
			if (data_header->request_id != request_id) {
				FAIL("Unexpected request ID (%08x != %08x)\n",
				     data_header->request_id, request_id);
				return -1;
			}
			if (data_header->offset != expected_offset) {
				FAIL("Unexpected data offset (%d != %d)\n", data_header->offset,
				     expected_offset);
				return -1;
			}
			data_len = common_header->len_encrypted - sizeof(*common_header) -
				   sizeof(struct epacket_interface_address_bt_le) -
				   sizeof(*decr_header) - sizeof(*data_header);
			net_buf_pull_mem(buf, data_len);

			expected_offset += data_len;

			if (expected_offset == total_data_len) {
				/* Data transfer complete */
				break;
			}
		}
		if (buf->len == 0) {
			net_buf_unref(buf);
			buf = NULL;
		}
	}

	if (buf == NULL) {
		buf = k_fifo_get(response_queue, K_SECONDS(2));
		if (buf == NULL) {
			FAIL("Failed to receive final response\n");
			return -1;
		}
		frame = net_buf_pull_mem(buf, sizeof(struct epacket_dummy_frame));
		if (frame->type != INFUSE_RECEIVED_EPACKET) {
			FAIL("Unexpected final response packet type\n");
			return -1;
		}
	}

	duration = k_uptime_get_32() - start_time;

	/* Expect the final RPC_RSP to be present as the last payload */
	common_header = net_buf_pull_mem(buf, sizeof(struct epacket_received_common_header));
	if (common_header->interface != EPACKET_INTERFACE_BT_CENTRAL) {
		FAIL("Unexpected interface\n");
		return -1;
	}
	net_buf_pull_mem(buf, sizeof(struct epacket_interface_address_bt_le));
	decr_header = net_buf_pull_mem(buf, sizeof(struct epacket_received_decrypted_header));
	if (decr_header->type != INFUSE_RPC_RSP) {
		FAIL("Unexpected packet type\n");
		return -1;
	}
	sender_rsp = net_buf_pull_mem(buf, sizeof(*sender_rsp));
	if (sender_rsp->header.request_id != request_id) {
		FAIL("Unexpected RPC_RSP request ID\n");
		return -1;
	}
	if (sender_rsp->header.command_id != rpc) {
		FAIL("Unexpected RPC_RSP command ID %d %d\n", sender_rsp->header.command_id, rpc);
		return -1;
	}
	if (sender_rsp->header.return_code != 0) {
		FAIL("Unexpected RPC_RSP return code\n");
		return -1;
	}
	net_buf_unref(buf);

	/* Give a short duration to allow for connection cleanup */
	k_sleep(K_MSEC(50));

	/* The connection should have been automatically terminated on the RPC_RSP */
	conn = bt_conn_lookup_addr_le(BT_ID_DEFAULT, addr);
	if (conn != NULL) {
		FAIL("Connection associated with one-shot RPC still active\n");
		return -1;
	}
	return duration;
}

static void main_gateway_remote_rpc_forward_auto_conn_rate_limit(void)
{
	bt_addr_le_t addr;

	(void)kv_store_delete(KV_KEY_BLUETOOTH_THROUGHPUT_LIMIT);

	common_init();
	if (observe_peers(&addr, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	/* Run the receiving process for 8kB with a slow uplink */
	if (run_data_sender(&addr, RPC_ID_DATA_SENDER, 8192, true, false) < 0) {
		return;
	}
	PASS("RPC auto-conn forwarder with delay based rate-limiting passed\n");
}

static void main_gateway_remote_rpc_forward_auto_conn_rate_throughput(void)
{
	bt_addr_le_t addr;
	int duration;

	struct kv_bluetooth_throughput_limit limit = {
		.limit_kbps = 8,
	};

	if (KV_STORE_WRITE(KV_KEY_BLUETOOTH_THROUGHPUT_LIMIT, &limit) != sizeof(limit)) {
		FAIL("Failed to write throughput limit\n");
		return;
	}

	common_init();
	if (observe_peers(&addr, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	/* Run the receiving process for 4kB with a 8kbps limit */
	duration = run_data_sender(&addr, RPC_ID_DATA_SENDER, 4096, false, true);
	if (duration < 0) {
		return;
	}
	/* Expect this to take between 4 and 5 seconds:
	 *    4 seconds for the data transfer
	 *  0-1 seconds for the connection
	 */
	if ((duration < 4000) || (duration > 5000)) {
		FAIL("Unexpected connection duration (%d ms)", duration);
	}
	PASS("RPC auto-conn forwarder with throughput based rate-limiting passed (%d ms)\n",
	     duration);
}

static void main_gateway_data_logger_read_throughput(void)
{
	bt_addr_le_t addr;
	int duration;

	struct kv_bluetooth_throughput_limit limit = {
		.limit_kbps = 8,
	};

	if (KV_STORE_WRITE(KV_KEY_BLUETOOTH_THROUGHPUT_LIMIT, &limit) != sizeof(limit)) {
		FAIL("Failed to write throughput limit\n");
		return;
	}

	common_init();
	if (observe_peers(&addr, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	/* Run the data logger read for 4kB with a 8kbps limit */
	duration = run_data_sender(&addr, RPC_ID_DATA_LOGGER_READ, 4096, false, false);
	if (duration < 0) {
		return;
	}
	/* Expect this to take between 4 and 5 seconds:
	 *    4 seconds for the data transfer
	 *  0-1 seconds for the connection
	 */
	if ((duration < 4000) || (duration > 5000)) {
		FAIL("Unexpected connection duration (%d ms)", duration);
	}
	PASS("Data logger read passed (%d ms)\n", duration);
}

static void main_gateway_bt_file_copy(void)
{
	const struct device *epacket_dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));
	const struct device *epacket_central = DEVICE_DT_GET(DT_NODELABEL(epacket_bt_central));
	struct epacket_bt_gatt_connect_params conn_params = {
		.conn_params = BT_LE_CONN_PARAM_INIT(0x10, 0x15, 0, 400),
		.inactivity_timeout = K_FOREVER,
		.absolute_timeout = K_FOREVER,
		.conn_timeout_ms = 2000,
		.preferred_phy = BT_GAP_LE_PHY_NONE,
		.subscribe_commands = true,
		.subscribe_data = false,
		.subscribe_logging = false,
	};
	struct epacket_read_response security_info;
	struct k_fifo *response_queue = epacket_dummmy_transmit_fifo_get();
	union epacket_interface_address address;
	struct bt_conn *conn = NULL;
	struct net_buf *buf;
	uint32_t data_crc;
	uint32_t file_len = 4132;
	uint8_t file_idx;
	bool already;
	int rc;

	common_init();
	if (observe_peers(&conn_params.peer, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}
	address.bluetooth = conn_params.peer;

	epacket_set_receive_handler(epacket_dummy, dummy_gateway_handler);
	epacket_set_receive_handler(epacket_central, dummy_gateway_handler);
	sys_rand_get(mem_buffer, sizeof(mem_buffer));

#ifdef CONFIG_INFUSE_LITTLEFS
	struct infuse_littlefs_metadata meta = {0};

	/* Filesystem backend support arbitrary file indices */
	file_idx = 0xAA;

	/* Write random data to the filesystem */
	rc = infuse_littlefs_file_create(INFUSE_LFS_FOLDER_COPY, file_idx, &meta);
	if (rc < 0) {
		FAIL("Failed to create file\n");
		return;
	}
	for (int i = 0; i < 8096; i += sizeof(mem_buffer)) {
		rc = infuse_littlefs_file_write(mem_buffer, sizeof(mem_buffer));
		if (rc < 0) {
			FAIL("Failed to write data at offset %d\n", i);
			return;
		}
	}
	rc = infuse_littlefs_file_close();
	if (rc < 0) {
		FAIL("Failed to close file\n");
		return;
	}
#else
	const struct flash_area *fa;

	/* Flash area backend only supports index 0 */
	file_idx = 0;

	/* Write random data to the file_partition */
	flash_area_open(PARTITION_ID(file_partition), &fa);
	for (int i = 0; i < 8096; i += sizeof(mem_buffer)) {
		flash_area_write(fa, i, mem_buffer, sizeof(mem_buffer));
	}

	flash_area_crc32(fa, 0, file_len, &data_crc, mem_buffer, sizeof(mem_buffer));
#endif

	/* Command requires a connection to the device to already exist */
	struct rpc_bt_file_copy_basic_request file_copy_request = {
		.header.command_id = RPC_ID_BT_FILE_COPY_BASIC,
		.header.request_id = 0xCC345678,
		.peer =
			{
				.type = conn_params.peer.type,
				.val =
					{
						conn_params.peer.a.val[0],
						conn_params.peer.a.val[1],
						conn_params.peer.a.val[2],
						conn_params.peer.a.val[3],
						conn_params.peer.a.val[4],
						conn_params.peer.a.val[5],
					},
			},
		/* FILE_FOR_COPY to simulate flash write times */
		.action = RPC_ENUM_FILE_ACTION_FILE_FOR_COPY,
		.file_idx = file_idx,
		.file_len = file_len,
		.ack_period = 1,
		.pipelining = 0,
	};
	struct epacket_dummy_frame dummy_header = {
		.type = INFUSE_RPC_CMD,
		.auth = EPACKET_AUTH_DEVICE,
	};
	struct infuse_rpc_rsp_header *rpc_rsp;
	struct epacket_dummy_frame *frame;

	/* Push packet at dummy interface */
	epacket_dummy_receive(epacket_dummy, &dummy_header, &file_copy_request,
			      sizeof(file_copy_request));

	/* Expect error response to appear on the epacket output */
	buf = k_fifo_get(response_queue, K_SECONDS(1));
	if (buf == NULL) {
		FAIL("Failed to receive response\n");
		return;
	}
	frame = net_buf_pull_mem(buf, sizeof(struct epacket_dummy_frame));
	if (frame->type != INFUSE_RPC_RSP) {
		FAIL("Unexpected packet type\n");
		return;
	}
	rpc_rsp = net_buf_pull_mem(buf, sizeof(struct infuse_rpc_rsp_header));
	if (rpc_rsp->command_id != RPC_ID_BT_FILE_COPY_BASIC) {
		FAIL("Unexpected command ID %d\n", rpc_rsp->command_id);
		return;
	}
	if (rpc_rsp->return_code != INFUSE_RPC_ERROR_BT_NOT_CONNECTED) {
		FAIL("Unexpected command return code\n");
		return;
	}
	net_buf_unref(buf);

#ifdef CONFIG_INFUSE_LITTLEFS
	/* Test trying to send a file we don't have */
	file_copy_request.file_idx += 1;

	epacket_dummy_receive(epacket_dummy, &dummy_header, &file_copy_request,
			      sizeof(file_copy_request));

	/* Expect error response to appear on the epacket output */
	buf = k_fifo_get(response_queue, K_SECONDS(1));
	if (buf == NULL) {
		FAIL("Failed to receive response\n");
		return;
	}
	frame = net_buf_pull_mem(buf, sizeof(struct epacket_dummy_frame));
	if (frame->type != INFUSE_RPC_RSP) {
		FAIL("Unexpected packet type\n");
		return;
	}
	rpc_rsp = net_buf_pull_mem(buf, sizeof(struct infuse_rpc_rsp_header));
	if (rpc_rsp->command_id != RPC_ID_BT_FILE_COPY_BASIC) {
		FAIL("Unexpected command ID %d\n", rpc_rsp->command_id);
		return;
	}
	if (rpc_rsp->return_code != INFUSE_RPC_ERROR_FILE_NOT_FOUND) {
		FAIL("Unexpected command return code\n");
		return;
	}
	net_buf_unref(buf);

	file_copy_request.file_idx -= 1;

	/* Try to send more data than exists in the file */
	file_copy_request.file_len += UINT16_MAX;

	epacket_dummy_receive(epacket_dummy, &dummy_header, &file_copy_request,
			      sizeof(file_copy_request));

	/* Expect error response to appear on the epacket output */
	buf = k_fifo_get(response_queue, K_SECONDS(1));
	if (buf == NULL) {
		FAIL("Failed to receive response\n");
		return;
	}
	frame = net_buf_pull_mem(buf, sizeof(struct epacket_dummy_frame));
	if (frame->type != INFUSE_RPC_RSP) {
		FAIL("Unexpected packet type\n");
		return;
	}
	rpc_rsp = net_buf_pull_mem(buf, sizeof(struct infuse_rpc_rsp_header));
	if (rpc_rsp->command_id != RPC_ID_BT_FILE_COPY_BASIC) {
		FAIL("Unexpected command ID %d\n", rpc_rsp->command_id);
		return;
	}
	if (rpc_rsp->return_code != INFUSE_RPC_ERROR_FILE_TOO_SMALL) {
		FAIL("Unexpected command return code\n");
		return;
	}
	net_buf_unref(buf);

	file_copy_request.file_len -= UINT16_MAX;
#endif

	/* The filesystem variant takes longer to setup due to the larger number of flash writes
	 * required to setup the file, resulting in less time to run the test.
	 */
	int iterations = IS_ENABLED(CONFIG_INFUSE_LITTLEFS) ? 2 : 4;

	/* Run the process several times */
	for (int i = 0; i < iterations; i++) {
		file_copy_request.header.request_id += 1;
		file_copy_request.file_len += 1;
#ifdef CONFIG_INFUSE_LITTLEFS
		rc = infuse_littlefs_file_crc32(INFUSE_LFS_FOLDER_COPY, file_idx,
						file_copy_request.file_len, &data_crc, mem_buffer,
						sizeof(mem_buffer));
		if (rc < 0) {
			FAIL("Failed to compute file CRC\n");
			return;
		}
#else
		flash_area_crc32(fa, 0, file_copy_request.file_len, &data_crc, mem_buffer,
				 sizeof(mem_buffer));
#endif
		file_copy_request.file_crc = data_crc;
		file_copy_request.ack_period = (i > 2) ? i - 1 : 1;
		file_copy_request.pipelining = (i > 0) ? 2 : 0;

		/* Create the Bluetooth connection */
		rc = epacket_bt_gatt_connect(&conn, &conn_params, &security_info, &already);
		if (rc != 0) {
			FAIL("Failed to create connection\n");
			return;
		}

		/* Push packet at dummy interface */
		printk("Queuing file_copy_basic command\n");
		epacket_dummy_receive(epacket_dummy, &dummy_header, &file_copy_request,
				      sizeof(file_copy_request));

		/* Expect response to appear on the epacket output */
		buf = k_fifo_get(response_queue, K_SECONDS(2));
		if (buf == NULL) {
			FAIL("Failed to receive response\n");
			return;
		}
		frame = net_buf_pull_mem(buf, sizeof(struct epacket_dummy_frame));
		if (frame->type != INFUSE_RPC_RSP) {
			FAIL("Unexpected packet type %d\n", frame->type);
			return;
		}
		rpc_rsp = net_buf_pull_mem(buf, sizeof(struct infuse_rpc_rsp_header));
		if (rpc_rsp->command_id != RPC_ID_BT_FILE_COPY_BASIC) {
			FAIL("Unexpected command ID %d\n", rpc_rsp->command_id);
			return;
		}
		if (rpc_rsp->return_code != 0) {
			FAIL("Unexpected command return code\n");
			return;
		}
		net_buf_unref(buf);

		rc = bt_conn_disconnect_sync(conn);
		bt_conn_unref(conn);
		if (rc != 0) {
			FAIL("Failed to disconnect\n");
			return;
		}

		/* Give a short duration to allow for connection cleanup*/
		k_sleep(K_MSEC(50));
	}

#ifndef CONFIG_INFUSE_LITTLEFS
	flash_area_close(fa);
#endif

	PASS("BT file copy passed\n");
}

static void main_gateway_mcumgr_reboot(void)
{
	struct net_buf *buf;
	bt_addr_le_t addr;

	common_init();
	if (observe_peers(&addr, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	struct rpc_bt_mcumgr_reboot_request connect = {
		.peer =
			{
				.type = addr.type,
				.val =
					{
						addr.a.val[0],
						addr.a.val[1],
						addr.a.val[2],
						addr.a.val[3],
						addr.a.val[4],
						addr.a.val[5],
					},
			},
		.conn_timeout_ms = 2000,
	};

	/* Non-existent device */
	connect.peer.val[0] += 1;
	send_rpc(500, RPC_ID_BT_MCUMGR_REBOOT, &connect, sizeof(connect));
	buf = expect_response(500, RPC_ID_BT_MCUMGR_REBOOT, INFUSE_RPC_ERROR_BT_CONNECTION_TIMEOUT);
	if (buf == NULL) {
		FAIL("Failed to connect via RPC\n");
		return;
	}
	net_buf_unref(buf);

	/* Device that exists */
	connect.peer.val[0] -= 1;
	send_rpc(1000, RPC_ID_BT_MCUMGR_REBOOT, &connect, sizeof(connect));
	buf = expect_response(1000, RPC_ID_BT_MCUMGR_REBOOT, 0);
	if (buf == NULL) {
		FAIL("Failed to connect via RPC\n");
		return;
	}
	net_buf_unref(buf);

	k_sleep(K_TIMEOUT_ABS_SEC(9));

	PASS("MCUMGR rebooter passed\n");
}

static void main_gateway_mcumgr_none_reboot(void)
{
	struct net_buf *buf;
	bt_addr_le_t addr;

	common_init();
	if (observe_peers(&addr, 1) < 0) {
		FAIL("Failed to observe peer\n");
		return;
	}

	struct rpc_bt_mcumgr_reboot_request connect = {
		.peer =
			{
				.type = addr.type,
				.val =
					{
						addr.a.val[0],
						addr.a.val[1],
						addr.a.val[2],
						addr.a.val[3],
						addr.a.val[4],
						addr.a.val[5],
					},
			},
		.conn_timeout_ms = 2000,
	};

	/* Device exists, but no MCUMGR characteristic */
	send_rpc(600, RPC_ID_BT_MCUMGR_REBOOT, &connect, sizeof(connect));
	buf = expect_response(600, RPC_ID_BT_MCUMGR_REBOOT,
			      INFUSE_RPC_ERROR_BT_CHARACTERISTIC_NOT_FOUND);
	if (buf == NULL) {
		FAIL("Failed to connect via RPC\n");
		return;
	}
	net_buf_unref(buf);

	k_sleep(K_TIMEOUT_ABS_SEC(9));

	PASS("MCUMGR NONE rebooter passed\n");
}

void test_tick(bs_time_t HW_device_time)
{
	if (bst_result != Passed) {
		FAIL("test failed (not passed after %i seconds)\n", WAIT_SECONDS);
	}
}

void test_init(void)
{
	bst_ticker_set_next_tick_absolute(WAIT_TIME);
	bst_result = In_progress;
}

static const struct bst_test_instance epacket_gateway[] = {
	{
		.test_id = "epacket_bt_gateway",
		.test_descr = "Basic Infuse-IoT Bluetooth gateway",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_epacket_bt_basic_broadcast,
	},
	{
		.test_id = "epacket_bt_gateway_scan",
		.test_descr = "Scans for advertising ePackets on advertising PHY",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_scan,
	},
	{
		.test_id = "epacket_bt_gateway_scan_suspend",
		.test_descr = "Test suspending scanning",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_scan_suspend,
	},
	{
		.test_id = "epacket_bt_gateway_scan_suspend_wdog",
		.test_descr = "Scan watchdog does not restart scanning while suspended",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_scan_suspend_wdog,
	},
	{
		.test_id = "epacket_bt_gateway_scan_wdog",
		.test_descr = "Check Bluetooth scan watchdog",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_scan_wdog,
	},
	{
		.test_id = "epacket_bt_gateway_scan_app_cb",
		.test_descr = "Test application Bluetooth callback",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_scan_app_cb,
	},
	{
		.test_id = "epacket_bt_gateway_connect",
		.test_descr = "Connect to peer device",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_connect,
	},
	{
		.test_id = "epacket_bt_gateway_connect_concurrent",
		.test_descr = "Concurrently reuse a connection",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_connect_concurrent,
	},
	{
		.test_id = "epacket_bt_gateway_connect_subscribe_wait",
		.test_descr = "Connect to peer device, wait for subscription updates",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_connect_subscribe_wait,
	},
	{
		.test_id = "epacket_bt_gateway_connect_multi",
		.test_descr = "Connect to multiple peer devices",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_connect_multi,
	},
	{
		.test_id = "epacket_bt_gateway_connect_then_scan",
		.test_descr = "Connect to peer device, then continue scanning",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_connect_then_scan,
	},
	{
		.test_id = "epacket_bt_gateway_connect_rpc",
		.test_descr = "Bluetooth gateway RPCs",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_rpcs,
	},
	{
		.test_id = "epacket_bt_gateway_connect_rpc_cloud_uplink",
		.test_descr = "Bluetooth gateway RPC cloud uplink subscription",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_rpcs_cloud_uplink,
	},
	{
		.test_id = "epacket_bt_gateway_connect_recv",
		.test_descr = "Connect to peer device and recv payloads",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_connect_recv,
	},
#if CONFIG_EPACKET_INTERFACE_BT_CENTRAL_BUFFERS_RX > 0
	{
		.test_id = "epacket_bt_gateway_connect_rx_pool",
		.test_descr = "Receive from a peer with the shared RX pool exhausted",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_connect_rx_pool,
	},
#endif /* CONFIG_EPACKET_INTERFACE_BT_CENTRAL_BUFFERS_RX > 0 */
	{
		.test_id = "epacket_bt_gateway_connect_cloud_uplink",
		.test_descr = "Connect to peer device and recv cloud uplink payloads",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_connect_cloud_uplink,
	},
	{
		.test_id = "epacket_bt_gateway_connect_idle_tx_timeout",
		.test_descr = "Connect to peer device, test TX idle timeout",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_connect_idle_tx_timeout,
	},
	{
		.test_id = "epacket_bt_gateway_connect_idle_rx_timeout",
		.test_descr = "Connect to peer device, test RX idle timeout",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_connect_idle_rx_timeout,
	},
	{
		.test_id = "epacket_bt_gateway_connect_idle_rx_log_ignored",
		.test_descr = "Connect to peer device, ensure logging output ignored for "
			      "inactivity timeout",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_connect_idle_rx_log_ignored,
	},
	{
		.test_id = "epacket_bt_gateway_connect_absolute_timeout",
		.test_descr = "Connect to peer device, test absolute timeout",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_connect_absolute_timeout,
	},
	{
		.test_id = "epacket_bt_gateway_connect_absolute_timeout_update",
		.test_descr = "Connect to peer device, absolute timeout updated on each call",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_connect_absolute_timeout_update,
	},
	{
		.test_id = "epacket_bt_gateway_connect_absolute_timeout_cancel",
		.test_descr = "Connect to peer device, test absolute timeout on disconnection",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_connect_absolute_timeout_cancel,
	},
	{
		.test_id = "epacket_bt_gateway_remote_rpc",
		.test_descr = "Connect to peer device and run RPC",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_remote_rpc_client,
	},
	{
		.test_id = "epacket_bt_gateway_remote_rpc_forward",
		.test_descr = "Connect to peer device and run RPC forwarded from serial",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_remote_rpc_forward,
	},
	{
		.test_id = "epacket_bt_gateway_remote_rpc_forward_auto_conn",
		.test_descr = "Run RPC forwarded from serial as INFUSE_EPACKET_FORWARD_AUTO_CONN",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_remote_rpc_forward_auto_conn,
	},
	{
		.test_id = "epacket_bt_gateway_relay",
		.test_descr = "Bluetooth relay with the peripheral interface as backhaul",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_relay,
	},
	{
		.test_id = "epacket_bt_gateway_relay_originator",
		.test_descr = "Send auto-conn forwarding requests through a Bluetooth relay",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_relay_originator,
	},
	{
		.test_id = "epacket_bt_gateway_relay_logger",
		.test_descr = "Bluetooth relay forwarding a data logger read",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_relay_logger,
	},
	{
		.test_id = "epacket_bt_gateway_relay_originator_logger",
		.test_descr = "Data logger read through a Bluetooth relay",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_relay_originator_logger,
	},
	{
		.test_id = "epacket_bt_gateway_relay_originator_rpc_logger",
		.test_descr = "Data logger read through a Bluetooth relay connected by RPC",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_relay_originator_rpc_logger,
	},
	{
		.test_id = "epacket_bt_gateway_relay_dual",
		.test_descr = "Bluetooth relay serving two clients",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_relay_dual,
	},
	{
		.test_id = "epacket_bt_gateway_relay_originator_a",
		.test_descr = "First of two clients sending requests through a Bluetooth relay",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_relay_originator_a,
	},
	{
		.test_id = "epacket_bt_gateway_relay_originator_b",
		.test_descr = "Second of two clients sending requests through a Bluetooth relay",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_relay_originator_b,
	},
	{
		.test_id = "epacket_bt_gateway_remote_rpc_forward_auto_conn_idle_race",
		.test_descr = "Forward a request while the previous connection is idling out",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_remote_rpc_forward_auto_conn_idle_race,
	},
	{
		.test_id = "epacket_bt_gateway_remote_rpc_forward_auto_conn_limit",
		.test_descr = "Limit gateway initiated auto-connections to two peers",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_remote_rpc_forward_auto_conn_limit,
	},
	{
		.test_id = "epacket_bt_gateway_remote_rpc_forward_auto_conn_single",
		.test_descr = "Run INFUSE_EPACKET_FORWARD_AUTO_CONN with SINGLE_RPC",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_remote_rpc_forward_auto_conn_single,
	},
	{
		.test_id = "epacket_bt_gateway_remote_rpc_forward_auto_conn_dc_notify",
		.test_descr = "Run INFUSE_EPACKET_FORWARD_AUTO_CONN with CONN_TERMINATED",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_remote_rpc_forward_auto_conn_dc_notify,
	},
	{
		.test_id = "epacket_bt_gateway_remote_rpc_forward_auto_conn_fail",
		.test_descr = "Run INFUSE_EPACKET_FORWARD_AUTO_CONN that fails to connect",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_remote_rpc_forward_auto_conn_fail,
	},
	{
		.test_id = "epacket_bt_gateway_remote_rpc_forward_auto_conn_auth_fail",
		.test_descr = "INFUSE_EPACKET_FORWARD_AUTO_CONN that fails authentication",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_remote_rpc_forward_auto_conn_auth_fail,
	},
	{
		.test_id = "epacket_bt_gateway_remote_rpc_forward_auto_conn_bad_key_id",
		.test_descr = "INFUSE_EPACKET_FORWARD_AUTO_CONN with a bad key identifier",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_remote_rpc_forward_auto_conn_bad_key_id,
	},
	{
		.test_id = "epacket_bt_gateway_remote_rpc_forward_auto_conn_rate_throughput",
		.test_descr = "Rate limiting integration based on target throughput",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_remote_rpc_forward_auto_conn_rate_throughput,
	},
	{
		.test_id = "epacket_bt_gateway_remote_rpc_forward_auto_conn_rate_limit",
		.test_descr = "Rate limiting integration based on pauses",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_remote_rpc_forward_auto_conn_rate_limit,
	},
	{
		.test_id = "epacket_bt_gateway_data_logger_read_throughput",
		.test_descr = "Data logger read integration",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_data_logger_read_throughput,
	},
	{
		.test_id = "epacket_bt_gateway_bt_file_copy",
		.test_descr = "Data logger read integration",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_bt_file_copy,
	},
	{
		.test_id = "epacket_bt_gateway_mcumgr_reboot",
		.test_descr = "Reboot remote device through MCUmgr",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_mcumgr_reboot,
	},
	{
		.test_id = "epacket_bt_gateway_mcumgr_none_reboot",
		.test_descr = "Try to reboot remote device that doesn't have MCUmgr",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = main_gateway_mcumgr_none_reboot,
	},
	BSTEST_END_MARKER};

struct bst_test_list *test_epacket_bt_gateway(struct bst_test_list *tests)
{
	return bst_add_tests(tests, epacket_gateway);
}

bst_test_install_t test_installers[] = {test_epacket_bt_gateway, NULL};

int main(void)
{
	bst_main();
	return 0;
}
