/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <zephyr/net_buf.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/led.h>

#include <infuse/rpc/commands.h>
#include <infuse/rpc/commands/led_set.h>
#include <infuse/rpc/types.h>
#include <infuse/time/epoch.h>

LOG_MODULE_DECLARE(rpc_server, CONFIG_INFUSE_RPC_LOG_LEVEL);

#define LED_SET_MAX_COLORS 8

static void led_set_update(struct k_work *work);

static const struct device *rgb_led = DEVICE_DT_GET(DT_ALIAS(rgb_led));
static K_WORK_DELAYABLE_DEFINE(led_work, led_set_update);
/* Protects @ref state and @ref led_override */
static K_MUTEX_DEFINE(led_lock);
/* LEDs are not written while the application has taken control */
static bool led_override;

static struct led_set_state {
	/* Uptime ticks of the pattern start, blinking is phase aligned to this instant */
	int64_t start;
	/* Uptime ticks of the pattern end, if @a has_end */
	int64_t end;
	/* Blink on time (ticks) */
	int64_t on;
	/* Blink period (ticks, 0 = solid) */
	int64_t period;
	uint8_t colors[LED_SET_MAX_COLORS];
	uint8_t num_colors;
	uint8_t led;
	bool has_end;
	/* A pattern has been requested */
	bool valid;
} state;

static int led_write(bool on)
{
	uint8_t off[LED_SET_MAX_COLORS] = {0};
	const uint8_t *colors = on ? state.colors : off;
	int rc;

	if (led_override) {
		/* Pattern timing continues, the state is applied when the override ends */
		return 0;
	}
	rc = led_set_color(rgb_led, state.led, state.num_colors, colors);
	if ((rc == -ENOSYS) && (state.num_colors == 1)) {
		/* Single channel LED without colour support */
		rc = led_set_brightness(rgb_led, state.led,
					(colors[0] * LED_BRIGHTNESS_MAX) / UINT8_MAX);
	}
	return rc;
}

static int led_set_run(void)
{
	int64_t now = k_uptime_ticks();
	int64_t next, cycle_start, phase;
	bool reschedule;
	bool on;
	int rc;

	if (now < state.start) {
		/* Pattern has not started yet */
		k_work_reschedule(&led_work, K_TIMEOUT_ABS_TICKS(state.start));
		return 0;
	}
	if (state.has_end && (now >= state.end)) {
		/* Pattern has finished */
		return led_write(false);
	}

	if (state.period == 0) {
		/* Solid, only needs to be updated again at the end */
		on = true;
		next = state.end;
		reschedule = state.has_end;
	} else {
		/* Blinking, position in the current cycle relative to the start */
		phase = (now - state.start) % state.period;
		cycle_start = now - phase;
		on = phase < state.on;
		next = cycle_start + (on ? state.on : state.period);
		if (state.has_end && (next > state.end)) {
			next = state.end;
		}
		reschedule = true;
	}

	rc = led_write(on);
	if (reschedule) {
		k_work_reschedule(&led_work, K_TIMEOUT_ABS_TICKS(next));
	}
	return rc;
}

static void led_set_update(struct k_work *work)
{
	int rc;

	k_mutex_lock(&led_lock, K_FOREVER);
	rc = led_set_run();
	k_mutex_unlock(&led_lock);
	if (rc < 0) {
		LOG_ERR("Failed to update LED (%d)", rc);
	}
}

void infuse_rpc_command_led_set_override(bool override)
{
	int rc = 0;

	k_mutex_lock(&led_lock, K_FOREVER);
	led_override = override;
	if (!override && state.valid) {
		/* Restore the current state of the pattern */
		rc = led_set_run();
	}
	k_mutex_unlock(&led_lock);
	if (rc < 0) {
		LOG_ERR("Failed to restore LED (%d)", rc);
	}
}

struct net_buf *rpc_command_led_set(struct net_buf *request)
{
	struct rpc_led_set_request *req = (void *)request->data;
	uint8_t num_colors = RPC_REQUEST_VAR_LEN(request, *req);
	const struct led_info *info = NULL;
	struct rpc_led_set_response rsp = {0};
	struct k_work_sync sync = {0};
	struct net_buf *response;
	int64_t now = k_uptime_ticks();
	int rc;

	/* LED information is optional for the driver to provide */
	rc = led_get_info(rgb_led, req->led, &info);
	if ((rc < 0) && (rc != -ENOSYS)) {
		return rpc_response_simple_req(request, INFUSE_RPC_ERROR_INVALID_ARGUMENT, &rsp,
					       sizeof(rsp));
	}

	/* Validate parameters */
	if ((RPC_REQUEST_VAR_LEN(request, *req) > LED_SET_MAX_COLORS) ||
	    ((info != NULL) && (num_colors != 0) && (num_colors != info->num_colors)) ||
	    (req->brightness > LED_BRIGHTNESS_MAX) || ((req->off_ms != 0) && (req->on_ms == 0))) {
		return rpc_response_simple_req(request, INFUSE_RPC_ERROR_INVALID_ARGUMENT, &rsp,
					       sizeof(rsp));
	}
	if ((req->start_epoch != 0) && (epoch_time_get_source() == TIME_SOURCE_NONE)) {
		/* Start time cannot be converted to local time */
		return rpc_response_simple_req(request, INFUSE_RPC_ERROR_TIME_UNKNOWN, &rsp,
					       sizeof(rsp));
	}

	/* Handler can re-arm itself while being cancelled, repeat until idle */
	while (k_work_cancel_delayable_sync(&led_work, &sync)) {
	}

	/* Store the requested state, colours scaled by the brightness */
	k_mutex_lock(&led_lock, K_FOREVER);
	state.valid = true;
	state.led = req->led;
	state.start = now;
	state.end = 0;
	state.has_end = false;
	state.on = 0;
	state.period = 0;
	if (req->start_epoch != 0) {
		/* Negative if the start is before boot */
		state.start = (int64_t)ticks_from_epoch_time(req->start_epoch);
	}
	if (num_colors == 0) {
		/* Empty colour array turns the LED off (at the start time) */
		state.num_colors = (info != NULL) ? info->num_colors : 1;
		memset(state.colors, 0x00, sizeof(state.colors));
	} else {
		state.num_colors = num_colors;
		for (int i = 0; i < num_colors; i++) {
			state.colors[i] = (req->colors[i] * req->brightness) / LED_BRIGHTNESS_MAX;
		}
		if (req->duration_ms != 0) {
			state.end = state.start + k_ms_to_ticks_ceil64(req->duration_ms);
			state.has_end = true;
		}
		if (req->off_ms != 0) {
			state.on = k_ms_to_ticks_ceil64(req->on_ms);
			state.period = state.on + k_ms_to_ticks_ceil64(req->off_ms);
		}
	}

	/* Apply the state now if it has already started so that errors are reported */
	rc = led_set_run();
	if (rc < 0) {
		LOG_ERR("Failed to set LED (%d)", rc);
		rc = INFUSE_RPC_ERROR_LED_SET_FAILED;
	}
	k_mutex_unlock(&led_lock);

	/* Report the LED colour mapping */
	if (info != NULL) {
		rsp.num_colors = info->num_colors;
	}
	response = rpc_response_simple_req(request, rc, &rsp, sizeof(rsp));
	if ((info != NULL) && (info->color_mapping != NULL) &&
	    (info->num_colors <= net_buf_tailroom(response))) {
		net_buf_add_mem(response, info->color_mapping, info->num_colors);
	}
	return response;
}
