/**
 * @file
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <zephyr/logging/log.h>
#include <zephyr/random/random.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#if defined(CONFIG_KV_STORE_NVS)
#include <zephyr/kvss/nvs.h>
#define ID_PRE 0
#define READ   nvs_read
#define WRITE  nvs_write
#define DELETE nvs_delete
#elif defined(CONFIG_KV_STORE_ZMS)
#include <zephyr/kvss/zms.h>
#define ID_PRE (CONFIG_KV_STORE_ZMS_ID_PREFIX << 16)
#define READ   zms_read
#define WRITE  zms_write
#define DELETE zms_delete
#endif

#include <infuse/security.h>
#include <infuse/fs/kv_store.h>
#include <infuse/crypto/hardware_unique_key.h>

#include <psa/internal_trusted_storage.h>
#include <psa/error.h>

#define CHACHA_NONCE_SIZE 12
#define CHACHA_TAG_SIZE   16
#define MAX_PAYLOAD_SIZE  CONFIG_INFUSE_SECURE_STORAGE_MAX_SIZE
#define OVERHEAD          (sizeof(struct psa_storage_info_t) + CHACHA_NONCE_SIZE + CHACHA_TAG_SIZE)
#define DATA_SIZE         (MAX_PAYLOAD_SIZE + CHACHA_TAG_SIZE)

struct secure_storage_format {
	struct psa_storage_info_t info;
	uint8_t nonce[CHACHA_NONCE_SIZE];
	uint8_t data[DATA_SIZE];
};
static psa_key_id_t secure_storage_key_id;

LOG_MODULE_REGISTER(secure_storage, LOG_LEVEL_INF);

/* Serializes the operations that modify an entry, which read it back before deciding what to
 * write or remove. psa_its_get() and psa_its_get_info() make a single KV store read and work on
 * their own copy of the data, so they don't need it.
 *
 * The mutex is held across psa_aead_*() calls on secure_storage_key_id. That is only safe while
 * the PSA core does not hold its own key slot lock when calling into ITS, which is the case as
 * long as MBEDTLS_THREADING_C is disabled.
 */
static K_MUTEX_DEFINE(its_write_lock);

/**
 * @brief Read, validate and authenticate a stored entry
 *
 * @param uid PSA storage UID (already range checked)
 * @param raw Storage for the encrypted entry
 * @param plaintext Output buffer of @a MAX_PAYLOAD_SIZE bytes for the decrypted payload
 * @param plaintext_len Length of the decrypted payload
 *
 * @retval PSA_SUCCESS Entry is valid, @a raw->info is authenticated
 * @retval PSA_ERROR_DOES_NOT_EXIST Entry does not exist
 * @retval PSA_ERROR_HARDWARE_FAILURE Entry could not be read from the KV store
 * @retval PSA_ERROR_DATA_CORRUPT Entry is malformed, too large or failed authentication
 */
static psa_status_t load_entry(psa_storage_uid_t uid, struct secure_storage_format *raw,
			       uint8_t *plaintext, size_t *plaintext_len)
{
	void *fs = kv_store_fs();
	psa_status_t status;
	size_t data_len;
	ssize_t rc;

	*plaintext_len = 0;

	rc = READ(fs, ID_PRE | uid, raw, sizeof(*raw));
	if (rc == -ENOENT) {
		return PSA_ERROR_DOES_NOT_EXIST;
	}
	if (rc < 0) {
		return PSA_ERROR_HARDWARE_FAILURE;
	}
	/* Header, nonce and tag must be present (zero-length payloads are valid) */
	if (rc < OVERHEAD) {
		return PSA_ERROR_DATA_CORRUPT;
	}
	/* Payloads larger than this build supports cannot be decrypted into the buffers. NVS
	 * reports the full stored length even when it only copies sizeof(*raw) bytes.
	 */
	if (raw->info.size > MAX_PAYLOAD_SIZE) {
		LOG_WRN("UID %llx: stored size %u exceeds %u", (unsigned long long)uid,
			raw->info.size, MAX_PAYLOAD_SIZE);
		return PSA_ERROR_DATA_CORRUPT;
	}
	data_len = rc - OVERHEAD;
	/* Sizes should match */
	if (raw->info.size != data_len) {
		return PSA_ERROR_DATA_CORRUPT;
	}
	/* Decrypt and authenticate the content (header is the additional data) */
	status = psa_aead_decrypt(secure_storage_key_id, PSA_ALG_CHACHA20_POLY1305, raw->nonce,
				  sizeof(raw->nonce), (uint8_t *)&raw->info, sizeof(raw->info),
				  raw->data, data_len + CHACHA_TAG_SIZE, plaintext,
				  MAX_PAYLOAD_SIZE, plaintext_len);
	if ((status != PSA_SUCCESS) || (*plaintext_len != data_len)) {
		mbedtls_platform_zeroize(plaintext, MAX_PAYLOAD_SIZE);
		*plaintext_len = 0;
		return PSA_ERROR_DATA_CORRUPT;
	}
	return PSA_SUCCESS;
}

