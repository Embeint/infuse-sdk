/**
 * @file
 * @copyright 2025 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <zephyr/logging/log.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_offload.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/device.h>
#include <zephyr/net/conn_mgr/connectivity_wifi_mgmt.h>

#include <infuse/drivers/wifi/wifi_sim.h>

/* Locally administered unicast address */
static uint8_t sim_wifi_mac[WIFI_MAC_ADDR_LEN] = {0x02, 0x00, 0x5E, 0x10, 0x20, 0x30};

struct wifi_sim_iface_data {
	struct scan_filter {
		struct wifi_scan_params params;
		char ssids[WIFI_MGMT_SCAN_SSID_FILT_MAX][WIFI_SSID_MAX_LEN + 1];
		uint8_t ssid_lengths[WIFI_MGMT_SCAN_SSID_FILT_MAX];
		uint8_t ssid_count;
	} scan_filter;
	struct k_work power_up;
	struct k_work power_down;
	struct k_work_delayable scan;
	struct k_work_delayable connect_success;
	struct k_work_delayable connect_failure;
	struct k_work disconnect;
	struct net_if *iface;
	scan_result_cb_t scan_cb;
	char country_code[WIFI_COUNTRY_CODE_LEN];
	uint32_t reg_domain_set_count;
	const struct wifi_scan_result *scan_results;
	size_t scan_result_count;
	bool ap_in_range;
	bool scanning;
	bool connecting;
	bool connected;
};

LOG_MODULE_REGISTER(sim_wifi, LOG_LEVEL_INF);

#define SIM_WIFI_SCAN_DELAY K_MSEC(100)

static int offload_dummy_get(net_sa_family_t family, enum net_sock_type type,
			     enum net_ip_protocol ip_proto, struct net_context **context)
{
	return -1;
}

/* Placeholders, until Zephyr IP stack updated to handle a NULL net_offload */
static struct net_offload offload_dummy = {
	.get = offload_dummy_get,
	.bind = NULL,
	.listen = NULL,
	.connect = NULL,
	.accept = NULL,
	.send = NULL,
	.sendto = NULL,
	.recv = NULL,
	.put = NULL,
};

static void sim_wifi_scan_params_store(struct wifi_sim_iface_data *data,
				       const struct wifi_scan_params *params)
{
	struct scan_filter *filter = &data->scan_filter;

	memset(&filter->params, 0, sizeof(filter->params));
	memset(filter->ssid_lengths, 0, sizeof(filter->ssid_lengths));
	filter->ssid_count = 0;

	if (params == NULL) {
		return;
	}

	filter->params = *params;
	memset(filter->params.ssids, 0, sizeof(filter->params.ssids));

	for (int i = 0; i < WIFI_MGMT_SCAN_SSID_FILT_MAX; i++) {
		size_t ssid_len;

		if (params->ssids[i] == NULL) {
			continue;
		}
		ssid_len = strlen(params->ssids[i]);
		if (ssid_len > WIFI_SSID_MAX_LEN) {
			filter->ssid_lengths[i] = UINT8_MAX;
		} else {
			memcpy(filter->ssids[i], params->ssids[i], ssid_len);
			filter->ssids[i][ssid_len] = '\0';
			filter->ssid_lengths[i] = ssid_len;
			filter->params.ssids[i] = filter->ssids[i];
		}
		filter->ssid_count++;
	}
}

static bool sim_wifi_scan_result_channel_requested(const struct scan_filter *filter,
						   const struct wifi_scan_result *result)
{
	bool channel_filtered = false;

	if ((filter->params.bands != 0) && !(filter->params.bands & BIT(result->band))) {
		return false;
	}

	for (int i = 0; i < WIFI_MGMT_SCAN_CHAN_MAX_MANUAL; i++) {
		const struct wifi_band_channel *chan = &filter->params.band_chan[i];

		if (chan->channel == 0) {
			continue;
		}
		channel_filtered = true;
		if ((chan->band == result->band) && (chan->channel == result->channel)) {
			return true;
		}
	}
	return !channel_filtered;
}

static bool sim_wifi_scan_result_ssid_requested(const struct scan_filter *filter,
						const struct wifi_scan_result *result)
{
	if (filter->ssid_count == 0) {
		return true;
	}

	for (int i = 0; i < WIFI_MGMT_SCAN_SSID_FILT_MAX; i++) {
		if (filter->ssid_lengths[i] != result->ssid_length) {
			continue;
		}
		if (memcmp(filter->ssids[i], result->ssid, result->ssid_length) == 0) {
			return true;
		}
	}
	return false;
}

