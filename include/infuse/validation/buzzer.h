/**
 * @file
 * @brief Buzzer validation
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 *
 * @details Validate buzzer hardware. Checks that tones can be played.
 * Note: Does not validate that the tones are audible
 */

#ifndef INFUSE_SDK_INCLUDE_INFUSE_VALIDATION_BUZZER_H_
#define INFUSE_SDK_INCLUDE_INFUSE_VALIDATION_BUZZER_H_

#include <zephyr/device.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup validation_buzzer Buzzer validation API
 * @ingroup infuse_validation
 * @{
 */

enum {
	/** Validate that the buzzer powers up */
	VALIDATION_BUZZER_POWER_UP = 0,
	/** Play the default tone followed by a frequency sweep */
	VALIDATION_BUZZER_TONES = BIT(0),
};

/**
 * @brief Validate the behaviour of a buzzer
 *
 * @param dev Buzzer
 * @param flags Validation tests to run
 *
 * @retval 0 On success
 * @retval -errno On failure
 */
int infuse_validation_buzzer(const struct device *dev, uint8_t flags);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* INFUSE_SDK_INCLUDE_INFUSE_VALIDATION_BUZZER_H_ */
