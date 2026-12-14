/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 *
 * The STM32U5 has no hardware isolated asymmetric key. Instead the identity private key is
 * derived on each use from the derived hardware unique key (DHUK) of the SAES peripheral, which
 * is unique to each device and cannot be read by the CPU. The private key only exists in RAM
 * while it is in use, but any code running on the device can derive it.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/sys/util.h>

#include <psa/crypto.h>
#include <mbedtls/platform_util.h>

#include <infuse/crypto/identity_key.h>

#ifdef CONFIG_CRYPTO_STM32_SAES_DHUK

#include <infuse/crypto/stm32_saes.h>

/* Derivation label, followed by a block counter byte */
#define DERIVATION_LABEL    "infuse-identity"
/* Rejection sampling attempts, each fails with a probability of ~2^-32 */
#define DERIVATION_ATTEMPTS 4

BUILD_ASSERT(sizeof(DERIVATION_LABEL) == STM32_SAES_BLOCK_SIZE);

static int identity_key_load(psa_key_id_t *key_id)
{
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	uint8_t input[2 * STM32_SAES_BLOCK_SIZE];
	uint8_t private_key[32];
	psa_status_t status;
	int rc = 0;

	if (psa_crypto_init() != PSA_SUCCESS) {
		return -EIO;
	}

	psa_set_key_type(&attributes, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
	psa_set_key_bits(&attributes, 256);
	psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_HASH);
	psa_set_key_algorithm(&attributes, PSA_ALG_ECDSA(PSA_ALG_SHA_256));

	memcpy(input, DERIVATION_LABEL, STM32_SAES_BLOCK_SIZE);
	memcpy(input + STM32_SAES_BLOCK_SIZE, DERIVATION_LABEL, STM32_SAES_BLOCK_SIZE);

	/* Rejection sampling: derive the next candidate if the previous one is not a valid
	 * private key (zero, or not less than the curve order).
	 */
	status = PSA_ERROR_INVALID_ARGUMENT;
	for (int attempt = 0;
	     (rc == 0) && (status == PSA_ERROR_INVALID_ARGUMENT) && (attempt < DERIVATION_ATTEMPTS);
	     attempt++) {
		input[STM32_SAES_BLOCK_SIZE - 1] = 2 * attempt;
		input[(2 * STM32_SAES_BLOCK_SIZE) - 1] = (2 * attempt) + 1;

		rc = stm32_saes_dhuk_encrypt(input, private_key, sizeof(input));
		if (rc == 0) {
			status = psa_import_key(&attributes, private_key, sizeof(private_key),
						key_id);
		}
	}
	mbedtls_platform_zeroize(private_key, sizeof(private_key));

	if ((rc == 0) && (status != PSA_SUCCESS)) {
		rc = -EIO;
	}
	return rc;
}

int identity_key_public_key(uint8_t public_key[IDENTITY_KEY_PUBLIC_KEY_SIZE])
{
	psa_key_id_t key_id;
	psa_status_t status;
	size_t len;
	int rc;

	rc = identity_key_load(&key_id);
	if (rc < 0) {
		return rc;
	}
	status = psa_export_public_key(key_id, public_key, IDENTITY_KEY_PUBLIC_KEY_SIZE, &len);
	(void)psa_destroy_key(key_id);
	if ((status != PSA_SUCCESS) || (len != IDENTITY_KEY_PUBLIC_KEY_SIZE)) {
		return -EIO;
	}
	return 0;
}

int identity_key_sign_hash(const uint8_t hash[IDENTITY_KEY_HASH_SIZE],
			   uint8_t signature[IDENTITY_KEY_SIGNATURE_SIZE])
{
	psa_key_id_t key_id;
	psa_status_t status;
	size_t len;
	int rc;

	rc = identity_key_load(&key_id);
	if (rc < 0) {
		return rc;
	}
	status = psa_sign_hash(key_id, PSA_ALG_ECDSA(PSA_ALG_SHA_256), hash, IDENTITY_KEY_HASH_SIZE,
			       signature, IDENTITY_KEY_SIGNATURE_SIZE, &len);
	(void)psa_destroy_key(key_id);
	if ((status != PSA_SUCCESS) || (len != IDENTITY_KEY_SIGNATURE_SIZE)) {
		return -EIO;
	}
	return 0;
}

#else

/* Only STM32U5 devices with the SAES peripheral have a DHUK */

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

#endif /* CONFIG_CRYPTO_STM32_SAES_DHUK */
