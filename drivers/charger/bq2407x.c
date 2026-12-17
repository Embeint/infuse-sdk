/*
 * Copyright (c) 2026 Embeint Holdings Pty Ltd
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_bq2407x

#include <zephyr/device.h>
#include <zephyr/drivers/charger.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(bq2407x, CONFIG_CHARGER_LOG_LEVEL);

/* Fast charge current factor (AΩ) */
#define BQ2407X_KISET 890U
/* Maximum input current factor (AΩ) */
#define BQ2407X_KILIM 1550U

/* Fixed input current limits */
#define BQ2407X_USB100_UA 100000U
#define BQ2407X_USB500_UA 500000U

/* CHG flashes at ~2 Hz (250 ms between edges) to indicate a safety timer fault.
 * Two edges closer than this window, the latest no older than the window, are
 * considered to be flashing.
 */
#define BQ2407X_FLASH_WINDOW_MS 600

/* Indexes match the `input-current-mode` enum, values are (EN2 << 1) | EN1 */
enum bq2407x_input_mode {
	BQ2407X_MODE_USB100 = 0,
	BQ2407X_MODE_USB500 = 1,
	BQ2407X_MODE_ILIM = 2,
	BQ2407X_MODE_SUSPEND = 3,
};

struct bq2407x_config {
	struct gpio_dt_spec pgood;
	struct gpio_dt_spec chg;
	struct gpio_dt_spec en1;
	struct gpio_dt_spec en2;
	struct gpio_dt_spec ce;
	uint32_t iset_ohms;
	uint32_t ilim_ohms;
	enum bq2407x_input_mode input_mode;
};

struct bq2407x_data {
	const struct device *dev;
	struct gpio_callback pgood_cb;
	struct gpio_callback chg_cb;
	struct k_work_delayable notify_work;
	struct k_spinlock lock;
	int64_t chg_edge_prev;
	int64_t chg_edge_last;
	charger_status_notifier_t status_notifier;
	charger_online_notifier_t online_notifier;
	enum charger_status notified_status;
	enum charger_online notified_online;
	enum bq2407x_input_mode input_mode;
	bool charge_enabled;
};

static bool bq2407x_has_en(const struct bq2407x_config *config)
{
	return (config->en1.port != NULL) && (config->en2.port != NULL);
}

/* Mode applied to EN1/EN2, USB suspend disables charging when CE is not connected */
static enum bq2407x_input_mode bq2407x_en_mode(const struct device *dev,
					       enum bq2407x_input_mode mode, bool charge_enabled)
{
	const struct bq2407x_config *config = dev->config;

	if ((config->ce.port == NULL) && !charge_enabled) {
		return BQ2407X_MODE_SUSPEND;
	}
	return mode;
}

static int bq2407x_en_write(const struct device *dev, enum bq2407x_input_mode mode)
{
	const struct bq2407x_config *config = dev->config;
	int rc;

	rc = gpio_pin_set_dt(&config->en1, mode & BIT(0));
	if (rc == 0) {
		rc = gpio_pin_set_dt(&config->en2, (mode & BIT(1)) >> 1);
	}
	return rc;
}

static bool bq2407x_chg_flashing(const struct device *dev)
{
	struct bq2407x_data *data = dev->data;
	int64_t now = k_uptime_get();
	k_spinlock_key_t key;
	bool flashing;

	key = k_spin_lock(&data->lock);
	flashing = ((now - data->chg_edge_last) < BQ2407X_FLASH_WINDOW_MS) &&
		   ((data->chg_edge_last - data->chg_edge_prev) < BQ2407X_FLASH_WINDOW_MS);
	k_spin_unlock(&data->lock, key);

	return flashing;
}

static int bq2407x_get_online(const struct device *dev, enum charger_online *online)
{
	const struct bq2407x_config *config = dev->config;
	int rc;

	rc = gpio_pin_get_dt(&config->pgood);
	if (rc < 0) {
		return rc;
	}
	*online = (rc == 1) ? CHARGER_ONLINE_FIXED : CHARGER_ONLINE_OFFLINE;
	return 0;
}

static int bq2407x_get_status(const struct device *dev, enum charger_status *status)
{
	const struct bq2407x_config *config = dev->config;
	struct bq2407x_data *data = dev->data;
	enum charger_online online;
	int rc;

	rc = bq2407x_get_online(dev, &online);
	if (rc < 0) {
		return rc;
	}
	if (online == CHARGER_ONLINE_OFFLINE) {
		*status = CHARGER_STATUS_DISCHARGING;
		return 0;
	}
	if (!data->charge_enabled || (data->input_mode == BQ2407X_MODE_SUSPEND) ||
	    bq2407x_chg_flashing(dev)) {
		/* Charging disabled, input suspended or safety timer fault */
		*status = CHARGER_STATUS_NOT_CHARGING;
		return 0;
	}

	rc = gpio_pin_get_dt(&config->chg);
	if (rc < 0) {
		return rc;
	}
	/* CHG is inactive once charging completes, including refresh charges */
	*status = (rc == 1) ? CHARGER_STATUS_CHARGING : CHARGER_STATUS_FULL;
	return 0;
}

