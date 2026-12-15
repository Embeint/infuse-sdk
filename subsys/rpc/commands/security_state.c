/**
 * @file
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <string.h>

#include <zephyr/net_buf.h>
#include <zephyr/logging/log.h>
#include <zephyr/random/random.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/sys/base64.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <infuse/identifiers.h>
#include <infuse/security.h>
#include <infuse/rpc/commands.h>
#include <infuse/rpc/commands/security_state.h>
#include <infuse/rpc/types.h>
#include <infuse/crypto/identity_key.h>

#ifdef CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_NRF_IDENTITY
#include <nrf_modem_at.h>
#ifdef CONFIG_INFUSE_NRF_MODEM_MONITOR
#include <infuse/lib/lte_modem_monitor.h>
#endif /* CONFIG_INFUSE_NRF_MODEM_MONITOR */
#endif /* CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_NRF_IDENTITY */

#include <psa/crypto.h>
#include <mbedtls/platform_util.h>

LOG_MODULE_DECLARE(rpc_server, CONFIG_INFUSE_RPC_LOG_LEVEL);

/* Response fields authenticated by the challenge response */
#define RSP_AUTH_FIELDS_LEN                                                                        \
	(offsetof(struct rpc_security_state_response, challenge_response) -                        \
	 offsetof(struct rpc_security_state_response, cloud_public_key))

#define SECURITY_STATE_HASH_SIZE 32

#if defined(CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY) ||                               \
	defined(CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_NRF_IDENTITY)

/* SHA-256 of prefix, authenticated response fields, challenge, hardware ID and device ID */
static int security_state_hash(const char *prefix, size_t prefix_len,
			       const struct rpc_security_state_response *rsp_header,
			       const uint8_t challenge[16], uint8_t hash[SECURITY_STATE_HASH_SIZE])
{
	psa_hash_operation_t operation = PSA_HASH_OPERATION_INIT;
	uint8_t hardware_id[16] = {0x00};
	uint8_t device_id[sizeof(uint64_t)];
	psa_status_t status;
	size_t hash_len;

	(void)hwinfo_get_device_id(hardware_id, sizeof(hardware_id));
	sys_put_le64(infuse_device_id(), device_id);

	status = psa_hash_setup(&operation, PSA_ALG_SHA_256);
	if (status == PSA_SUCCESS) {
		status = psa_hash_update(&operation, prefix, prefix_len);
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
		status = psa_hash_finish(&operation, hash, SECURITY_STATE_HASH_SIZE, &hash_len);
	}
	mbedtls_platform_zeroize(hardware_id, sizeof(hardware_id));
	if (status != PSA_SUCCESS) {
		(void)psa_hash_abort(&operation);
		return -EIO;
	}
	return 0;
}

/* Response with a fixed size challenge response payload, NULL if the payload does not fit */
static struct net_buf *identity_response(struct net_buf *request,
					 struct rpc_security_state_response *rsp_header,
					 const void *payload, size_t payload_len)
{
	struct net_buf *rsp_buf;

	rsp_buf = rpc_response_simple_req(request, 0, rsp_header, sizeof(*rsp_header));
	if ((rsp_buf->len < sizeof(*rsp_header)) || (net_buf_tailroom(rsp_buf) < payload_len)) {
		net_buf_unref(rsp_buf);
		return NULL;
	}
	net_buf_add_mem(rsp_buf, payload, payload_len);
	return rsp_buf;
}

#endif /* IDENTITY_KEY || NRF_IDENTITY */

#ifdef CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY

BUILD_ASSERT(sizeof(struct security_state_response_identity_ecdsa_p256) ==
	     IDENTITY_KEY_SIGNATURE_SIZE);
BUILD_ASSERT(SECURITY_STATE_HASH_SIZE == IDENTITY_KEY_HASH_SIZE);

static int identity_challenge_sign(struct rpc_security_state_response *rsp_header,
				   const uint8_t challenge[16],
				   struct security_state_response_identity_ecdsa_p256 *identity)
{
	uint8_t hash[SECURITY_STATE_HASH_SIZE];
	int rc;

	rc = security_state_hash(SECURITY_STATE_IDENTITY_SIGN_PREFIX,
				 sizeof(SECURITY_STATE_IDENTITY_SIGN_PREFIX) - 1, rsp_header,
				 challenge, hash);
	if (rc != 0) {
		return rc;
	}

	rc = identity_key_sign_hash(hash, identity->signature);
	if ((rc != 0) && (rc != -ENOENT)) {
		LOG_WRN("Identity key signing failed (%d)", rc);
	}
	return rc;
}

#endif /* CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY */

#ifdef CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_NRF_IDENTITY

/* Space for the AT response and the decoded token, with margin for longer tokens */
#define NRF_ATTEST_AT_RSP_SIZE 320
#define NRF_ATTEST_TOKEN_MAX   232
#define NRF_ATTEST_AT_PREFIX   "%ATTESTTOKEN: \""

