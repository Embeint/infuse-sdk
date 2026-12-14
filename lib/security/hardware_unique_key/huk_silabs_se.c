/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 *
 * The Hardware Unique Key is derived from the TrustZone root key of the Silicon Labs Secure
 * Engine. The root key is a device generated AES-256 key that is immutable and never leaves
 * the Secure Engine. A 256 bit key is derived from it with the NIST SP 800-108 counter mode
 * KDF using AES-CMAC as the PRF.
 *
 * The root key is only usable from SE firmware 2.2.0 onwards on Series 2 devices.
 */

/* Must be first, declares memset_s() */
#include <infuse/util/memset_s.h>

#include <errno.h>
#include <string.h>

#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <sl_se_manager.h>
#include <sl_se_manager_cipher.h>
#include <sl_se_manager_internal_keys.h>
#include <sl_se_manager_util.h>

#include <infuse/crypto/hardware_unique_key.h>
#include <psa/crypto.h>

#define HUK_BITS  256
#define CMAC_SIZE 16

/* First SE firmware with TrustZone root key support, SLI_SE_FIRST_VERSION_WITH_SRK_SUPPORT */
#define SE_VERSION_ROOT_KEY 0x00020200
/* Upper byte of the SE version is the die ID */
#define SE_VERSION_MASK     0x00FFFFFF

/* SP 800-108 fixed input data: [i]_1 || Label || 0x00 || [L]_2 */
static const char kdf_label[] = "INFUSE_HUK";
#define KDF_INPUT_SIZE (1 + sizeof(kdf_label) + 2)

static psa_key_id_t huk_key_id;

static int huk_derive(uint8_t key[HUK_BITS / 8])
{
	const sl_se_key_descriptor_t root_key = SL_SE_TRUSTZONE_ROOT_KEY;
	sl_se_command_context_t cmd_ctx;
	/* SE buffers must be word aligned */
	uint32_t input[DIV_ROUND_UP(KDF_INPUT_SIZE, sizeof(uint32_t))] = {0};
	uint32_t output[CMAC_SIZE / sizeof(uint32_t)];
	uint8_t *in = (uint8_t *)input;
	uint32_t se_version;
	int rc = 0;

	/* Label includes the NULL terminator as the 0x00 separator */
	memcpy(in + 1, kdf_label, sizeof(kdf_label));
	sys_put_be16(HUK_BITS, in + 1 + sizeof(kdf_label));

	if ((sl_se_init() != SL_STATUS_OK) ||
	    (sl_se_init_command_context(&cmd_ctx) != SL_STATUS_OK)) {
		return -EIO;
	}
	if (sl_se_get_se_version(&cmd_ctx, &se_version) != SL_STATUS_OK) {
		rc = -EIO;
		goto cleanup;
	}
	if ((se_version & SE_VERSION_MASK) < SE_VERSION_ROOT_KEY) {
		rc = -ENOTSUP;
		goto cleanup;
	}
	for (int i = 0; i < (HUK_BITS / 8) / CMAC_SIZE; i++) {
		in[0] = i + 1;
		if (sl_se_cmac(&cmd_ctx, &root_key, in, KDF_INPUT_SIZE, (uint8_t *)output) !=
		    SL_STATUS_OK) {
			rc = -EIO;
			break;
		}
		memcpy(key + (CMAC_SIZE * i), output, CMAC_SIZE);
	}
cleanup:
	(void)sl_se_deinit_command_context(&cmd_ctx);
	memset_s(output, sizeof(output), 0x00, sizeof(output));
	return rc;
}

int hardware_unique_key_init(void)
{
	psa_key_attributes_t key_attributes = PSA_KEY_ATTRIBUTES_INIT;
	uint8_t key[HUK_BITS / 8];
	psa_status_t status;
	int rc;

	/* Infuse HUK PSA attributes */
	psa_set_key_usage_flags(&key_attributes, PSA_KEY_USAGE_DERIVE);
	psa_set_key_lifetime(&key_attributes, PSA_KEY_LIFETIME_VOLATILE);
	psa_set_key_algorithm(&key_attributes, PSA_ALG_HKDF(PSA_ALG_SHA_256));
	psa_set_key_type(&key_attributes, PSA_KEY_TYPE_DERIVE);
	psa_set_key_bits(&key_attributes, HUK_BITS);

	rc = huk_derive(key);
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
