/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <string.h>

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>

#if defined(CONFIG_KV_STORE_NVS)
#define ID_PRE 0
#include <zephyr/kvss/nvs.h>
#define WRITE nvs_write
#define READ  nvs_read
#elif defined(CONFIG_KV_STORE_ZMS)
#define ID_PRE (CONFIG_KV_STORE_ZMS_ID_PREFIX << 16)
#include <zephyr/kvss/zms.h>
#define WRITE zms_write
#define READ  zms_read
#else
#error Unknown KV store backend
#endif

#include <infuse/security.h>
#include <infuse/fs/kv_store.h>
#include <infuse/fs/kv_types.h>
#include <infuse/crypto/hardware_unique_key.h>

#include <psa/crypto.h>

#define HUK_ID (ID_PRE | KV_KEY_HARDWARE_UNIQUE_KEY_RESERVED)

int kv_store_init(void);

/* Re-initialise the HUK, releasing the previous PSA key */
static void huk_reinit(void)
{
	(void)psa_destroy_key(hardware_unique_key_id());
	zassert_equal(0, hardware_unique_key_init());
	zassert_not_equal(PSA_KEY_ID_NULL, hardware_unique_key_id());
}

/* Fingerprint of the HUK, through a key derived from it */
static void huk_fingerprint(uint8_t fingerprint[32])
{
	psa_key_id_t key_id;
	uint8_t key[32];
	size_t len;

	key_id = infuse_security_derive_chacha_key(hardware_unique_key_id(), "salt", 4, "info", 4,
						   true);
	zassert_not_equal(PSA_KEY_ID_NULL, key_id);
	zassert_equal(PSA_SUCCESS, psa_export_key(key_id, key, sizeof(key), &len));
	zassert_equal(sizeof(key), len);
	zassert_equal(PSA_SUCCESS, psa_destroy_key(key_id));
	memcpy(fingerprint, key, sizeof(key));
}

ZTEST(huk_kv_store, test_generate_and_reload)
{
	struct kv_hardware_unique_key_reserved stored, reloaded;
	uint8_t fp_first[32], fp_reload[32];
	void *fs = kv_store_fs();

	/* No key exists after a KV store reset */
	zassert_equal(-ENOENT, READ(fs, HUK_ID, &stored, sizeof(stored)));

	/* Key generated and stored on first init */
	huk_reinit();
	zassert_equal(sizeof(stored), READ(fs, HUK_ID, &stored, sizeof(stored)));
	huk_fingerprint(fp_first);

	/* Same key loaded on subsequent init */
	huk_reinit();
	zassert_equal(sizeof(reloaded), READ(fs, HUK_ID, &reloaded, sizeof(reloaded)));
	zassert_mem_equal(&stored, &reloaded, sizeof(stored));
	huk_fingerprint(fp_reload);
	zassert_mem_equal(fp_first, fp_reload, sizeof(fp_first));
}

ZTEST(huk_kv_store, test_reset_regenerates)
{
	uint8_t fp_first[32], fp_reset[32];

	huk_reinit();
	huk_fingerprint(fp_first);

	/* Resetting the KV store generates a new key */
	zassert_equal(0, kv_store_reset());
	huk_reinit();
	huk_fingerprint(fp_reset);
	zassert_true(memcmp(fp_first, fp_reset, sizeof(fp_first)) != 0);
}

ZTEST(huk_kv_store, test_invalid_entry_regenerates)
{
	struct kv_hardware_unique_key_reserved stored;
	uint8_t invalid[4] = {0x01, 0x02, 0x03, 0x04};
	void *fs = kv_store_fs();

	/* Entry with the wrong size is replaced */
	zassert_equal(sizeof(invalid), WRITE(fs, HUK_ID, invalid, sizeof(invalid)));
	huk_reinit();
	zassert_equal(sizeof(stored), READ(fs, HUK_ID, &stored, sizeof(stored)));
}

ZTEST(huk_kv_store, test_not_externally_accessible)
{
	struct kv_hardware_unique_key_reserved stored;

	huk_reinit();

	/* Key is not accessible through the KV store API or remote commands */
	zassert_false(kv_store_key_enabled(KV_KEY_HARDWARE_UNIQUE_KEY_RESERVED));
	zassert_equal(-EACCES,
		      kv_store_read(KV_KEY_HARDWARE_UNIQUE_KEY_RESERVED, &stored, sizeof(stored)));
	zassert_equal(-EACCES, kv_store_external_write_only(KV_KEY_HARDWARE_UNIQUE_KEY_RESERVED));
	zassert_equal(-EACCES, kv_store_external_read_only(KV_KEY_HARDWARE_UNIQUE_KEY_RESERVED));
}

static void *huk_setup(void)
{
	zassert_true(IS_ENABLED(CONFIG_INFUSE_HUK_KV_STORE));
	kv_store_init();
	zassert_equal(PSA_SUCCESS, psa_crypto_init());
	return NULL;
}

static void huk_before(void *fixture)
{
	kv_store_reset();
}

ZTEST_SUITE(huk_kv_store, NULL, huk_setup, huk_before, NULL, NULL);
