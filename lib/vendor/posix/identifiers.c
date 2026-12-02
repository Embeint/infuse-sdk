/**
 * @file
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <stdint.h>

#if defined(CONFIG_SOC_SERIES_BSIM_NRFXX)
#include <soc.h>
#endif

#if defined(CONFIG_INFUSE_POSIX_RANDOM_DEVICE_ID)
#include <nsi_host_trampolines.h>
#endif

#if defined(CONFIG_BOARD_NATIVE_SIM)
#include "cmdline.h"
#include "soc.h"
#endif

#define POSIX_DEFAULT_DEVICE_ID 0x0000000001000000ULL

#if defined(CONFIG_BOARD_NATIVE_SIM) && !defined(CONFIG_INFUSE_SECURITY_TEST_CREDENTIALS)

/* Device ID provided on the command line (0 == not provided) */
static uint64_t cmdline_infuse_id;

static void infuse_id_native_options(void)
{
	static struct args_struct_t infuse_id_options[] = {
		{
			.option = "infuse_id",
			.name = "id",
			.type = 'U',
			.dest = (void *)&cmdline_infuse_id,
			.descript = "Infuse-IoT device ID to use instead of the default ID "
				    "(e.g. 0x1000003)",
		},
		ARG_TABLE_ENDMARKER,
	};

	native_add_command_line_opts(infuse_id_options);
}

NATIVE_TASK(infuse_id_native_options, PRE_BOOT_1, 10);

#endif /* CONFIG_BOARD_NATIVE_SIM && !CONFIG_INFUSE_SECURITY_TEST_CREDENTIALS */

#if defined(CONFIG_INFUSE_POSIX_RANDOM_DEVICE_ID)

static uint64_t random_device_id(void)
{
	static uint64_t device_id;
	uint32_t random = 0;
	int fd;

	if (device_id != 0) {
		return device_id;
	}

	/* Use the host RNG, as the native_sim entropy source is seeded with a fixed
	 * value by default, which would result in the same ID on every boot.
	 * O_RDONLY is 0 on all host platforms.
	 */
	fd = nsi_host_open("/dev/urandom", 0);
	if (fd >= 0) {
		(void)nsi_host_read(fd, &random, sizeof(random));
		(void)nsi_host_close(fd);
	}
	device_id = POSIX_DEFAULT_DEVICE_ID | (random & 0x00FFFFFF);
	return device_id;
}

#endif /* CONFIG_INFUSE_POSIX_RANDOM_DEVICE_ID */

uint64_t vendor_infuse_device_id(void)
{
	/* Hardcoded ID */
#if defined(CONFIG_INFUSE_SECURITY_TEST_CREDENTIALS)
	return 0xFFFFFFFFFFFFFFFDULL;
#elif defined(CONFIG_SOC_SERIES_BSIM_NRFXX)
	return 0xB000000000000000ULL + NRF_FICR->DEVICEADDR[0];
#else
#if defined(CONFIG_BOARD_NATIVE_SIM)
	if (cmdline_infuse_id != 0) {
		return cmdline_infuse_id;
	}
#endif /* CONFIG_BOARD_NATIVE_SIM */
#if defined(CONFIG_INFUSE_POSIX_RANDOM_DEVICE_ID)
	return random_device_id();
#else
	return POSIX_DEFAULT_DEVICE_ID;
#endif /* CONFIG_INFUSE_POSIX_RANDOM_DEVICE_ID */
#endif /* CONFIG_INFUSE_SECURITY_TEST_CREDENTIALS */
}
