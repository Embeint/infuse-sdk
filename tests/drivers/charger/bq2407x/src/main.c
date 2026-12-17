/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <zephyr/device.h>
#include <zephyr/drivers/charger.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

/* Physical pin numbers on the emulated GPIO controller */
#define FULL_PGOOD  0
#define FULL_CHG    1
#define FULL_EN1    2
#define FULL_EN2    3
#define FULL_CE     4
#define MIN_PGOOD   5
#define MIN_CHG     6
#define NO_CE_PGOOD 7
#define NO_CE_CHG   8
#define NO_CE_EN1   9
#define NO_CE_EN2   10

/* Time for the driver to resolve CHG flashing and run notifications */
#define SETTLE K_MSEC(700)

/* KILIM / RILIM and KISET / RISET */
#define ILIM_UA (1550000000ULL / 3240)
#define ISET_UA (890000000ULL / 8870)

static const struct device *gpio = DEVICE_DT_GET(DT_NODELABEL(test_gpio));
static const struct device *full = DEVICE_DT_GET(DT_NODELABEL(bq2407x_full));
static const struct device *min = DEVICE_DT_GET(DT_NODELABEL(bq2407x_min));
static const struct device *no_ce = DEVICE_DT_GET(DT_NODELABEL(bq2407x_no_ce));

static enum charger_status last_status;
static enum charger_online last_online;
static int status_notifications;
static int online_notifications;

static void status_cb(enum charger_status status)
{
	last_status = status;
	status_notifications++;
}

static void online_cb(enum charger_online online)
{
	last_online = online;
	online_notifications++;
}

/* Set the physical level of a BQ2407x open-drain output (0 = asserted) */
static void pin_set(gpio_pin_t pin, int level)
{
	zassert_ok(gpio_emul_input_set(gpio, pin, level));
}

static enum charger_status status_get(const struct device *dev)
{
	union charger_propval val;

	zassert_ok(charger_get_prop(dev, CHARGER_PROP_STATUS, &val));
	return val.status;
}

static enum charger_health health_get(const struct device *dev)
{
	union charger_propval val;

	zassert_ok(charger_get_prop(dev, CHARGER_PROP_HEALTH, &val));
	return val.health;
}

static enum charger_online online_get(const struct device *dev)
{
	union charger_propval val;

	zassert_ok(charger_get_prop(dev, CHARGER_PROP_ONLINE, &val));
	return val.online;
}

static int dev_input_current_set(const struct device *dev, uint32_t current_ua)
{
	union charger_propval val = {.input_current_regulation_current_ua = current_ua};

	return charger_set_prop(dev, CHARGER_PROP_INPUT_REGULATION_CURRENT_UA, &val);
}

static uint32_t dev_input_current_get(const struct device *dev)
{
	union charger_propval val;

	zassert_ok(charger_get_prop(dev, CHARGER_PROP_INPUT_REGULATION_CURRENT_UA, &val));
	return val.input_current_regulation_current_ua;
}

static int input_current_set(uint32_t current_ua)
{
	return dev_input_current_set(full, current_ua);
}

static uint32_t input_current_get(void)
{
	return dev_input_current_get(full);
}

static void dev_en_pins_check(gpio_pin_t pin_en2, gpio_pin_t pin_en1, int en2, int en1)
{
	zassert_equal(en1, gpio_emul_output_get(gpio, pin_en1));
	zassert_equal(en2, gpio_emul_output_get(gpio, pin_en2));
}

static void en_pins_check(int en2, int en1)
{
	dev_en_pins_check(FULL_EN2, FULL_EN1, en2, en1);
}

static void no_ce_en_pins_check(int en2, int en1)
{
	dev_en_pins_check(NO_CE_EN2, NO_CE_EN1, en2, en1);
}

static void chg_flash(gpio_pin_t pin, int edges)
{
	for (int i = 0; i < edges; i++) {
		pin_set(pin, i % 2);
		k_sleep(K_MSEC(250));
	}
}