static int bq2407x_get_health(const struct device *dev, enum charger_health *health)
{
	enum charger_online online;
	int rc;

	rc = bq2407x_get_online(dev, &online);
	if (rc < 0) {
		return rc;
	}
	if (online == CHARGER_ONLINE_OFFLINE) {
		*health = CHARGER_HEALTH_UNKNOWN;
	} else if (bq2407x_chg_flashing(dev)) {
		*health = CHARGER_HEALTH_SAFETY_TIMER_EXPIRE;
	} else {
		*health = CHARGER_HEALTH_GOOD;
	}
	return 0;
}

static uint32_t bq2407x_ilim_ua(const struct bq2407x_config *config)
{
	if (config->ilim_ohms == 0) {
		return 0;
	}
	return (uint32_t)(((uint64_t)BQ2407X_KILIM * 1000000U) / config->ilim_ohms);
}

static int bq2407x_get_input_current(const struct device *dev, uint32_t *current_ua)
{
	const struct bq2407x_config *config = dev->config;
	struct bq2407x_data *data = dev->data;

	if (!bq2407x_has_en(config)) {
		return -ENOTSUP;
	}

	switch (bq2407x_en_mode(dev, data->input_mode, data->charge_enabled)) {
	case BQ2407X_MODE_USB100:
		*current_ua = BQ2407X_USB100_UA;
		break;
	case BQ2407X_MODE_USB500:
		*current_ua = BQ2407X_USB500_UA;
		break;
	case BQ2407X_MODE_ILIM:
		*current_ua = bq2407x_ilim_ua(config);
		if (*current_ua == 0) {
			return -ENOTSUP;
		}
		break;
	default:
		*current_ua = 0;
		break;
	}
	return 0;
}

static int bq2407x_set_input_mode(const struct device *dev, enum bq2407x_input_mode mode)
{
	struct bq2407x_data *data = dev->data;
	int rc;

	/* The requested mode is applied once charging is re-enabled */
	rc = bq2407x_en_write(dev, bq2407x_en_mode(dev, mode, data->charge_enabled));
	if (rc == 0) {
		data->input_mode = mode;
		/* Entering or leaving USB suspend changes the charge status */
		(void)k_work_reschedule(&data->notify_work, K_NO_WAIT);
	}
	return rc;
}

static int bq2407x_set_input_current(const struct device *dev, uint32_t current_ua)
{
	const struct bq2407x_config *config = dev->config;
	const uint32_t limits_ua[] = {
		[BQ2407X_MODE_USB100] = BQ2407X_USB100_UA,
		[BQ2407X_MODE_USB500] = BQ2407X_USB500_UA,
		[BQ2407X_MODE_ILIM] = bq2407x_ilim_ua(config),
	};
	enum bq2407x_input_mode mode = BQ2407X_MODE_SUSPEND;
	uint32_t best_ua = 0;

	if (!bq2407x_has_en(config)) {
		return -ENOTSUP;
	}

	/* 0 suspends the input */
	if (current_ua == 0) {
		return bq2407x_set_input_mode(dev, BQ2407X_MODE_SUSPEND);
	}

	/* Select the highest available limit that does not exceed the request */
	for (size_t i = 0; i < ARRAY_SIZE(limits_ua); i++) {
		if ((limits_ua[i] != 0) && (limits_ua[i] <= current_ua) &&
		    (limits_ua[i] > best_ua)) {
			best_ua = limits_ua[i];
			mode = i;
		}
	}
	if (best_ua == 0) {
		return -EINVAL;
	}
	return bq2407x_set_input_mode(dev, mode);
}

static int bq2407x_get_prop(const struct device *dev, charger_prop_t prop,
			    union charger_propval *val)
{
	const struct bq2407x_config *config = dev->config;

