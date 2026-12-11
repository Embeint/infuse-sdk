/**
 * @file
 * @copyright 2025 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <stdlib.h>

#include <zephyr/drivers/cellular.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/toolchain.h>

#include <infuse/lib/lte_modem_monitor.h>
#include <infuse/fs/kv_store.h>
#include <infuse/fs/kv_types.h>
#include <infuse/reboot.h>
#include <infuse/work_q.h>

#include "../modem_monitor.h"

BUILD_ASSERT(IS_ENABLED(CONFIG_INFUSE_MODEM_MONITOR_DEFAULT_PDP_APN_SET), "Default APN required");

LOG_MODULE_DECLARE(modem_monitor, CONFIG_INFUSE_MODEM_MONITOR_LOG_LEVEL);

static struct {
	struct lte_modem_network_state network_state;
	struct kv_store_cb lte_kv_cb;
#ifdef CONFIG_INFUSE_MODEM_MONITOR_CONN_STATE_LOG
	uint8_t conn_status_loggers;
#endif /* CONFIG_INFUSE_MODEM_MONITOR_CONN_STATE_LOG */
	struct k_work_delayable shutdown_fallback;
	struct k_work_delayable network_status_query;
	bool at_link_dead;
	enum cellular_sim_status sim_status;
} monitor;

bool lte_modem_monitor_is_at_safe(void)
{
	/* Always AT safe for now */
	return true;
}

bool lte_modem_monitor_is_registered(void)
{
	const enum cellular_registration_status status = monitor.network_state.nw_reg_status;

	return (status == CELLULAR_REGISTRATION_REGISTERED_HOME) ||
	       (status == CELLULAR_REGISTRATION_REGISTERED_ROAMING);
}

void lte_modem_monitor_configure(const struct lte_modem_monitor_config *config)
{
#ifdef CONFIG_INFUSE_MODEM_MONITOR_CONN_STATE_LOG
	monitor.conn_status_loggers = config->conn_status_logger_mask;
#else
	ARG_UNUSED(config);
#endif /* CONFIG_INFUSE_MODEM_MONITOR_CONN_STATE_LOG */
}

int lte_modem_monitor_signal_quality(int16_t *rsrp, int8_t *rsrq, bool cached)
{
	ARG_UNUSED(cached);

	/* Updated by CELLULAR_EVENT_NETWORK_STATUS_CHANGED, from the network_status_query work */
	*rsrp = monitor.network_state.cell.rsrp;
	*rsrq = monitor.network_state.cell.rsrq;

	return 0;
}

void lte_modem_monitor_network_state(struct lte_modem_network_state *state)
{
	*state = monitor.network_state;
}

enum cellular_sim_status lte_modem_monitor_sim_status(void)
{
	return monitor.sim_status;
}

static void modem_info_changed(const struct device *dev, const struct cellular_evt_modem_info *mi)
{
	KV_STRUCT_KV_STRING_VAR(65) info;
	int rc;

	/* Pull the information to a local buffer */
	rc = cellular_get_modem_info(dev, mi->field, info.value, sizeof(info.value));
	if (rc != 0) {
		LOG_WRN("Modem failed to return reported info for field %d (%d)", mi->field, rc);
		return;
	}
	info.value_num = strlen(info.value) + 1;

	LOG_DBG("%d: %s", mi->field, info.value);

	/* Handle field that changed */
	switch (mi->field) {
	case CELLULAR_MODEM_INFO_IMEI: {
		struct kv_lte_modem_imei modem_imei = {
			.imei = strtoull(info.value, NULL, 10),
		};
		(void)KV_STORE_WRITE(KV_KEY_LTE_MODEM_IMEI, &modem_imei);
	} break;
	case CELLULAR_MODEM_INFO_SERIAL_NUMBER:
		kv_store_write(KV_KEY_LTE_MODEM_ESN, &info, 1 + info.value_num);
		break;
	case CELLULAR_MODEM_INFO_MODEL_ID:
		kv_store_write(KV_KEY_LTE_MODEM_MODEL, &info, 1 + info.value_num);
		break;
	case CELLULAR_MODEM_INFO_MANUFACTURER:
		break;
	case CELLULAR_MODEM_INFO_FW_VERSION:
		kv_store_write(KV_KEY_LTE_MODEM_FIRMWARE_REVISION, &info, 1 + info.value_num);
		break;
	case CELLULAR_MODEM_INFO_SIM_IMSI: {
		struct kv_lte_sim_imsi sim_imsi = {
			.imsi = strtoull(info.value, NULL, 10),
		};
		if (KV_STORE_WRITE(KV_KEY_LTE_SIM_IMSI, &sim_imsi) > 0) {
			/* Print value when first saved to KV store */
			LOG_INF("IMSI: %lld", sim_imsi.imsi);
		}
	} break;
	case CELLULAR_MODEM_INFO_SIM_ICCID: {
		/* ICCID can only be read from an initialised SIM card.
		 * Fallback until modem drivers emit CELLULAR_EVENT_SIM_STATUS_CHANGED.
		 */
		monitor.sim_status = CELLULAR_SIM_STATUS_READY;
		if (kv_store_write(KV_KEY_LTE_SIM_UICC, &info, 1 + info.value_num) > 0) {
			/* Print value when first saved to KV store */
			LOG_INF("UICC: %s", info.value);
		}
	} break;
	}
}

