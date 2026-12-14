/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 *
 * The application attestation key is generated in the factory and stored in the immutable
 * Secure Engine OTP of Secure Vault High devices. Its public key is certified by the device
 * (MCU) certificate, which chains to the Silicon Labs factory certificates.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/sys/util.h>

#include <em_device.h>
#include <sl_se_manager.h>
#include <sl_se_manager_internal_keys.h>
#include <sl_se_manager_signature.h>
#include <sl_se_manager_util.h>

#include <infuse/crypto/identity_key.h>

#if (_SILICON_LABS_SECURITY_FEATURE == _SILICON_LABS_SECURITY_FEATURE_VAULT)

int identity_key_public_key(uint8_t public_key[IDENTITY_KEY_PUBLIC_KEY_SIZE])
{
	sl_se_command_context_t cmd_ctx;
	/* SE buffers must be word aligned */
	uint32_t key[(IDENTITY_KEY_PUBLIC_KEY_SIZE - 1) / sizeof(uint32_t)];
	sl_status_t status;

	if ((sl_se_init() != SL_STATUS_OK) ||
	    (sl_se_init_command_context(&cmd_ctx) != SL_STATUS_OK)) {
		return -EIO;
	}
	status =
		sl_se_read_pubkey(&cmd_ctx, SL_SE_KEY_TYPE_IMMUTABLE_ATTESTATION, key, sizeof(key));
	(void)sl_se_deinit_command_context(&cmd_ctx);
	if (status != SL_STATUS_OK) {
		return -EIO;
	}

	public_key[0] = 0x04;
	memcpy(public_key + 1, key, sizeof(key));
	return 0;
}

int identity_key_sign_hash(const uint8_t hash[IDENTITY_KEY_HASH_SIZE],
			   uint8_t signature[IDENTITY_KEY_SIGNATURE_SIZE])
{
	const sl_se_key_descriptor_t key = SL_SE_APPLICATION_ATTESTATION_KEY;
	sl_se_command_context_t cmd_ctx;
	/* SE buffers must be word aligned */
	uint32_t digest[IDENTITY_KEY_HASH_SIZE / sizeof(uint32_t)];
	uint32_t sig[IDENTITY_KEY_SIGNATURE_SIZE / sizeof(uint32_t)];
	sl_status_t status;

	if ((sl_se_init() != SL_STATUS_OK) ||
	    (sl_se_init_command_context(&cmd_ctx) != SL_STATUS_OK)) {
		return -EIO;
	}
	memcpy(digest, hash, sizeof(digest));
	status = sl_se_ecc_sign(&cmd_ctx, &key, SL_SE_HASH_SHA256, true, (const uint8_t *)digest,
				sizeof(digest), (uint8_t *)sig, sizeof(sig));
	(void)sl_se_deinit_command_context(&cmd_ctx);
	if (status != SL_STATUS_OK) {
		return -EIO;
	}

	memcpy(signature, sig, sizeof(sig));
	return 0;
}

#else

/* Only Secure Vault High devices have an application attestation key */

int identity_key_public_key(uint8_t public_key[IDENTITY_KEY_PUBLIC_KEY_SIZE])
{
	ARG_UNUSED(public_key);
	return -ENOENT;
}

int identity_key_sign_hash(const uint8_t hash[IDENTITY_KEY_HASH_SIZE],
			   uint8_t signature[IDENTITY_KEY_SIGNATURE_SIZE])
{
	ARG_UNUSED(hash);
	ARG_UNUSED(signature);
	return -ENOENT;
}

#endif /* _SILICON_LABS_SECURITY_FEATURE == _SILICON_LABS_SECURITY_FEATURE_VAULT */