static psa_status_t its_set(psa_storage_uid_t uid, uint32_t data_length, const void *p_data,
			    psa_storage_create_flags_t create_flags)
{
	uint8_t existing[MAX_PAYLOAD_SIZE];
	void *fs = kv_store_fs();
	struct secure_storage_format data;
	psa_status_t status;
	size_t total_len, existing_len, out_len;
	ssize_t rc;

	/* Only overwrite entries that don't exist, are valid and mutable, or are corrupt */
	status = load_entry(uid, &data, existing, &existing_len);
	mbedtls_platform_zeroize(existing, sizeof(existing));
	if (status == PSA_SUCCESS) {
		if (data.info.flags & PSA_STORAGE_FLAG_WRITE_ONCE) {
			LOG_ERR("Writing to WRITE_ONCE ID");
			return PSA_ERROR_NOT_PERMITTED;
		}
	} else if (status == PSA_ERROR_DATA_CORRUPT) {
		LOG_WRN("Overwriting corrupt UID %llx", (unsigned long long)uid);
	} else if (status != PSA_ERROR_DOES_NOT_EXIST) {
		return status;
	}

	/* Populate header and nonce */
	data.info.flags = create_flags;
	data.info.size = data_length;
	sys_csrand_get(data.nonce, sizeof(data.nonce));

	/* Encrypt data */
	status = psa_aead_encrypt(secure_storage_key_id, PSA_ALG_CHACHA20_POLY1305, data.nonce,
				  sizeof(data.nonce), (uint8_t *)&data.info, sizeof(data.info),
				  p_data, data_length, data.data, sizeof(data.data), &out_len);
	if (status != PSA_SUCCESS) {
		mbedtls_platform_zeroize(&data, sizeof(data));
		return PSA_ERROR_STORAGE_FAILURE;
	}

	/* Write data to the KV store */
	total_len = sizeof(data.info) + sizeof(data.nonce) + out_len;
	rc = WRITE(fs, ID_PRE | uid, &data, total_len);

	/* Cleanup stack variables */
	mbedtls_platform_zeroize(&data, sizeof(data));

	/* Return result */
	return rc == total_len ? PSA_SUCCESS : PSA_ERROR_HARDWARE_FAILURE;
}

psa_status_t psa_its_set(psa_storage_uid_t uid, uint32_t data_length, const void *p_data,
			 psa_storage_create_flags_t create_flags)
{
	psa_status_t status;

	LOG_DBG("UID: %lld LEN: %d FLAGS: %08X", uid, data_length, create_flags);
	if ((uid < PSA_KEY_ID_INFUSE_MIN) || (uid > PSA_KEY_ID_INFUSE_MAX)) {
		return PSA_ERROR_INVALID_HANDLE;
	}
	if (data_length > MAX_PAYLOAD_SIZE) {
		return PSA_ERROR_INSUFFICIENT_STORAGE;
	}
	if ((data_length > 0) && (p_data == NULL)) {
		return PSA_ERROR_INVALID_ARGUMENT;
	}

	k_mutex_lock(&its_write_lock, K_FOREVER);
	status = its_set(uid, data_length, p_data, create_flags);
	k_mutex_unlock(&its_write_lock);
	return status;
}

