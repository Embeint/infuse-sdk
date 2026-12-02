/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/led.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/conn_mgr_connectivity.h>

#include <infuse/data_logger/backend/epacket.h>
#include <infuse/data_logger/high_level/tdf.h>
#include <infuse/epacket/interface.h>
#include <infuse/epacket/packet.h>
#include <infuse/states.h>
#include <infuse/task_runner/runner.h>
#include <infuse/task_runner/tasks/infuse_tasks.h>
#include <infuse/zbus/channels.h>

LOG_MODULE_REGISTER(app, LOG_LEVEL_INF);

/* How long the LED is on for each TDF packet result */
#define TDF_BLINK_DURATION K_MSEC(200)

/* Application state: LED flashes in response to TDF ACKs/NAKs (set on boot) */
#define APP_STATE_LED_FLASH INFUSE_STATES_APP_START

static void led_blink_end(struct k_work *work);

static const struct device *rgb_led = DEVICE_DT_GET_OR_NULL(DT_ALIAS(rgb_led));
static K_WORK_DELAYABLE_DEFINE(led_blink_work, led_blink_end);
static struct epacket_interface_cb epacket_cb;
static struct infuse_state_cb state_cb;

static void rgb_led_set(uint8_t r, uint8_t g, uint8_t b)
{
	const uint8_t color[3] = {r, g, b};

	if (rgb_led != NULL) {
		(void)led_set_color(rgb_led, 0, ARRAY_SIZE(color), color);
	}
}

static void led_blink_end(struct k_work *work)
{
	rgb_led_set(0, 0, 0);
}

static void app_state_cleared(enum infuse_state state, void *user_ctx)
{
	/* Turn off any flash in progress when flashing is disabled */
	if (state == APP_STATE_LED_FLASH) {
		k_work_cancel_delayable(&led_blink_work);
		rgb_led_set(0, 0, 0);
	}
}

static void udp_tx_result(const struct net_buf *buf, int result, void *user_ctx)
{
	const struct epacket_tx_metadata *meta = net_buf_user_data(buf);

	if (meta->type != INFUSE_TDF) {
		return;
	}
	if (result != 0) {
		LOG_WRN("TDF packet not acknowledged (%d)", result);
	}
	if (!infuse_state_get(APP_STATE_LED_FLASH)) {
		return;
	}
	/* Blink the LED for each TDF packet, green if the server acknowledged it, red if the
	 * packet failed to send or the acknowledgment timed out.
	 */
	if (result == 0) {
		rgb_led_set(0, 255, 0);
	} else {
		rgb_led_set(255, 0, 0);
	}
	k_work_reschedule(&led_blink_work, TDF_BLINK_DURATION);
}

/* Battery channel read by the task runner auto iteration (no battery on native_sim) */
INFUSE_ZBUS_CHAN_DEFINE(INFUSE_ZBUS_CHAN_BATTERY);

static const struct task_schedule schedules[] = {
	{
		.task_id = TASK_ID_TDF_LOGGER,
		.validity = TASK_VALID_ALWAYS,
		.periodicity_type = TASK_PERIODICITY_FIXED,
		.periodicity.fixed.period_s = 5,
		.task_args.tdf_logger =
			{
				.loggers = TDF_DATA_LOGGER_UDP,
				.tdfs = TASK_TDF_LOGGER_LOG_ANNOUNCE,
			},
	},
};

TASK_SCHEDULE_STATES_DEFINE(states, schedules);
TASK_RUNNER_TASKS_DEFINE(app_tasks, app_tasks_data, (TDF_LOGGER_TASK, NULL));

int main(void)
{
	struct net_if *iface = net_if_get_default();
	struct net_in_addr addr;

	/* LED flashing defaults to enabled, and can be disabled remotely through the
	 * `infuse_states_update` RPC.
	 */
	state_cb.state_cleared = app_state_cleared;
	infuse_state_register_callback(&state_cb);
	infuse_state_set(APP_STATE_LED_FLASH);

	/* Request an acknowledgment from the server for every TDF packet, and blink the LED
	 * with the result.
	 */
	logger_epacket_flags_set(DEVICE_DT_GET(DT_NODELABEL(data_logger_udp)),
				 EPACKET_FLAGS_ACK_REQUEST);
	epacket_cb.tx_result = udp_tx_result;
	epacket_register_callback(DEVICE_DT_GET(DT_NODELABEL(epacket_udp)), &epacket_cb);

	/* The native offloaded sockets interface has no IP address of its own, as all
	 * traffic is routed through the host. Assign a placeholder address so that the
	 * connection manager reports L4 connectivity to the ePacket UDP interface.
	 */
	net_addr_pton(NET_AF_INET, "192.0.2.1", &addr);
	net_if_ipv4_addr_add(iface, &addr, NET_ADDR_MANUAL, 0);
	conn_mgr_all_if_up(true);

	/* Initialise task runner */
	task_runner_init(schedules, states, ARRAY_SIZE(schedules), app_tasks, app_tasks_data,
			 ARRAY_SIZE(app_tasks));

	/* Start auto iteration */
	task_runner_start_auto_iterate();

	/* No more work to do in this context */
	k_sleep(K_FOREVER);
}