static bool reg_status_is_registered(enum cellular_registration_status status)
{
	return (status == CELLULAR_REGISTRATION_REGISTERED_HOME) ||
	       (status == CELLULAR_REGISTRATION_REGISTERED_ROAMING);
}

/* Statuses in which the modem is camped on, or looking for, a cell */
static bool reg_status_has_cell(enum cellular_registration_status status)
{
	return reg_status_is_registered(status) || (status == CELLULAR_REGISTRATION_SEARCHING) ||
	       (status == CELLULAR_REGISTRATION_DENIED);
}

static void registration_status_changed(const struct device *dev,
					const struct cellular_evt_registration_status *rs)
{
	bool was_registered;
	bool had_cell;

	/* Callback does not mean that status has necessarily changed (unsolicited CxREG) */
	if (rs->status == monitor.network_state.nw_reg_status) {
		return;
	}

	was_registered = reg_status_is_registered(monitor.network_state.nw_reg_status);
	had_cell = reg_status_has_cell(monitor.network_state.nw_reg_status);

	LOG_DBG("Registration status: %d", rs->status);
	monitor.network_state.nw_reg_status = rs->status;

	if (reg_status_is_registered(rs->status)) {
		if (!was_registered) {
			/* Don't restart timers if we switch between home and roaming */
			modem_monitor_ip_connectivity_expected(true);
		}
	} else {
		modem_monitor_ip_connectivity_expected(false);
	}

	/* Query the serving cell whenever there may be one, including when denied */
	if (!reg_status_has_cell(rs->status)) {
		k_work_cancel_delayable(&monitor.network_status_query);
	} else if (!had_cell || (reg_status_is_registered(rs->status) && !was_registered)) {
		/* Query immediately on reaching a cell, and again on registering */
		infuse_work_reschedule(&monitor.network_status_query, K_NO_WAIT);
	}
}

static void network_status_changed(const struct device *dev,
				   const struct cellular_evt_network_status *ns)
{
	monitor.network_state.lte_mode = ns->access_tech;
	monitor.network_state.band = ns->cell.lte.band;
	monitor.network_state.cell.mcc = ns->cell.lte.mcc;
	monitor.network_state.cell.mnc = ns->cell.lte.mnc;
	monitor.network_state.cell.tac = ns->cell.lte.tac;
	monitor.network_state.cell.earfcn = ns->cell.lte.earfcn;
	monitor.network_state.cell.id = ns->cell.lte.gci;
	monitor.network_state.cell.phys_cell_id = ns->cell.lte.phys_cell_id;
	monitor.network_state.cell.rsrp = ns->cell.lte.rsrp;
	monitor.network_state.cell.rsrq = ns->cell.lte.rsrq;
}

static void edrx_changed(const struct device *dev, const struct cellular_evt_edrx_parameters *edrx)
{
	monitor.network_state.edrx_cfg.mode = edrx->access_tech;
	monitor.network_state.edrx_cfg.edrx = edrx->edrx;
	monitor.network_state.edrx_cfg.ptw = edrx->ptw;
}

