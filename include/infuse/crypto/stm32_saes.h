/**
 * @file
 * @brief STM32 SAES derived hardware unique key (DHUK) API
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 *
 * The DHUK of the SAES peripheral is unique to each device and cannot be read by the CPU, but any
 * code running on the device can use it. It depends on the TrustZone security state and privilege
 * level, so results change if the application is moved to a different security state.
 */

#ifndef INFUSE_SDK_INCLUDE_INFUSE_CRYPTO_STM32_SAES_H_
#define INFUSE_SDK_INCLUDE_INFUSE_CRYPTO_STM32_SAES_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief STM32 SAES APIs
 * @defgroup stm32_saes_apis STM32 SAES APIs
 * @ingroup infuse_security_crypto
 * @{
 */

/** SAES block size */
#define STM32_SAES_BLOCK_SIZE 16

/**
 * @brief AES-256-ECB encrypt with the SAES derived hardware unique key (DHUK)
 *
 * Powers the SAES peripheral for the duration of the call, and clears the loaded key and data
 * before returning.
 *
 * @param input Plaintext, a multiple of the block size
 * @param output Ciphertext, same length as @p input
 * @param len Length of @p input and @p output
 *
 * @retval 0 On success
 * @retval -EINVAL If @p len is not a multiple of the block size
 * @retval -ETIMEDOUT If the peripheral did not respond
 * @retval -EIO If SAES failed to fetch a random number when leaving reset
 */
int stm32_saes_dhuk_encrypt(const uint8_t *input, uint8_t *output, size_t len);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* INFUSE_SDK_INCLUDE_INFUSE_CRYPTO_STM32_SAES_H_ */
