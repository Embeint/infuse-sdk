/**
 * @file
 * @brief Simulated nRF modem library control
 * @copyright 2025 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#ifndef INFUSE_SDK_INCLUDE_INFUSE_LIB_NRF_MODEM_LIB_SIM_H_
#define INFUSE_SDK_INCLUDE_INFUSE_LIB_NRF_MODEM_LIB_SIM_H_

#include <modem/lte_lc.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup nrf_modem_lib_sim_apis Simulated nRF modem library
 * @ingroup infuse_lib
 * @{
 */

/**
 * @brief Query currently configured default PDN context
 *
 * @param apn Access Point Name
 * @param family IP family
 */
void nrf_modem_lib_sim_default_pdn_ctx(const char **apn, enum lte_lc_pdn_family *family);

/**
 * @brief Set reported signal strength and quality
 *
 * Value is returned by subsequent `AT+CESQ` queries. If `AT%CESQ=1` has been
 * run, a `%CESQ` notification is also generated.
 *
 * @param rsrp Raw RSRP index
 * @param rsrq Raw RSRQ index
 */
void nrf_modem_lib_sim_signal_strength(uint8_t rsrp, uint8_t rsrq);

/**
 * @brief Push an AT message through the system
 *
 * @param msg AT message
 */
void nrf_modem_lib_sim_send_at(const char *msg);

/** Device UUID in simulated attestation tokens */
#define NRF_MODEM_LIB_SIM_ATTEST_DEVICE_UUID                                                       \
	{0x50, 0x36, 0x39, 0x53, 0x32, 0x34, 0x44, 0xb0,                                           \
	 0x80, 0x1e, 0x05, 0x1c, 0xc1, 0xcd, 0xdd, 0x36}
/** Modem firmware UUID in simulated attestation tokens */
#define NRF_MODEM_LIB_SIM_ATTEST_FW_UUID                                                           \
	{0x11, 0x86, 0x6d, 0xbb, 0x3d, 0x51, 0x42, 0x26,                                           \
	 0x80, 0x98, 0x59, 0xdc, 0x6b, 0x9b, 0x5a, 0x50}
/** Device type in simulated attestation tokens, in the standard layout */
#define NRF_MODEM_LIB_SIM_ATTEST_DEVICE_TYPE              4
/** Device type in simulated attestation tokens, in the non-standard layout */
#define NRF_MODEM_LIB_SIM_ATTEST_DEVICE_TYPE_NON_STANDARD 24

/** Simulated `AT%ATTESTTOKEN` behaviour */
enum nrf_modem_lib_sim_attest_mode {
	/** Token with the layout of current modem firmware */
	NRF_MODEM_LIB_SIM_ATTEST_STANDARD,
	/** Token with a two byte CBOR device type, so a different layout */
	NRF_MODEM_LIB_SIM_ATTEST_NON_STANDARD,
	/** Standard layout token whose nonce is not the requested challenge */
	NRF_MODEM_LIB_SIM_ATTEST_WRONG_NONCE,
	/** Command fails with `ERROR` */
	NRF_MODEM_LIB_SIM_ATTEST_ERROR,
};

/**
 * @brief Configure the simulated `AT%ATTESTTOKEN` command
 *
 * Simulated tokens contain the requested challenge as the nonce, and a signature whose byte
 * `i` has the value `i`.
 *
 * @param mode Token behaviour
 */
void nrf_modem_lib_sim_attest_mode_set(enum nrf_modem_lib_sim_attest_mode mode);

/**
 * @brief Get the challenge of the last `AT%ATTESTTOKEN` command
 *
 * @param challenge Output challenge
 *
 * @retval true A challenge was requested since the last call
 * @retval false No challenge was requested
 */
bool nrf_modem_lib_sim_attest_challenge_get(uint8_t challenge[16]);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* INFUSE_SDK_INCLUDE_INFUSE_LIB_NRF_MODEM_LIB_SIM_H_ */