static void sim_status_changed(const struct device *dev, const struct cellular_evt_sim_status *ss)
{
	LOG_DBG("SIM status: %d", ss->status);
	monitor.sim_status = ss->status;
}

static void network_status_query(struct k_work *work)
{
	const struct device *modem = DEVICE_DT_GET(DT_ALIAS(modem));
	int rc;

	/* Stop if losing the cell raced the cancellation */
	if (!reg_status_has_cell(monitor.network_state.nw_reg_status)) {
		return;
	}

	/* The periodic modem script does not report the serving cell, query it so that
	 * signal quality and cell changes are observed while searching, denied or registered.
	 */
	rc = cellular_query_network_status(modem);
	if (rc == -ENOSYS) {
		/* Not supported by the modem, don't retry */
		return;
	}
	if ((rc != 0) && (rc != -EALREADY)) {
		LOG_WRN("Network status query failed (%d)", rc);
	}
	infuse_work_reschedule(
		&monitor.network_status_query,
		K_SECONDS(CONFIG_INFUSE_CELLULAR_MODEM_MONITOR_NETWORK_STATUS_PERIOD));
}

static void modem_shutdown_fallback(struct k_work *work)
{
	const struct device *modem = DEVICE_DT_GET(DT_ALIAS(modem));

	LOG_ERR("Clean modem shutdown timed out, rebooting");
	infuse_reboot(INFUSE_REBOOT_LTE_MODEM_FAULT, (uintptr_t)modem, 0xA800DEAD);
}

static void comms_check_result(const struct device *dev,
			       const struct cellular_evt_modem_comms_check_result *ccr)
{
	struct net_if *iface = net_if_get_first_by_type(&(NET_L2_GET_NAME(PPP)));
	static uint8_t consecutive_failures;

	if (ccr->success) {
		/* Reset failure count */
		consecutive_failures = 0;
		return;
	}
	/* Only take action if multiple failures happen in a row */
	if (++consecutive_failures < 5) {
		return;
	}
	LOG_WRN("Modem AT link dead, suspending %s", dev->name);
	/* Suspend the modem */
	monitor.at_link_dead = true;
	net_if_down(iface);
	/* Fallback reboot if interface doesn't go down nicely */
	k_work_schedule(&monitor.shutdown_fallback, K_SECONDS(30));
}

static void modem_suspended(const struct device *dev)
{
	/* SIM card status is re-reported on next modem resume */
	monitor.sim_status = CELLULAR_SIM_STATUS_UNKNOWN;

	/* Don't reboot if the suspension wasn't due to the periodic script failing */
	if (!monitor.at_link_dead) {
		return;
	}
	LOG_WRN("Modem suspended, rebooting");
	infuse_reboot_delayed(INFUSE_REBOOT_LTE_MODEM_FAULT, (uintptr_t)dev, 0xA700DEAD,
			      K_SECONDS(2));
}

static void modem_event_cb(const struct device *dev, enum cellular_event evt, const void *payload,
			   void *user_data)
{
	ARG_UNUSED(user_data);

	switch (evt) {
	case CELLULAR_EVENT_MODEM_INFO_CHANGED:
		modem_info_changed(dev, payload);
		break;
	case CELLULAR_EVENT_REGISTRATION_STATUS_CHANGED:
		registration_status_changed(dev, payload);
		break;
	case CELLULAR_EVENT_NETWORK_STATUS_CHANGED:
		network_status_changed(dev, payload);
		break;
	case CELLULAR_EVENT_MODEM_COMMS_CHECK_RESULT:
		comms_check_result(dev, payload);
		break;
	case CELLULAR_EVENT_MODEM_SUSPENDED:
		modem_suspended(dev);
		break;
	case CELLULAR_EVENT_EDRX_PARAMETERS_CHANGED:
		edrx_changed(dev, payload);
		break;
	case CELLULAR_EVENT_SIM_STATUS_CHANGED:
		sim_status_changed(dev, payload);
		break;
	default:
		break;
	}
}

