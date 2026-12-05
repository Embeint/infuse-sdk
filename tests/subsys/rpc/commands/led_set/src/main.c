/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <zephyr/ztest.h>
#include <zephyr/drivers/led.h>
#include <zephyr/dt-bindings/led/led.h>

#include <infuse/drivers/led/led_native_sim.h>
#include <infuse/rpc/commands/led_set.h>
#include <infuse/rpc/errors.h>
#include <infuse/rpc/types.h>
#include <infuse/epacket/packet.h>
#include <infuse/epacket/interface/epacket_dummy.h>
#include <infuse/time/epoch.h>

static const struct device *rgb_led = DEVICE_DT_GET(DT_ALIAS(rgb_led));

struct led_set_params {
	uint64_t start_epoch;
	uint32_t duration_ms;
	uint16_t on_ms;
	uint16_t off_ms;
	uint8_t led;
	uint8_t brightness;
	const uint8_t *colors;
	uint8_t num_colors;
};

static void send_led_set_command(uint32_t request_id, const struct led_set_params *params)
{
	const struct device *epacket_dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));
	struct epacket_dummy_frame header = {
		.type = INFUSE_RPC_CMD,
		.auth = EPACKET_AUTH_DEVICE,
		.flags = 0x0000,
	};
	uint8_t buffer[sizeof(struct rpc_led_set_request) + 16];
	struct rpc_led_set_request *req = (void *)buffer;

	zassert_true(params->num_colors <= 16);
	req->header.request_id = request_id;
	req->header.command_id = RPC_ID_LED_SET;
	req->start_epoch = params->start_epoch;
	req->duration_ms = params->duration_ms;
	req->on_ms = params->on_ms;
	req->off_ms = params->off_ms;
	req->led = params->led;
	req->brightness = params->brightness;
	memcpy(req->colors, params->colors, params->num_colors);

	/* Push command at RPC server */
	epacket_dummy_receive(epacket_dummy, &header, buffer, sizeof(*req) + params->num_colors);
}

static void expect_led_set_response(uint32_t request_id, int16_t rc, uint8_t num_colors,
				    const uint8_t *mapping)
{
	struct k_fifo *response_queue = epacket_dummmy_transmit_fifo_get();
	struct rpc_led_set_response *response;
	struct net_buf *rsp;
	size_t mapping_len;

	zassert_not_null(response_queue);

	/* Response was sent */
	rsp = k_fifo_get(response_queue, K_MSEC(100));
	zassert_not_null(rsp);
	response = (void *)(rsp->data + sizeof(struct epacket_dummy_frame));
	mapping_len = rsp->len - sizeof(struct epacket_dummy_frame) - sizeof(*response);

	/* Parameters match what we expect */
	zassert_equal(request_id, response->header.request_id);
	zassert_equal(rc, response->header.return_code);
	zassert_equal(num_colors, response->num_colors);
	if (mapping != NULL) {
		zassert_equal(num_colors, mapping_len);
		zassert_mem_equal(mapping, response->color_mapping, num_colors);
	}

	/* Free the response */
	net_buf_unref(rsp);
}

static void run_led_set(uint32_t request_id, const struct led_set_params *params, int16_t rc)
{
	static const uint8_t rgb_mapping[] = {LED_COLOR_ID_RED, LED_COLOR_ID_GREEN,
					      LED_COLOR_ID_BLUE};
	static const uint8_t white_mapping[] = {LED_COLOR_ID_WHITE};
	const uint8_t *mapping = params->led == 0 ? rgb_mapping : white_mapping;
	uint8_t num_colors = params->led == 0 ? ARRAY_SIZE(rgb_mapping) : ARRAY_SIZE(white_mapping);

	send_led_set_command(request_id, params);
	if (params->led > 1) {
		/* Invalid LED, no information available */
		expect_led_set_response(request_id, rc, 0, NULL);
	} else if (rc == INFUSE_RPC_ERROR_INVALID_ARGUMENT || rc == INFUSE_RPC_ERROR_TIME_UNKNOWN) {
		/* Validation failures respond before querying the mapping */
		expect_led_set_response(request_id, rc, 0, NULL);
	} else {
		expect_led_set_response(request_id, rc, num_colors, mapping);
	}
}

