/**
 * @file
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <stdio.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/sys_heap.h>
#include <zephyr/drivers/led.h>

#include <infuse/security.h>
#include <infuse/identifiers.h>
#include <infuse/validation/bluetooth.h>
#include <infuse/validation/button.h>
#include <infuse/validation/buzzer.h>
#include <infuse/validation/core.h>
#include <infuse/validation/die_temp.h>
#include <infuse/validation/disk.h>
#include <infuse/validation/dmic.h>
#include <infuse/validation/env.h>
#include <infuse/validation/haptics.h>
#include <infuse/validation/imu.h>
#include <infuse/validation/leds.h>
#include <infuse/validation/light.h>
#include <infuse/validation/lora.h>
#include <infuse/validation/magnetometer.h>
#include <infuse/validation/pwr.h>
#include <infuse/validation/flash.h>
#include <infuse/validation/gnss.h>
#include <infuse/validation/nrf_modem.h>
#include <infuse/validation/cellular_modem.h>
#include <infuse/validation/wifi.h>
#include <infuse/validation/nrf70_radio_test.h>

#ifdef CONFIG_NRF_MODEM_LIB
#include <modem/nrf_modem_lib.h>
#endif

LOG_MODULE_REGISTER(app, LOG_LEVEL_INF);

static K_SEM_DEFINE(task_complete, 0, INT_MAX);
static atomic_t validators_registered;
static atomic_t validators_passed;
static atomic_t validators_failed;
static atomic_t validators_complete;

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(imu0))
static K_SEM_DEFINE(imu_complete, 0, 1);

static int imu_validator(void *a, void *b, void *c)
{
	uint8_t imu_tests = VALIDATION_IMU_SELF_TEST;

	if (IS_ENABLED(CONFIG_VALIDATION_DRIVER_TESTS)) {
		imu_tests |= VALIDATION_IMU_DRIVER;
	}
	atomic_inc(&validators_registered);
	if (infuse_validation_imu(DEVICE_DT_GET(DT_ALIAS(imu0)), imu_tests) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
	k_sem_give(&imu_complete);
	k_sem_give(&task_complete);
	return 0;
}

K_THREAD_DEFINE(imu_thread, 2048, imu_validator, NULL, NULL, NULL, 5, 0, 0);
#endif /* DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(imu0)) */

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(haptics0))
static int haptics_validator(void *a, void *b, void *c)
{
	atomic_inc(&validators_registered);
#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(imu0))
	/* Vibration would disturb the IMU self-test */
	k_sem_take(&imu_complete, K_FOREVER);
#endif /* DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(imu0)) */
	if (infuse_validation_haptics(DEVICE_DT_GET(DT_ALIAS(haptics0)),
				      VALIDATION_HAPTICS_OUTPUT) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
	k_sem_give(&task_complete);
	return 0;
}

K_THREAD_DEFINE(haptics_thread, 1024, haptics_validator, NULL, NULL, NULL, 5, 0, 0);
#endif /* DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(haptics0)) */

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(buzzer0))
static int buzzer_validator(void *a, void *b, void *c)
{
	atomic_inc(&validators_registered);
	if (infuse_validation_buzzer(DEVICE_DT_GET(DT_ALIAS(buzzer0)), VALIDATION_BUZZER_TONES) ==
	    0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
	k_sem_give(&task_complete);
	return 0;
}

K_THREAD_DEFINE(buzzer_thread, 1024, buzzer_validator, NULL, NULL, NULL, 5, 0, 0);
#endif /* DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(buzzer0)) */

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(environmental0))

static void env_validation_run(const struct device *dev)
{
	if (infuse_validation_env(dev, VALIDATION_ENV_DRIVER) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
}

#endif /* DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(environmental0)) */

static int simple_sensor_validator(void *a, void *b, void *c)
{
	if (IS_ENABLED(DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(die_temp0)))) {
		atomic_inc(&validators_registered);
	}
	if (IS_ENABLED(DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(environmental0)))) {
		atomic_inc(&validators_registered);
	}
	if (IS_ENABLED(DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(environmental1)))) {
		atomic_inc(&validators_registered);
	}
	if (IS_ENABLED(DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(light0)))) {
		atomic_inc(&validators_registered);
	}
	if (IS_ENABLED(DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(magn0)))) {
		atomic_inc(&validators_registered);
	}
	if (IS_ENABLED(DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(fuel_gauge0)))) {
		atomic_inc(&validators_registered);
	}

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(die_temp0))
	if (infuse_validation_die_temperature(DEVICE_DT_GET(DT_ALIAS(die_temp0)),
					      VALIDATION_DIE_TEMP_TEMPERATURE) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
#endif /* DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(die_temp0)) */

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(environmental0))
	env_validation_run(DEVICE_DT_GET(DT_ALIAS(environmental0)));
