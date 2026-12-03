/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef INFUSE_SDK_INCLUDE_INFUSE_DRIVERS_LED_LED_NATIVE_SIM_H_
#define INFUSE_SDK_INCLUDE_INFUSE_DRIVERS_LED_LED_NATIVE_SIM_H_

#include <stdint.h>

#include <zephyr/device.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Emulated native_sim LED controller
 * @defgroup led_native_sim_apis native_sim LED controller API
 * @ingroup infuse_drivers
 * @{
 */

/**
 * @brief Get the current state of an emulated LED
 *
 * Allows tests to validate the state applied through the LED API.
 *
 * @param dev `embeint,led-native-sim` LED controller
 * @param led LED index on the controller
 * @param brightness Output brightness of the LED (0 to 100), can be NULL
 * @param color Output colour channel values, in the LED colour mapping order, can be NULL
 * @param num_colors Number of colour channels in @a color
 *
 * @retval 0 On success
 * @retval -EINVAL Invalid LED index, or @a num_colors does not match the LED
 */
int led_native_sim_state_get(const struct device *dev, uint32_t led, uint8_t *brightness,
			     uint8_t *color, uint8_t num_colors);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* INFUSE_SDK_INCLUDE_INFUSE_DRIVERS_LED_LED_NATIVE_SIM_H_ */
