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
#include <zephyr/sys/byteorder.h>

#include <infuse/identifiers.h>
#include <infuse/security.h>
#include <infuse/rpc/commands.h>
#include <infuse/rpc/commands/security_state.h>
#include <infuse/rpc/types.h>
#include <infuse/crypto/identity_key.h>

#include <psa/crypto.h>
#include <mbedtls/platform_util.h>

LOG_MODULE_DECLARE(rpc_server, CONFIG_INFUSE_RPC_LOG_LEVEL);

/* Response fields authenticated by the challenge response */
#define RSP_AUTH_FIELDS_LEN                                                                        \
	(offsetof(struct rpc_security_state_response, challenge_response) -                        \
	 offsetof(struct rpc_security_state_response, cloud_public_key))

#ifdef CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY

BUILD_ASSERT(sizeof(struct security_state_response_identity_ecdsa_p256) ==
	     IDENTITY_KEY_SIGNATURE_SIZE);

static int identity_challenge_sign(struct rpc_security_state_response *rsp_header,
				   const uint8_t challenge[16],
				   struct security_state_response_identity_ecdsa_p256 *identity)
{
	psa_hash_operation_t operation = PSA_HASH_OPERATION_INIT;
	uint8_t hash[IDENTITY_KEY_HASH_SIZE];
	uint8_t hardware_id[16] = {0x00};
	uint8_t device_id[sizeof(uint64_t)];
	psa_status_t status;
	size_t hash_len;
	int rc;

	(void)hwinfo_get_device_id(hardware_id, sizeof(hardware_id));
	sys_put_le64(infuse_device_id(), device_id);

	status = psa_hash_setup(&operation, PSA_ALG_SHA_256);
	if (status == PSA_SUCCESS) {
		status = psa_hash_update(&operation, SECURITY_STATE_IDENTITY_SIGN_PREFIX,
					 sizeof(SECURITY_STATE_IDENTITY_SIGN_PREFIX) - 1);
	}
	if (status == PSA_SUCCESS) {
		status = psa_hash_update(&operation, rsp_header->cloud_public_key,
					 RSP_AUTH_FIELDS_LEN);
	}
	if (status == PSA_SUCCESS) {
		status = psa_hash_update(&operation, challenge, 16);
	}
	if (status == PSA_SUCCESS) {
		status = psa_hash_update(&operation, hardware_id, sizeof(hardware_id));
	}
	if (status == PSA_SUCCESS) {
		status = psa_hash_update(&operation, device_id, sizeof(device_id));
	}
	if (status == PSA_SUCCESS) {
		status = psa_hash_finish(&operation, hash, sizeof(hash), &hash_len);
	}
	mbedtls_platform_zeroize(hardware_id, sizeof(hardware_id));
	if (status != PSA_SUCCESS) {
		(void)psa_hash_abort(&operation);
		return -EIO;
	}

	rc = identity_key_sign_hash(hash, identity->signature);
	if ((rc != 0) && (rc != -ENOENT)) {
		LOG_WRN("Identity key signing failed (%d)", rc);
	}
	return rc;
}

static struct net_buf *
identity_ecdsa_p256_response(struct net_buf *request,
			     struct rpc_security_state_response *rsp_header,
			     const struct security_state_response_identity_ecdsa_p256 *identity)
{
	struct infuse_rpc_rsp_header *header;
	struct net_buf *rsp_buf;

	rsp_buf = rpc_response_simple_req(request, 0, rsp_header, sizeof(*rsp_header));
	if (rsp_buf->len < sizeof(*rsp_header)) {
		/* Full response did not fit, nothing more to add */
		return rsp_buf;
	}
	header = (void *)rsp_buf->data;
	if (net_buf_tailroom(rsp_buf) < sizeof(*identity)) {
		header->return_code = INFUSE_RPC_ERROR_RESPONSE_BUFFER_TOO_SMALL;
		return rsp_buf;
	}
	net_buf_add_mem(rsp_buf, identity, sizeof(*identity));
	return rsp_buf;
}

#endif /* CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY */

struct net_buf *rpc_command_security_state(struct net_buf *request)
{
	struct rpc_security_state_request *req = (void *)request->data;
	psa_key_id_t sign_key = infuse_security_device_sign_key();
	struct rpc_security_state_response rsp_header = {0};
	struct security_state_response_hw_id challenge_response;
	struct security_state_response_hw_id_encrypted *rsp;
	struct infuse_rpc_rsp_header *header;
	struct net_buf *rsp_buf;
	psa_status_t status;
	size_t olen;

	/* Populate security state */
	infuse_security_cloud_public_key(rsp_header.cloud_public_key);
	infuse_security_device_public_key(rsp_header.device_public_key);
	rsp_header.network_id = infuse_security_network_key_identifier();

#ifdef CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY
	struct security_state_response_identity_ecdsa_p256 identity;

	/* Prove identity with the hardware identity key if it has been provisioned */
	rsp_header.challenge_response_type = CHALLENGE_RESPONSE_IDENTITY_ECDSA_P256;
	if (identity_challenge_sign(&rsp_header, req->challenge, &identity) == 0) {
		return identity_ecdsa_p256_response(request, &rsp_header, &identity);
	}
#endif /* CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY */

	/* Fallback to the encrypted hardware ID */
	rsp_header.challenge_response_type = CHALLENGE_RESPONSE_HARDWARE_ID;

	/* Allocate response */
	rsp_buf = rpc_response_simple_req(request, 0, &rsp_header, sizeof(rsp_header));
	if (rsp_buf->len < sizeof(rsp_header)) {
		/* Full response did not fit, nothing more to add */
		return rsp_buf;
	}
	header = (void *)rsp_buf->data;
	if (net_buf_tailroom(rsp_buf) < sizeof(*rsp)) {
		header->return_code = INFUSE_RPC_ERROR_RESPONSE_BUFFER_TOO_SMALL;
		return rsp_buf;
	}
	rsp = net_buf_add(rsp_buf, sizeof(*rsp));

	/* Populate hardware ID  */
	memcpy(challenge_response.challenge, req->challenge, sizeof(req->challenge));
	memset(challenge_response.hardware_id, 0x00, sizeof(challenge_response.hardware_id));
	(void)hwinfo_get_device_id(challenge_response.hardware_id,
				   sizeof(challenge_response.hardware_id));
	challenge_response.device_id = infuse_device_id();

	/* Encrypt the challenge response */
	sys_csrand_get(rsp->nonce, sizeof(rsp->nonce));
	status = psa_aead_encrypt(sign_key, PSA_ALG_CHACHA20_POLY1305, rsp->nonce,
				  sizeof(rsp->nonce), rsp_header.cloud_public_key,
				  RSP_AUTH_FIELDS_LEN, (void *)&challenge_response,
				  sizeof(challenge_response), (void *)&rsp->ciphertext,
				  sizeof(rsp->ciphertext), &olen);
	if (status != PSA_SUCCESS) {
		LOG_ERR("Failed to encrypt challenge response (%d)", status);
		/* Don't forward any response on failure */
		net_buf_remove_mem(rsp_buf, sizeof(*rsp));
		((struct rpc_security_state_response *)rsp_buf->data)->header.return_code =
			INFUSE_RPC_ERROR_CRYPTO_FAILED;
	}

	/* Clear sensitive information */
	mbedtls_platform_zeroize(&challenge_response, sizeof(challenge_response));

	/* Return the response */
	return rsp_buf;
}