#endif /* DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(environmental0)) */
#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(environmental1))
	env_validation_run(DEVICE_DT_GET(DT_ALIAS(environmental1)));
#endif /* DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(environmental1)) */

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(light0))
	if (infuse_validation_light(DEVICE_DT_GET(DT_ALIAS(light0)),
				    VALIDATION_LIGHT_ILLUMINANCE) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
#endif /* DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(light0)) */

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(magn0))
	if (infuse_validation_magnetometer(DEVICE_DT_GET(DT_ALIAS(magn0)),
					   VALIDATION_MAGNETOMETER_FIELD) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
#endif /* DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(magn0)) */

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(fuel_gauge0))
	/* Give the fuel gauge a second to settle to steady state */
	k_sleep(K_TIMEOUT_ABS_MS(1000));
	if (infuse_validation_pwr(DEVICE_DT_GET(DT_ALIAS(fuel_gauge0)),
				  VALIDATION_PWR_BATTERY_VOLTAGE | VALIDATION_PWR_BATTERY_CURRENT |
					  VALIDATION_PWR_BATTERY_SOC |
					  VALIDATION_PWR_BATTERY_TEMPERATURE) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
#endif /* DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(environmental1)) */

	k_sem_give(&task_complete);
	return 0;
}

K_THREAD_DEFINE(sensor_thread, 2048, simple_sensor_validator, NULL, NULL, NULL, 5, 0, 0);

#if defined(CONFIG_SPI_NOR)
#define FLASH_COMPAT jedec_spi_nor
#elif defined(CONFIG_FLASH_MSPI_NOR)
#define FLASH_COMPAT jedec_nor
#elif defined(CONFIG_SPI_NAND)
#define FLASH_COMPAT jedec_spi_nand
#endif

