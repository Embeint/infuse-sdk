/**
 * @file
 * @brief led_set RPC application hooks
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#ifndef INFUSE_SDK_INCLUDE_INFUSE_RPC_COMMANDS_LED_SET_H_
#define INFUSE_SDK_INCLUDE_INFUSE_RPC_COMMANDS_LED_SET_H_

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @addtogroup rpc_commands_apis
 * @{
 */

/**
 * @brief Temporarily take control of the LEDs from the `led_set` RPC
 *
 * While overridden, `led_set` requests are still accepted and their patterns continue to be
 * tracked, but the LEDs are not written. Ending the override immediately applies the current
 * state of the most recent pattern, if one has been requested.
 *
 * @param override True to stop `led_set` from writing the LEDs, false to restore it
 */
void infuse_rpc_command_led_set_override(bool override);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* INFUSE_SDK_INCLUDE_INFUSE_RPC_COMMANDS_LED_SET_H_ */
