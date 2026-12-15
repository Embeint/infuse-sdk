/**
 * @file
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>

#include <infuse/drivers/watchdog.h>
#include <infuse/epacket/packet.h>
#include <infuse/epacket/interface.h>
#include <infuse/epacket/interface/epacket_serial.h>
#include <infuse/work_q.h>
#include <infuse/reboot.h>

#ifdef CONFIG_INFUSE_SECURITY
#include <infuse/security.h>
#endif

#include "interfaces/epacket_internal.h"

#define SCRATCH_BUFFERS (IS_ENABLED(CONFIG_EPACKET_PROCESS_THREAD_SPLIT) ? 2 : 1)

/* Round the maximum buffer size up to the word size of the platform so that all
 * individual buffers are aligned as well.
 */
#define BUFFER_ROUNDED ROUND_UP(CONFIG_EPACKET_PACKET_SIZE_MAX, sizeof(void *))

#define EXHAUST_TIMEOUT K_SECONDS(CONFIG_EPACKET_BUFFER_EXHAUSTION_TIMEOUT)

static void tx_destroy(struct net_buf *buf);
static void rx_destroy(struct net_buf *buf);
static void buffer_exhaustion_timeout(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(tx_exhausted, buffer_exhaustion_timeout);
static K_WORK_DELAYABLE_DEFINE(rx_exhausted, buffer_exhaustion_timeout);

NET_BUF_POOL_DEFINE(epacket_scratch, SCRATCH_BUFFERS, BUFFER_ROUNDED, 0, NULL);
NET_BUF_POOL_DEFINE(epacket_pool_tx, CONFIG_EPACKET_BUFFERS_TX, BUFFER_ROUNDED,
		    sizeof(struct epacket_tx_metadata), tx_destroy);
NET_BUF_POOL_DEFINE(epacket_pool_rx, CONFIG_EPACKET_BUFFERS_RX, BUFFER_ROUNDED,
		    sizeof(struct epacket_rx_metadata), rx_destroy);

K_THREAD_STACK_DEFINE(epacket_stack_area, CONFIG_EPACKET_PROCESS_THREAD_STACK_SIZE);
static struct k_thread epacket_process_thread;
COND_CODE_0(CONFIG_ZTEST, (static), ())
k_tid_t epacket_processor_thread;

#ifdef CONFIG_EPACKET_PROCESS_THREAD_SPLIT
K_THREAD_STACK_DEFINE(epacket_rx_stack_area, CONFIG_EPACKET_PROCESS_THREAD_STACK_SIZE);
static struct k_thread epacket_rx_process_thread;
static k_timeout_t loop_period_rx = K_FOREVER;
static int wdog_channel_rx = -ENODEV;
k_tid_t epacket_rx_processor_thread;
#endif /* CONFIG_EPACKET_PROCESS_THREAD_SPLIT */

static K_FIFO_DEFINE(epacket_rx_queue);
static K_FIFO_DEFINE(epacket_tx_queue);
#ifdef CONFIG_EPACKET_DEFERRED_TX_COMPLETE
static K_FIFO_DEFINE(epacket_tx_complete_queue);
#endif /* CONFIG_EPACKET_DEFERRED_TX_COMPLETE */
static k_timeout_t loop_period = K_FOREVER;
static int wdog_channel = -ENODEV;
static atomic_t rate_limit_delay;
static atomic_t rate_limit_throughput;
static uint16_t global_flags;

#ifdef CONFIG_EPACKET_INTERFACE_BT_ADV
static struct k_poll_signal bt_adv_signal_send_next;
#endif /* CONFIG_EPACKET_INTERFACE_BT_ADV */

LOG_MODULE_REGISTER(epacket, CONFIG_EPACKET_LOG_LEVEL);

static void epacket_receive_timeout(struct k_work *work)
{
	struct k_work_delayable *delayable = k_work_delayable_from_work(work);
	struct epacket_interface_common_data *data =
		CONTAINER_OF(delayable, struct epacket_interface_common_data, receive_timeout);
	const struct epacket_interface_api *api = data->dev->api;

	/* Disable reception on the interface */
	LOG_DBG("Receive on %s expired", data->dev->name);
	api->receive_ctrl(data->dev, false);
}

void epacket_interface_common_init(const struct device *dev)
{
	struct epacket_interface_common_data *data = dev->data;

	data->dev = dev;
	data->receive_handler = epacket_default_receive_handler;
	k_work_init_delayable(&data->receive_timeout, epacket_receive_timeout);
	sys_slist_init(&data->callback_list);
}

void epacket_global_flags_set(uint16_t flags)
{
	global_flags = flags & (EPACKET_FLAGS_CLOUD_FORWARDING | EPACKET_FLAGS_CLOUD_SELF);
}

uint16_t epacket_global_flags_get(void)
{
	return global_flags;
}

struct net_buf *epacket_encryption_scratch(void)
{
	return net_buf_alloc(&epacket_scratch, K_FOREVER);
}

int epacket_num_buffers_free_tx(void)
{
	return net_buf_get_available(&epacket_pool_tx);
}

int epacket_num_buffers_free_rx(void)
{
	return net_buf_get_available(&epacket_pool_rx);
}

static void buffer_exhaustion_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);

	LOG_ERR("%s pool exhausted", dwork == &tx_exhausted ? "TX" : "RX");
