/**
 * @file
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <string.h>

#include <zephyr/sys/util.h>

#include <soc.h>
#include <stm32_ll_utils.h>

#include <infuse/identifiers.h>

#ifdef CONFIG_SOC_SERIES_STM32L4X
/* Not provided by the STM32L4 device headers */
#define FLASH_OTP_BASE 0x1FFF7000
#endif

#ifndef FLASH_OTP_BASE
#error Unknown SOC series
#endif

struct stm32_otp_structure {
	uint64_t infuse_device_id;
};

/* MurmurHash3 64 bit finalizer */
static uint64_t mix64(uint64_t h)
{
	h ^= h >> 33;
	h *= 0xff51afd7ed558ccdULL;
	h ^= h >> 33;
	h *= 0xc4ceb9fe1a85ec53ULL;
	h ^= h >> 33;
	return h;
}

/* 48 bit address derived from the factory programmed 96 bit unique ID.
 *
 * The UID encodes the lot number, wafer number and wafer coordinates, so it is
 * hashed to spread the entropy across the output bits. The result is formatted
 * such that it is both a static random Bluetooth address (top two bits set) and,
 * when interpreted as a MAC address, a locally administered unicast address.
 */
static uint64_t stm32_uid_addr48(void)
{
	const uint64_t uid_low = ((uint64_t)LL_GetUID_Word1() << 32) | LL_GetUID_Word0();
	const uint64_t hash = mix64(uid_low ^ mix64(LL_GetUID_Word2()));
	/* First octet: static random (0b11xxxxxx), locally administered (bit 1), unicast (bit 0) */
	const uint64_t mask = 0x3FFFFFFFFFFFULL & ~BIT64(40);

	return BLUETOOTH_STATIC_RANDOM_PREFIX | BIT64(41) | (hash & mask);
}

uint64_t vendor_infuse_device_id(void)
{
	struct stm32_otp_structure readout;

	memcpy(&readout, (const void *)FLASH_OTP_BASE, sizeof(readout));

	if (readout.infuse_device_id == UINT64_MAX) {
		/* Device not provisioned, generate a locally administered address from the
		 * factory programmed unique ID.
		 */
		return local_infuse_device_id_from_bt(stm32_uid_addr48());
	}

	return readout.infuse_device_id;
}
