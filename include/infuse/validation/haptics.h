/**
 * @file
 * @brief Haptics validation
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 *
 * @details Validate haptic hardware. Checks that a haptic effect can be played.
 * Note: Does not validate that the effect can be felt
 */

#ifndef INFUSE_SDK_INCLUDE_INFUSE_VALIDATION_HAPTICS_H_
#define INFUSE_SDK_INCLUDE_INFUSE_VALIDATION_HAPTICS_H_

#include <zephyr/device.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup validation_haptics Haptics validation API
 * @ingroup infuse_validation
 * @{
 */

enum {
	/** Validate that the haptic driver powers up */
	VALIDATION_HAPTICS_POWER_UP = 0,
	/** Play a haptic effect */
	VALIDATION_HAPTICS_OUTPUT = BIT(0),
};

/**
 * @brief Validate the behaviour of a haptic driver
 *
 * @param dev Haptic driver
 * @param flags Validation tests to run
 *
 * @retval 0 On success
 * @retval -errno On failure
 */
int infuse_validation_haptics(const struct device *dev, uint8_t flags);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* INFUSE_SDK_INCLUDE_INFUSE_VALIDATION_HAPTICS_H_ */