static void expect_rgb(uint8_t r, uint8_t g, uint8_t b)
{
	uint8_t expected[3] = {r, g, b};
	uint8_t color[3];

	zassert_equal(0, led_native_sim_state_get(rgb_led, 0, NULL, color, sizeof(color)));
	zassert_mem_equal(expected, color, sizeof(color), "Expected %d,%d,%d got %d,%d,%d", r, g, b,
			  color[0], color[1], color[2]);
}

static void set_epoch_reference(void)
{
	struct timeutil_sync_instant reference = {
		.local = k_uptime_ticks(),
		.ref = epoch_time_from_unix(1796263721, 0),
	};

	zassert_equal(0, epoch_time_set_reference(TIME_SOURCE_NTP, &reference));
}

static uint64_t epoch_offset_ms(int32_t offset_ms)
{
	int64_t delta = ((int64_t)offset_ms * INFUSE_EPOCH_TIME_TICKS_PER_SEC) / MSEC_PER_SEC;

	return epoch_time_now() + delta;
}

/* Sleep until a time relative to a base uptime, so that samples do not accumulate drift */
static void sleep_until_ms(int64_t base, uint32_t offset_ms)
{
	k_sleep(K_TIMEOUT_ABS_TICKS(base + k_ms_to_ticks_ceil64(offset_ms)));
}

static const uint8_t orange[] = {255, 128, 0};

ZTEST(rpc_command_led_set, test_solid)
{
	struct led_set_params params = {
		.brightness = 100,
		.colors = orange,
		.num_colors = ARRAY_SIZE(orange),
	};

	run_led_set(1, &params, 0);
	expect_rgb(255, 128, 0);

	/* Solid state is held indefinitely */
	k_sleep(K_SECONDS(5));
	expect_rgb(255, 128, 0);
}

ZTEST(rpc_command_led_set, test_brightness)
{
	struct led_set_params params = {
		.brightness = 50,
		.colors = orange,
		.num_colors = ARRAY_SIZE(orange),
	};

	run_led_set(1, &params, 0);
	expect_rgb(127, 64, 0);

	params.brightness = 0;
	run_led_set(2, &params, 0);
	expect_rgb(0, 0, 0);
}

ZTEST(rpc_command_led_set, test_single_channel)
{
	const uint8_t white[] = {200};
	struct led_set_params params = {
		.led = 1,
		.brightness = 100,
		.colors = white,
		.num_colors = ARRAY_SIZE(white),
	};
	uint8_t color;

	run_led_set(1, &params, 0);
	zassert_equal(0, led_native_sim_state_get(rgb_led, 1, NULL, &color, 1));
	zassert_equal(200, color);
	/* Other LED is unchanged */
	expect_rgb(0, 0, 0);
}

ZTEST(rpc_command_led_set, test_invalid)
{
	const uint8_t too_many[9] = {0};
	struct led_set_params params = {
		.brightness = 100,
		.colors = orange,
		.num_colors = ARRAY_SIZE(orange),
	};

	/* Colour count does not match the LED */
	params.num_colors = 2;
	run_led_set(1, &params, INFUSE_RPC_ERROR_INVALID_ARGUMENT);
	params.num_colors = ARRAY_SIZE(orange);

	/* Too many colours */
	params.colors = too_many;
	params.num_colors = ARRAY_SIZE(too_many);
	run_led_set(2, &params, INFUSE_RPC_ERROR_INVALID_ARGUMENT);
	params.colors = orange;
	params.num_colors = ARRAY_SIZE(orange);

	/* Brightness out of range */
	params.brightness = LED_BRIGHTNESS_MAX + 1;
	run_led_set(3, &params, INFUSE_RPC_ERROR_INVALID_ARGUMENT);
	params.brightness = 100;

	/* Blinking that is never on */
	params.off_ms = 100;
	run_led_set(4, &params, INFUSE_RPC_ERROR_INVALID_ARGUMENT);
	params.off_ms = 0;

	/* LED does not exist */
	params.led = 2;
	run_led_set(5, &params, INFUSE_RPC_ERROR_INVALID_ARGUMENT);
	params.led = 0;

	/* LED unchanged by failed requests */
	expect_rgb(0, 0, 0);
}

ZTEST(rpc_command_led_set, test_duration)
{
	struct led_set_params params = {
		.duration_ms = 500,
		.brightness = 100,
		.colors = orange,
		.num_colors = ARRAY_SIZE(orange),
	};

	run_led_set(1, &params, 0);
	expect_rgb(255, 128, 0);
	k_sleep(K_MSEC(250));
	expect_rgb(255, 128, 0);
	k_sleep(K_MSEC(500));
	expect_rgb(0, 0, 0);
}