#ifdef CONFIG_INFUSE_REBOOT
	/* Trigger a reboot, referenced to the worker so we can determine
	 * which buffer was the problem.
	 */
	infuse_reboot_delayed(INFUSE_REBOOT_SW_WATCHDOG, (uintptr_t)dwork,
			      CONFIG_EPACKET_BUFFER_EXHAUSTION_TIMEOUT, K_SECONDS(2));
#else
	k_oops();
#endif /* CONFIG_INFUSE_REBOOT */
}

static void tx_destroy(struct net_buf *buf)
{
	k_work_cancel_delayable(&tx_exhausted);
	net_buf_destroy(buf);
}

static void rx_destroy(struct net_buf *buf)
{
	k_work_cancel_delayable(&rx_exhausted);
	net_buf_destroy(buf);
}

struct net_buf *epacket_alloc_tx(k_timeout_t timeout)
{
	struct net_buf *buf = net_buf_alloc(&epacket_pool_tx, timeout);

	if ((buf != NULL) && (epacket_num_buffers_free_tx() == 0)) {
		/* No TX buffers remaining, start exhaustion timer */
		LOG_DBG("%s pool empty", "TX");
		k_work_schedule(&tx_exhausted, EXHAUST_TIMEOUT);
	}
	return buf;
}

struct net_buf *epacket_alloc_rx(k_timeout_t timeout)
{
	struct net_buf *buf = net_buf_alloc(&epacket_pool_rx, timeout);

	if (buf != NULL) {
		struct epacket_rx_metadata *meta = net_buf_user_data(buf);
		/* Default authorisation state is failure */
		meta->auth = EPACKET_AUTH_FAILURE;

		if (epacket_num_buffers_free_rx() == 0) {
			/* No RX buffers remaining, start exhaustion timer */
			LOG_DBG("%s pool empty", "RX");
			k_work_schedule(&rx_exhausted, EXHAUST_TIMEOUT);
		}
	}
	return buf;
}

void epacket_rate_limit_reset(void)
{
	atomic_clear(&rate_limit_delay);
	atomic_clear(&rate_limit_throughput);
}

void epacket_rate_limit_tx(k_ticks_t *last_call, uint16_t bytes_transmitted)
{
	atomic_t delay = atomic_clear(&rate_limit_delay);
	atomic_t throughput_bps = 1024 * atomic_get(&rate_limit_throughput);

	if (throughput_bps) {
		k_ticks_t now = k_uptime_ticks();
		uint32_t bits_sent = 8 * bytes_transmitted;
		k_ticks_t expected_time_ticks =
			((uint64_t)CONFIG_SYS_CLOCK_TICKS_PER_SEC * bits_sent) / throughput_bps;
		k_ticks_t actual_time_ticks = now - *last_call;
		k_ticks_t to_wait = expected_time_ticks - actual_time_ticks;

		if (to_wait > 0) {
			k_sleep(K_TICKS(to_wait));
			now = k_uptime_ticks();
		}

		*last_call = now;
	}

	if (delay) {
		k_sleep(K_MSEC(delay));
	}
}