static void lte_kv_value_changed(uint16_t key, const void *data, size_t data_len, void *user_ctx)
{
	if (key == KV_KEY_LTE_PDP_CONFIG) {
		LOG_INF("Rebooting to apply updated %s configuration", "PDP");
	} else if (key == KV_KEY_LTE_NETWORKING_MODES) {
		LOG_INF("Rebooting to apply updated %s configuration", "LTE mode");
	} else {
		return;
	}

#ifdef CONFIG_INFUSE_REBOOT
	/* PDP contexts can only be changed when the PDN is inactive.
	 * Networking modes can only be changed while LTE is disabled.
	 * The easiest way to achieve this is to reboot the application and let
	 * infuse_modem_init configure it appropriately.
	 */
	infuse_reboot_delayed(INFUSE_REBOOT_CFG_CHANGE, key, data_len, K_SECONDS(2));
#else
	LOG_WRN("No reboot support!");
#endif /* CONFIG_INFUSE_REBOOT */
}

int lte_modem_monitor_init(void)
{
	struct net_if *iface = net_if_get_first_by_type(&(NET_L2_GET_NAME(PPP)));
	const struct device *modem = DEVICE_DT_GET(DT_ALIAS(modem));
	const enum cellular_event cb_events =
		CELLULAR_EVENT_MODEM_INFO_CHANGED | CELLULAR_EVENT_REGISTRATION_STATUS_CHANGED |
		CELLULAR_EVENT_NETWORK_STATUS_CHANGED | CELLULAR_EVENT_MODEM_COMMS_CHECK_RESULT |
		CELLULAR_EVENT_MODEM_SUSPENDED | CELLULAR_EVENT_EDRX_PARAMETERS_CHANGED |
		CELLULAR_EVENT_SIM_STATUS_CHANGED;

#ifdef CONFIG_INFUSE_MODEM_MONITOR_DEFAULT_PDP_APN_SET
	const KV_KEY_TYPE_VAR(KV_KEY_LTE_PDP_CONFIG,
			      sizeof(CONFIG_INFUSE_MODEM_MONITOR_DEFAULT_PDP_APN)) pdp_default = {
		.apn =
			{
				.value_num =
					strlen(CONFIG_INFUSE_MODEM_MONITOR_DEFAULT_PDP_APN) + 1,
				.value = CONFIG_INFUSE_MODEM_MONITOR_DEFAULT_PDP_APN,
			},
#if defined(CONFIG_INFUSE_MODEM_MONITOR_DEFAULT_PDP_FAMILY_IPV4)
		.family = 0,
#else
#error "MODEM_CELLULAR currently hardcoded to IPV4 only"
#endif
	};
	KV_KEY_TYPE_VAR(KV_KEY_LTE_PDP_CONFIG, 32) pdp_config;

	/* Read the configured value, falling back to the default */
	(void)kv_store_read_fallback(KV_KEY_LTE_PDP_CONFIG, &pdp_config, sizeof(pdp_config),
				     &pdp_default, sizeof(pdp_default));
	LOG_INF("Using APN: %s", pdp_config.apn.value);
	if (cellular_set_apn(modem, pdp_config.apn.value) < 0) {
		LOG_ERR("Failed to set APN");
	}

#endif /* CONFIG_INFUSE_MODEM_MONITOR_DEFAULT_PDP_APN_SET */

	k_work_init_delayable(&monitor.shutdown_fallback, modem_shutdown_fallback);
	k_work_init_delayable(&monitor.network_status_query, network_status_query);

	/* Setup KV callbacks */
	monitor.lte_kv_cb.value_changed = lte_kv_value_changed;
	kv_store_register_callback(&monitor.lte_kv_cb);

	/* Initial state */
	monitor.network_state.psm_cfg.tau = -1;
	monitor.network_state.psm_cfg.active_time = -1;
	monitor.network_state.edrx_cfg.edrx = -1.0f;
	monitor.network_state.edrx_cfg.ptw = -1.0f;
	monitor.network_state.cell.rsrp = INT16_MIN;
	monitor.network_state.cell.rsrq = INT8_MIN;
	monitor.network_state.as_rai = UINT8_MAX;
	monitor.network_state.cp_rai = UINT8_MAX;
	/* Cellular modem events */
	cellular_set_callback(modem, cb_events, modem_event_cb, NULL);
	/* Initialise generic monitor */
	modem_monitor_init(iface);
	return 0;
}

SYS_INIT(lte_modem_monitor_init, APPLICATION, CONFIG_INFUSE_CELLULAR_MODEM_MONITOR_INIT_PRIORITY);