static bool sim_wifi_scan_result_requested(const struct scan_filter *filter,
					   const struct wifi_scan_result *result)
{
	return sim_wifi_scan_result_channel_requested(filter, result) &&
	       sim_wifi_scan_result_ssid_requested(filter, result);
}

static void sim_wifi_scan_work(struct k_work *work)
{
	struct k_work_delayable *delayable = k_work_delayable_from_work(work);
	struct wifi_sim_iface_data *data =
		CONTAINER_OF(delayable, struct wifi_sim_iface_data, scan);
	scan_result_cb_t cb = data->scan_cb;
	uint16_t emitted = 0;

	LOG_INF("Delivering scan results");
	for (size_t i = 0; i < data->scan_result_count; i++) {
		const struct wifi_scan_result *result = &data->scan_results[i];

		if (sim_wifi_scan_result_requested(&data->scan_filter, result)) {
			cb(data->iface, 0, (struct wifi_scan_result *)result);
			emitted++;
			if ((data->scan_filter.params.max_bss_cnt != 0) &&
			    (emitted >= data->scan_filter.params.max_bss_cnt)) {
				break;
			}
		}
	}

	LOG_DBG("Scan results delivered");
	data->scan_cb = NULL;
	data->scanning = false;
	cb(data->iface, 0, NULL);
}

static int sim_wifi_scan(const struct device *dev, struct net_if *iface,
			 struct wifi_scan_params *params, scan_result_cb_t cb)
{
	struct wifi_sim_iface_data *data = dev->data;

	if (data->scanning) {
		return -EBUSY;
	}

	data->scan_cb = cb;
	sim_wifi_scan_params_store(data, params);
	data->scanning = true;

	LOG_INF("Scan will return up to %zu networks", data->scan_result_count);
	k_work_schedule(&data->scan, SIM_WIFI_SCAN_DELAY);
	return 0;
}

static void sim_wifi_connect_success_work(struct k_work *work)
{
	struct k_work_delayable *delayable = k_work_delayable_from_work(work);
	struct wifi_sim_iface_data *data =
		CONTAINER_OF(delayable, struct wifi_sim_iface_data, connect_success);

	LOG_INF("Submitting connection success");
	data->connected = true;
	data->connecting = false;
	net_if_dormant_off(data->iface);
	wifi_mgmt_raise_connect_result_event(data->iface, 0);
}

static void sim_wifi_connect_failure_work(struct k_work *work)
{
	struct k_work_delayable *delayable = k_work_delayable_from_work(work);
	struct wifi_sim_iface_data *data =
		CONTAINER_OF(delayable, struct wifi_sim_iface_data, connect_failure);

	LOG_INF("Submitting connection failed");
	data->connected = false;
	data->connecting = false;
	wifi_mgmt_raise_connect_result_event(data->iface, -ETIMEDOUT);
}

static bool sim_wifi_security_valid(const struct wifi_connect_req_params *params)
{
	if (IS_ENABLED(CONFIG_WIFI_SIM_AP_SAE)) {
		return (params->security == WIFI_SECURITY_TYPE_SAE) &&
		       (params->mfp == WIFI_MFP_REQUIRED);
	}
	return params->security == WIFI_SECURITY_TYPE_PSK;
}

static bool sim_wifi_password_valid(const struct wifi_connect_req_params *params)
{
	const uint8_t *password = params->psk;
	uint8_t password_length = params->psk_length;

	if (IS_ENABLED(CONFIG_WIFI_SIM_AP_SAE)) {
		password = params->sae_password;
		password_length = params->sae_password_length;
	}
	return (password != NULL) && (password_length == strlen(CONFIG_WIFI_SIM_AP_PSK)) &&
	       (strncmp(password, CONFIG_WIFI_SIM_AP_PSK, password_length) == 0);
}

static int sim_wifi_connect(const struct device *dev, struct net_if *iface,
			    struct wifi_connect_req_params *params)
{
	struct wifi_sim_iface_data *data = dev->data;

	if (data->connecting || data->connected) {
		return -EINVAL;
	}