/* Fixed token layout of the compact format */
#define NRF_ATTEST_MSG_LEN       57
#define NRF_ATTEST_COSE_LEN      77
#define NRF_ATTEST_MSG_UUID      6
#define NRF_ATTEST_MSG_TYPE      22
#define NRF_ATTEST_MSG_FW_HDR    23
#define NRF_ATTEST_MSG_FW_UUID   24
#define NRF_ATTEST_MSG_NONCE_HDR 40
#define NRF_ATTEST_MSG_NONCE     41
#define NRF_ATTEST_COSE_SIG      13
#define CBOR_BSTR_16             0x50
#define CBOR_UINT_INLINE_MAX     23

/* Tag 55799, array(5), payload ID 1, bstr(16) */
static const uint8_t attest_msg_prefix[] = {0xd9, 0xd9, 0xf7, 0x85, 0x01, CBOR_BSTR_16};
/* Tag 18, array(4), bstr(<<{1: -7}>>), {4: h'21'}, nil, bstr(64) */
static const uint8_t attest_cose_prefix[] = {0xd2, 0x84, 0x43, 0xa1, 0x01, 0x26, 0xa1,
					     0x04, 0x41, 0x21, 0xf6, 0x58, 0x40};

BUILD_ASSERT(sizeof(attest_msg_prefix) == NRF_ATTEST_MSG_UUID);
BUILD_ASSERT(sizeof(attest_cose_prefix) == NRF_ATTEST_COSE_SIG);
BUILD_ASSERT(NRF_ATTEST_MSG_NONCE + 16 == NRF_ATTEST_MSG_LEN);
BUILD_ASSERT(sizeof(struct security_state_response_nordic_identity_compact) == 98);

/* Request the attestation token, and split it into the attestation message and COSE_Sign1 */
static int nrf_attest_token_get(const uint8_t challenge[16], uint8_t token[NRF_ATTEST_TOKEN_MAX],
				size_t *msg_len, size_t *cose_len)
{
	char at_rsp[NRF_ATTEST_AT_RSP_SIZE];
	char challenge_hex[2 * 16 + 1];
	char *start, *dot, *end;
	int rc;

#ifdef CONFIG_INFUSE_NRF_MODEM_MONITOR
	if (!lte_modem_monitor_is_at_safe()) {
		return -EAGAIN;
	}
#endif /* CONFIG_INFUSE_NRF_MODEM_MONITOR */

	(void)bin2hex(challenge, 16, challenge_hex, sizeof(challenge_hex));
	rc = nrf_modem_at_cmd(at_rsp, sizeof(at_rsp), "AT%%ATTESTTOKEN=%s", challenge_hex);
	if (rc != 0) {
		/* Negative errno, or positive AT error */
		LOG_WRN("Attestation token request failed (%d)", rc);
		return -EIO;
	}

	/* Response is `%ATTESTTOKEN: "<base64url message>.<base64url COSE_Sign1>"` */
	start = strstr(at_rsp, NRF_ATTEST_AT_PREFIX);
	if (start == NULL) {
		return -EBADMSG;
	}
	start += sizeof(NRF_ATTEST_AT_PREFIX) - 1;
	end = strchr(start, '"');
	dot = (end == NULL) ? NULL : memchr(start, '.', end - start);
	if (dot == NULL) {
		return -EBADMSG;
	}

	rc = base64url_decode(token, NRF_ATTEST_TOKEN_MAX, msg_len, start, dot - start);
	if ((rc != 0) || (*msg_len == 0) || (*msg_len > UINT8_MAX)) {
		return -EBADMSG;
	}
	rc = base64url_decode(token + *msg_len, NRF_ATTEST_TOKEN_MAX - *msg_len, cose_len, dot + 1,
			      end - (dot + 1));
	if ((rc != 0) || (*cose_len == 0)) {
		return -EBADMSG;
	}
	return 0;
}

static bool nrf_attest_token_is_compact(const uint8_t *msg, size_t msg_len, const uint8_t *cose,
					size_t cose_len)
{
	return (msg_len == NRF_ATTEST_MSG_LEN) && (cose_len == NRF_ATTEST_COSE_LEN) &&
	       (memcmp(msg, attest_msg_prefix, sizeof(attest_msg_prefix)) == 0) &&
	       (msg[NRF_ATTEST_MSG_TYPE] <= CBOR_UINT_INLINE_MAX) &&
	       (msg[NRF_ATTEST_MSG_FW_HDR] == CBOR_BSTR_16) &&
	       (msg[NRF_ATTEST_MSG_NONCE_HDR] == CBOR_BSTR_16) &&
	       (memcmp(cose, attest_cose_prefix, sizeof(attest_cose_prefix)) == 0);
}

