/**
 * @file
 * @copyright 2025 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <stdio.h>
#include <string.h>

#include <zephyr/logging/log.h>
#include <zephyr/sys/base64.h>
#include <zephyr/sys/util.h>

#include <nrf_socket.h>
#include <nrf_modem.h>
#include <nrf_modem_at.h>
#include <modem/lte_lc.h>
#include <modem/nrf_modem_lib.h>

#include <infuse/lib/nrf_modem_lib_sim.h>

LOG_MODULE_REGISTER(nrf_modem_sim, LOG_LEVEL_INF);

static char input_buffer[256];
static char output_buffer[256];
static nrf_modem_at_notif_handler_t at_handler;
static bool is_init;
static uint8_t rsrp_stored = 255;
static uint8_t rsrq_stored = 255;
static bool cesq_subscribed;
static enum nrf_modem_lib_sim_attest_mode attest_mode;
static uint8_t attest_challenge[16];
static bool attest_challenge_valid;

int nrf_modem_at_sem_timeout_set(int timeout_ms)
{
	ARG_UNUSED(timeout_ms);

	return 0;
}

bool nrf_modem_is_initialized(void)
{
	return is_init;
}

int nrf_modem_lib_init(void)
{
	int err = 0;

	is_init = true;

	STRUCT_SECTION_FOREACH(nrf_modem_lib_init_cb, e) {
		LOG_DBG("Modem init callback: %p", e->callback);
		e->callback(err, e->context);
	}
	return 0;
}

int nrf_setdnsaddr(int family, const void *in_addr, nrf_socklen_t in_size)
{
	ARG_UNUSED(family);
	ARG_UNUSED(in_addr);
	ARG_UNUSED(in_size);

	return -1;
}

int nrf_inet_pton(int af, const char *src, void *dst)
{
	ARG_UNUSED(af);
	ARG_UNUSED(src);
	ARG_UNUSED(dst);

	return -1;
}

int nrf_modem_at_notif_handler_set(nrf_modem_at_notif_handler_t callback)
{
	at_handler = callback;
	return 0;
}

void nrf_modem_lib_sim_send_at(const char *msg)
{
	LOG_DBG("%s", msg);
	at_handler(msg);
}

void nrf_modem_lib_sim_signal_strength(uint8_t rsrp, uint8_t rsrq)
{
	rsrp_stored = rsrp;
	rsrq_stored = rsrq;

	if (cesq_subscribed && (at_handler != NULL)) {
		/* Threshold indices are not used by the monitor */
		snprintf(output_buffer, sizeof(output_buffer), "%%CESQ: %d,0,%d,0\r\n", rsrp, rsrq);
		at_handler(output_buffer);
	}
}

int nrf_modem_at_printf(const char *fmt, ...)
{
	va_list args;

	/* Generate command */
	va_start(args, fmt);
	(void)vsnprintf(input_buffer, sizeof(input_buffer), fmt, args);
	va_end(args);

	LOG_INF("%s: %s", __func__, input_buffer);
	if (strcmp(input_buffer, "AT%CESQ=1") == 0) {
		cesq_subscribed = true;
	} else if (strcmp(input_buffer, "AT%CESQ=0") == 0) {
		cesq_subscribed = false;
	}
	return 0;
}

int nrf_modem_at_scanf(const char *cmd, const char *fmt, ...)
{
	const char *out = NULL;
	va_list args;
	int found;

	if (strstr("AT+CGMM", cmd)) {
		out = CONFIG_INFUSE_NRF_MODEM_LIB_SIM_MODEL "\nOK";
	} else if (strstr("AT+CGMR", cmd)) {
		out = CONFIG_INFUSE_NRF_MODEM_LIB_SIM_FIRMWARE "\nOK";
	} else if (strstr("AT+CGSN=0", cmd)) {
		out = CONFIG_INFUSE_NRF_MODEM_LIB_SIM_ESN "\nOK";
	} else if (strstr("AT+CGSN=1", cmd)) {
		out = "+CGSN: \"" CONFIG_INFUSE_NRF_MODEM_LIB_SIM_IMEI "\"\nOK";
	} else if (strstr("AT+CIMI", cmd)) {
		out = CONFIG_INFUSE_NRF_MODEM_LIB_SIM_IMSI "\nOK";
	} else if (strstr("AT%XICCID", cmd)) {
		out = "%XICCID: " CONFIG_INFUSE_NRF_MODEM_LIB_SIM_UICC "\nOK";
	} else if (strstr("AT+CESQ", cmd)) {
		snprintf(output_buffer, sizeof(output_buffer), "+CESQ: 99,99,255,255,%d,%d\nOK",
			 rsrq_stored, rsrp_stored);
		out = output_buffer;
	} else if (strstr("AT%XMONITOR", cmd)) {
		out = "%XMONITOR: "
		      "5,\"\",\"\",\"50501\",\"702A\",7,28,\"08C3BD0C\",103,9410,27,21,\"\","
		      "\"00001000\",\"00101101\",\"01011111\"\r\nOK\r\n";
	} else if (strstr("AT%XCONNSTAT?", cmd)) {
		out = "%XCONNSTAT: 0,0,18,6,0,0";
	}
	if (out == NULL) {
		LOG_WRN("Didn't handle %s %s", cmd, fmt);
		return 0;
	}
	LOG_INF("%s: %s\n%s", __func__, cmd, out);

	va_start(args, fmt);
	found = vsscanf(out, fmt, args);
	va_end(args);
	return found;
}

