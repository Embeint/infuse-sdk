/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/buzzer.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/sys/util.h>

#include <infuse/validation/core.h>
#include <infuse/validation/buzzer.h>

#define TEST "BUZZER"

#define TONE_DURATION_MS 150
#define TONE_GAP_MS      50

static const uint16_t sweep_hz[] = {1000, 2000, 3000, 4000};

static int buzzer_tones(const struct device *dev)
{
	int rc;

	rc = buzzer_set_volume(dev, BUZZER_VOLUME_MAX);
	if (rc < 0) {
		VALIDATION_REPORT_ERROR(TEST, "buzzer_set_volume (%d)", rc);
		return rc;
	}

	/* The buzzer API does not wait for the tone to complete */
	rc = buzzer_beep(dev, 2 * TONE_DURATION_MS);
	if (rc < 0) {
		VALIDATION_REPORT_ERROR(TEST, "buzzer_beep (%d)", rc);
		return rc;
	}
	k_sleep(K_MSEC(2 * TONE_DURATION_MS + TONE_GAP_MS));

	for (int i = 0; i < ARRAY_SIZE(sweep_hz); i++) {
		VALIDATION_REPORT_INFO(TEST, "Tone %d Hz", sweep_hz[i]);
		rc = buzzer_tone(dev, sweep_hz[i], TONE_DURATION_MS);
		if (rc < 0) {
			VALIDATION_REPORT_ERROR(TEST, "buzzer_tone %d Hz (%d)", sweep_hz[i], rc);
			return rc;
		}
		k_sleep(K_MSEC(TONE_DURATION_MS + TONE_GAP_MS));
	}

	rc = buzzer_stop(dev);
	if (rc < 0) {
		VALIDATION_REPORT_ERROR(TEST, "buzzer_stop (%d)", rc);
	}
	return rc;
}

int infuse_validation_buzzer(const struct device *dev, uint8_t flags)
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

	if (flags & VALIDATION_BUZZER_TONES) {
		rc = buzzer_tones(dev);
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
