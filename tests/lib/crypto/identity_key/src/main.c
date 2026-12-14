/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <errno.h>
#include <string.h>

#include <zephyr/ztest.h>

#include <psa/crypto.h>

#include <infuse/crypto/identity_key.h>

static const char message[] = "infuse-iot identity key";

static void message_hash(uint8_t hash[IDENTITY_KEY_HASH_SIZE])
{
	size_t olen;

	zassert_equal(PSA_SUCCESS, psa_hash_compute(PSA_ALG_SHA_256, message, sizeof(message), hash,
						    IDENTITY_KEY_HASH_SIZE, &olen));
}

static psa_status_t verify(const uint8_t public_key[IDENTITY_KEY_PUBLIC_KEY_SIZE],
			   const uint8_t hash[IDENTITY_KEY_HASH_SIZE],
			   const uint8_t signature[IDENTITY_KEY_SIGNATURE_SIZE])
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_status_t status;
	psa_key_id_t key;

	psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
	psa_set_key_bits(&attr, 256);
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_HASH);
	psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
	zassert_equal(PSA_SUCCESS,
		      psa_import_key(&attr, public_key, IDENTITY_KEY_PUBLIC_KEY_SIZE, &key));
	status = psa_verify_hash(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256), hash, IDENTITY_KEY_HASH_SIZE,
				 signature, IDENTITY_KEY_SIGNATURE_SIZE);
	(void)psa_destroy_key(key);
	return status;
}

static void identity_public_key(uint8_t public_key[IDENTITY_KEY_PUBLIC_KEY_SIZE])
{
	int rc = identity_key_public_key(public_key);

	if (rc == -ENOENT) {
		ztest_test_skip();
	}
	zassert_equal(0, rc, "Unexpected rc %d", rc);
}

ZTEST(identity_key, test_public_key)
{
	uint8_t public_key[2][IDENTITY_KEY_PUBLIC_KEY_SIZE];

	/* Identity key is stable */
	identity_public_key(public_key[0]);
	identity_public_key(public_key[1]);
	zassert_equal(0x04, public_key[0][0]);
	zassert_mem_equal(public_key[0], public_key[1], IDENTITY_KEY_PUBLIC_KEY_SIZE);

	TC_PRINT("Identity key: ");
	for (int i = 0; i < IDENTITY_KEY_PUBLIC_KEY_SIZE; i++) {
		TC_PRINT("%02x", public_key[0][i]);
	}
	TC_PRINT("\n");
}

ZTEST(identity_key, test_sign)
{
	uint8_t signature[2][IDENTITY_KEY_SIGNATURE_SIZE];
	uint8_t public_key[IDENTITY_KEY_PUBLIC_KEY_SIZE];
	uint8_t hash[IDENTITY_KEY_HASH_SIZE];

	identity_public_key(public_key);
	message_hash(hash);

	/* ECDSA signatures are randomised, both must verify */
	zassert_equal(0, identity_key_sign_hash(hash, signature[0]));
	zassert_equal(0, identity_key_sign_hash(hash, signature[1]));
	zassert_true(memcmp(signature[0], signature[1], IDENTITY_KEY_SIGNATURE_SIZE) != 0);
	zassert_equal(PSA_SUCCESS, verify(public_key, hash, signature[0]));
	zassert_equal(PSA_SUCCESS, verify(public_key, hash, signature[1]));

	/* Signature does not verify against a different hash */
	hash[0] ^= 0x01;
	zassert_equal(PSA_ERROR_INVALID_SIGNATURE, verify(public_key, hash, signature[0]));
}

static void *suite_setup(void)
{
	zassert_equal(PSA_SUCCESS, psa_crypto_init());
	return NULL;
}

ZTEST_SUITE(identity_key, NULL, suite_setup, NULL, NULL, NULL);
