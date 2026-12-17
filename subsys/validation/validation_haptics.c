/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/haptics.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/sys/util.h>

#ifdef CONFIG_HAPTICS_DRV2605
#include <zephyr/drivers/haptics/drv2605.h>
#endif /* CONFIG_HAPTICS_DRV2605 */

#include <infuse/validation/core.h>
#include <infuse/validation/haptics.h>

#define TEST "HAPTICS"

/* Time allowed for the effect to play before stopping the output */
#define EFFECT_DURATION_MS 1000

#ifdef CONFIG_HAPTICS_DRV2605

#define DRV2605_ACTUATOR_LRA 1

struct drv2605_instance {
	const struct device *dev;
	bool lra;
};

#define DRV2605_INSTANCE(node)                                                                     \
	{                                                                                          \
		.dev = DEVICE_DT_GET(node),                                                        \
		.lra = DT_ENUM_IDX(node, actuator_mode) == DRV2605_ACTUATOR_LRA,                   \
	},

static const struct drv2605_instance drv2605_instances[] = {
	DT_FOREACH_STATUS_OKAY(ti_drv2605, DRV2605_INSTANCE)};

static int effect_configure(const struct device *dev)
{
	struct drv2605_rom_data rom_data = {
		.trigger = DRV2605_MODE_INTERNAL_TRIGGER,
		.library = DRV2605_LIBRARY_TS2200_A,
		/* Strong Click - 100%, pause, Buzz 1 - 100% */
		.seq_regs = {1, DRV2605_WAVEFORM_SEQUENCER_WAIT_MS(200), 47},
	};
	union drv2605_config_data config_data = {
		.rom_data = &rom_data,
	};

	for (int i = 0; i < ARRAY_SIZE(drv2605_instances); i++) {
		if (drv2605_instances[i].dev != dev) {
			continue;
		}
		if (drv2605_instances[i].lra) {
			rom_data.library = DRV2605_LIBRARY_LRA;
		}
		return drv2605_haptic_config(dev, DRV2605_HAPTICS_SOURCE_ROM, &config_data);
	}
	/* Not a DRV2605, play whatever the driver is configured for */
	return 0;
}

#else

static int effect_configure(const struct device *dev)
{
	ARG_UNUSED(dev);

	/* Play whatever the driver is configured for */
	return 0;
}

#endif /* CONFIG_HAPTICS_DRV2605 */

static int haptics_output(const struct device *dev)
{
	int rc;

	rc = effect_configure(dev);
	if (rc < 0) {
		VALIDATION_REPORT_ERROR(TEST, "Effect configuration (%d)", rc);
		return rc;
	}

	rc = haptics_start_output(dev);
	if (rc < 0) {
		VALIDATION_REPORT_ERROR(TEST, "haptics_start_output (%d)", rc);
		return rc;
	}

	k_sleep(K_MSEC(EFFECT_DURATION_MS));

	rc = haptics_stop_output(dev);
	if (rc < 0) {
		VALIDATION_REPORT_ERROR(TEST, "haptics_stop_output (%d)", rc);
	}
	return rc;
}

int infuse_validation_haptics(const struct device *dev, uint8_t flags)
{
	int rc;

	VALIDATION_REPORT_INFO(TEST, "DEV=%s", dev->name);

	/* Check init succeeded */
	if (!device_is_ready(dev)) {
		VALIDATION_REPORT_ERROR(TEST, "Device not ready");
		rc = -ENODEV;
		goto test_end;
	}

	/* Power up device */
	rc = pm_device_runtime_get(dev);
	if (rc < 0) {
		VALIDATION_REPORT_ERROR(TEST, "pm_device_runtime_get (%d)", rc);
		goto test_end;
	}

	if (flags & VALIDATION_HAPTICS_OUTPUT) {
		rc = haptics_output(dev);
	}

	/* Power down device */
	if (pm_device_runtime_put(dev) < 0) {
		if (rc == 0) {
			VALIDATION_REPORT_ERROR(TEST, "pm_device_runtime_put");
			rc = -EIO;
		}
	}
test_end:
	if (rc == 0) {
		VALIDATION_REPORT_PASS(TEST, "DEV=%s", dev->name);
	}

	return rc;
}