#ifdef CONFIG_INFUSE_SECURITY
int epacket_send_key_ids(const struct device *dev, k_timeout_t timeout)
{
	struct net_buf *rsp = epacket_alloc_tx_for_interface(dev, EPACKET_AUTH_NETWORK, timeout);

	if (rsp) {
		/* Infuse ID and network key ID in header, device key ID in payload */
		epacket_set_tx_metadata(rsp, EPACKET_AUTH_NETWORK, 0, INFUSE_KEY_IDS,
					EPACKET_ADDR_ALL);
		net_buf_add_le24(rsp, infuse_security_device_key_identifier());
		epacket_queue(dev, rsp);
	}
	return rsp == NULL ? -EAGAIN : 0;
}
#endif /* CONFIG_INFUSE_SECURITY */

void epacket_queue(const struct device *dev, struct net_buf *buf)
{
	struct epacket_tx_metadata *meta = net_buf_user_data(buf);

	/* Store transmit device */
	meta->interface = dev;

	/* Push packet at processing queue */
	k_fifo_put(&epacket_tx_queue, buf);
}

int epacket_receive(const struct device *dev, k_timeout_t timeout)
{
	struct epacket_interface_common_data *data = dev->data;
	const struct epacket_interface_api *api = dev->api;
	struct k_work_sync sync;
	int rc;

	/* If not control is available there is nothing to do */
	if (api->receive_ctrl == NULL) {
		return -ENOTSUP;
	}

	/* Cancel any pending work and block until complete */
	(void)k_work_cancel_delayable_sync(&data->receive_timeout, &sync);

	/* Put receiving into desired state */
	rc = api->receive_ctrl(dev, K_TIMEOUT_EQ(timeout, K_NO_WAIT) ? false : true);
	if (rc < 0) {
		return rc;
	}

	/* No timeout required */
	if (K_TIMEOUT_EQ(timeout, K_FOREVER) || K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		return 0;
	}

	/* Schedule the receive termination work */
	return infuse_work_schedule(&data->receive_timeout, timeout);
}

#ifdef CONFIG_EPACKET_DEFERRED_TX_COMPLETE
void epacket_tx_complete_defer(struct net_buf *buf)
{
	/* Push packet at processing queue */
	k_fifo_put(&epacket_tx_complete_queue, buf);
}
#endif /* CONFIG_EPACKET_DEFERRED_TX_COMPLETE */

void epacket_raw_receive_handler(struct net_buf *buf)
{
	/* Push packet at processing queue */
	k_fifo_put(&epacket_rx_queue, buf);
}

void epacket_notify_tx_result(const struct device *dev, struct net_buf *buf, int result)
{
	struct epacket_tx_metadata *meta = net_buf_user_data(buf);
	struct epacket_interface_common_data *data = dev->data;
	struct epacket_interface_cb *cb;

	/* Per buffer notification */
	if (meta->tx_done) {
		meta->tx_done(dev, buf, result, meta->tx_done_user_data);
	}

	/* Interface send notification */
	SYS_SLIST_FOR_EACH_CONTAINER(&data->callback_list, cb, node) {
		if (cb->tx_result) {
			cb->tx_result(buf, result, cb->user_ctx);
		}
	}
}