ZTEST(rpc_command_led_set, test_blink)
{
	struct led_set_params params = {
		.duration_ms = 1000,
		.on_ms = 100,
		.off_ms = 200,
		.brightness = 100,
		.colors = orange,
		.num_colors = ARRAY_SIZE(orange),
	};
	/* State at the midpoint of each 50 ms slot of the 300 ms period */
	const bool expected[] = {true, true, false, false, false, false};
	int64_t base = k_uptime_ticks();

	run_led_set(1, &params, 0);
	for (int i = 0; i < 18; i++) {
		sleep_until_ms(base, 25 + (50 * i));
		if (expected[i % ARRAY_SIZE(expected)]) {
			expect_rgb(255, 128, 0);
		} else {
			expect_rgb(0, 0, 0);
		}
	}

	/* LED off after the duration (on period from 900 ms is cut short) */
	sleep_until_ms(base, 925);
	expect_rgb(255, 128, 0);
	sleep_until_ms(base, 1025);
	expect_rgb(0, 0, 0);
	sleep_until_ms(base, 2000);
	expect_rgb(0, 0, 0);
}

ZTEST(rpc_command_led_set, test_off)
{
	struct led_set_params params = {
		.on_ms = 100,
		.off_ms = 100,
		.brightness = 100,
		.colors = orange,
		.num_colors = ARRAY_SIZE(orange),
	};
	struct led_set_params off = {0};

	/* Indefinite blinking */
	run_led_set(1, &params, 0);
	expect_rgb(255, 128, 0);

	/* Empty colours turn the LED off and cancel the blinking */
	k_sleep(K_MSEC(50));
	run_led_set(2, &off, 0);
	expect_rgb(0, 0, 0);
	for (int i = 0; i < 10; i++) {
		k_sleep(K_MSEC(50));
		expect_rgb(0, 0, 0);
	}
}

ZTEST(rpc_command_led_set, test_start_time_unknown)
{
	struct led_set_params params = {
		.start_epoch = epoch_time_from_unix(1796263721, 0),
		.brightness = 100,
		.colors = orange,
		.num_colors = ARRAY_SIZE(orange),
	};

	run_led_set(1, &params, INFUSE_RPC_ERROR_TIME_UNKNOWN);
	expect_rgb(0, 0, 0);
}

ZTEST(rpc_command_led_set, test_start_future)
{
	struct led_set_params params = {
		.duration_ms = 500,
		.brightness = 100,
		.colors = orange,
		.num_colors = ARRAY_SIZE(orange),
	};
	const uint8_t blue[] = {0, 0, 255};

	set_epoch_reference();

	/* Previous state is retained until the start time */
	params.colors = blue;
	params.duration_ms = 0;
	run_led_set(1, &params, 0);
	expect_rgb(0, 0, 255);

	params.colors = orange;
	params.duration_ms = 500;
	params.start_epoch = epoch_offset_ms(500);
	run_led_set(2, &params, 0);
	k_sleep(K_MSEC(250));
	expect_rgb(0, 0, 255);

	/* Displayed for the duration after the start time */
	k_sleep(K_MSEC(500));
	expect_rgb(255, 128, 0);
	k_sleep(K_MSEC(500));
	expect_rgb(0, 0, 0);
}

ZTEST(rpc_command_led_set, test_start_future_off)
{
	struct led_set_params params = {
		.brightness = 100,
		.colors = orange,
		.num_colors = ARRAY_SIZE(orange),
	};
	struct led_set_params off = {0};

	set_epoch_reference();
	run_led_set(1, &params, 0);
	expect_rgb(255, 128, 0);

	/* Turning the LED off is also deferred until the start time */
	off.start_epoch = epoch_offset_ms(500);
	run_led_set(2, &off, 0);
	k_sleep(K_MSEC(250));
	expect_rgb(255, 128, 0);
	k_sleep(K_MSEC(500));
	expect_rgb(0, 0, 0);
}