#ifdef FLASH_COMPAT
static int flash_validator(void *a, void *b, void *c)
{
	atomic_inc(&validators_registered);
	if (infuse_validation_flash(DEVICE_DT_GET_ONE(FLASH_COMPAT), VALIDATION_FLASH_DRIVER) ==
	    0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
	k_sem_give(&task_complete);
	return 0;
}

K_THREAD_DEFINE(flash_thread, 2048, flash_validator, NULL, NULL, NULL, 5, 0, 0);
#endif /* FLASH_COMPAT */

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(gnss)) && IS_ENABLED(CONFIG_GNSS_VALIDATION_SUPPORTED)
static int gnss_validator(void *a, void *b, void *c)
{
	atomic_inc(&validators_registered);
	if (infuse_validation_gnss(DEVICE_DT_GET(DT_ALIAS(gnss)), VALIDATION_GNSS_POWER_UP) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
	k_sem_give(&task_complete);
	return 0;
}

K_THREAD_DEFINE(gnss_thread, 2048, gnss_validator, NULL, NULL, NULL, 5, 0, 0);
#endif /* DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(gnss)) && IS_ENABLED(CONFIG_GNSS_VALIDATION_SUPPORTED)  \
	*/

#ifdef CONFIG_DISK_DRIVER_SDMMC
static int disk_validator(void *a, void *b, void *c)
{
#ifdef CONFIG_SDMMC_STM32
	const char *const disk = DT_PROP(DT_COMPAT_GET_ANY_STATUS_OKAY(st_stm32_sdmmc), disk_name);
#else
	const char *const disk =
		DT_PROP(DT_COMPAT_GET_ANY_STATUS_OKAY(zephyr_sdmmc_disk), disk_name);
#endif

	atomic_inc(&validators_registered);
	if (infuse_validation_disk(disk, VALIDATION_DISK_DRIVER) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
	k_sem_give(&task_complete);
	return 0;
}

K_THREAD_DEFINE(disk_thread, 2048, disk_validator, NULL, NULL, NULL, 5, 0, 0);
#endif /* CONFIG_DISK_DRIVER_SDMMC */

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(modem))
static int cellular_modem_validator(void *a, void *b, void *c)
{
	const struct device *modem = DEVICE_DT_GET(DT_ALIAS(modem));
	uint8_t tests = VALIDATION_CELLULAR_MODEM_FW_VERSION | VALIDATION_CELLULAR_MODEM_SIM_CARD;

	atomic_inc(&validators_registered);
	if (infuse_validation_cellular_modem(modem, tests) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
	k_sem_give(&task_complete);
	return 0;
}

K_THREAD_DEFINE(cellular_modem_thread, 2048, cellular_modem_validator, NULL, NULL, NULL, 5, 0, 0);
#endif /* DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(modem)) */

#if CONFIG_LORA
static void lora_validation_run(const struct device *dev)
{
	if (infuse_validation_lora(dev, VALIDATION_LORA_TX | VALIDATION_LORA_CAD) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
	k_sem_give(&task_complete);
}

static int lora_validator(void *a, void *b, void *c)
{
	atomic_inc(&validators_registered);
#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(lora1))
	atomic_inc(&validators_registered);
	lora_validation_run(DEVICE_DT_GET(DT_ALIAS(lora1)));
#endif
	lora_validation_run(DEVICE_DT_GET(DT_ALIAS(lora0)));
	return 0;
}

K_THREAD_DEFINE(lora_thread, 2048, lora_validator, NULL, NULL, NULL, 5, 0, 0);
#endif /* CONFIG_LORA */

#if CONFIG_AUDIO_DMIC
static int dmic_validator(void *a, void *b, void *c)
{
	const struct device *microphone = DEVICE_DT_GET(DT_ALIAS(dmic_dev));

	atomic_inc(&validators_registered);
	if (infuse_validation_dmic(microphone, VALIDATION_DMIC_POWER_UP |
						       VALIDATION_DMIC_STATISTICAL_SAMPLE) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
	k_sem_give(&task_complete);
	return 0;
}

K_THREAD_DEFINE(dmic_thread, 2048, dmic_validator, NULL, NULL, NULL, 5, 0, 0);
#endif /* CONFIG_AUDIO_DMIC */

#ifdef CONFIG_WIFI
#ifdef CONFIG_NRF70_RADIO_TEST

static int wifi_validator(void *a, void *b, void *c)
{
	const struct device *dev = DEVICE_DT_GET(DT_COMPAT_GET_ANY_STATUS_OKAY(nordic_wlan));

	atomic_inc(&validators_registered);

	if (infuse_validation_nrf70_radio_test(dev, VALIDATION_NRF70_RADIO_TEST_XO_TUNE, 1) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}

	atomic_inc(&validators_complete);
	k_sem_give(&task_complete);
	return 0;
}

#else

static int wifi_validator(void *a, void *b, void *c)
{
	struct net_if *iface;

	atomic_inc(&validators_registered);

	iface = net_if_get_first_wifi();
	if (iface == NULL) {
		VALIDATION_REPORT_ERROR("SYS", "Failed to retrieve WiFi interface");
		atomic_inc(&validators_failed);
		goto end;
	}

	if (infuse_validation_wifi(iface, VALIDATION_WIFI_POWER_UP | VALIDATION_WIFI_SSID_SCAN) ==
	    0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
end:
	atomic_inc(&validators_complete);
	k_sem_give(&task_complete);
	return 0;
}

#endif /* CONFIG_NRF70_RADIO_TEST */

K_THREAD_DEFINE(wifi_thread, 6144, wifi_validator, NULL, NULL, NULL, 5, 0, 0);
#endif /* CONFIG_WIFI */

#ifdef CONFIG_INFUSE_VALIDATION_BUTTON_REQUIRE_MANUAL
static int button_validator(void *a, void *b, void *c)
{
	static const struct gpio_dt_spec button = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);

	atomic_inc(&validators_registered);

	if (infuse_validation_button(&button, VALIDATION_BUTTON_MODE_BOTH) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
	k_sem_give(&task_complete);
	return 0;
}

K_THREAD_DEFINE(button_thread, 512, button_validator, NULL, NULL, NULL, 5, 0, 0);
#endif /* CONFIG_INFUSE_VALIDATION_BUTTON_REQUIRE_MANUAL */

#if defined(CONFIG_INFUSE_VALIDATION_LEDS_GPIO) || defined(CONFIG_INFUSE_VALIDATION_LEDS_PWM)
#define GET_GPIO_SPEC(gpio_spec) GPIO_DT_SPEC_GET(gpio_spec, gpios)
#define GET_PWM_SPEC(pwm_spec)   PWM_DT_SPEC_GET(pwm_spec)
#define GPIO_LEDS_NODE           DT_COMPAT_GET_ANY_STATUS_OKAY(gpio_leds)
#define PWM_LEDS_NODE            DT_COMPAT_GET_ANY_STATUS_OKAY(pwm_leds)
static int leds_validator(void *a, void *b, void *c)
{
	/* Register all validators up front so the main thread doesn't complete early */
	if (IS_ENABLED(CONFIG_INFUSE_VALIDATION_LEDS_GPIO)) {
		atomic_inc(&validators_registered);
	}
	if (IS_ENABLED(CONFIG_INFUSE_VALIDATION_LEDS_PWM)) {
		atomic_inc(&validators_registered);
	}

#ifdef CONFIG_INFUSE_VALIDATION_LEDS_GPIO
	/* clang-format off */
	const struct gpio_dt_spec gpio_leds[] = {
		DT_FOREACH_CHILD_STATUS_OKAY_SEP(GPIO_LEDS_NODE, GET_GPIO_SPEC, (,))};
	/* clang-format on */

	if (infuse_validation_leds_gpio(gpio_leds, ARRAY_SIZE(gpio_leds),
					VALIDATION_LEDS_OBSERVE_ONLY) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
#endif /* CONFIG_INFUSE_VALIDATION_LEDS_GPIO */

#ifdef CONFIG_INFUSE_VALIDATION_LEDS_PWM
	/* clang-format off */
	const struct pwm_dt_spec pwm_leds[] = {
		DT_FOREACH_CHILD_STATUS_OKAY_SEP(PWM_LEDS_NODE, GET_PWM_SPEC, (,))};
	/* clang-format on */

	if (infuse_validation_leds_pwm(pwm_leds, ARRAY_SIZE(pwm_leds),
				       VALIDATION_LEDS_OBSERVE_ONLY) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
#endif /* CONFIG_INFUSE_VALIDATION_LEDS_PWM */

	k_sem_give(&task_complete);
	return 0;
}

K_THREAD_DEFINE(leds_thread, 1024, leds_validator, NULL, NULL, NULL, 5, 0, 0);
#endif /* CONFIG_INFUSE_VALIDATION_LEDS_GPIO || CONFIG_INFUSE_VALIDATION_LEDS_PWM */

#ifdef CONFIG_INFUSE_VALIDATION_LEDS_CONTROLLER
static int leds_validator(void *a, void *b, void *c)
{
	/* clang-format off */
	const struct led_dt_spec leds[] = {
		DT_FOREACH_CHILD_STATUS_OKAY_SEP(DT_ALIAS(led_controller0), LED_DT_SPEC_GET, (,))};
	/* clang-format on */

	atomic_inc(&validators_registered);

	if (infuse_validation_leds_controller(leds, ARRAY_SIZE(leds),
					      VALIDATION_LEDS_OBSERVE_ONLY) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
	k_sem_give(&task_complete);
	return 0;
}

K_THREAD_DEFINE(leds_thread, 1024, leds_validator, NULL, NULL, NULL, 5, 0, 0);
#endif /* CONFIG_INFUSE_VALIDATION_LEDS_CONTROLLER */

#if CONFIG_BT
static int bt_validator(void *a, void *b, void *c)
{
	uint8_t flags = VALIDATION_BLUETOOTH_INIT;

#if DT_NODE_EXISTS(DT_COMPAT_GET_ANY_STATUS_OKAY(embeint_epacket_bt_adv))
	flags |= VALIDATION_BLUETOOTH_ADV_TX;
#else
	flags |= VALIDATION_BLUETOOTH_LEGACY_ADV_TX;
#endif /* DT_NODE_EXISTS(DT_COMPAT_GET_ANY_STATUS_OKAY(embeint_epacket_bt_adv)) */

	atomic_inc(&validators_registered);
	if (infuse_validation_bluetooth(flags) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
	k_sem_give(&task_complete);
	return 0;
}

K_THREAD_DEFINE(bt_thread, 2048, bt_validator, NULL, NULL, NULL, 5, 0, 0);
#endif /* CONFIG_BT */

static int validation_init(void)
{
	int rc;

#if defined(CONFIG_NRF_MODEM_LIB) && !defined(CONFIG_NRF_MODEM_LIB_NET_IF_AUTO_START)
	/* Some crypto functionality depends on the modem being initialised */
	VALIDATION_REPORT_INFO("SYS", "Initialising nRF modem library");
	rc = nrf_modem_lib_init();
	if (rc < 0) {
		VALIDATION_REPORT_ERROR("SYS", "Failed to initialise nRF modem library (%d)", rc);
	}
#endif /* defined(CONFIG_NRF_MODEM_LIB) && !defined(CONFIG_NRF_MODEM_LIB_NET_IF_AUTO_START) */

	rc = infuse_security_init();
	if (rc < 0) {
		VALIDATION_REPORT_ERROR("SYS", "Security init failed");
	}
	return 0;
}

SYS_INIT(validation_init, APPLICATION, 99);

int main(void)
{
	uint64_t device_id = infuse_device_id();

	VALIDATION_REPORT_INFO("SYS", "Starting");
	VALIDATION_REPORT_VALUE("SYS", "INFUSE_ID", "0x%016llx", device_id);

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(charger0))
	/* No API checking, just validate the device initialised correctly */
	const struct device *charger = DEVICE_DT_GET(DT_ALIAS(charger0));

	atomic_inc(&validators_registered);
	VALIDATION_REPORT_INFO("CHARGER", "DEV=%s", charger->name);

	if (device_is_ready(charger)) {
		VALIDATION_REPORT_INFO("CHARGER", "Device ready");
		VALIDATION_REPORT_PASS("CHARGER", "DEV=%s", charger->name);
		atomic_inc(&validators_passed);
	} else {
		VALIDATION_REPORT_ERROR("CHARGER", "Device not ready");
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
#endif /* DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(charger0)) */

	/* Delay to allow other tests to register */
	k_sleep(K_MSEC(10));

#if CONFIG_NRF_MODEM_LIB
	uint8_t nrf_modem_tests = VALIDATION_NRF_MODEM_FW_VERSION | VALIDATION_NRF_MODEM_SIM_CARD;

	if (IS_ENABLED(CONFIG_VALIDATION_DRIVER_TESTS)) {
		nrf_modem_tests |= VALIDATION_NRF_MODEM_LTE_SCAN;
	}
	atomic_inc(&validators_registered);
	if (infuse_validation_nrf_modem(nrf_modem_tests) == 0) {
		atomic_inc(&validators_passed);
	} else {
		atomic_inc(&validators_failed);
	}
	atomic_inc(&validators_complete);
	k_sem_give(&task_complete);
#endif /* CONFIG_NRF_MODEM_LIB */

	for (;;) {
		k_sem_take(&task_complete, K_FOREVER);
		if (validators_registered == validators_complete) {
			break;
		}
	}

#ifdef CONFIG_SYS_HEAP_RUNTIME_STATS
	struct sys_memory_stats heap_stats;
	struct sys_heap **heaps;
	int num_heaps;
	int rc;

	num_heaps = sys_heap_array_get(&heaps);
	for (int i = 0; i < num_heaps; i++) {
		rc = sys_heap_runtime_stats_get(heaps[i], &heap_stats);
		if ((rc != 0) || (heaps[i]->init_bytes == 0)) {
			continue;
		}
		VALIDATION_REPORT_INFO("SYS", "Heap %p= Current %6d Max %6d Size %6d", heaps[i],
				       heap_stats.allocated_bytes, heap_stats.max_allocated_bytes,
				       heaps[i]->init_bytes);
	}

#endif /* CONFIG_SYS_HEAP_RUNTIME_STATS */

	(void)validators_failed;
	if (validators_passed == validators_registered) {
		VALIDATION_REPORT_PASS("SYS", "Complete with %d/%d passed",
				       (int32_t)validators_passed, (int32_t)validators_registered);
	} else {
		VALIDATION_REPORT_ERROR("SYS", "Complete with %d/%d passed",
					(int32_t)validators_passed, (int32_t)validators_registered);
	}

	k_sleep(K_FOREVER);
	return 0;
}