#ifdef CONFIG_INFUSE_SECURITY
static void key_ids_respond(const struct device *dev)
{
	static uint32_t prev_key_response = UINT32_MAX;
	uint32_t uptime = k_uptime_seconds();

	/* Limit responses to one per second to limit the number of packets
	 * an unauthenticated peer can trigger.
	 */
	if (prev_key_response == uptime) {
		LOG_WRN("Too many INFUSE_KEY_IDS requests");
		return;
	}
	prev_key_response = uptime;

	if (epacket_send_key_ids(dev, K_NO_WAIT) != 0) {
		LOG_WRN("Unable to respond to key ID request");
	}
}
#endif /* CONFIG_INFUSE_SECURITY */

static void epacket_handle_rx(struct net_buf *buf)
{
	struct epacket_interface_common_data *interface_data;
	struct epacket_rx_metadata *metadata = net_buf_user_data(buf);
	const struct epacket_interface_api *api = metadata->interface->api;
	struct epacket_interface_cb *cb, *cbs;
	bool default_process = true;
	int rc;

	interface_data = metadata->interface->data;

	LOG_DBG("%s: received %d byte packet (%d dBm)", metadata->interface->name, buf->len,
		metadata->rssi);

	__ASSERT_NO_MSG(metadata->rx_timestamp >= 0);

#ifdef CONFIG_INFUSE_SECURITY
	/* Key ID request */
	if ((buf->len == 1) && (buf->data[0] == EPACKET_KEY_ID_REQ_MAGIC)) {
		key_ids_respond(metadata->interface);
		net_buf_unref(buf);
		return;
	}
#endif /* CONFIG_INFUSE_SECURITY */

	/* Rate limit requests */
	if ((buf->len > 0) && (buf->data[0] == EPACKET_RATE_LIMIT_REQ_MAGIC)) {
		if (buf->len == sizeof(struct epacket_rate_limit_req)) {
			struct epacket_rate_limit_req *req = (void *)buf->data;

			LOG_DBG("Rate limit delay %d ms", req->delay_ms);
			atomic_set(&rate_limit_delay, req->delay_ms);
			net_buf_unref(buf);
			return;
		}
		if (buf->len == sizeof(struct epacket_rate_throughput_req)) {
			struct epacket_rate_throughput_req *req = (void *)buf->data;

			LOG_INF("Rate limit throughput to %d kbps", req->target_throughput_kbps);
			atomic_set(&rate_limit_throughput, req->target_throughput_kbps);
			net_buf_unref(buf);
			return;
		}
	}

	/* Payload decoding */
	switch (metadata->interface_id) {
#ifdef CONFIG_EPACKET_INTERFACE_SERIAL
	case EPACKET_INTERFACE_SERIAL:
		rc = epacket_serial_decrypt(buf);
		break;
#endif /* CONFIG_EPACKET_INTERFACE_SERIAL */
#ifdef CONFIG_EPACKET_INTERFACE_UDP
	case EPACKET_INTERFACE_UDP:
		rc = epacket_udp_decrypt(buf);
		break;
#endif /* CONFIG_EPACKET_INTERFACE_UDP */
#ifdef CONFIG_EPACKET_INTERFACE_BT_ADV
	case EPACKET_INTERFACE_BT_ADV:
		rc = epacket_bt_adv_decrypt(buf);
		break;
#endif /* CONFIG_EPACKET_INTERFACE_BT_ADV */
#ifdef CONFIG_EPACKET_INTERFACE_BT_PERIPHERAL
	case EPACKET_INTERFACE_BT_PERIPHERAL:
		rc = epacket_bt_gatt_decrypt(buf);
		break;
#endif /* CONFIG_EPACKET_INTERFACE_BT_PERIPHERAL */
#ifdef CONFIG_EPACKET_INTERFACE_BT_CENTRAL
	case EPACKET_INTERFACE_BT_CENTRAL:
		rc = epacket_bt_gatt_decrypt(buf);
		break;
#endif /* CONFIG_EPACKET_INTERFACE_BT_CENTRAL */
#ifdef CONFIG_EPACKET_INTERFACE_HCI
	case EPACKET_INTERFACE_HCI:
		rc = epacket_hci_decrypt(buf);
		break;
#endif /* CONFIG_EPACKET_INTERFACE_HCI */
#ifdef CONFIG_EPACKET_INTERFACE_DUMMY
	case EPACKET_INTERFACE_DUMMY:
		rc = epacket_dummy_decrypt(buf);
		break;
#endif /* CONFIG_EPACKET_INTERFACE_DUMMY */
	default:
		LOG_WRN("Unknown interface ID %d", metadata->interface_id);
		rc = -1;
	}
	LOG_DBG("Decrypt result: %d", rc);
	if (api->decrypt_result != NULL) {
		/* Notify backend of decryption result */
		api->decrypt_result(metadata->interface, buf, rc);
	}
#ifdef CONFIG_INFUSE_SECURITY
	if (rc == -2) {
		/* Bad device key identifier, notify the sender */
		key_ids_respond(metadata->interface);
	}
#endif /* CONFIG_INFUSE_SECURITY */

	/* Run any external interface receive callbacks
	 * (safe as callback may trigger unregistration)
	 */
	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&interface_data->callback_list, cb, cbs, node) {
		if (cb->packet_received) {
			if (!cb->packet_received(buf, rc == 0, cb->user_ctx)) {
				default_process = false;
			}
		}
	}

	if (default_process) {
		/* Payload handling */
		interface_data->receive_handler(buf);
	} else {
		/* Free the buffer, since the interface handler can't */
		net_buf_unref(buf);
	}
}

