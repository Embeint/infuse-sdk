/**
 * @file
 * @brief security_state RPC response definitions
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#ifndef INFUSE_SDK_INCLUDE_INFUSE_RPC_COMMANDS_SECURITY_STATE_H_
#define INFUSE_SDK_INCLUDE_INFUSE_RPC_COMMANDS_SECURITY_STATE_H_

#include <stdint.h>

#include <zephyr/toolchain.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @addtogroup rpc_commands_apis
 * @{
 */

enum {
	/** @ref security_state_response_hw_id_encrypted */
	CHALLENGE_RESPONSE_HARDWARE_ID = 0,
	/**
	 * @ref security_state_response_nordic_identity_compact or
	 * @ref security_state_response_nordic_identity_full
	 */
	CHALLENGE_RESPONSE_NORDIC_IDENTITY,
	/** @ref security_state_response_identity_ecdsa_p256 */
	CHALLENGE_RESPONSE_IDENTITY_ECDSA_P256,
};

/** Domain separation prefix of the @ref CHALLENGE_RESPONSE_IDENTITY_ECDSA_P256 message */
#define SECURITY_STATE_IDENTITY_SIGN_PREFIX "infuse-sec-state-identity-v1"

/** Domain separation prefix of the @ref CHALLENGE_RESPONSE_NORDIC_IDENTITY modem challenge */
#define SECURITY_STATE_NORDIC_IDENTITY_PREFIX "infuse-sec-state-nrf-attest-v1"

/** @ref security_state_response_nordic_identity_compact */
#define SECURITY_STATE_NORDIC_IDENTITY_FORMAT_COMPACT 0
/** @ref security_state_response_nordic_identity_full */
#define SECURITY_STATE_NORDIC_IDENTITY_FORMAT_FULL    1

/** @brief Hardware ID challenge response (plaintext) */
struct security_state_response_hw_id {
	/** Challenge bytes echoed from the request */
	uint8_t challenge[16];
	/** Hardware ID from hwinfo, zero padded */
	uint8_t hardware_id[16];
	/** Infuse-IoT device ID */
	uint64_t device_id;
} __packed;

/** @brief Hardware ID challenge response, encrypted with ChaCha20-Poly1305 */
struct security_state_response_hw_id_encrypted {
	/** Encryption nonce */
	uint8_t nonce[12];
	/** Encrypted payload */
	struct {
		/** Encrypted @ref security_state_response_hw_id */
		struct security_state_response_hw_id data;
		/** Authentication tag */
		uint8_t tag[16];
	} __packed ciphertext;
} __packed;

/**
 * @brief Hardware identity key challenge response (ECDSA secp256r1)
 *
 * Signature by a secp256r1 identity key pair that is held by the hardware and whose public
 * key was recorded when the device was provisioned (e.g. the CRACEN IKG identity key on the
 * nRF54L series). The signature is over the SHA-256 hash of:
 *   - @ref SECURITY_STATE_IDENTITY_SIGN_PREFIX (without the NULL terminator)
 *   - Response fields from `cloud_public_key` to `challenge_response_type` (69 bytes)
 *   - Challenge bytes from the request (16 bytes)
 *   - Hardware ID from hwinfo, zero padded (16 bytes)
 *   - Infuse-IoT device ID (8 bytes, little endian)
 *
 * The hardware ID is not transmitted, the verifier uses the value recorded when the
 * identity public key was provisioned.
 */
struct security_state_response_identity_ecdsa_p256 {
	/** ECDSA signature (r || s) */
	uint8_t signature[64];
} __packed;

/**
 * @brief nRF91 modem attestation challenge response, compact format
 *
 * The modem attestation token (`AT%ATTESTTOKEN`) is requested with a 16 byte challenge equal to
 * the first 16 bytes of the SHA-256 hash of:
 *   - @ref SECURITY_STATE_NORDIC_IDENTITY_PREFIX (without the NULL terminator)
 *   - Response fields from `cloud_public_key` to `challenge_response_type` (69 bytes)
 *   - Challenge bytes from the request (16 bytes)
 *   - Hardware ID from hwinfo, zero padded (16 bytes)
 *   - Infuse-IoT device ID (8 bytes, little endian)
 *
 * The compact format contains only the token fields that vary between tokens. The verifier
 * rebuilds the attestation message and COSE_Sign1 from the fixed token layout, using the
 * challenge it recomputes as the nonce. Used when the token matches the fixed layout and its
 * nonce is the challenge. A token with the fixed layout but a different nonce is not sent.
 */
struct security_state_response_nordic_identity_compact {
	/** @ref SECURITY_STATE_NORDIC_IDENTITY_FORMAT_COMPACT */
	uint8_t format;
	/** Device UUID (attestation message item 1) */
	uint8_t device_uuid[16];
	/** Device type (attestation message item 2) */
	uint8_t device_type;
	/** Modem firmware UUID (attestation message item 3) */
	uint8_t modem_fw_uuid[16];
	/** COSE_Sign1 ES256 signature (r || s) */
	uint8_t signature[64];
} __packed;

/**
 * @brief nRF91 modem attestation challenge response, full format
 *
 * Challenge as for @ref security_state_response_nordic_identity_compact. Used when the token
 * does not match the fixed layout of the compact format.
 */
struct security_state_response_nordic_identity_full {
	/** @ref SECURITY_STATE_NORDIC_IDENTITY_FORMAT_FULL */
	uint8_t format;
	/** Length of the attestation message */
	uint8_t attestation_len;
	/** Attestation message (CBOR), followed by the COSE_Sign1 */
	uint8_t data[];
} __packed;

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* INFUSE_SDK_INCLUDE_INFUSE_RPC_COMMANDS_SECURITY_STATE_H_ */