void nrf_modem_lib_sim_attest_mode_set(enum nrf_modem_lib_sim_attest_mode mode)
{
	attest_mode = mode;
}

bool nrf_modem_lib_sim_attest_challenge_get(uint8_t challenge[16])
{
	bool valid = attest_challenge_valid;

	memcpy(challenge, attest_challenge, sizeof(attest_challenge));
	attest_challenge_valid = false;
	return valid;
}

static int attest_token_cmd(char *buf, size_t len, const char *hex)
{
	static const uint8_t device_uuid[16] = NRF_MODEM_LIB_SIM_ATTEST_DEVICE_UUID;
	static const uint8_t fw_uuid[16] = NRF_MODEM_LIB_SIM_ATTEST_FW_UUID;
	static const uint8_t msg_prefix[] = {0xd9, 0xd9, 0xf7, 0x85, 0x01, 0x50};
	static const uint8_t cose_prefix[] = {0xd2, 0x84, 0x43, 0xa1, 0x01, 0x26, 0xa1,
					      0x04, 0x41, 0x21, 0xf6, 0x58, 0x40};
	char msg_b64[96], cose_b64[112];
	uint8_t msg[64], cose[80];
	size_t msg_len = 0;
	size_t b64_len;
	int written;

	if ((attest_mode == NRF_MODEM_LIB_SIM_ATTEST_ERROR) || (strlen(hex) != 32) ||
	    (hex2bin(hex, 32, attest_challenge, sizeof(attest_challenge)) != 16)) {
		/* Generic AT `ERROR` */
		return 65536;
	}
	attest_challenge_valid = true;

	memcpy(msg, msg_prefix, sizeof(msg_prefix));
	msg_len += sizeof(msg_prefix);
	memcpy(msg + msg_len, device_uuid, sizeof(device_uuid));
	msg_len += sizeof(device_uuid);
	if (attest_mode != NRF_MODEM_LIB_SIM_ATTEST_NON_STANDARD) {
		msg[msg_len++] = NRF_MODEM_LIB_SIM_ATTEST_DEVICE_TYPE;
	} else {
		/* CBOR uint8 */
		msg[msg_len++] = 0x18;
		msg[msg_len++] = NRF_MODEM_LIB_SIM_ATTEST_DEVICE_TYPE_NON_STANDARD;
	}
	msg[msg_len++] = 0x50;
	memcpy(msg + msg_len, fw_uuid, sizeof(fw_uuid));
	msg_len += sizeof(fw_uuid);
	msg[msg_len++] = 0x50;
	memcpy(msg + msg_len, attest_challenge, sizeof(attest_challenge));
	if (attest_mode == NRF_MODEM_LIB_SIM_ATTEST_WRONG_NONCE) {
		msg[msg_len] ^= 0xFF;
	}
	msg_len += sizeof(attest_challenge);

	memcpy(cose, cose_prefix, sizeof(cose_prefix));
	for (int i = 0; i < 64; i++) {
		cose[sizeof(cose_prefix) + i] = i;
	}

	(void)base64url_encode(msg_b64, sizeof(msg_b64), &b64_len, msg, msg_len);
	(void)base64url_encode(cose_b64, sizeof(cose_b64), &b64_len, cose,
			       sizeof(cose_prefix) + 64);
	written = snprintf(buf, len, "%%ATTESTTOKEN: \"%s.%s\"\r\nOK\r\n", msg_b64, cose_b64);
	return (written >= len) ? -E2BIG : 0;
}

int nrf_modem_at_cmd(void *buf, size_t len, const char *fmt, ...)
{
	va_list args;

	/* Generate command */
	va_start(args, fmt);
	(void)vsnprintf(input_buffer, sizeof(input_buffer), fmt, args);
	va_end(args);

	LOG_INF("%s: %s", __func__, input_buffer);

	if (strncmp(input_buffer, "AT%ATTESTTOKEN=", 15) == 0) {
		return attest_token_cmd(buf, len, input_buffer + 15);
	}
	return 0;
}

void lte_net_if_modem_fault_app_handler(struct nrf_modem_fault_info *fault_info);

void nrf_modem_fault_handler(struct nrf_modem_fault_info *fault_info)
{
	/* Normally this is routed through `lte_net_if.c` */
	lte_net_if_modem_fault_app_handler(fault_info);
}

static char pdn_default_apn[32];
static enum lte_lc_pdn_family pdn_default_fam;

int pdn_ctx_configure(uint8_t cid, const char *apn, enum lte_lc_pdn_family family,
		      struct lte_lc_pdn_pdp_context_opts *opt)
{
	ARG_UNUSED(opt);

	if (cid != 0) {
		return 0;
	}
	strncpy(pdn_default_apn, apn, sizeof(pdn_default_apn));
	pdn_default_fam = family;
	return 0;
}

void nrf_modem_lib_sim_default_pdn_ctx(const char **apn, enum lte_lc_pdn_family *family)
{
	*apn = pdn_default_apn;
	*family = pdn_default_fam;
}