static void epacket_handle_tx(struct net_buf *buf)
{
	struct epacket_tx_metadata *meta = net_buf_user_data(buf);
	const struct epacket_interface_api *api;
	const struct device *dev;
	size_t pool_max;

	dev = meta->interface;
	api = dev->api;
	pool_max = net_buf_pool_get(buf->pool_id)->alloc->max_alloc_size;

	/* Reverse any footer reservation that was done at allocation */
	if (buf->size < pool_max) {
		buf->size = pool_max;
	}

	LOG_DBG("%s: TX %d byte packet", dev->name, buf->len);
	/* Run the send function of the interface*/
	api->send(dev, buf);
}

#ifdef CONFIG_EPACKET_DEFERRED_TX_COMPLETE
static void epacket_handle_tx_complete(struct net_buf *buf)
{
	struct epacket_tx_metadata *meta = net_buf_user_data(buf);
	const struct device *dev = meta->interface;
	const struct epacket_interface_api *api = dev->api;

	/* Interfaces only defer completion if they implement the handler */
	__ASSERT_NO_MSG(api->tx_complete != NULL);
	api->tx_complete(dev, buf);
}
#endif /* CONFIG_EPACKET_DEFERRED_TX_COMPLETE */

#ifdef CONFIG_EPACKET_INTERFACE_BT_ADV
void epacket_bt_adv_send_next_trigger(void)
{
	k_poll_signal_raise(&bt_adv_signal_send_next, 0);
}
#endif

enum epacket_processor_event {
	EVENT_TX,
#ifdef CONFIG_EPACKET_DEFERRED_TX_COMPLETE
	EVENT_TX_COMPLETE,
#endif /* CONFIG_EPACKET_DEFERRED_TX_COMPLETE */
#ifdef CONFIG_EPACKET_INTERFACE_BT_ADV
	EVENT_BT_ADV_SEND_NEXT,
#endif /* CONFIG_EPACKET_INTERFACE_BT_ADV */
#ifndef CONFIG_EPACKET_PROCESS_THREAD_SPLIT
	EVENT_RX,
#endif /* CONFIG_EPACKET_PROCESS_THREAD_SPLIT */
	EVENT_NUM,
};

