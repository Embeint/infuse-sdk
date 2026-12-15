/**
 * @file
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <zephyr/ztest.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/drivers/hwinfo.h>

#include <infuse/common_boot.h>
#include <infuse/types.h>
#include <infuse/security.h>
#include <infuse/identifiers.h>
#include <infuse/fs/kv_store.h>
#include <infuse/fs/kv_types.h>
#include <infuse/rpc/types.h>
#include <infuse/rpc/commands/security_state.h>
#include <infuse/epacket/packet.h>
#include <infuse/epacket/interface/epacket_dummy.h>
#include <infuse/crypto/identity_key.h>
#ifdef CONFIG_INFUSE_NRF_MODEM_LIB_SIM
#include <infuse/lib/nrf_modem_lib_sim.h>
#endif /* CONFIG_INFUSE_NRF_MODEM_LIB_SIM */

#include <psa/crypto.h>

static void send_security_state_command(uint32_t request_id, uint8_t challenge[16])
{
	const struct device *epacket_dummy = DEVICE_DT_GET(DT_NODELABEL(epacket_dummy));
	struct epacket_dummy_frame header = {
		.type = INFUSE_RPC_CMD,
		.auth = EPACKET_AUTH_NETWORK,
		.flags = 0x0000,
	};
	struct rpc_security_state_request params = {
		.header =
			{
				.request_id = request_id,
				.command_id = RPC_ID_SECURITY_STATE,
			},
	};
	memcpy(params.challenge, challenge, sizeof(params.challenge));

	/* Push command at RPC server */
	epacket_dummy_receive(epacket_dummy, &header, &params, sizeof(params));
}

static struct net_buf *expect_security_state_response(uint32_t request_id)
{
	struct k_fifo *response_queue = epacket_dummmy_transmit_fifo_get();
	struct rpc_security_state_response *response;
	struct net_buf *rsp;

	zassert_not_null(response_queue);

	/* Response was sent */
	rsp = k_fifo_get(response_queue, K_SECONDS(10));
	zassert_not_null(rsp);
	net_buf_pull_mem(rsp, sizeof(struct epacket_dummy_frame));
	response = (void *)rsp->data;

	/* Parameters match what we expect */
	zassert_equal(request_id, response->header.request_id);
	zassert_equal(0, response->header.return_code);

	/* Return the response */
	return rsp;
}

/* Whether the device is expected to respond with the identity key */
static bool identity_key_expected(void)
{
#ifdef CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY
	uint8_t public_key[IDENTITY_KEY_PUBLIC_KEY_SIZE];

	return identity_key_public_key(public_key) == 0;
#else
	return false;
#endif /* CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY */
}

#if defined(CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY) ||                               \
	defined(CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_NRF_IDENTITY)

static void security_state_hash(const char *prefix, struct rpc_security_state_response *response,
				const uint8_t challenge[16], const uint8_t hardware_id[16],
				uint8_t hash[32])
{
	psa_hash_operation_t operation = PSA_HASH_OPERATION_INIT;
	uint8_t device_id[sizeof(uint64_t)];
	size_t hash_len;

	sys_put_le64(infuse_device_id(), device_id);
	zassert_equal(PSA_SUCCESS, psa_hash_setup(&operation, PSA_ALG_SHA_256));
	zassert_equal(PSA_SUCCESS, psa_hash_update(&operation, prefix, strlen(prefix)));
	zassert_equal(PSA_SUCCESS, psa_hash_update(&operation, response->cloud_public_key, 69));
	zassert_equal(PSA_SUCCESS, psa_hash_update(&operation, challenge, 16));
	zassert_equal(PSA_SUCCESS, psa_hash_update(&operation, hardware_id, 16));
	zassert_equal(PSA_SUCCESS, psa_hash_update(&operation, device_id, sizeof(device_id)));
	zassert_equal(PSA_SUCCESS, psa_hash_finish(&operation, hash, 32, &hash_len));
}

#endif /* IDENTITY_KEY || NRF_IDENTITY */

#ifdef CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY

