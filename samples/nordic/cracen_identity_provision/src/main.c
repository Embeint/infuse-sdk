/**
 * @file
 * @brief CRACEN IKG identity provisioning image
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 *
 * Provisions the CRACEN IKG seed if it does not exist, then publishes the IKG identity
 * public key at the start of RAM for the provisioning host to read over SWD. The image then
 * waits for the host to write a challenge, which it signs with the IKG identity key to prove
 * possession of the private key.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/util.h>

#include <ocrypto_sha256.h>

#include <infuse/crypto/cracen_ikg.h>

#define RESULT_MAGIC  0x4B474B49 /* "IKGK" */
#define REQUEST_MAGIC 0x51474B49 /* "IKGQ" */
#define DONE_MAGIC    0x44474B49 /* "IKGD" */

/* Domain separation, so the signature cannot be valid in any other context */
#define SIGN_PREFIX "infuse-ikg-provision-v1"

struct ikg_identity_result {
	/* Written last by the device, once the identity fields are valid */
	uint32_t magic;
	/* Result of cracen_ikg_seed_init() (1 = newly generated) */
	int32_t seed;
	/* Result of cracen_ikg_identity_public_key() */
	int32_t status;
	/* Uncompressed secp256r1 public key */
	uint8_t public_key[CRACEN_IKG_PUBLIC_KEY_SIZE];
	uint8_t reserved[3];
	/* hwinfo_get_device_id(), zero padded (as used by security_state) */
	uint8_t hardware_id[16];
	/* Written last by the host, once the challenge is valid */
	uint32_t request;
	/* Challenge from the cloud */
	uint8_t challenge[16];
	/* Result of cracen_ikg_identity_sign_hash() */
	int32_t sign_status;
	/* ECDSA signature (r || s) of SHA-256(SIGN_PREFIX || hardware_id || challenge) */
	uint8_t signature[CRACEN_IKG_SIGNATURE_SIZE];
	/* Written last by the device, once the signature is valid */
	uint32_t done;
} __packed;

/* Offsets written by read_identity.py */
BUILD_ASSERT(offsetof(struct ikg_identity_result, request) == 96);
BUILD_ASSERT(offsetof(struct ikg_identity_result, challenge) == 100);
BUILD_ASSERT(sizeof(struct ikg_identity_result) == 188);

static struct ikg_identity_result result Z_GENERIC_SECTION(.ikg_identity_result);

static void sign_challenge(void)
{
	uint8_t message[sizeof(SIGN_PREFIX) - 1 + sizeof(result.hardware_id) +
			sizeof(result.challenge)];
	uint8_t hash[CRACEN_IKG_HASH_SIZE];
	uint8_t *p = message;

	/* Wait for the host to write the challenge */
	while (*(volatile uint32_t *)&result.request != REQUEST_MAGIC) {
		k_msleep(10);
	}
	barrier_dsync_fence_full();

	memcpy(p, SIGN_PREFIX, sizeof(SIGN_PREFIX) - 1);
	p += sizeof(SIGN_PREFIX) - 1;
	memcpy(p, result.hardware_id, sizeof(result.hardware_id));
	p += sizeof(result.hardware_id);
	memcpy(p, result.challenge, sizeof(result.challenge));

	ocrypto_sha256(hash, message, sizeof(message));
	result.sign_status = cracen_ikg_identity_sign_hash(hash, result.signature);

	barrier_dsync_fence_full();
	result.done = DONE_MAGIC;
}

int main(void)
{
	memset(&result, 0x00, sizeof(result));

	(void)hwinfo_get_device_id(result.hardware_id, sizeof(result.hardware_id));
	result.seed = cracen_ikg_seed_init();
	if (result.seed >= 0) {
		result.status = cracen_ikg_identity_public_key(result.public_key);
	} else {
		result.status = result.seed;
	}

	barrier_dsync_fence_full();
	result.magic = RESULT_MAGIC;

	if (result.status == 0) {
		sign_challenge();
	}
	return 0;
}