static void epacket_processor(void *a, void *b, void *c)
{
	struct k_poll_event events[EVENT_NUM] = {
		[EVENT_TX] = K_POLL_EVENT_STATIC_INITIALIZER(K_POLL_TYPE_FIFO_DATA_AVAILABLE,
							     K_POLL_MODE_NOTIFY_ONLY,
							     &epacket_tx_queue, 0),
#ifdef CONFIG_EPACKET_DEFERRED_TX_COMPLETE
		[EVENT_TX_COMPLETE] = K_POLL_EVENT_STATIC_INITIALIZER(
			K_POLL_TYPE_FIFO_DATA_AVAILABLE, K_POLL_MODE_NOTIFY_ONLY,
			&epacket_tx_complete_queue, 0),
#endif /* CONFIG_EPACKET_DEFERRED_TX_COMPLETE */
#ifdef CONFIG_EPACKET_INTERFACE_BT_ADV
		[EVENT_BT_ADV_SEND_NEXT] = K_POLL_EVENT_STATIC_INITIALIZER(
			K_POLL_TYPE_SIGNAL, K_POLL_MODE_NOTIFY_ONLY, &bt_adv_signal_send_next, 0),
#endif /* CONFIG_EPACKET_INTERFACE_BT_ADV */
#ifndef CONFIG_EPACKET_PROCESS_THREAD_SPLIT
		[EVENT_RX] = K_POLL_EVENT_STATIC_INITIALIZER(K_POLL_TYPE_FIFO_DATA_AVAILABLE,
							     K_POLL_MODE_NOTIFY_ONLY,
							     &epacket_rx_queue, 0),
#endif /* CONFIG_EPACKET_PROCESS_THREAD_SPLIT */
	};
	struct net_buf *buf;
	int rc;

#ifdef CONFIG_EPACKET_INTERFACE_BT_ADV
	k_poll_signal_init(&bt_adv_signal_send_next);
#endif

#ifdef CONFIG_EPACKET_PROCESS_THREAD_SPLIT
	k_thread_name_set(NULL, "ep_tx_proc");
#else
	k_thread_name_set(NULL, "ep_proc");
#endif
	/* Watchdog channel is registered against this thread in `epacket_watchdog_install` */
	while (true) {
		rc = k_poll(events, ARRAY_SIZE(events), loop_period);
		infuse_watchdog_feed(wdog_channel);
		if (rc == -EAGAIN) {
			/* Only woke to feed the watchdog */
			continue;
		}

#ifdef CONFIG_EPACKET_DEFERRED_TX_COMPLETE
		/* Run before EVENT_TX to free pending buffers ASAP */
		if (events[EVENT_TX_COMPLETE].state == K_POLL_STATE_FIFO_DATA_AVAILABLE) {
			buf = k_fifo_get(events[EVENT_TX_COMPLETE].fifo, K_NO_WAIT);
			epacket_handle_tx_complete(buf);
			events[EVENT_TX_COMPLETE].state = K_POLL_STATE_NOT_READY;
		}
#endif /* CONFIG_EPACKET_DEFERRED_TX_COMPLETE */

		if (events[EVENT_TX].state == K_POLL_STATE_FIFO_DATA_AVAILABLE) {
			buf = k_fifo_get(events[EVENT_TX].fifo, K_NO_WAIT);
			epacket_handle_tx(buf);
			events[EVENT_TX].state = K_POLL_STATE_NOT_READY;
		}

#ifdef CONFIG_EPACKET_INTERFACE_BT_ADV
		if (events[EVENT_BT_ADV_SEND_NEXT].state == K_POLL_STATE_SIGNALED) {
			k_poll_signal_reset(&bt_adv_signal_send_next);
			epacket_bt_adv_send_next();
			events[EVENT_BT_ADV_SEND_NEXT].state = K_POLL_STATE_NOT_READY;
		}
#endif /* CONFIG_EPACKET_INTERFACE_BT_ADV */

#ifndef CONFIG_EPACKET_PROCESS_THREAD_SPLIT
		if (events[EVENT_RX].state == K_POLL_STATE_FIFO_DATA_AVAILABLE) {
			buf = k_fifo_get(events[EVENT_RX].fifo, K_NO_WAIT);
			epacket_handle_rx(buf);
			events[EVENT_RX].state = K_POLL_STATE_NOT_READY;
		}
#endif /* CONFIG_EPACKET_PROCESS_THREAD_SPLIT */

		/* Feed watchdog before sleeping again */
		infuse_watchdog_feed(wdog_channel);
	}
}

