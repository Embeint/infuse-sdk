/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 *
 * The Hardware Unique Key is derived from the derived hardware unique key (DHUK) of the STM32U5
 * SAES peripheral, by encrypting two fixed blocks with it (AES-256-ECB). The DHUK is unique to
 * each device and cannot be read by the CPU, but any code running on the device can use it.
 *
 * The DHUK also depends on the TrustZone security state and privilege level, so the HUK changes
 * if the application is moved to a different security state.
 */

/* Must be first, declares memset_s() */
#include <infuse/util/memset_s.h>

#include <errno.h>
#include <string.h>

#include <zephyr/sys/util.h>

#include <infuse/crypto/hardware_unique_key.h>
#include <infuse/crypto/stm32_saes.h>
#include <psa/crypto.h>

/* Derivation label, followed by a block counter byte */
#define DERIVATION_LABEL "infuse-huk-dhuk"
#define HUK_BITS         256

static psa_key_id_t huk_key_id;

BUILD_ASSERT(sizeof(DERIVATION_LABEL) == STM32_SAES_BLOCK_SIZE);
BUILD_ASSERT((HUK_BITS / 8) == (2 * STM32_SAES_BLOCK_SIZE));

int hardware_unique_key_init(void)
{
	psa_key_attributes_t key_attributes = PSA_KEY_ATTRIBUTES_INIT;
	uint8_t input[2 * STM32_SAES_BLOCK_SIZE];
	uint8_t key[HUK_BITS / 8];
	psa_status_t status;
	int rc;

	/* Infuse HUK PSA attributes */
	psa_set_key_usage_flags(&key_attributes, PSA_KEY_USAGE_DERIVE);
	psa_set_key_lifetime(&key_attributes, PSA_KEY_LIFETIME_VOLATILE);
	psa_set_key_algorithm(&key_attributes, PSA_ALG_HKDF(PSA_ALG_SHA_256));
	psa_set_key_type(&key_attributes, PSA_KEY_TYPE_DERIVE);
	psa_set_key_bits(&key_attributes, HUK_BITS);

	/* Label with the block counter replacing the NULL terminator */
	memcpy(input, DERIVATION_LABEL, STM32_SAES_BLOCK_SIZE);
	memcpy(input + STM32_SAES_BLOCK_SIZE, DERIVATION_LABEL, STM32_SAES_BLOCK_SIZE);
	input[STM32_SAES_BLOCK_SIZE - 1] = 0;
	input[(2 * STM32_SAES_BLOCK_SIZE) - 1] = 1;

	rc = stm32_saes_dhuk_encrypt(input, key, sizeof(input));
	if (rc == 0) {
		status = psa_import_key(&key_attributes, key, sizeof(key), &huk_key_id);
		rc = status == PSA_SUCCESS ? 0 : -EINVAL;
	}

	/* Remove key material from RAM, including any partial derivation */
	memset_s(key, sizeof(key), 0x00, sizeof(key));
	return rc;
}

psa_key_id_t hardware_unique_key_id(void)
{
	return huk_key_id;
}