ZTEST(rpc_command_led_set, test_start_past_phase)
{
	struct led_set_params params = {
		.on_ms = 100,
		.off_ms = 100,
		.brightness = 100,
		.colors = orange,
		.num_colors = ARRAY_SIZE(orange),
	};
	int64_t base;

	set_epoch_reference();
	k_sleep(K_SECONDS(1));

	/* Started 250 ms ago, currently 50 ms into an on period */
	base = k_uptime_ticks();
	params.start_epoch = epoch_offset_ms(-250);
	run_led_set(1, &params, 0);
	expect_rgb(255, 128, 0);
	sleep_until_ms(base, 25);
	expect_rgb(255, 128, 0);
	/* Off from 50 ms (300 ms after the start), on again from 150 ms */
	sleep_until_ms(base, 75);
	expect_rgb(0, 0, 0);
	sleep_until_ms(base, 175);
	expect_rgb(255, 128, 0);
	sleep_until_ms(base, 275);
	expect_rgb(0, 0, 0);
}

ZTEST(rpc_command_led_set, test_start_past_finished)
{
	struct led_set_params params = {
		.duration_ms = 500,
		.brightness = 100,
		.colors = orange,
		.num_colors = ARRAY_SIZE(orange),
	};

	set_epoch_reference();
	k_sleep(K_SECONDS(2));

	/* Pattern finished before the command was received */
	params.start_epoch = epoch_offset_ms(-1000);
	run_led_set(1, &params, 0);
	expect_rgb(0, 0, 0);
}

ZTEST(rpc_command_led_set, test_override_solid)
{
	struct led_set_params params = {
		.brightness = 100,
		.colors = orange,
		.num_colors = ARRAY_SIZE(orange),
	};
	const uint8_t green[] = {0, 255, 0};
	const uint8_t blue[] = {0, 0, 255};

	run_led_set(1, &params, 0);
	expect_rgb(255, 128, 0);

	/* Application takes control of the LED */
	infuse_rpc_command_led_set_override(true);
	zassert_equal(0, led_set_color(rgb_led, 0, ARRAY_SIZE(blue), blue));
	expect_rgb(0, 0, 255);

	/* Requests are accepted but do not change the LED */
	params.colors = green;
	run_led_set(2, &params, 0);
	expect_rgb(0, 0, 255);
	k_sleep(K_MSEC(500));
	expect_rgb(0, 0, 255);

	/* Most recent request is applied once the override ends */
	infuse_rpc_command_led_set_override(false);
	expect_rgb(0, 255, 0);
}

ZTEST(rpc_command_led_set, test_override_blink)
{
	struct led_set_params params = {
		.duration_ms = 1000,
		.on_ms = 100,
		.off_ms = 100,
		.brightness = 100,
		.colors = orange,
		.num_colors = ARRAY_SIZE(orange),
	};
	const uint8_t red[] = {255, 0, 0};
	int64_t base = k_uptime_ticks();

	run_led_set(1, &params, 0);
	sleep_until_ms(base, 25);
	expect_rgb(255, 128, 0);

	/* Application state is not modified by the blinking */
	infuse_rpc_command_led_set_override(true);
	zassert_equal(0, led_set_color(rgb_led, 0, ARRAY_SIZE(red), red));
	for (int i = 0; i < 6; i++) {
		sleep_until_ms(base, 75 + (50 * i));
		expect_rgb(255, 0, 0);
	}

	/* Restored in phase with the original start, 25 ms into an off period */
	sleep_until_ms(base, 325);
	infuse_rpc_command_led_set_override(false);
	expect_rgb(0, 0, 0);
	sleep_until_ms(base, 425);
	expect_rgb(255, 128, 0);

	/* Pattern finishes while overridden, LED turned off on restore */
	infuse_rpc_command_led_set_override(true);
	zassert_equal(0, led_set_color(rgb_led, 0, ARRAY_SIZE(red), red));
	sleep_until_ms(base, 1100);
	expect_rgb(255, 0, 0);
	infuse_rpc_command_led_set_override(false);
	expect_rgb(0, 0, 0);
}

static void led_set_before(void *fixture)
{
	struct led_set_params off = {0};
	uint8_t white_off = 0;

	/* Cancel any running pattern and reset the LEDs */
	infuse_rpc_command_led_set_override(false);
	epoch_time_reset();
	run_led_set(UINT32_MAX, &off, 0);
	(void)led_set_color(rgb_led, 1, 1, &white_off);
}

ZTEST_SUITE(rpc_command_led_set, NULL, NULL, led_set_before, NULL, NULL);
