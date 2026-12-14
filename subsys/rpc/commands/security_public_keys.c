/**
 * @file
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <zephyr/net_buf.h>
#include <zephyr/logging/log.h>
#include <zephyr/random/random.h>
#include <zephyr/drivers/hwinfo.h>

#include <infuse/identifiers.h>
#include <infuse/security.h>
#include <infuse/rpc/commands.h>
#include <infuse/rpc/types.h>
#include <infuse/crypto/identity_key.h>

#include <psa/crypto.h>
#include <mbedtls/platform_util.h>

LOG_MODULE_DECLARE(rpc_server, CONFIG_INFUSE_RPC_LOG_LEVEL);

#ifdef CONFIG_CRYPTO_IDENTITY_KEY

/* Uncompressed SEC1 point (0x04 || X || Y) */
static uint8_t identity_key[IDENTITY_KEY_PUBLIC_KEY_SIZE];
static bool identity_key_valid;

/* Queried once per RPC, so that both halves of the key or neither are reported */
static void identity_public_key_load(void)
{
	/* The identity key cannot change without a device reset */
	if (!identity_key_valid) {
		identity_key_valid = identity_key_public_key(identity_key) == 0;
	}
}

static int identity_public_key_x(uint8_t key[32])
{
	if (!identity_key_valid) {
		return -ENOENT;
	}
	memcpy(key, identity_key + 1, 32);
	return 0;
}

static int identity_public_key_y(uint8_t key[32])
{
	if (!identity_key_valid) {
		return -ENOENT;
	}
	memcpy(key, identity_key + 1 + 32, 32);
	return 0;
}

#endif /* CONFIG_CRYPTO_IDENTITY_KEY */

struct public_key_helper {
	uint8_t id;
	int (*retrieve)(uint8_t key[32]);
};

const struct public_key_helper public_key_list[] = {
	{
		.id = RPC_ENUM_KEY_ID_DEVICE_PUBLIC_KEY,
		.retrieve = infuse_security_device_public_key,
	},
	{
		.id = RPC_ENUM_KEY_ID_CLOUD_PUBLIC_KEY,
		.retrieve = infuse_security_cloud_public_key,
	},
#ifdef CONFIG_INFUSE_SECURITY_SECONDARY_REMOTE_ENABLE
	{
		.id = RPC_ENUM_KEY_ID_SECONDARY_REMOTE_PUBLIC_KEY,
		.retrieve = infuse_security_secondary_remote_public_key,
	},
#endif /* CONFIG_INFUSE_SECURITY_SECONDARY_REMOTE_ENABLE */
#ifdef CONFIG_CRYPTO_IDENTITY_KEY
	/* Only present if the identity key has been provisioned. Last in the list, so a key that
	 * only becomes readable between paginated requests does not shift earlier entries.
	 */
	{
		.id = RPC_ENUM_KEY_ID_IDENTITY_ECDSA_P256_X,
		.retrieve = identity_public_key_x,
	},
	{
		.id = RPC_ENUM_KEY_ID_IDENTITY_ECDSA_P256_Y,
		.retrieve = identity_public_key_y,
	},
#endif /* CONFIG_CRYPTO_IDENTITY_KEY */
};

struct net_buf *rpc_command_security_public_keys(struct net_buf *request)
{
	struct rpc_security_public_keys_request *req = (void *)request->data;
	struct rpc_security_public_keys_response rsp_header = {0};
	struct rpc_security_public_keys_response *rsp_p;
	struct rpc_struct_public_key_info_256bit *key;
	struct net_buf *rsp_buf;
	uint8_t key_buf[32];
	uint8_t key_idx = 0;

	/* Allocate response */
	rsp_buf = rpc_response_simple_req(request, 0, &rsp_header, sizeof(rsp_header));
	if (rsp_buf->len < sizeof(rsp_header)) {
		/* Full response did not fit, nothing more to add */
		return rsp_buf;
	}
	rsp_p = (void *)rsp_buf->data;

#ifdef CONFIG_CRYPTO_IDENTITY_KEY
	identity_public_key_load();
#endif /* CONFIG_CRYPTO_IDENTITY_KEY */

	/* Iterate over public keys */
	for (int i = 0; i < ARRAY_SIZE(public_key_list); i++) {
		if (public_key_list[i].retrieve(key_buf) != 0) {
			continue;
		}
		rsp_p->keys_total += 1;

		if (key_idx++ < req->skip) {
			continue;
		}
		if (net_buf_tailroom(rsp_buf) < sizeof(*key)) {
			continue;
		}

		key = net_buf_add(rsp_buf, sizeof(*key));
		key->id = public_key_list[i].id;
		memcpy(key->key, key_buf, sizeof(key->key));
		rsp_p->keys_included += 1;
	}

	/* Return the response */
	return rsp_buf;
}
