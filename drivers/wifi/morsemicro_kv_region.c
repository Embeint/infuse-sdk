/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <string.h>

#include <zephyr/logging/log.h>
#include <zephyr/net/wifi.h>

#include <morsemicro/region.h>

#include <infuse/fs/kv_store.h>
#include <infuse/fs/kv_types.h>

LOG_MODULE_REGISTER(morsemicro_kv_region, LOG_LEVEL_INF);

const char *morsemicro_boot_region(void)
{
	/* Referenced by the driver for its lifetime */
	static char region[WIFI_COUNTRY_CODE_LEN + 1];
	KV_KEY_TYPE(KV_KEY_WIFI_REGION) kv_region;

	if (KV_STORE_READ(KV_KEY_WIFI_REGION, &kv_region) != sizeof(kv_region)) {
		return CONFIG_WIFI_MORSEMICRO_REGION;
	}
	memcpy(region, kv_region.country_code, WIFI_COUNTRY_CODE_LEN);
	region[WIFI_COUNTRY_CODE_LEN] = '\0';
	LOG_INF("Boot region %s", region);
	return region;
}