static struct net_buf *nrf_identity_response(struct net_buf *request,
					     struct rpc_security_state_response *rsp_header,
					     const uint8_t rpc_challenge[16])
{
	struct security_state_response_nordic_identity_compact compact;
	uint8_t full_buf[sizeof(struct security_state_response_nordic_identity_full) +
			 NRF_ATTEST_TOKEN_MAX];
	struct security_state_response_nordic_identity_full *full = (void *)full_buf;
	uint8_t hash[SECURITY_STATE_HASH_SIZE];
	size_t msg_len, cose_len;
	const uint8_t *msg, *cose;
	int rc;

	rsp_header->challenge_response_type = CHALLENGE_RESPONSE_NORDIC_IDENTITY;

	/* Modem challenge binds the token to the security state */
	rc = security_state_hash(SECURITY_STATE_NORDIC_IDENTITY_PREFIX,
				 sizeof(SECURITY_STATE_NORDIC_IDENTITY_PREFIX) - 1, rsp_header,
				 rpc_challenge, hash);
	if (rc == 0) {
		rc = nrf_attest_token_get(hash, full->data, &msg_len, &cose_len);
	}
	if (rc != 0) {
		return NULL;
	}
	msg = full->data;
	cose = full->data + msg_len;

	if (nrf_attest_token_is_compact(msg, msg_len, cose, cose_len)) {
		/* The compact format omits the nonce, so it must be the requested challenge */
		if (memcmp(msg + NRF_ATTEST_MSG_NONCE, hash, 16) != 0) {
			LOG_WRN("Attestation token nonce mismatch");
			return NULL;
		}
		compact.format = SECURITY_STATE_NORDIC_IDENTITY_FORMAT_COMPACT;
		memcpy(compact.device_uuid, msg + NRF_ATTEST_MSG_UUID, sizeof(compact.device_uuid));
		compact.device_type = msg[NRF_ATTEST_MSG_TYPE];
		memcpy(compact.modem_fw_uuid, msg + NRF_ATTEST_MSG_FW_UUID,
		       sizeof(compact.modem_fw_uuid));
		memcpy(compact.signature, cose + NRF_ATTEST_COSE_SIG, sizeof(compact.signature));
		return identity_response(request, rsp_header, &compact, sizeof(compact));
	}

	LOG_WRN("Unexpected attestation token layout (%zu/%zu)", msg_len, cose_len);
	full->format = SECURITY_STATE_NORDIC_IDENTITY_FORMAT_FULL;
	full->attestation_len = msg_len;
	return identity_response(request, rsp_header, full, sizeof(*full) + msg_len + cose_len);
}

#endif /* CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_NRF_IDENTITY */

static struct net_buf *hardware_id_response(struct net_buf *request,
					    struct rpc_security_state_response *rsp_header,
					    const uint8_t rpc_challenge[16])
{
	psa_key_id_t sign_key = infuse_security_device_sign_key();
	struct security_state_response_hw_id challenge_response;
	struct security_state_response_hw_id_encrypted *rsp;
	struct infuse_rpc_rsp_header *header;
	struct net_buf *rsp_buf;
	psa_status_t status;
	size_t olen;

	rsp_header->challenge_response_type = CHALLENGE_RESPONSE_HARDWARE_ID;

	/* Allocate response */
	rsp_buf = rpc_response_simple_req(request, 0, rsp_header, sizeof(*rsp_header));
	if (rsp_buf->len < sizeof(*rsp_header)) {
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
	memcpy(challenge_response.challenge, rpc_challenge, sizeof(challenge_response.challenge));
	memset(challenge_response.hardware_id, 0x00, sizeof(challenge_response.hardware_id));
	(void)hwinfo_get_device_id(challenge_response.hardware_id,
				   sizeof(challenge_response.hardware_id));
	challenge_response.device_id = infuse_device_id();

	/* Encrypt the challenge response */
	sys_csrand_get(rsp->nonce, sizeof(rsp->nonce));
	status = psa_aead_encrypt(sign_key, PSA_ALG_CHACHA20_POLY1305, rsp->nonce,
				  sizeof(rsp->nonce), rsp_header->cloud_public_key,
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

struct net_buf *rpc_command_security_state(struct net_buf *request)
{
	struct rpc_security_state_request *req = (void *)request->data;
	struct rpc_security_state_response rsp_header = {0};
	struct net_buf *rsp_buf __maybe_unused;

	/* Populate security state */
	infuse_security_cloud_public_key(rsp_header.cloud_public_key);
	infuse_security_device_public_key(rsp_header.device_public_key);
	rsp_header.network_id = infuse_security_network_key_identifier();

#ifdef CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY
	struct security_state_response_identity_ecdsa_p256 identity;

	/* Prove identity with the hardware identity key if it has been provisioned */
	rsp_header.challenge_response_type = CHALLENGE_RESPONSE_IDENTITY_ECDSA_P256;
	if (identity_challenge_sign(&rsp_header, req->challenge, &identity) == 0) {
		rsp_buf = identity_response(request, &rsp_header, &identity, sizeof(identity));
		if (rsp_buf != NULL) {
			return rsp_buf;
		}
	}
#endif /* CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY */

#ifdef CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_NRF_IDENTITY
	/* Prove identity with the nRF91 modem attestation token */
	rsp_buf = nrf_identity_response(request, &rsp_header, req->challenge);
	if (rsp_buf != NULL) {
		return rsp_buf;
	}
#endif /* CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_NRF_IDENTITY */

	/* Fallback to the encrypted hardware ID */
	return hardware_id_response(request, &rsp_header, req->challenge);
}
