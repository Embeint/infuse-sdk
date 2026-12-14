/**
 * @file
 * @copyright 2025 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

/* Must be first, declares memset_s() */
#include <infuse/util/memset_s.h>

#include <zephyr/devicetree.h>
#include <zephyr/random/random.h>

#include <infuse/crypto/hardware_unique_key.h>
#include <psa/crypto.h>

#include <cracen/lib_kmu.h>

static psa_key_id_t huk_key_id;

#define KMU_PUSH_AREA_SIZE 32

/* RAM reserved for KMU pushes. The slot destination is fixed when the HUK is provisioned, so
 * this address must not change between application versions.
 */
#define KMU_PUSH_AREA_NODE DT_NODELABEL(kmu_push_area)
BUILD_ASSERT(DT_NODE_EXISTS(KMU_PUSH_AREA_NODE), "KMU push area not defined in devicetree");
BUILD_ASSERT(DT_REG_SIZE(KMU_PUSH_AREA_NODE) >= KMU_PUSH_AREA_SIZE, "KMU push area too small");

static uint8_t *const kmu_push_area = (uint8_t *)DT_REG_ADDR(KMU_PUSH_AREA_NODE);

int hardware_unique_key_init(void)
{
	psa_key_attributes_t key_attributes = PSA_KEY_ATTRIBUTES_INIT;
	struct kmu_src kmu_src_info = {0};
	psa_status_t status;
	int rc = 0;

	/* Infuse HUK PSA attributes */
	psa_set_key_usage_flags(&key_attributes, PSA_KEY_USAGE_DERIVE);
	psa_set_key_lifetime(&key_attributes, PSA_KEY_LIFETIME_VOLATILE);
	psa_set_key_algorithm(&key_attributes, PSA_ALG_HKDF(PSA_ALG_SHA_256));
	psa_set_key_type(&key_attributes, PSA_KEY_TYPE_DERIVE);
	psa_set_key_bits(&key_attributes, 256);

	/* Ensure HUK exists in KMU */
	if (lib_kmu_is_slot_empty(0)) {
		/* Infuse-IoT HUK can rotate, no metadata needed */
		kmu_src_info.metadata = 0;
		kmu_src_info.rpolicy = LIB_KMU_REV_POLICY_ROTATING;

		/* 256 bit key needs 2 key slots */
		for (int i = 0; i < 2; i++) {
			/* Cryptographically secure random data */
			rc = sys_csrand_get(kmu_src_info.value, sizeof(kmu_src_info.value));
			if (rc != 0) {
				goto cleanup;
			}
			/* Pushed to a continuous memory region */
			kmu_src_info.dest = (uintptr_t)kmu_push_area + (16 * i);
			/* Push the HUK to the KMU */
			rc = lib_kmu_provision_slot(i, &kmu_src_info);
			if (rc != LIB_KMU_SUCCESS) {
				rc = -EIO;
				goto cleanup;
			}
		}
	}

	/* Push key data to kmu_push_area */
	if ((lib_kmu_push_slot(0) != LIB_KMU_SUCCESS) ||
	    (lib_kmu_push_slot(1) != LIB_KMU_SUCCESS)) {
		rc = -EIO;
		goto cleanup;
	}

	/* Import the key into PSA */
	status = psa_import_key(&key_attributes, kmu_push_area, 32, &huk_key_id);
	rc = status == PSA_SUCCESS ? 0 : -EINVAL;

cleanup:
	/* Remove key material from RAM, including any partial push or generation */
	memset_s(kmu_push_area, KMU_PUSH_AREA_SIZE, 0x00, KMU_PUSH_AREA_SIZE);
	memset_s(&kmu_src_info, sizeof(kmu_src_info), 0x00, sizeof(kmu_src_info));
	return rc;
}

psa_key_id_t hardware_unique_key_id(void)
{
	return huk_key_id;
}