psa_status_t psa_its_get(psa_storage_uid_t uid, uint32_t data_offset, uint32_t data_length,
			 void *p_data, size_t *p_data_length)
{
	uint8_t decrypt_buf[MAX_PAYLOAD_SIZE];
	struct secure_storage_format data;
	psa_status_t status;
	size_t data_len;

	*p_data_length = 0;

	LOG_DBG("UID: %lld OFF: %d LEN: %d", uid, data_offset, data_length);
	if ((uid < PSA_KEY_ID_INFUSE_MIN) || (uid > PSA_KEY_ID_INFUSE_MAX)) {
		return PSA_ERROR_INVALID_HANDLE;
	}

	/* Zero-length reads still validate the entry, which allows checking that it exists and
	 * is intact without retrieving its data.
	 */
	status = load_entry(uid, &data, decrypt_buf, &data_len);
	if (status != PSA_SUCCESS) {
		goto cleanup;
	}
	/* Offset beyond the end of the data */
	if (data_offset > data_len) {
		status = PSA_ERROR_INVALID_ARGUMENT;
		goto cleanup;
	}

	/* Limit requested data to valid memory (no overflow, data_offset <= data_len) */
	*p_data_length = MIN(data_length, data_len - data_offset);
	if (*p_data_length > 0) {
		memcpy(p_data, decrypt_buf + data_offset, *p_data_length);
	}

cleanup:
	/* Cleanup stack variables */
	mbedtls_platform_zeroize(decrypt_buf, sizeof(decrypt_buf));

	/* Return result */
	return status;
}

psa_status_t psa_its_get_info(psa_storage_uid_t uid, struct psa_storage_info_t *p_info)
{
	void *fs = kv_store_fs();
	ssize_t expected, rc;

	LOG_DBG("UID: %lld", uid);
	if ((uid < PSA_KEY_ID_INFUSE_MIN) || (uid > PSA_KEY_ID_INFUSE_MAX)) {
		return PSA_ERROR_INVALID_HANDLE;
	}

	/* Read off header info */
	rc = READ(fs, ID_PRE | uid, p_info, sizeof(*p_info));
	if (rc == -ENOENT) {
		return PSA_ERROR_DOES_NOT_EXIST;
	} else if (rc < 0) {
		return PSA_ERROR_HARDWARE_FAILURE;
	}
	/* Matches the validation in load_entry() */
	if (p_info->size > MAX_PAYLOAD_SIZE) {
		return PSA_ERROR_DATA_CORRUPT;
	}
	expected = (sizeof(*p_info) + CHACHA_NONCE_SIZE + p_info->size + CHACHA_TAG_SIZE);
#ifdef CONFIG_KV_STORE_ZMS
	/* ZMS has different return value semantics for reading less than the complete value */
	if ((rc != sizeof(*p_info)) || (expected != zms_get_data_length(fs, ID_PRE | uid))) {
		return PSA_ERROR_DATA_CORRUPT;
	}
#else
	if (rc != expected) {
		return PSA_ERROR_DATA_CORRUPT;
	}
#endif /* CONFIG_KV_STORE_ZMS */
	return PSA_SUCCESS;
}

static psa_status_t its_remove(psa_storage_uid_t uid)
{
	uint8_t existing[MAX_PAYLOAD_SIZE];
	struct secure_storage_format data;
	void *fs = kv_store_fs();
	psa_status_t status;
	size_t existing_len;

	/* Only remove entries that are valid and mutable, or are corrupt */
	status = load_entry(uid, &data, existing, &existing_len);
	mbedtls_platform_zeroize(existing, sizeof(existing));
	if (status == PSA_SUCCESS) {
		if (data.info.flags & PSA_STORAGE_FLAG_WRITE_ONCE) {
			LOG_ERR("Erasing WRITE_ONCE ID");
			return PSA_ERROR_NOT_PERMITTED;
		}
	} else if (status == PSA_ERROR_DATA_CORRUPT) {
		LOG_WRN("Removing corrupt UID %llx", (unsigned long long)uid);
	} else {
		return status;
	}

	/* Erase value */
	return DELETE(fs, ID_PRE | uid) == 0 ? PSA_SUCCESS : PSA_ERROR_HARDWARE_FAILURE;
}

psa_status_t psa_its_remove(psa_storage_uid_t uid)
{
	psa_status_t status;

	LOG_DBG("UID: %lld", uid);
	if ((uid < PSA_KEY_ID_INFUSE_MIN) || (uid > PSA_KEY_ID_INFUSE_MAX)) {
		return PSA_ERROR_INVALID_HANDLE;
	}

	k_mutex_lock(&its_write_lock, K_FOREVER);
	status = its_remove(uid);
	k_mutex_unlock(&its_write_lock);
	return status;
}

int secure_storage_init(void)
{
	psa_key_id_t huk_id = hardware_unique_key_id();
	const char *const info = "SECURE_STORAGE";
	const char *const salt = "SS_SALT";

	/* Derive secure storage key from HUK */
	secure_storage_key_id = infuse_security_derive_chacha_key(huk_id, salt, strlen(salt), info,
								  strlen(info), false);
	return secure_storage_key_id == PSA_KEY_ID_NULL ? -EINVAL : 0;
}