ZTEST(bq2407x, test_status)
{
	/* No input source */
	zassert_equal(CHARGER_ONLINE_OFFLINE, online_get(full));
	zassert_equal(CHARGER_STATUS_DISCHARGING, status_get(full));
	zassert_equal(CHARGER_HEALTH_UNKNOWN, health_get(full));

	/* Input source, charging */
	pin_set(FULL_PGOOD, 0);
	pin_set(FULL_CHG, 0);
	zassert_equal(CHARGER_ONLINE_FIXED, online_get(full));
	zassert_equal(CHARGER_STATUS_CHARGING, status_get(full));
	zassert_equal(CHARGER_HEALTH_GOOD, health_get(full));
	k_sleep(SETTLE);

	/* Charge complete */
	pin_set(FULL_CHG, 1);
	zassert_equal(CHARGER_STATUS_FULL, status_get(full));
	zassert_equal(CHARGER_HEALTH_GOOD, health_get(full));
	k_sleep(SETTLE);

	/* Input removed */
	pin_set(FULL_PGOOD, 1);
	zassert_equal(CHARGER_STATUS_DISCHARGING, status_get(full));

	/* Minimal instance reports the same states */
	pin_set(MIN_PGOOD, 0);
	pin_set(MIN_CHG, 0);
	zassert_equal(CHARGER_STATUS_CHARGING, status_get(min));
	k_sleep(SETTLE);
	pin_set(MIN_CHG, 1);
	zassert_equal(CHARGER_STATUS_FULL, status_get(min));
}

ZTEST(bq2407x, test_safety_timer_fault)
{
	pin_set(FULL_PGOOD, 0);
	k_sleep(SETTLE);

	/* CHG flashing at 2 Hz */
	chg_flash(FULL_CHG, 6);
	zassert_equal(CHARGER_STATUS_NOT_CHARGING, status_get(full));
	zassert_equal(CHARGER_HEALTH_SAFETY_TIMER_EXPIRE, health_get(full));

	/* Fault cleared, CHG left inactive */
	pin_set(FULL_CHG, 1);
	k_sleep(SETTLE);
	zassert_equal(CHARGER_STATUS_FULL, status_get(full));
	zassert_equal(CHARGER_HEALTH_GOOD, health_get(full));
}

ZTEST(bq2407x, test_input_current)
{
	union charger_propval val;

	/* Boot default is USB100 */
	zassert_equal(100000, input_current_get());
	en_pins_check(0, 0);

	zassert_ok(input_current_set(500000));
	zassert_equal(500000, input_current_get());
	en_pins_check(0, 1);

	/* ILIM (478 mA) is the highest limit not above 490 mA */
	zassert_ok(input_current_set(490000));
	zassert_equal(ILIM_UA, input_current_get());
	en_pins_check(1, 0);

	zassert_ok(input_current_set(1500000));
	zassert_equal(500000, input_current_get());

	zassert_ok(input_current_set(150000));
	zassert_equal(100000, input_current_get());
	en_pins_check(0, 0);

	/* No limit at or below the request */
	zassert_equal(-EINVAL, input_current_set(50000));
	zassert_equal(100000, input_current_get());

	/* USB suspend stops charging */
	pin_set(FULL_PGOOD, 0);
	pin_set(FULL_CHG, 0);
	zassert_equal(CHARGER_STATUS_CHARGING, status_get(full));
	zassert_ok(input_current_set(0));
	zassert_equal(0, input_current_get());
	en_pins_check(1, 1);
	zassert_equal(CHARGER_STATUS_NOT_CHARGING, status_get(full));

	/* Not supported without EN1/EN2 */
	zassert_equal(-ENOTSUP,
		      charger_get_prop(min, CHARGER_PROP_INPUT_REGULATION_CURRENT_UA, &val));
	zassert_equal(-ENOTSUP,
		      charger_set_prop(min, CHARGER_PROP_INPUT_REGULATION_CURRENT_UA, &val));
}

ZTEST(bq2407x, test_charge_current)
{
	union charger_propval val;

	zassert_ok(charger_get_prop(full, CHARGER_PROP_CONSTANT_CHARGE_CURRENT_UA, &val));
	zassert_equal(ISET_UA, val.const_charge_current_ua);
	zassert_equal(-ENOTSUP,
		      charger_get_prop(min, CHARGER_PROP_CONSTANT_CHARGE_CURRENT_UA, &val));
}

ZTEST(bq2407x, test_charge_enable)
{
	pin_set(FULL_PGOOD, 0);
	pin_set(FULL_CHG, 0);

	/* CE is active low */
	zassert_equal(0, gpio_emul_output_get(gpio, FULL_CE));
	zassert_equal(CHARGER_STATUS_CHARGING, status_get(full));

	zassert_ok(charger_charge_enable(full, false));
	zassert_equal(1, gpio_emul_output_get(gpio, FULL_CE));
	zassert_equal(CHARGER_STATUS_NOT_CHARGING, status_get(full));

	zassert_ok(charger_charge_enable(full, true));
	zassert_equal(0, gpio_emul_output_get(gpio, FULL_CE));
	zassert_equal(CHARGER_STATUS_CHARGING, status_get(full));

	/* EN1/EN2 are not used for charge control when CE is connected */
	zassert_ok(charger_charge_enable(full, false));
	en_pins_check(0, 0);
	zassert_ok(charger_charge_enable(full, true));

	zassert_equal(-ENOTSUP, charger_charge_enable(min, false));
}