	if (!data->ap_in_range) {
		LOG_INF("Connection will fail (%s)", "out of range");
		k_work_schedule(&data->connect_failure, K_MSEC(500));
	} else if (!sim_wifi_security_valid(params)) {
		LOG_INF("Connection will fail (%s)", "bad security");
		k_work_schedule(&data->connect_failure, K_MSEC(500));
	} else if ((params->ssid_length != strlen(CONFIG_WIFI_SIM_AP_SSID)) ||
		   (strncmp(params->ssid, CONFIG_WIFI_SIM_AP_SSID, params->ssid_length) != 0)) {
		LOG_INF("Connection will fail (%s)", "bad SSID");
		k_work_schedule(&data->connect_failure, K_MSEC(500));
	} else if (!sim_wifi_password_valid(params)) {
		LOG_INF("Connection will fail (%s)", "bad PSK");
		k_work_schedule(&data->connect_failure, K_MSEC(500));
	} else {
		/* Checks passed, simulated connection */
		LOG_INF("Connection will succeed");
		k_work_schedule(&data->connect_success, K_MSEC(500));
	}
	data->connecting = true;
	return 0;
}

static void sim_wifi_disconnect_work(struct k_work *work)
{
	struct wifi_sim_iface_data *data =
		CONTAINER_OF(work, struct wifi_sim_iface_data, disconnect);

	data->connected = false;
	data->connecting = false;
	net_if_dormant_on(data->iface);
	wifi_mgmt_raise_disconnect_result_event(data->iface, 0);
}

static int sim_wifi_disconnect(const struct device *dev, struct net_if *iface)
{
	struct wifi_sim_iface_data *data = dev->data;

	if (data->connecting) {
		LOG_INF("Triggering disconnect while connecting");
		k_work_cancel_delayable(&data->connect_success);
		k_work_reschedule(&data->connect_failure, K_NO_WAIT);
		k_sleep(K_TICKS(1));
	} else if (data->connected) {
		LOG_INF("Triggering disconnect when connected");
		k_work_submit(&data->disconnect);
		k_sleep(K_TICKS(1));
	} else {
		LOG_DBG("No connection present");
		return -EINVAL;
	}
	return 0;
}

static bool sim_wifi_country_code_valid(const char *country_code)
{
	for (int i = 0; i < WIFI_COUNTRY_CODE_LEN; i++) {
		if ((country_code[i] < 'A') || (country_code[i] > 'Z')) {
			return false;
		}
	}
	return true;
}

static int sim_wifi_reg_domain(const struct device *dev, struct net_if *iface,
			       struct wifi_reg_domain *reg_domain)
{
	struct wifi_sim_iface_data *data = dev->data;

	switch (reg_domain->oper) {
	case WIFI_MGMT_GET:
		memcpy(reg_domain->country_code, data->country_code, WIFI_COUNTRY_CODE_LEN);
		reg_domain->num_channels = 0;
		return 0;
	case WIFI_MGMT_SET:
		data->reg_domain_set_count++;
		if (!sim_wifi_country_code_valid(reg_domain->country_code)) {
			LOG_INF("Invalid region %.2s", reg_domain->country_code);
			return -EINVAL;
		}
		if (data->connecting || data->connected) {
			return -EBUSY;
		}
		LOG_INF("Region now %.2s", reg_domain->country_code);
		memcpy(data->country_code, reg_domain->country_code, WIFI_COUNTRY_CODE_LEN);
		return 0;
	default:
		return -EINVAL;
	}
}

static void sim_wifi_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct wifi_sim_iface_data *data = dev->data;

	iface->if_dev->offload = &offload_dummy;
	data->iface = iface;
	(void)net_if_set_link_addr(iface, sim_wifi_mac, sizeof(sim_wifi_mac), NET_LINK_ETHERNET);

	if (!IS_ENABLED(CONFIG_WIFI_SIM_IF_AUTO_START)) {
		net_if_flag_set(iface, NET_IF_NO_AUTO_START);
	}

	net_if_carrier_off(iface);
	net_if_dormant_on(iface);
}

static void sim_wifi_power_up_work(struct k_work *work)
{
	struct wifi_sim_iface_data *data = CONTAINER_OF(work, struct wifi_sim_iface_data, power_up);

	net_if_carrier_on(data->iface);
}

static void sim_wifi_power_down_work(struct k_work *work)
{
	struct wifi_sim_iface_data *data =
		CONTAINER_OF(work, struct wifi_sim_iface_data, power_down);

	net_if_carrier_off(data->iface);
	net_if_carrier_off(data->iface);
}

