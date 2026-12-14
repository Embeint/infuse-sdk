/**
 * @file
 * @brief Hardware identity key API
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 *
 * An ECDSA secp256r1 key pair bound to the device hardware. Unless noted otherwise, the private
 * key is never accessible to the CPU. Backends select @kconfig{CONFIG_CRYPTO_IDENTITY_KEY}:
 *   - @kconfig{CONFIG_CRYPTO_CRACEN_IKG}: CRACEN IKG identity key (nRF54L)
 *   - @kconfig{CONFIG_CRYPTO_SILABS_SE_IDENTITY}: Secure Engine application attestation key
 *     (Silicon Labs Series 2, Secure Vault High)
 *   - @kconfig{CONFIG_CRYPTO_STM32_DHUK_IDENTITY}: Derived from the SAES DHUK (STM32U5). The
 *     private key is held in RAM while in use.
 */

#ifndef INFUSE_SDK_INCLUDE_INFUSE_CRYPTO_IDENTITY_KEY_H_
#define INFUSE_SDK_INCLUDE_INFUSE_CRYPTO_IDENTITY_KEY_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup identity_key_apis Hardware identity key APIs
 * @{
 */

/** Uncompressed SEC1 public key size (0x04 || X || Y) */
#define IDENTITY_KEY_PUBLIC_KEY_SIZE 65
/** SHA-256 hash size */
#define IDENTITY_KEY_HASH_SIZE       32
/** Raw ECDSA signature size (r || s) */
#define IDENTITY_KEY_SIGNATURE_SIZE  64

/**
 * @brief Get the identity public key
 *
 * @param public_key Output uncompressed SEC1 public key
 *
 * @retval 0 on success
 * @retval -ENOENT the device has no identity key
 * @retval -errno on other error
 */
int identity_key_public_key(uint8_t public_key[IDENTITY_KEY_PUBLIC_KEY_SIZE]);

/**
 * @brief Sign a SHA-256 hash with the identity key
 *
 * @param hash SHA-256 hash to sign
 * @param signature Output ECDSA signature (r || s, big endian)
 *
 * @retval 0 on success
 * @retval -ENOENT the device has no identity key
 * @retval -errno on other error
 */
int identity_key_sign_hash(const uint8_t hash[IDENTITY_KEY_HASH_SIZE],
			   uint8_t signature[IDENTITY_KEY_SIGNATURE_SIZE]);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* INFUSE_SDK_INCLUDE_INFUSE_CRYPTO_IDENTITY_KEY_H_ */
