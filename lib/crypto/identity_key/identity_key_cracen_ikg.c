/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <zephyr/toolchain.h>

#include <infuse/crypto/cracen_ikg.h>
#include <infuse/crypto/identity_key.h>

BUILD_ASSERT(IDENTITY_KEY_PUBLIC_KEY_SIZE == CRACEN_IKG_PUBLIC_KEY_SIZE);
BUILD_ASSERT(IDENTITY_KEY_HASH_SIZE == CRACEN_IKG_HASH_SIZE);
BUILD_ASSERT(IDENTITY_KEY_SIGNATURE_SIZE == CRACEN_IKG_SIGNATURE_SIZE);

int identity_key_public_key(uint8_t public_key[IDENTITY_KEY_PUBLIC_KEY_SIZE])
{
	return cracen_ikg_identity_public_key(public_key);
}

int identity_key_sign_hash(const uint8_t hash[IDENTITY_KEY_HASH_SIZE],
			   uint8_t signature[IDENTITY_KEY_SIGNATURE_SIZE])
{
	return cracen_ikg_identity_sign_hash(hash, signature);
}
