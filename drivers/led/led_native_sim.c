/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Emulated LED controller for native_sim. LED state changes are printed to the host stdout as
 * single machine-readable lines, so that external tooling can render the LEDs:
 *
 *     @LED <dev> <led> <red> <green> <blue>
 *
 * Where <dev> is the devicetree node name, <led> the LED index on the controller and the colour
 * components are 0-255, already scaled by the LED brightness.
 */

#define DT_DRV_COMPAT embeint_led_native_sim

#include <zephyr/device.h>
#include <zephyr/drivers/led.h>
#include <zephyr/dt-bindings/led/led.h>
#include <zephyr/arch/posix/posix_trace.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include <infuse/drivers/led/led_native_sim.h>

#define LED_NATIVE_SIM_MAX_COLORS 4

struct led_native_sim_led_state {
	uint8_t brightness;
	uint8_t color[LED_NATIVE_SIM_MAX_COLORS];
};

struct led_native_sim_config {
	const char *name;
	const struct led_info *leds;
	struct led_native_sim_led_state *state;
	uint8_t num_leds;
};

static void led_native_sim_output(const struct device *dev, int idx)
{
	const struct led_native_sim_config *config = dev->config;
	const struct led_info *info = &config->leds[idx];
	const struct led_native_sim_led_state *state = &config->state[idx];
	uint32_t rgb[3] = {0};

	for (int i = 0; i < info->num_colors; i++) {
		uint32_t value = state->color[i];

		switch (info->color_mapping[i]) {
		case LED_COLOR_ID_WHITE:
			rgb[0] += value;
			rgb[1] += value;
			rgb[2] += value;
			break;
		case LED_COLOR_ID_RED:
			rgb[0] += value;
			break;
		case LED_COLOR_ID_GREEN:
			rgb[1] += value;
			break;
		case LED_COLOR_ID_BLUE:
			rgb[2] += value;
			break;
		case LED_COLOR_ID_AMBER:
			rgb[0] += value;
			rgb[1] += (value * 191) / 255;
			break;
		case LED_COLOR_ID_VIOLET:
			rgb[0] += (value * 143) / 255;
			rgb[2] += value;
			break;
		case LED_COLOR_ID_YELLOW:
			rgb[0] += value;
			rgb[1] += value;
			break;
		default:
			/* Not visible */
			break;
		}
	}
	for (int i = 0; i < ARRAY_SIZE(rgb); i++) {
		rgb[i] = (MIN(rgb[i], 255) * state->brightness) / LED_BRIGHTNESS_MAX;
	}

	/* Single host call per line, so lines from different LEDs cannot interleave */
	posix_print_trace("@LED %s %u %u %u %u\n", config->name, info->index, rgb[0], rgb[1],
			  rgb[2]);
}

static int led_native_sim_find(const struct device *dev, uint32_t led)
{
	const struct led_native_sim_config *config = dev->config;

	for (int i = 0; i < config->num_leds; i++) {
		if (config->leds[i].index == led) {
			return i;
		}
	}
	return -EINVAL;
}

int led_native_sim_state_get(const struct device *dev, uint32_t led, uint8_t *brightness,
			     uint8_t *color, uint8_t num_colors)
{
	const struct led_native_sim_config *config = dev->config;
	int idx = led_native_sim_find(dev, led);

	if (idx < 0) {
		return idx;
	}
	if ((color != NULL) && (num_colors != config->leds[idx].num_colors)) {
		return -EINVAL;
	}
	if (brightness != NULL) {
		*brightness = config->state[idx].brightness;
	}
	if (color != NULL) {
		memcpy(color, config->state[idx].color, num_colors);
	}
	return 0;
}

static int led_native_sim_get_info(const struct device *dev, uint32_t led,
				   const struct led_info **info)
{
	const struct led_native_sim_config *config = dev->config;
	int idx = led_native_sim_find(dev, led);

	if (idx < 0) {
		return idx;
	}
	*info = &config->leds[idx];
	return 0;
}

static int led_native_sim_set_brightness(const struct device *dev, uint32_t led, uint8_t value)
{
	const struct led_native_sim_config *config = dev->config;
	int idx = led_native_sim_find(dev, led);

	if (idx < 0) {
		return idx;
	}
	config->state[idx].brightness = value;
	led_native_sim_output(dev, idx);
	return 0;
}

static int led_native_sim_set_color(const struct device *dev, uint32_t led, uint8_t num_colors,
				    const uint8_t *color)
{
	const struct led_native_sim_config *config = dev->config;
	int idx = led_native_sim_find(dev, led);

	if (idx < 0) {
		return idx;
	}
	if (num_colors != config->leds[idx].num_colors) {
		return -EINVAL;
	}
	memcpy(config->state[idx].color, color, num_colors);
	led_native_sim_output(dev, idx);
	return 0;
}

static int led_native_sim_init(const struct device *dev)
{
	const struct led_native_sim_config *config = dev->config;

	for (int i = 0; i < config->num_leds; i++) {
		if (config->leds[i].num_colors == 1) {
			/* Single colour LEDs are controlled through the brightness (including
			 * led_on/led_off), so the colour channel is fully on and the LED is off.
			 */
			config->state[i].color[0] = UINT8_MAX;
			config->state[i].brightness = 0;
		} else {
			/* Brightness defaults to maximum so that colours are visible without an
			 * explicit brightness call, all colour channels default to off.
			 */
			config->state[i].brightness = LED_BRIGHTNESS_MAX;
		}
		led_native_sim_output(dev, i);
	}
	return 0;
}

static DEVICE_API(led, led_native_sim_api) = {
	.get_info = led_native_sim_get_info,
	.set_brightness = led_native_sim_set_brightness,
	.set_color = led_native_sim_set_color,
};

#define COLOR_MAPPING(led_node_id)                                                                 \
	BUILD_ASSERT(DT_PROP_LEN(led_node_id, color_mapping) <= LED_NATIVE_SIM_MAX_COLORS,         \
		     "Too many colours for LED");                                                  \
	static const uint8_t color_mapping_##led_node_id[] = DT_PROP(led_node_id, color_mapping);

#define LED_INFO(led_node_id)                                                                      \
	{                                                                                          \
		.label = DT_PROP_OR(led_node_id, label, NULL),                                     \
		.index = DT_PROP(led_node_id, index),                                              \
		.num_colors = DT_PROP_LEN(led_node_id, color_mapping),                             \
		.color_mapping = color_mapping_##led_node_id,                                      \
	},

#define LED_NATIVE_SIM_DEFINE(inst)                                                                \
	DT_INST_FOREACH_CHILD(inst, COLOR_MAPPING)                                                 \
	static const struct led_info leds_##inst[] = {DT_INST_FOREACH_CHILD(inst, LED_INFO)};      \
	static struct led_native_sim_led_state state_##inst[ARRAY_SIZE(leds_##inst)];              \
	static const struct led_native_sim_config config_##inst = {                                \
		.name = DT_NODE_FULL_NAME(DT_DRV_INST(inst)),                                      \
		.leds = leds_##inst,                                                               \
		.state = state_##inst,                                                             \
		.num_leds = ARRAY_SIZE(leds_##inst),                                               \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, led_native_sim_init, NULL, NULL, &config_##inst, POST_KERNEL,  \
			      CONFIG_LED_INIT_PRIORITY, &led_native_sim_api);

DT_INST_FOREACH_STATUS_OKAY(LED_NATIVE_SIM_DEFINE)
