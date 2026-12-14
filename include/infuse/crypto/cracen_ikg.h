/**
 * @file
 * @brief Nordic CRACEN Isolated Key Generator (IKG) API
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#ifndef INFUSE_SDK_INCLUDE_INFUSE_CRYPTO_CRACEN_IKG_H_
#define INFUSE_SDK_INCLUDE_INFUSE_CRYPTO_CRACEN_IKG_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief CRACEN IKG APIs
 * @defgroup cracen_ikg_apis CRACEN IKG APIs
 * @ingroup infuse_security_crypto
 * @{
 */

/** First KMU slot of the 384 bit IKG seed (matches nRF Connect SDK) */
#define CRACEN_IKG_SEED_KMU_SLOT  183
/** Number of KMU slots used by the IKG seed */
#define CRACEN_IKG_SEED_KMU_SLOTS 3

/** Size of an uncompressed secp256r1 public key */
#define CRACEN_IKG_PUBLIC_KEY_SIZE 65
/** Size of the SHA-256 hash signed by the identity key */
#define CRACEN_IKG_HASH_SIZE       32
/** Size of a raw secp256r1 ECDSA signature (r || s) */
#define CRACEN_IKG_SIGNATURE_SIZE  64

/**
 * @brief Ensure the IKG seed exists in the KMU
 *
 * If the seed slots are empty, a random seed is generated and provisioned with the
 * LOCKED revocation policy, using the same slots and metadata as the nRF Connect SDK.
 * The seed can then only be removed by an ERASEALL (e.g. `nrfutil device recover`).
 *
 * @retval 0 Seed was already present
 * @retval 1 Seed was generated and provisioned
 * @retval -EIO Seed slots are partially provisioned (device must be recovered)
 * @retval -errno Other error code on failure
 */
int cracen_ikg_seed_init(void);

/**
 * @brief Get the public key of the IKG identity key
 *
 * The identity key is a secp256r1 key pair derived by the IKG from the seed in the KMU.
 * The private key is never accessible to the CPU.
 *
 * @param public_key Output buffer for the uncompressed public key (0x04 || X || Y)
 *
 * @retval 0 on success
 * @retval -ENOENT IKG seed has not been provisioned
 * @retval -EIO on hardware failure
 */
int cracen_ikg_identity_public_key(uint8_t public_key[CRACEN_IKG_PUBLIC_KEY_SIZE]);

/**
 * @brief Sign a SHA-256 hash with the IKG identity key
 *
 * @param hash SHA-256 hash of the message to sign
 * @param signature Output buffer for the raw ECDSA signature (r || s)
 *
 * @retval 0 on success
 * @retval -ENOENT IKG seed has not been provisioned
 * @retval -EIO on hardware failure
 */
int cracen_ikg_identity_sign_hash(const uint8_t hash[CRACEN_IKG_HASH_SIZE],
				  uint8_t signature[CRACEN_IKG_SIGNATURE_SIZE]);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* INFUSE_SDK_INCLUDE_INFUSE_CRYPTO_CRACEN_IKG_H_ */