static void validate_identity_response(struct net_buf *rsp, const uint8_t challenge[16],
				       const uint8_t hardware_id[16])
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	struct rpc_security_state_response *response = (void *)rsp->data;
	struct security_state_response_identity_ecdsa_p256 *identity =
		(void *)response->challenge_response;
	uint8_t public_key[IDENTITY_KEY_PUBLIC_KEY_SIZE];
	uint8_t hash[IDENTITY_KEY_HASH_SIZE];
	psa_key_id_t key_id;

	zassert_equal(CHALLENGE_RESPONSE_IDENTITY_ECDSA_P256, response->challenge_response_type);
	zassert_equal(sizeof(*identity), rsp->len - sizeof(*response));

	zassert_equal(0, identity_key_public_key(public_key));
	psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
	psa_set_key_bits(&attr, 256);
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_HASH);
	psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
	zassert_equal(PSA_SUCCESS, psa_import_key(&attr, public_key, sizeof(public_key), &key_id));

	/* Signature over the expected message is valid */
	security_state_hash(SECURITY_STATE_IDENTITY_SIGN_PREFIX, response, challenge, hardware_id,
			    hash);
	zassert_equal(PSA_SUCCESS,
		      psa_verify_hash(key_id, PSA_ALG_ECDSA(PSA_ALG_SHA_256), hash, sizeof(hash),
				      identity->signature, sizeof(identity->signature)));

	/* Signature does not validate a different response type (downgrade) */
	response->challenge_response_type = CHALLENGE_RESPONSE_HARDWARE_ID;
	security_state_hash(SECURITY_STATE_IDENTITY_SIGN_PREFIX, response, challenge, hardware_id,
			    hash);
	zassert_equal(PSA_ERROR_INVALID_SIGNATURE,
		      psa_verify_hash(key_id, PSA_ALG_ECDSA(PSA_ALG_SHA_256), hash, sizeof(hash),
				      identity->signature, sizeof(identity->signature)));

	zassert_equal(PSA_SUCCESS, psa_destroy_key(key_id));
}

#endif /* CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY */

#ifdef CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_NRF_IDENTITY

static const uint8_t sim_device_uuid[16] = NRF_MODEM_LIB_SIM_ATTEST_DEVICE_UUID;
static const uint8_t sim_fw_uuid[16] = NRF_MODEM_LIB_SIM_ATTEST_FW_UUID;
/* Tag 18, array(4), bstr(<<{1: -7}>>), {4: h'21'}, nil, bstr(64) */
static const uint8_t cose_prefix[] = {0xd2, 0x84, 0x43, 0xa1, 0x01, 0x26, 0xa1,
				      0x04, 0x41, 0x21, 0xf6, 0x58, 0x40};

static void expected_binding(struct rpc_security_state_response *response,
			     const uint8_t challenge[16], const uint8_t hardware_id[16],
			     uint8_t binding[16])
{
	uint8_t hash[32];

	security_state_hash(SECURITY_STATE_NORDIC_IDENTITY_PREFIX, response, challenge, hardware_id,
			    hash);
	memcpy(binding, hash, 16);
}

static void validate_signature_pattern(const uint8_t signature[64])
{
	for (int i = 0; i < 64; i++) {
		zassert_equal(i, signature[i]);
	}
}

static void validate_nrf_identity_compact(struct net_buf *rsp, const uint8_t challenge[16],
					  const uint8_t hardware_id[16])
{
	struct rpc_security_state_response *response = (void *)rsp->data;
	struct security_state_response_nordic_identity_compact *compact =
		(void *)response->challenge_response;
	uint8_t binding[16], requested[16];

	zassert_equal(CHALLENGE_RESPONSE_NORDIC_IDENTITY, response->challenge_response_type);
	zassert_equal(sizeof(*compact), rsp->len - sizeof(*response));
	zassert_equal(SECURITY_STATE_NORDIC_IDENTITY_FORMAT_COMPACT, compact->format);
	zassert_mem_equal(sim_device_uuid, compact->device_uuid, sizeof(sim_device_uuid));
	zassert_equal(NRF_MODEM_LIB_SIM_ATTEST_DEVICE_TYPE, compact->device_type);
	zassert_mem_equal(sim_fw_uuid, compact->modem_fw_uuid, sizeof(sim_fw_uuid));
	validate_signature_pattern(compact->signature);

	/* The modem was asked to attest the binding of the security state */
	zassert_true(nrf_modem_lib_sim_attest_challenge_get(requested));
	expected_binding(response, challenge, hardware_id, binding);
	zassert_mem_equal(binding, requested, sizeof(binding));

	/* Binding commits to the response type */
	response->challenge_response_type = CHALLENGE_RESPONSE_HARDWARE_ID;
	expected_binding(response, challenge, hardware_id, binding);
	zassert_true(memcmp(binding, requested, sizeof(binding)) != 0);
}