static int sim_wifi_enable(const struct net_if *iface, bool state)
{
	const struct device *dev = iface->if_dev->dev;
	struct wifi_sim_iface_data *data = dev->data;

	if (state) {
		k_work_submit(&data->power_up);
	} else {
		k_work_submit(&data->power_down);
	}
	return 0;
}

static int sim_wifi_dev_init(const struct device *dev)
{
	struct wifi_sim_iface_data *data = dev->data;

	data->ap_in_range = true;
	memcpy(data->country_code, CONFIG_WIFI_SIM_REGION, WIFI_COUNTRY_CODE_LEN);
	k_work_init(&data->power_up, sim_wifi_power_up_work);
	k_work_init(&data->power_down, sim_wifi_power_down_work);
	k_work_init_delayable(&data->scan, sim_wifi_scan_work);
	k_work_init_delayable(&data->connect_success, sim_wifi_connect_success_work);
	k_work_init_delayable(&data->connect_failure, sim_wifi_connect_failure_work);
	k_work_init(&data->disconnect, sim_wifi_disconnect_work);

	return 0;
}

static enum offloaded_net_if_types sim_wifi_get_type(void)
{
	return L2_OFFLOADED_NET_IF_TYPE_WIFI;
}

static const struct wifi_mgmt_ops sim_wifi_mgmt = {
	.scan = sim_wifi_scan,
	.connect = sim_wifi_connect,
	.disconnect = sim_wifi_disconnect,
	.reg_domain = sim_wifi_reg_domain,
};

static const struct net_wifi_mgmt_offload sim_wifi_api = {
	.wifi_iface.iface_api.init = sim_wifi_init,
	.wifi_iface.get_type = sim_wifi_get_type,
	.wifi_iface.enable = sim_wifi_enable,
	.wifi_mgmt_api = &sim_wifi_mgmt,
};

static struct wifi_sim_iface_data data;
NET_DEVICE_OFFLOAD_INIT(sim_wifi_dev, "sim_wifi_dev", sim_wifi_dev_init, NULL, &data, NULL,
			CONFIG_WIFI_INIT_PRIORITY, &sim_wifi_api, NET_ETH_MTU);
#if defined(CONFIG_NET_CONNECTION_MANAGER_CONNECTIVITY_WIFI_MGMT)
CONNECTIVITY_WIFI_MGMT_BIND(sim_wifi_dev);
#endif

void wifi_sim_in_network_range(bool in_range)
{
	const struct device *dev = &DEVICE_NAME_GET(sim_wifi_dev);
	struct wifi_sim_iface_data *data = dev->data;

	LOG_INF("AP is now %s", in_range ? "in range" : "out of range");
	data->ap_in_range = in_range;
}

void wifi_sim_scan_results_set(const struct wifi_scan_result *results, size_t result_count)
{
	const struct device *dev = &DEVICE_NAME_GET(sim_wifi_dev);
	struct wifi_sim_iface_data *data = dev->data;

	data->scan_results = results;
	data->scan_result_count = results == NULL ? 0 : result_count;
}

const struct wifi_scan_params *wifi_sim_scan_params_get(void)
{
	const struct device *dev = &DEVICE_NAME_GET(sim_wifi_dev);
	struct wifi_sim_iface_data *data = dev->data;

	return &data->scan_filter.params;
}

void wifi_sim_trigger_disconnect(void)
{
	const struct device *dev = &DEVICE_NAME_GET(sim_wifi_dev);
	struct wifi_sim_iface_data *data = dev->data;

	if (data->connected) {
		LOG_INF("Simulating network disconnect");
		k_work_submit(&data->disconnect);
		k_sleep(K_TICKS(1));
	}
}

void wifi_sim_region_get(char country_code[WIFI_COUNTRY_CODE_LEN])
{
	const struct device *dev = &DEVICE_NAME_GET(sim_wifi_dev);
	struct wifi_sim_iface_data *data = dev->data;

	memcpy(country_code, data->country_code, WIFI_COUNTRY_CODE_LEN);
}

uint32_t wifi_sim_region_set_count(void)
{
	const struct device *dev = &DEVICE_NAME_GET(sim_wifi_dev);
	struct wifi_sim_iface_data *data = dev->data;

	return data->reg_domain_set_count;
}