ZTEST(bq2407x, test_charge_enable_no_ce)
{
	pin_set(NO_CE_PGOOD, 0);
	pin_set(NO_CE_CHG, 0);

	/* Boot input current mode */
	no_ce_en_pins_check(0, 1);
	zassert_equal(500000, dev_input_current_get(no_ce));
	zassert_equal(CHARGER_STATUS_CHARGING, status_get(no_ce));

	/* Disabling charging suspends the input */
	zassert_ok(charger_charge_enable(no_ce, false));
	no_ce_en_pins_check(1, 1);
	zassert_equal(0, dev_input_current_get(no_ce));
	zassert_equal(CHARGER_STATUS_NOT_CHARGING, status_get(no_ce));

	/* Input current changes are deferred while charging is disabled */
	zassert_ok(dev_input_current_set(no_ce, 100000));
	no_ce_en_pins_check(1, 1);
	zassert_equal(0, dev_input_current_get(no_ce));
	zassert_equal(CHARGER_STATUS_NOT_CHARGING, status_get(no_ce));

	/* Re-enabling charging restores the requested limit */
	zassert_ok(charger_charge_enable(no_ce, true));
	no_ce_en_pins_check(0, 0);
	zassert_equal(100000, dev_input_current_get(no_ce));
	zassert_equal(CHARGER_STATUS_CHARGING, status_get(no_ce));

	/* Restore the boot mode */
	zassert_ok(dev_input_current_set(no_ce, 500000));
	no_ce_en_pins_check(0, 1);
}

ZTEST(bq2407x, test_notifications)
{
	union charger_propval val;

	val.status_notification = status_cb;
	zassert_ok(charger_set_prop(full, CHARGER_PROP_STATUS_NOTIFICATION, &val));
	val.online_notification = online_cb;
	zassert_ok(charger_set_prop(full, CHARGER_PROP_ONLINE_NOTIFICATION, &val));

	/* Input connected, charging */
	pin_set(FULL_PGOOD, 0);
	pin_set(FULL_CHG, 0);
	k_sleep(SETTLE);
	zassert_equal(1, online_notifications);
	zassert_equal(CHARGER_ONLINE_FIXED, last_online);
	zassert_equal(1, status_notifications);
	zassert_equal(CHARGER_STATUS_CHARGING, last_status);

	/* Charge complete */
	pin_set(FULL_CHG, 1);
	k_sleep(SETTLE);
	zassert_equal(2, status_notifications);
	zassert_equal(CHARGER_STATUS_FULL, last_status);

	/* Safety timer fault, a single notification while flashing */
	chg_flash(FULL_CHG, 8);
	zassert_equal(3, status_notifications);
	zassert_equal(CHARGER_STATUS_NOT_CHARGING, last_status);

	/* Fault cleared */
	pin_set(FULL_CHG, 1);
	k_sleep(K_MSEC(1500));
	zassert_equal(4, status_notifications);
	zassert_equal(CHARGER_STATUS_FULL, last_status);

	/* Input removed */
	pin_set(FULL_PGOOD, 1);
	k_sleep(SETTLE);
	zassert_equal(2, online_notifications);
	zassert_equal(CHARGER_ONLINE_OFFLINE, last_online);
	zassert_equal(5, status_notifications);
	zassert_equal(CHARGER_STATUS_DISCHARGING, last_status);

	/* No notifications without a change */
	k_sleep(SETTLE);
	zassert_equal(2, online_notifications);
	zassert_equal(5, status_notifications);
}

static void bq2407x_before(void *fixture)
{
	union charger_propval val = {0};

	/* Disconnected input, CHG inactive, default configuration */
	pin_set(FULL_PGOOD, 1);
	pin_set(FULL_CHG, 1);
	pin_set(MIN_PGOOD, 1);
	pin_set(MIN_CHG, 1);
	pin_set(NO_CE_PGOOD, 1);
	pin_set(NO_CE_CHG, 1);
	zassert_ok(charger_charge_enable(full, true));
	zassert_ok(charger_charge_enable(no_ce, true));
	zassert_ok(input_current_set(100000));
	zassert_ok(charger_set_prop(full, CHARGER_PROP_STATUS_NOTIFICATION, &val));
	zassert_ok(charger_set_prop(full, CHARGER_PROP_ONLINE_NOTIFICATION, &val));

	/* Let any CHG edges age out and pending notifications run */
	k_sleep(SETTLE);
	status_notifications = 0;
	online_notifications = 0;
}

ZTEST_SUITE(bq2407x, NULL, NULL, bq2407x_before, NULL, NULL);