#endif /* CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_NRF_IDENTITY */

static void validate_hardware_id_response(struct net_buf *rsp, const uint8_t challenge[16],
					  const uint8_t hardware_id[16])
{
	psa_key_id_t sign_key = infuse_security_device_sign_key();
	struct rpc_security_state_response *response = (void *)rsp->data;
	struct security_state_response_hw_id_encrypted *hwid_encrypted =
		(void *)response->challenge_response;
	struct security_state_response_hw_id hwid;
	psa_status_t status;
	size_t olen;

	zassert_not_equal(PSA_KEY_ID_NULL, sign_key);

	/* Validate challenge response */
	zassert_equal(CHALLENGE_RESPONSE_HARDWARE_ID, response->challenge_response_type);
	/* Nonce + Challenge + Secret + ID + Tag */
	zassert_equal(12 + 16 + 16 + 8 + 16, rsp->len - sizeof(*response));

	/* Encrypted challenge can be decrypted */
	status = psa_aead_decrypt(sign_key, PSA_ALG_CHACHA20_POLY1305, hwid_encrypted->nonce,
				  sizeof(hwid_encrypted->nonce), response->cloud_public_key, 69,
				  (void *)&hwid_encrypted->ciphertext,
				  sizeof(hwid_encrypted->ciphertext), (void *)&hwid, sizeof(hwid),
				  &olen);
	zassert_equal(PSA_SUCCESS, status);
	zassert_equal(sizeof(hwid), olen);

	/* Challenge contents */
	zassert_equal(infuse_device_id(), hwid.device_id);
	zassert_mem_equal(challenge, hwid.challenge, 16);
	zassert_mem_equal(hardware_id, hwid.hardware_id, sizeof(hwid.hardware_id));
}

ZTEST(rpc_command_security_state, test_security_state)
{
	uint8_t hw_id[16] = {0x00};
	uint8_t challenge[16];
	struct net_buf *rsp;

	hwinfo_get_device_id(hw_id, sizeof(hw_id));

	/* Get random challenge bytes */
	sys_rand_get(challenge, sizeof(challenge));

	send_security_state_command(0x100, challenge);
	rsp = expect_security_state_response(0x100);

	if (identity_key_expected()) {
#ifdef CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY
		validate_identity_response(rsp, challenge, hw_id);
#endif /* CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY */
	} else if (IS_ENABLED(CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_NRF_IDENTITY)) {
#ifdef CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_NRF_IDENTITY
		validate_nrf_identity_compact(rsp, challenge, hw_id);
#endif /* CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_NRF_IDENTITY */
	} else {
		validate_hardware_id_response(rsp, challenge, hw_id);
	}
	net_buf_unref(rsp);
}

#ifdef CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_NRF_IDENTITY