	switch (prop) {
	case CHARGER_PROP_ONLINE:
		return bq2407x_get_online(dev, &val->online);
	case CHARGER_PROP_STATUS:
		return bq2407x_get_status(dev, &val->status);
	case CHARGER_PROP_HEALTH:
		return bq2407x_get_health(dev, &val->health);
	case CHARGER_PROP_INPUT_REGULATION_CURRENT_UA:
		return bq2407x_get_input_current(dev, &val->input_current_regulation_current_ua);
	case CHARGER_PROP_CONSTANT_CHARGE_CURRENT_UA:
		if (config->iset_ohms == 0) {
			return -ENOTSUP;
		}
		val->const_charge_current_ua =
			(uint32_t)(((uint64_t)BQ2407X_KISET * 1000000U) / config->iset_ohms);
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int bq2407x_set_prop(const struct device *dev, charger_prop_t prop,
			    const union charger_propval *val)
{
	struct bq2407x_data *data = dev->data;

	switch (prop) {
	case CHARGER_PROP_INPUT_REGULATION_CURRENT_UA:
		return bq2407x_set_input_current(dev, val->input_current_regulation_current_ua);
	case CHARGER_PROP_STATUS_NOTIFICATION:
		data->status_notifier = val->status_notification;
		return 0;
	case CHARGER_PROP_ONLINE_NOTIFICATION:
		data->online_notifier = val->online_notification;
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int bq2407x_charge_enable(const struct device *dev, const bool enable)
{
	const struct bq2407x_config *config = dev->config;
	struct bq2407x_data *data = dev->data;
	int rc;

	if (config->ce.port != NULL) {
		rc = gpio_pin_set_dt(&config->ce, enable ? 1 : 0);
	} else if (bq2407x_has_en(config)) {
		/* No CE control, suspend the input through EN1/EN2 instead */
		rc = bq2407x_en_write(dev, bq2407x_en_mode(dev, data->input_mode, enable));
	} else {
		return -ENOTSUP;
	}
	if (rc == 0) {
		data->charge_enabled = enable;
		(void)k_work_reschedule(&data->notify_work, K_NO_WAIT);
	}
	return rc;
}

static const char *bq2407x_status_str(enum charger_status status)
{
	switch (status) {
	case CHARGER_STATUS_CHARGING:
		return "charging";
	case CHARGER_STATUS_DISCHARGING:
		return "discharging";
	case CHARGER_STATUS_NOT_CHARGING:
		return "not charging";
	case CHARGER_STATUS_FULL:
		return "full";
	default:
		return "unknown";
	}
}

static const char *bq2407x_online_str(enum charger_online online)
{
	return (online == CHARGER_ONLINE_OFFLINE) ? "offline" : "online";
}

static void bq2407x_notify_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct bq2407x_data *data = CONTAINER_OF(dwork, struct bq2407x_data, notify_work);
	const struct device *dev = data->dev;
	enum charger_online online;
	enum charger_status status;

	if ((bq2407x_get_online(dev, &online) == 0) && (online != data->notified_online)) {
		LOG_INF("%s: input %s -> %s", dev->name, bq2407x_online_str(data->notified_online),
			bq2407x_online_str(online));
		data->notified_online = online;
		if (data->online_notifier != NULL) {
			data->online_notifier(online);
		}
	}
	if ((bq2407x_get_status(dev, &status) == 0) && (status != data->notified_status)) {
		LOG_INF("%s: status %s -> %s", dev->name, bq2407x_status_str(data->notified_status),
			bq2407x_status_str(status));
		if ((status == CHARGER_STATUS_NOT_CHARGING) && bq2407x_chg_flashing(dev)) {
			LOG_WRN("%s: safety timer expired", dev->name);
		}
		data->notified_status = status;
		if (data->status_notifier != NULL) {
			data->status_notifier(status);
		}
	}
	if (bq2407x_chg_flashing(dev)) {
		/* Re-evaluate once the flashing stops */
		(void)k_work_reschedule(dwork, K_MSEC(BQ2407X_FLASH_WINDOW_MS));
	}
}

static void bq2407x_pgood_handler(const struct device *port, struct gpio_callback *cb,
				  gpio_port_pins_t pins)
{
	struct bq2407x_data *data = CONTAINER_OF(cb, struct bq2407x_data, pgood_cb);

	/* Allow CHG to settle after the input changes */
	(void)k_work_reschedule(&data->notify_work, K_MSEC(BQ2407X_FLASH_WINDOW_MS));
}

static void bq2407x_chg_handler(const struct device *port, struct gpio_callback *cb,
				gpio_port_pins_t pins)
{
	struct bq2407x_data *data = CONTAINER_OF(cb, struct bq2407x_data, chg_cb);
	k_spinlock_key_t key;

	key = k_spin_lock(&data->lock);
	data->chg_edge_prev = data->chg_edge_last;
	data->chg_edge_last = k_uptime_get();
	k_spin_unlock(&data->lock, key);

	/* Not rescheduled, so that a flashing CHG is still evaluated */
	(void)k_work_schedule(&data->notify_work, K_MSEC(BQ2407X_FLASH_WINDOW_MS));
}

static int bq2407x_input_init(const struct gpio_dt_spec *spec, struct gpio_callback *cb,
			      gpio_callback_handler_t handler)
{
	int rc;

	if (!gpio_is_ready_dt(spec)) {
		return -ENODEV;
	}
	rc = gpio_pin_configure_dt(spec, GPIO_INPUT);
	if (rc < 0) {
		return rc;
	}
	gpio_init_callback(cb, handler, BIT(spec->pin));
	rc = gpio_add_callback_dt(spec, cb);
	if (rc < 0) {
		return rc;
	}
	return gpio_pin_interrupt_configure_dt(spec, GPIO_INT_EDGE_BOTH);
}

static int bq2407x_output_init(const struct gpio_dt_spec *spec, int value)
{
	if (spec->port == NULL) {
		return 0;
	}
	if (!gpio_is_ready_dt(spec)) {
		return -ENODEV;
	}
	return gpio_pin_configure_dt(spec, value ? GPIO_OUTPUT_ACTIVE : GPIO_OUTPUT_INACTIVE);
}

static int bq2407x_init(const struct device *dev)
{
	const struct bq2407x_config *config = dev->config;
	struct bq2407x_data *data = dev->data;
	int rc;

	data->dev = dev;
	data->charge_enabled = true;
	data->input_mode = BQ2407X_MODE_USB100;
	/* No CHG edges observed yet */
	data->chg_edge_prev = -2 * BQ2407X_FLASH_WINDOW_MS;
	data->chg_edge_last = -BQ2407X_FLASH_WINDOW_MS;
	k_work_init_delayable(&data->notify_work, bq2407x_notify_work);

	if ((config->en1.port != NULL) != (config->en2.port != NULL)) {
		LOG_ERR("EN1 and EN2 must be provided together");
		return -EINVAL;
	}
	if (bq2407x_has_en(config)) {
		data->input_mode = config->input_mode;
		rc = bq2407x_output_init(&config->en1, config->input_mode & BIT(0));
		if (rc == 0) {
			rc = bq2407x_output_init(&config->en2, (config->input_mode & BIT(1)) >> 1);
		}
		if (rc < 0) {
			LOG_ERR("EN configuration failed (%d)", rc);
			return rc;
		}
	}
	rc = bq2407x_output_init(&config->ce, 1);
	if (rc < 0) {
		LOG_ERR("CE configuration failed (%d)", rc);
		return rc;
	}

	rc = bq2407x_input_init(&config->pgood, &data->pgood_cb, bq2407x_pgood_handler);
	if (rc < 0) {
		LOG_ERR("PGOOD configuration failed (%d)", rc);
		return rc;
	}
	rc = bq2407x_input_init(&config->chg, &data->chg_cb, bq2407x_chg_handler);
	if (rc < 0) {
		LOG_ERR("CHG configuration failed (%d)", rc);
		return rc;
	}

	/* Initial state for change detection */
	(void)bq2407x_get_online(dev, &data->notified_online);
	(void)bq2407x_get_status(dev, &data->notified_status);
	LOG_DBG("%s: input %s, status %s", dev->name, bq2407x_online_str(data->notified_online),
		bq2407x_status_str(data->notified_status));
	return 0;
}

static DEVICE_API(charger, bq2407x_api) = {
	.get_property = bq2407x_get_prop,
	.set_property = bq2407x_set_prop,
	.charge_enable = bq2407x_charge_enable,
};

#define BQ2407X_INIT(inst)                                                                         \
	static const struct bq2407x_config bq2407x_config_##inst = {                               \
		.pgood = GPIO_DT_SPEC_INST_GET(inst, pgood_gpios),                                 \
		.chg = GPIO_DT_SPEC_INST_GET(inst, chg_gpios),                                     \
		.en1 = GPIO_DT_SPEC_INST_GET_OR(inst, en1_gpios, {0}),                             \
		.en2 = GPIO_DT_SPEC_INST_GET_OR(inst, en2_gpios, {0}),                             \
		.ce = GPIO_DT_SPEC_INST_GET_OR(inst, ce_gpios, {0}),                               \
		.iset_ohms = DT_INST_PROP_OR(inst, iset_resistor_ohms, 0),                         \
		.ilim_ohms = DT_INST_PROP_OR(inst, ilim_resistor_ohms, 0),                         \
		.input_mode = DT_INST_ENUM_IDX(inst, input_current_mode),                          \
	};                                                                                         \
	static struct bq2407x_data bq2407x_data_##inst;                                            \
	DEVICE_DT_INST_DEFINE(inst, bq2407x_init, NULL, &bq2407x_data_##inst,                      \
			      &bq2407x_config_##inst, POST_KERNEL, CONFIG_CHARGER_INIT_PRIORITY,   \
			      &bq2407x_api);

DT_INST_FOREACH_STATUS_OKAY(BQ2407X_INIT)