#ifdef CONFIG_EPACKET_PROCESS_THREAD_SPLIT

static void epacket_processor_rx(void *a, void *b, void *c)
{
	struct k_poll_event events[] = {
		K_POLL_EVENT_STATIC_INITIALIZER(K_POLL_TYPE_FIFO_DATA_AVAILABLE,
						K_POLL_MODE_NOTIFY_ONLY, &epacket_rx_queue, 0),

	};
	struct net_buf *buf;
	int rc;

	k_thread_name_set(NULL, "ep_rx_proc");
	/* Watchdog channel is registered against this thread in `epacket_watchdog_install` */
	while (true) {
		rc = k_poll(events, ARRAY_SIZE(events), loop_period_rx);
		infuse_watchdog_feed(wdog_channel_rx);
		if (rc == -EAGAIN) {
			/* Only woke to feed the watchdog */
			continue;
		}

		if (events[0].state == K_POLL_STATE_FIFO_DATA_AVAILABLE) {
			buf = k_fifo_get(events[0].fifo, K_NO_WAIT);
			epacket_handle_rx(buf);
			events[0].state = K_POLL_STATE_NOT_READY;
		}

		/* Feed watchdog before sleeping again */
		infuse_watchdog_feed(wdog_channel_rx);
	}
}

#endif /* CONFIG_EPACKET_PROCESS_THREAD_SPLIT */

static int epacket_boot(void)
{
#ifdef CONFIG_EPACKET_INFUSE_WATCHDOG
	/* Processing threads start before the watchdog channels are installed (see
	 * `epacket_watchdog_install`). Periodically wake from the start so that the
	 * threads never block indefinitely once the channels exist.
	 */
	loop_period = INFUSE_WATCHDOG_FEED_PERIOD;
#ifdef CONFIG_EPACKET_PROCESS_THREAD_SPLIT
	loop_period_rx = INFUSE_WATCHDOG_FEED_PERIOD;
#endif /* CONFIG_EPACKET_PROCESS_THREAD_SPLIT */
#endif /* CONFIG_EPACKET_INFUSE_WATCHDOG */

	epacket_processor_thread =
		k_thread_create(&epacket_process_thread, epacket_stack_area,
				K_THREAD_STACK_SIZEOF(epacket_stack_area), epacket_processor, NULL,
				NULL, NULL, 0, K_ESSENTIAL, K_NO_WAIT);

#ifdef CONFIG_EPACKET_PROCESS_THREAD_SPLIT
	epacket_rx_processor_thread =
		k_thread_create(&epacket_rx_process_thread, epacket_rx_stack_area,
				K_THREAD_STACK_SIZEOF(epacket_rx_stack_area), epacket_processor_rx,
				NULL, NULL, NULL, 0, K_ESSENTIAL, K_NO_WAIT);
#endif /* CONFIG_EPACKET_PROCESS_THREAD_SPLIT */
	return 0;
}

SYS_INIT(epacket_boot, POST_KERNEL, 0);

#ifdef CONFIG_EPACKET_INFUSE_WATCHDOG

static int epacket_watchdog_install(void)
{
	/* Watchdog channels can only be installed once the watchdog device is initialised */
	wdog_channel = infuse_watchdog_install(&loop_period);
	infuse_watchdog_thread_register(wdog_channel, epacket_processor_thread);
#ifdef CONFIG_EPACKET_PROCESS_THREAD_SPLIT
	wdog_channel_rx = infuse_watchdog_install(&loop_period_rx);
	infuse_watchdog_thread_register(wdog_channel_rx, epacket_rx_processor_thread);
#endif /* CONFIG_EPACKET_PROCESS_THREAD_SPLIT */
	return 0;
}

SYS_INIT(epacket_watchdog_install, POST_KERNEL, CONFIG_INFUSE_WATCHDOG_INSTALL_INIT_PRIORITY);

#endif /* CONFIG_EPACKET_INFUSE_WATCHDOG */
