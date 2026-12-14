/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <string.h>

#include <zephyr/ztest.h>

#include <psa/crypto.h>

#include <infuse/crypto/cracen_ikg.h>

static const char message[] = "infuse-iot cracen ikg";

static void message_hash(uint8_t hash[CRACEN_IKG_HASH_SIZE])
{
	size_t olen;

	zassert_equal(PSA_SUCCESS, psa_hash_compute(PSA_ALG_SHA_256, message, sizeof(message), hash,
						    CRACEN_IKG_HASH_SIZE, &olen));
}

static psa_status_t verify(const uint8_t public_key[CRACEN_IKG_PUBLIC_KEY_SIZE],
			   const uint8_t hash[CRACEN_IKG_HASH_SIZE],
			   const uint8_t signature[CRACEN_IKG_SIGNATURE_SIZE])
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t key;
	psa_status_t status;

	psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
	psa_set_key_bits(&attr, 256);
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_HASH);
	psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
	zassert_equal(PSA_SUCCESS,
		      psa_import_key(&attr, public_key, CRACEN_IKG_PUBLIC_KEY_SIZE, &key));
	status = psa_verify_hash(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256), hash, CRACEN_IKG_HASH_SIZE,
				 signature, CRACEN_IKG_SIGNATURE_SIZE);
	(void)psa_destroy_key(key);
	return status;
}

ZTEST(cracen_ikg, test_public_key)
{
	uint8_t public_key[2][CRACEN_IKG_PUBLIC_KEY_SIZE];

	zassert_true(cracen_ikg_seed_init() >= 0);

	/* Identity key is stable */
	zassert_equal(0, cracen_ikg_identity_public_key(public_key[0]));
	zassert_equal(0, cracen_ikg_identity_public_key(public_key[1]));
	zassert_equal(0x04, public_key[0][0]);
	zassert_mem_equal(public_key[0], public_key[1], CRACEN_IKG_PUBLIC_KEY_SIZE);
}

ZTEST(cracen_ikg, test_sign)
{
	uint8_t public_key[CRACEN_IKG_PUBLIC_KEY_SIZE];
	uint8_t signature[2][CRACEN_IKG_SIGNATURE_SIZE];
	uint8_t hash[CRACEN_IKG_HASH_SIZE];

	zassert_true(cracen_ikg_seed_init() >= 0);
	zassert_equal(0, cracen_ikg_identity_public_key(public_key));
	message_hash(hash);

	/* ECDSA signatures are randomised, both must verify */
	zassert_equal(0, cracen_ikg_identity_sign_hash(hash, signature[0]));
	zassert_equal(0, cracen_ikg_identity_sign_hash(hash, signature[1]));
	zassert_true(memcmp(signature[0], signature[1], CRACEN_IKG_SIGNATURE_SIZE) != 0);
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

ZTEST_SUITE(cracen_ikg, NULL, suite_setup, NULL, NULL, NULL);
