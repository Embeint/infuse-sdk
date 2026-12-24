/**
 * @file
 * @brief Typed key-value store for Infuse-IoT
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 *
 * @details
 * Built on top of Zephyr NVS with the addition of defined types per key
 */

#ifndef INFUSE_SDK_INCLUDE_INFUSE_FS_KV_STORE_H_
#define INFUSE_SDK_INCLUDE_INFUSE_FS_KV_STORE_H_

#include <stdint.h>
#include <stdbool.h>
#include <sys/types.h>

#include <zephyr/sys/slist.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Key-value store APIs
 * @defgroup kv_store_apis Key-value store APIs
 * @ingroup infuse_storage
 * @{
 */

/**
 * @brief KV store callback structure.
 *
 * Callbacks run in the context of the thread modifying the KV store, with the
 * KV store lock held. This ensures that callbacks for a key are delivered in
 * the same order that the values were written. The lock is recursive, so
 * callbacks may call KV store APIs, including unregistering themselves.
 * Callbacks must not block on a resource held by another thread that may be
 * waiting to modify the KV store.
 */
struct kv_store_cb {
	/** @brief Validate a value before it is written.
	 *
	 * This callback allows code to apply its own limits to the values that can
	 * be stored for a key. It is called before a value is committed to the
	 * store, for both @ref kv_store_write and the fallback value written by
	 * @ref kv_store_read_fallback. The write is rejected if any registered
	 * callback returns false, in which case the stored value is not modified
	 * and value_changed is not called.
	 *
	 * Callbacks must return true for keys that they do not handle. The contents
	 * and length of the value can come from an external source, so @a data_len
	 * must be checked before accessing @a data.
	 *
	 * @note Values that are already stored and deletions are not validated.
	 *
	 * @note The source of the write is not known, so this callback cannot be used to
	 *       authorise external requests. See @ref infuse_rpc_command_kv_write_validate.
	 *
	 * @param key Key that is being written
	 * @param data Pointer to proposed value
	 * @param data_len Length of proposed value in bytes
	 * @param user_ctx User context pointer
	 *
	 * @retval true Value can be written
	 * @retval false Value is invalid, reject the write
	 */
	bool (*value_validate)(uint16_t key, const void *data, size_t data_len, void *user_ctx);

	/** @brief The value for a key has changed.
	 *
	 * This callback notifies the application that the value stored
	 * for a key has changed or been deleted.
	 *
	 * @param key Key that has changed
	 * @param data Pointer to value, or NULL if deleted
	 * @param data_len Length of value in bytes
	 * @param user_ctx User context pointer
	 */
	void (*value_changed)(uint16_t key, const void *data, size_t data_len, void *user_ctx);

	/** User provided context pointer */
	void *user_ctx;

	/** @cond INTERNAL_HIDDEN */
	sys_snode_t node;
	/** @endcond */
};

/**
 * @brief Get filesystem used by KV store
 *
 * @return void* struct @ref nvs_fs pointer
 */
void *kv_store_fs(void);

/**
 * @brief Reset key-value storage
 *
 * @retval 0 on success
 * @retval -errno on failure
 */
int kv_store_reset(void);

/**
 * @brief Register to be notified of KV store events
 *
 * @param cb Callback struct to register
 */
void kv_store_register_callback(struct kv_store_cb *cb);

/**
 * @brief Unregister a previously registered KV store callback
 *
 * @param cb Callback struct to unregister
 *
 * @retval true Callback was registered and has been removed
 * @retval false Callback was not registered
 */
bool kv_store_unregister_callback(struct kv_store_cb *cb);

/**
 * @brief Get the current KV store reflect CRC
 *
 * While this value does not change value, there have been no changes
 * to any KV data that need to be actioned by the cloud.
 *
 * @return uint32_t Current global CRC over KV store data
 */
uint32_t kv_store_reflect_crc(void);

/**
 * @brief Check whether a given key is valid for reading/writing
 *
 * @param key Key to check
 *
 * @return true Key is valid to use
 * @return false Key is invalid
 */
bool kv_store_key_enabled(uint16_t key);

/**
 * @brief Check whether a given key exists in the store
 *
 * @param key Key to check
 *
 * @return true Key value exists in the store
 * @return false Key value does not exist
 */
bool kv_store_key_exists(uint16_t key);

/**
 * @brief Check the size of data stored for a key
 *
 * @param key Key to check
 *
 * @retval >0 Size of the stored key value in bytes
 * @retval -ENOENT If key value does not exist in the store
 */
ssize_t kv_store_key_data_size(uint16_t key);

/**
 * @brief Check whether a given keys data is valid to return externally
 *
 * @param key Key to check
 *
 * @retval 0 key data is valid to return
 * @retval -EACCESS key is not enabled
 * @retval -EPERM key data should not be returned
 */
int kv_store_external_write_only(uint16_t key);

/**
 * @brief Check whether a given keys data is valid to update externally
 *
 * @param key Key to check
 *
 * @retval 0 key data is valid to update
 * @retval -EACCESS key is not enabled
 * @retval -EPERM key data should not be updated
 */
int kv_store_external_read_only(uint16_t key);

/**
 * @brief Delete a value from the KV store
 *
 * @param key Key to delete
 *
 * @retval 0 if key was deleted
 * @retval -EACCES if key is not enabled
 * @retval -ENOENT if key does not exist
 */
ssize_t kv_store_delete(uint16_t key);

/**
 * @brief Write a value to the KV store
 *
 * @param key Key to write to
 * @param data Pointer to value
 * @param data_len Length of value in bytes
 *
 * @note Values are deleted with @ref kv_store_delete, not zero length writes.
 *
 * @retval 0 if data already matched
 * @retval >0 length of data written
 * @retval -EACCES if key is not enabled
 * @retval -EINVAL if @a data_len is 0
 * @retval -EFBIG if the key is reflected and @a data_len exceeds
 *                @kconfig{CONFIG_KV_STORE_REFLECT_MAX_SIZE}
 * @retval -ERANGE if the value was rejected by a @ref kv_store_cb value_validate callback
 * @retval -errno value from the storage backend otherwise
 */
ssize_t kv_store_write(uint16_t key, const void *data, size_t data_len);

/**
 * @brief Write a key to the KV store
 *
 * @note Data size is automatically determined from provided argument type
 *
 * @param key Key to write to
 * @param data Pointer to value
 *
 * @return a value from @ref kv_store_write
 */
#define KV_STORE_WRITE(key, data) kv_store_write(key, data, sizeof(*data))

/**
 * @brief Read a value from the KV store
 *
 * @param key Key to read from
 * @param data Pointer to buffer for data
 * @param max_data_len Maximum size of data buffer
 *
 * @retval >0 length of the stored value. If this is larger than @a max_data_len,
 *             only the first @a max_data_len bytes were copied into @a data.
 * @retval -EACCES if key is not enabled
 * @retval -errno value from the storage backend otherwise
 */
ssize_t kv_store_read(uint16_t key, void *data, size_t max_data_len);

/**
 * @brief Read a key from the KV store
 *
 * @note Data size is automatically determined from provided argument type
 *
 * @param key Key to read from
 * @param data Pointer to value
 *
 * @return a value from @ref kv_store_read
 */
#define KV_STORE_READ(key, data) kv_store_read(key, data, sizeof(*data))

/**
 * @brief Read a key from the KV store, with a fallback if it doesn't exist
 *
 * @param key Key to read from
 * @param data Pointer to buffer for data
 * @param max_data_len Maximum size of data buffer
 * @param fallback Pointer to the fallback value
 * @param fallback_len Size of the fallback value
 *
 * @retval >0 length of the stored value, as for @ref kv_store_read
 * @retval -EACCES if key is not enabled
 * @retval -EINVAL if @a fallback_len is 0
 * @retval -EFBIG if the key is reflected and @a fallback_len exceeds
 *                @kconfig{CONFIG_KV_STORE_REFLECT_MAX_SIZE}
 * @retval -ERANGE if the key does not exist and the fallback value was rejected by a
 *                 @ref kv_store_cb value_validate callback
 * @retval -errno value from the storage backend otherwise
 */
ssize_t kv_store_read_fallback(uint16_t key, void *data, size_t max_data_len, const void *fallback,
			       size_t fallback_len);

/**
 * @brief Read a key from the KV store, with a fallback if it doesn't exist
 *
 * @param key Key to read from
 * @param data Pointer to value
 * @param fallback Pointer to fallback value
 *
 * @return a value from @ref kv_store_read_fallback
 */
#define KV_STORE_READ_FALLBACK(key, data, fallback)                                                \
	kv_store_read_fallback(key, data, sizeof(*data), fallback, sizeof(*fallback))

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* INFUSE_SDK_INCLUDE_INFUSE_FS_KV_STORE_H_ */
