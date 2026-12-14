/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 *
 * The Hardware Unique Key is a random key generated on first boot and stored in the KV store,
 * for devices without a hardware key. The key is stored in plaintext, so it is only protected by
 * the flash readout protection of the device, but unlike a hash of the hardware ID it cannot be
 * computed without access to the device.
 *
 * The key is stored under a KV key that is never enabled, so it cannot be accessed through the
 * KV store API or remote KV commands. Resetting the KV store erases the key along with the
 * secure storage entries that depend on it.
 */

/* Must be first, declares memset_s() */
#include <infuse/util/memset_s.h>

#include <errno.h>
#include <string.h>

#include <zephyr/sys/util.h>

#if defined(CONFIG_KV_STORE_NVS)
#include <zephyr/kvss/nvs.h>
#define ID_PRE 0
#define READ   nvs_read
#define WRITE  nvs_write
#elif defined(CONFIG_KV_STORE_ZMS)
#include <zephyr/kvss/zms.h>
#define ID_PRE (CONFIG_KV_STORE_ZMS_ID_PREFIX << 16)
#define READ   zms_read
#define WRITE  zms_write
#endif

#include <infuse/fs/kv_store.h>
#include <infuse/fs/kv_types.h>
#include <infuse/crypto/hardware_unique_key.h>
#include <psa/crypto.h>

#define HUK_BITS 256
#define HUK_ID   (ID_PRE | KV_KEY_HARDWARE_UNIQUE_KEY_RESERVED)

BUILD_ASSERT(sizeof(struct kv_hardware_unique_key_reserved) == (HUK_BITS / 8));

static psa_key_id_t huk_key_id;

static int huk_load(struct kv_hardware_unique_key_reserved *huk)
{
	struct kv_hardware_unique_key_reserved readback;
	void *fs = kv_store_fs();
	ssize_t rc;

	rc = READ(fs, HUK_ID, huk, sizeof(*huk));
	if (rc == sizeof(*huk)) {
		return 0;
	}
	if ((rc != -ENOENT) && (rc < 0)) {
		return -EIO;
	}

	/* No key (or an invalid one), generate a new key. Nothing can be stored under a key
	 * before it has been written, so interrupting this process loses nothing.
	 */
	if (psa_generate_random(huk->key, sizeof(huk->key)) != PSA_SUCCESS) {
		return -EIO;
	}
	rc = WRITE(fs, HUK_ID, huk, sizeof(*huk));
	if (rc < 0) {
		return -EIO;
	}

	/* Validate the key was written correctly before anything depends on it */
	rc = READ(fs, HUK_ID, &readback, sizeof(readback));
	if ((rc != sizeof(readback)) || (memcmp(huk, &readback, sizeof(readback)) != 0)) {
		rc = -EIO;
	} else {
		rc = 0;
	}
	memset_s(&readback, sizeof(readback), 0x00, sizeof(readback));
	return rc;
}

int hardware_unique_key_init(void)
{
	psa_key_attributes_t key_attributes = PSA_KEY_ATTRIBUTES_INIT;
	struct kv_hardware_unique_key_reserved huk;
	psa_status_t status;
	int rc;

	/* Infuse HUK PSA attributes */
	psa_set_key_usage_flags(&key_attributes, PSA_KEY_USAGE_DERIVE);
	psa_set_key_lifetime(&key_attributes, PSA_KEY_LIFETIME_VOLATILE);
	psa_set_key_algorithm(&key_attributes, PSA_ALG_HKDF(PSA_ALG_SHA_256));
	psa_set_key_type(&key_attributes, PSA_KEY_TYPE_DERIVE);
	psa_set_key_bits(&key_attributes, HUK_BITS);

	rc = huk_load(&huk);
	if (rc == 0) {
		status = psa_import_key(&key_attributes, huk.key, sizeof(huk.key), &huk_key_id);
		rc = status == PSA_SUCCESS ? 0 : -EINVAL;
	}

	/* Remove key material from RAM, including any partial generation */
	memset_s(&huk, sizeof(huk), 0x00, sizeof(huk));
	return rc;
}

psa_key_id_t hardware_unique_key_id(void)
{
	return huk_key_id;
}