ZTEST(rpc_command_security_state, test_nrf_identity_full)
{
	struct rpc_security_state_response *response;
	struct security_state_response_nordic_identity_full *full;
	uint8_t hw_id[16] = {0x00};
	uint8_t challenge[16], binding[16];
	const uint8_t *msg, *cose;
	struct net_buf *rsp;

	hwinfo_get_device_id(hw_id, sizeof(hw_id));
	sys_rand_get(challenge, sizeof(challenge));

	/* Token layout that the compact format can't represent */
	nrf_modem_lib_sim_attest_mode_set(NRF_MODEM_LIB_SIM_ATTEST_NON_STANDARD);
	send_security_state_command(0x101, challenge);
	rsp = expect_security_state_response(0x101);
	response = (void *)rsp->data;
	full = (void *)response->challenge_response;

	zassert_equal(CHALLENGE_RESPONSE_NORDIC_IDENTITY, response->challenge_response_type);
	zassert_equal(SECURITY_STATE_NORDIC_IDENTITY_FORMAT_FULL, full->format);
	/* Two byte device type */
	zassert_equal(58, full->attestation_len);
	zassert_equal(sizeof(*full) + 58 + 77, rsp->len - sizeof(*response));
	msg = full->data;
	cose = full->data + full->attestation_len;

	/* Attestation message contents */
	zassert_mem_equal(sim_device_uuid, msg + 6, sizeof(sim_device_uuid));
	zassert_equal(0x18, msg[22]);
	zassert_equal(NRF_MODEM_LIB_SIM_ATTEST_DEVICE_TYPE_NON_STANDARD, msg[23]);
	zassert_mem_equal(sim_fw_uuid, msg + 25, sizeof(sim_fw_uuid));

	/* Nonce is the binding of the security state */
	expected_binding(response, challenge, hw_id, binding);
	zassert_mem_equal(binding, msg + 42, sizeof(binding));

	/* COSE_Sign1 is forwarded unchanged */
	zassert_mem_equal(cose_prefix, cose, sizeof(cose_prefix));
	validate_signature_pattern(cose + sizeof(cose_prefix));

	nrf_modem_lib_sim_attest_mode_set(NRF_MODEM_LIB_SIM_ATTEST_STANDARD);
	net_buf_unref(rsp);
}

ZTEST(rpc_command_security_state, test_nrf_identity_wrong_nonce)
{
	uint8_t hw_id[16] = {0x00};
	uint8_t challenge[16];
	struct net_buf *rsp;

	hwinfo_get_device_id(hw_id, sizeof(hw_id));
	sys_rand_get(challenge, sizeof(challenge));

	/* Token not bound to the request falls back to the hardware ID */
	nrf_modem_lib_sim_attest_mode_set(NRF_MODEM_LIB_SIM_ATTEST_WRONG_NONCE);
	send_security_state_command(0x104, challenge);
	rsp = expect_security_state_response(0x104);
	validate_hardware_id_response(rsp, challenge, hw_id);

	nrf_modem_lib_sim_attest_mode_set(NRF_MODEM_LIB_SIM_ATTEST_STANDARD);
	net_buf_unref(rsp);
}

ZTEST(rpc_command_security_state, test_nrf_identity_modem_error)
{
	uint8_t hw_id[16] = {0x00};
	uint8_t challenge[16];
	struct net_buf *rsp;

	hwinfo_get_device_id(hw_id, sizeof(hw_id));
	sys_rand_get(challenge, sizeof(challenge));

	/* Modem failure falls back to the hardware ID */
	nrf_modem_lib_sim_attest_mode_set(NRF_MODEM_LIB_SIM_ATTEST_ERROR);
	send_security_state_command(0x102, challenge);
	rsp = expect_security_state_response(0x102);
	validate_hardware_id_response(rsp, challenge, hw_id);

	nrf_modem_lib_sim_attest_mode_set(NRF_MODEM_LIB_SIM_ATTEST_STANDARD);
	net_buf_unref(rsp);
}

ZTEST(rpc_command_security_state, test_nrf_identity_too_large)
{
	const size_t overhead = sizeof(struct epacket_dummy_frame) +
				DT_PROP(DT_NODELABEL(epacket_dummy), footer_size) +
				sizeof(struct rpc_security_state_response);
	uint8_t hw_id[16] = {0x00};
	uint8_t challenge[16];
	struct net_buf *rsp;

	hwinfo_get_device_id(hw_id, sizeof(hw_id));
	sys_rand_get(challenge, sizeof(challenge));

	/* Room for the hardware ID response, but not the attestation token */
	epacket_dummy_set_max_packet(overhead +
				     sizeof(struct security_state_response_hw_id_encrypted));
	send_security_state_command(0x103, challenge);
	rsp = expect_security_state_response(0x103);
	validate_hardware_id_response(rsp, challenge, hw_id);

	epacket_dummy_set_max_packet(CONFIG_EPACKET_PACKET_SIZE_MAX);
	net_buf_unref(rsp);
}

#endif /* CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_NRF_IDENTITY */

ZTEST_SUITE(rpc_command_security_state, NULL, NULL, NULL, NULL, NULL);
