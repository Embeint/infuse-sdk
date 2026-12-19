/**
 * @file
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <string.h>

#include <zephyr/logging/log.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/conn_mgr_connectivity.h>
#include <zephyr/net/conn_mgr/connectivity_wifi_mgmt.h>

#include <infuse/fs/kv_store.h>
#include <infuse/fs/kv_types.h>

#define WIFI_MGMT_EVENTS      (NET_EVENT_WIFI_CONNECT_RESULT | NET_EVENT_WIFI_DISCONNECT_RESULT)
/* Maximum time to block the caller of `conn_mgr_if_connect` waiting for WPA supplicant */
#define WPA_READY_CALLER_WAIT K_SECONDS(1)

static struct net_mgmt_event_callback wifi_mgmt_cb;
#ifdef CONFIG_KV_STORE_KEY_WIFI_MAC
static struct net_mgmt_event_callback iface_mgmt_cb;
static struct k_work mac_store;
#endif /* CONFIG_KV_STORE_KEY_WIFI_MAC */
#ifdef CONFIG_NET_DHCPV4
static struct net_mgmt_event_callback ipv4_mgmt_cb;
#endif /* CONFIG_NET_DHCPV4 */
static struct k_work_delayable conn_config_changed;
static struct k_work_delayable conn_create;
static struct k_work_delayable conn_timeout;
static struct k_work conn_terminate;
static struct net_if *wifi_if;
static enum wifi_frequency_bands last_band;
static unsigned int last_channel;
static bool connection_requested;
static bool did_conn_timeout;
static bool manual_disconnect;
static bool is_connected;
#ifdef CONFIG_KV_STORE_KEY_WIFI_REGION
/* Regulatory domain last applied to the interface (empty if unknown) */
static char region_applied[WIFI_COUNTRY_CODE_LEN];
#endif /* CONFIG_KV_STORE_KEY_WIFI_REGION */

#ifdef CONFIG_CONN_MGR_WIFI_KV_STORE_PRECOMPUTE_PBKDF2

#include "common.h"
#include "sha1.h"

static uint8_t pbkdf2_cache[WIFI_PSK_PBKDF2_KEY_LEN];
static bool pbkdf2_cache_valid;

#endif /* CONFIG_CONN_MGR_WIFI_KV_STORE_PRECOMPUTE_PBKDF2 */

LOG_MODULE_REGISTER(wifi_mgmt, LOG_LEVEL_INF);

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT

#include <supp_events.h>

static struct net_mgmt_event_callback wpa_supp_cb;
static bool wpa_ready;

static void wpa_supp_event_handler(struct net_mgmt_event_callback *cb, uint64_t mgmt_event,
				   struct net_if *iface)
{
	/* With multiple interfaces (e.g. STA + AP), the supplicant raises READY only for
	 * the first interface it manages, and NOT_READY only once all are removed. Track
	 * whether our own interface is currently managed instead.
	 */
	switch (mgmt_event) {
	case NET_EVENT_SUPPLICANT_READY:
	case NET_EVENT_SUPPLICANT_IFACE_ADDED:
		if (iface == wifi_if) {
			LOG_DBG("WPA_SUPP_READY");
			wpa_ready = true;
		}
		break;
	case NET_EVENT_SUPPLICANT_IFACE_REMOVING:
		if (iface == wifi_if) {
			LOG_DBG("WPA_SUPP_IFACE_REMOVING");
			wpa_ready = false;
		}
		break;
	case NET_EVENT_SUPPLICANT_NOT_READY:
		/* Supplicant no longer running */
		LOG_DBG("WPA_SUPP_NOT_READY");
		wpa_ready = false;
		break;
	default:
		break;
	}
}
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT */

#ifdef CONFIG_KV_STORE_KEY_WIFI_REGION
/* Apply the stored regulatory domain to the interface, if any */
static int region_apply(void)
{
	KV_KEY_TYPE(KV_KEY_WIFI_REGION) region;
	struct wifi_reg_domain domain = {0};
	int rc;

	if (KV_STORE_READ(KV_KEY_WIFI_REGION, &region) != sizeof(region)) {
		/* No region configured, driver default applies */
		return 0;
	}
	if (memcmp(region.country_code, region_applied, WIFI_COUNTRY_CODE_LEN) == 0) {
		return 0;
	}

	/* Setting the region can be expensive (e.g. Morse Micro reboots the chip), skip it if
	 * the driver is already using the requested region. Not all drivers support querying
	 * the region without a channel buffer, so failures are not fatal.
	 */
	domain.oper = WIFI_MGMT_GET;
	rc = net_mgmt(NET_REQUEST_WIFI_REG_DOMAIN, wifi_if, &domain, sizeof(domain));
	if (rc == -ENOTSUP) {
		LOG_WRN("Regulatory domain not supported by driver");
		return 0;
	}
	if ((rc == 0) &&
	    (memcmp(region.country_code, domain.country_code, WIFI_COUNTRY_CODE_LEN) == 0)) {
		memcpy(region_applied, region.country_code, WIFI_COUNTRY_CODE_LEN);
		return 0;
	}

	LOG_INF("Setting regulatory domain to '%.2s'", region.country_code);
	memset(&domain, 0x00, sizeof(domain));
	domain.oper = WIFI_MGMT_SET;
	memcpy(domain.country_code, region.country_code, WIFI_COUNTRY_CODE_LEN);
	rc = net_mgmt(NET_REQUEST_WIFI_REG_DOMAIN, wifi_if, &domain, sizeof(domain));
	if (rc < 0) {
		LOG_ERR("Failed to set regulatory domain '%.2s' (%d)", region.country_code, rc);
		/* Driver state is unknown after a failure */
		memset(region_applied, 0x00, sizeof(region_applied));
		return rc;
	}
	memcpy(region_applied, region.country_code, WIFI_COUNTRY_CODE_LEN);
	return 0;
}
#endif /* CONFIG_KV_STORE_KEY_WIFI_REGION */

static void conn_config_invalid(void)
{
	if (conn_mgr_if_get_timeout(wifi_if) > CONN_MGR_IF_NO_TIMEOUT) {
		/* Cancel the timeout worker that was started */
		k_work_cancel_delayable(&conn_timeout);
		/* Notify stack of timeout */
		net_mgmt_event_notify(NET_EVENT_CONN_IF_TIMEOUT, wifi_if);
	}
}

static void conn_create_worker(struct k_work *work)
{
	KV_KEY_TYPE_VAR(KV_KEY_WIFI_SSID, WIFI_SSID_MAX_LEN) wifi_ssid;
	KV_KEY_TYPE_VAR(KV_KEY_WIFI_PSK, WIFI_PSK_MAX_LEN) wifi_psk;
	KV_KEY_TYPE_VAR(KV_KEY_WIFI_CHANNELS, 1) wifi_channels;
	struct wifi_connect_req_params params = {0};

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
	if (!wpa_ready) {
		/* WPA supplicant needs a few milliseconds to initialise after IF up */
		LOG_DBG("Delaying for WPA supplicant");
		if (work == NULL) {
			struct conn_mgr_conn_binding *const binding =
				conn_mgr_if_get_binding(wifi_if);
			k_timepoint_t end = sys_timepoint_calc(WPA_READY_CALLER_WAIT);

			/* Called from `conn_mgr_if_connect` context, block until ready */
			__ASSERT_NO_MSG(
				IS_ENABLED(CONFIG_CONN_MGR_WIFI_KV_STORE_CONNECT_CALLER_CONTEXT));

			/* Wait until WPA ready (binding must be unlocked to allow WPA callbacks) */
			conn_mgr_binding_unlock(binding);
			while (!wpa_ready && !sys_timepoint_expired(end)) {
				k_sleep(K_MSEC(5));
			}
			conn_mgr_binding_lock(binding);
			if (!wpa_ready) {
				/* Don't block the caller indefinitely, continue waiting on the
				 * workqueue instead.
				 */
				LOG_WRN("WPA supplicant not ready, deferring connection");
				k_work_reschedule(&conn_create, K_MSEC(5));
				return;
			}
		} else {
			k_work_reschedule(k_work_delayable_from_work(work), K_MSEC(5));
			return;
		}
	}
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT */

	/* This attempt uses the latest configuration, a pending change notification
	 * would only tear the new connection down again. Cancelled before reading the
	 * configuration so that later changes are still handled.
	 */
	k_work_cancel_delayable(&conn_config_changed);

	/* Load connection parameters */
	params.band = WIFI_FREQ_BAND_UNKNOWN;
	params.channel = WIFI_CHANNEL_ANY;
	if (kv_store_read(KV_KEY_WIFI_SSID, &wifi_ssid, sizeof(wifi_ssid)) <= 0) {
		LOG_WRN("No WiFi SSID");
		conn_config_invalid();
		return;
	}
#ifdef CONFIG_KV_STORE_KEY_WIFI_REGION
	if (region_apply() < 0) {
		/* Connecting with an unknown regulatory domain is not permitted */
		conn_config_invalid();
		return;
	}
#endif /* CONFIG_KV_STORE_KEY_WIFI_REGION */
	params.ssid = wifi_ssid.ssid.value;
	params.ssid_length = wifi_ssid.ssid.value_num - 1;
	if (kv_store_read(KV_KEY_WIFI_PSK, &wifi_psk, sizeof(wifi_psk)) <= 0) {
		/* Open network, management frame protection disabled */
		params.security = WIFI_SECURITY_TYPE_NONE;
		params.mfp = WIFI_MFP_DISABLE;
	} else if (IS_ENABLED(CONFIG_CONN_MGR_WIFI_KV_STORE_SAE)) {
		/* WPA3-SAE uses the passphrase directly, and mandates protected frames */
		params.security = WIFI_SECURITY_TYPE_SAE;
		params.sae_password = wifi_psk.psk.value;
		params.sae_password_length = wifi_psk.psk.value_num - 1;
		params.mfp = WIFI_MFP_REQUIRED;
	} else {
		params.security = WIFI_SECURITY_TYPE_PSK;
		params.psk = wifi_psk.psk.value;
		params.psk_length = wifi_psk.psk.value_num - 1;
#ifdef CONFIG_CONN_MGR_WIFI_KV_STORE_PRECOMPUTE_PBKDF2
		if (pbkdf2_cache_valid) {
			LOG_DBG("Using cached PBKDF2 key");
		} else {
			/* Pre-compute the PBKDF2 output for all future runs */
			LOG_DBG("Computing PBKDF2 key");
			if (pbkdf2_sha1(params.psk, params.ssid, params.ssid_length, 4096,
					pbkdf2_cache, sizeof(pbkdf2_cache)) == 0) {
				pbkdf2_cache_valid = true;
			} else {
				LOG_WRN("Failed to compute PBKDF2 key");
			}
		}
		if (pbkdf2_cache_valid) {
			params.psk = pbkdf2_cache;
			params.psk_length = sizeof(pbkdf2_cache);
			params.psk_is_pbkdf2 = true;
		}
#endif /* CONFIG_CONN_MGR_WIFI_KV_STORE_PRECOMPUTE_PBKDF2 */
	}
	params.band = WIFI_FREQ_BAND_UNKNOWN;
	params.channel = WIFI_CHANNEL_ANY;
	if (kv_store_read(KV_KEY_WIFI_CHANNELS, &wifi_channels, sizeof(wifi_channels)) ==
	    sizeof(wifi_channels)) {
		if (wifi_channels.band <= WIFI_FREQ_BAND_MAX) {
			params.band = wifi_channels.band;
		}
		params.channel = wifi_channels.channels[0];
	}

	if (IS_ENABLED(CONFIG_CONN_MGR_WIFI_KV_STORE_CACHE_LAST_FREQUENCY)) {
		/* Override band and channel with cached values from last connection */
		if (last_band <= WIFI_FREQ_BAND_MAX) {
			params.band = last_band;
		}
		if (last_channel < UINT_MAX) {
			params.channel = last_channel;
		}
	}

	/* Initiate connection */
	LOG_INF("Initiating connection to '%s'", params.ssid);
	(void)net_mgmt(NET_REQUEST_WIFI_CONNECT, wifi_if, &params,
		       sizeof(struct wifi_connect_req_params));
}

static void conn_timeout_worker(struct k_work *work)
{
	did_conn_timeout = true;
	manual_disconnect = true;
	LOG_INF("Connection attempt timed out");

	/* Reset cached band & channel information */
	last_band = WIFI_FREQ_BAND_UNKNOWN;
	last_channel = UINT_MAX;

	/* Cancel any pending connections */
	k_work_cancel_delayable(&conn_create);
	(void)net_mgmt(NET_REQUEST_WIFI_DISCONNECT, wifi_if, NULL, 0);

	/* Notify stack of timeout */
	net_mgmt_event_notify(NET_EVENT_CONN_IF_TIMEOUT, wifi_if);
}

static void conn_config_changed_worker(struct k_work *work)
{
	int timeout;

	/* If interface is not requested to be up, nothing to do */
	if (!net_if_is_admin_up(wifi_if)) {
		return;
	}

	/* If a connection is not currently requested, nothing to do */
	if (!connection_requested) {
		return;
	}

	/* Configuration changed, trigger a disconnect */
	manual_disconnect = true;
	(void)net_mgmt(NET_REQUEST_WIFI_DISCONNECT, wifi_if, NULL, 0);
	/* Reschedule connection */
	if (conn_mgr_if_get_flag(wifi_if, CONN_MGR_IF_PERSISTENT)) {
		/* Schedule reconnection attempt */
		k_work_schedule(&conn_create, K_SECONDS(1));
		/* Schedule the timeout if set */
		timeout = conn_mgr_if_get_timeout(wifi_if);
		if (timeout > CONN_MGR_IF_NO_TIMEOUT) {
			k_work_reschedule(&conn_timeout, K_SECONDS(timeout));
		}
	}
}

static void wifi_mgmt_event_handler(struct net_mgmt_event_callback *cb, uint64_t mgmt_event,
				    struct net_if *iface)
{
	bool persistent = conn_mgr_if_get_flag(wifi_if, CONN_MGR_IF_PERSISTENT);
	const struct wifi_status *status = cb->info;
	struct wifi_iface_status iface_status = {0};
	int timeout;
	int rc;

	if (iface != wifi_if) {
		return;
	}

	switch (mgmt_event) {
	case NET_EVENT_WIFI_CONNECT_RESULT:
		is_connected = status->conn_status == WIFI_STATUS_CONN_SUCCESS;
		if (status->conn_status == WIFI_STATUS_CONN_SUCCESS) {
			/* Cancel any pending work timeout */
			(void)k_work_cancel_delayable(&conn_timeout);
			manual_disconnect = false;
			/* Get the connection parameters */
			rc = net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface, &iface_status,
				      sizeof(struct wifi_iface_status));
			if (rc == 0) {
				last_band = iface_status.band;
				last_channel = iface_status.channel;
			} else {
				last_band = WIFI_FREQ_BAND_UNKNOWN;
				last_channel = UINT_MAX;
			}
			LOG_INF("Connection successful (Band %d, Channel %d)", iface_status.band,
				iface_status.channel);
		} else {
			last_band = WIFI_FREQ_BAND_UNKNOWN;
			last_channel = UINT_MAX;
			if (did_conn_timeout && !persistent) {
				/* Don't retry if the connection timed out and its not persistent */
				LOG_INF("Non-persistent connection timed-out");
			} else {
				/* Attempt to schedule the connection again */
				LOG_WRN("Connection failed, retrying (%d)", status->conn_status);
				k_work_schedule(&conn_create, K_SECONDS(1));
			}
		}
		break;
	case NET_EVENT_WIFI_DISCONNECT_RESULT:
		is_connected = false;
		if (!connection_requested) {
			/* Disconnected as a result of user request */
			LOG_INF("Connection released");
			return;
		}
		LOG_INF("Connection lost (%d)%s", status->disconn_reason,
			persistent ? ", retrying" : "");

		if (persistent) {
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
			/* WPA SUPP automatically attempts to reconnect.
			 * Unless we explicitly requested the disconnect.
			 */
			if (manual_disconnect) {
				k_work_schedule(&conn_create, K_SECONDS(1));
			}
#else
			/* Schedule reconnection attempt */
			k_work_schedule(&conn_create, K_SECONDS(1));
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT */
			/* Schedule the timeout if set */
			timeout = conn_mgr_if_get_timeout(wifi_if);
			if (timeout > CONN_MGR_IF_NO_TIMEOUT) {
				k_work_reschedule(&conn_timeout, K_SECONDS(timeout));
			}
		} else {
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
			/* Stop reconnection attempts (unless explicit disconnect already did) */
			if (!manual_disconnect) {
				(void)net_mgmt(NET_REQUEST_WIFI_DISCONNECT, wifi_if, NULL, 0);
			}
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT */
		}
		break;
	}
}

static bool wifi_mgmt_has_connection_config(struct conn_mgr_conn_binding *const binding)
{
	return kv_store_key_exists(KV_KEY_WIFI_SSID);
}

static int wifi_mgmt_connect(struct conn_mgr_conn_binding *const binding)
{
	int timeout;

	if (is_connected) {
		/* Already connected */
		return 0;
	}
	/* Get connection timeout information */
	timeout = conn_mgr_if_get_timeout(binding->iface);
	/* Connection is now requested */
	connection_requested = true;
	did_conn_timeout = false;
	if (IS_ENABLED(CONFIG_CONN_MGR_WIFI_KV_STORE_CACHE_LAST_FREQUENCY) &&
	    (timeout == CONN_MGR_IF_NO_TIMEOUT)) {
		/* Don't use cached information without a timeout, as there is no guarantee
		 * that the AP is still available on the same band/channel. Failing to overwrite
		 * the cache could result in the connection never succeeding despite the network
		 * being available. Furthermore, if there is no timeout on the connection, power
		 * usage is most likely not an issue.
		 */
		LOG_WRN("No connection timeout with cached band & channel");
		last_band = WIFI_FREQ_BAND_UNKNOWN;
		last_channel = UINT_MAX;
	}

	/* (Re)start the timeout if set. Started before the connection attempt so that
	 * `conn_create_worker` can cancel it when there is no configuration.
	 */
	if (timeout > CONN_MGR_IF_NO_TIMEOUT) {
		k_work_reschedule(&conn_timeout, K_SECONDS(timeout));
	}

	if (IS_ENABLED(CONFIG_CONN_MGR_WIFI_KV_STORE_CONNECT_CALLER_CONTEXT)) {
		/* Run the connect call directly */
		conn_create_worker(NULL);
	} else {
		/* Schedule the connection */
		k_work_schedule(&conn_create, K_NO_WAIT);
	}

	/* Return immediately, function is required to be non-blocking */
	return 0;
}

static void conn_terminate_worker(struct k_work *work)
{
	manual_disconnect = true;
	(void)net_mgmt(NET_REQUEST_WIFI_DISCONNECT, wifi_if, NULL, 0);
}

static int wifi_mgmt_disconnect(struct conn_mgr_conn_binding *const binding)
{
	/* Connection no longer requested */
	connection_requested = false;
	/* Cancel any pending connection work and timeout */
	k_work_cancel_delayable(&conn_create);
	k_work_cancel_delayable(&conn_timeout);
	/* Disconnect from the system workqueue */
	k_work_submit(&conn_terminate);
	/* Return immediately, function is required to be non-blocking */
	return 0;
}

static void kv_value_changed(uint16_t key, const void *data, size_t data_len, void *user_ctx)
{
	ARG_UNUSED(data);
	ARG_UNUSED(data_len);
	ARG_UNUSED(user_ctx);

	switch (key) {
	case KV_KEY_WIFI_SSID:
	case KV_KEY_WIFI_PSK:
#ifdef CONFIG_CONN_MGR_WIFI_KV_STORE_PRECOMPUTE_PBKDF2
		/* SSID or PSK changed, cached PBKDF2 output is invalid */
		pbkdf2_cache_valid = false;
#endif /* CONFIG_CONN_MGR_WIFI_KV_STORE_PRECOMPUTE_PBKDF2 */
		__fallthrough;
	case KV_KEY_WIFI_CHANNELS:
#ifdef CONFIG_KV_STORE_KEY_WIFI_REGION
	case KV_KEY_WIFI_REGION:
#endif /* CONFIG_KV_STORE_KEY_WIFI_REGION */
		LOG_INF("Configuration changed (%d %s)", key, data ? "updated" : "deleted");
		/* Reset cached band/channel info */
		last_band = WIFI_FREQ_BAND_UNKNOWN;
		last_channel = UINT_MAX;
		k_work_reschedule(&conn_config_changed, K_MSEC(100));
	}
}

#ifdef CONFIG_KV_STORE_KEY_WIFI_MAC
static void mac_store_worker(struct k_work *work)
{
	struct net_linkaddr *link_addr = net_if_get_link_addr(wifi_if);
	KV_KEY_TYPE(KV_KEY_WIFI_MAC) mac;

	if (link_addr->len != sizeof(mac.mac)) {
		/* Link address not yet populated by the driver */
		return;
	}
	memcpy(mac.mac, link_addr->addr, sizeof(mac.mac));
	(void)KV_STORE_WRITE(KV_KEY_WIFI_MAC, &mac);
}

static void iface_mgmt_event_handler(struct net_mgmt_event_callback *cb, uint64_t mgmt_event,
				     struct net_if *iface)
{
	if ((iface != wifi_if) || (mgmt_event != NET_EVENT_IF_UP)) {
		return;
	}
	/* Some drivers only populate the link address when the interface is brought up.
	 * KV store writes can be stack intensive, run from the system workqueue.
	 */
	k_work_submit(&mac_store);
}
#endif /* CONFIG_KV_STORE_KEY_WIFI_MAC */

#ifdef CONFIG_NET_DHCPV4
static void ipv4_mgmt_event_handler(struct net_mgmt_event_callback *cb, uint64_t mgmt_event,
				    struct net_if *iface)
{
	const struct net_if_dhcpv4 *dhcpv4 = cb->info;
	char addr[NET_IPV4_ADDR_LEN];
	char server[NET_IPV4_ADDR_LEN];

	if ((iface != wifi_if) || (mgmt_event != NET_EVENT_IPV4_DHCP_BOUND)) {
		return;
	}

	(void)net_addr_ntop(NET_AF_INET, &dhcpv4->requested_ip, addr, sizeof(addr));
	(void)net_addr_ntop(NET_AF_INET, &dhcpv4->server_id, server, sizeof(server));
	LOG_INF("IP address %s from %s (lease %u s)", addr, server, dhcpv4->lease_time);
}
#endif /* CONFIG_NET_DHCPV4 */

static void wifi_mgmt_init(struct conn_mgr_conn_binding *const binding)
{
	static struct kv_store_cb kv_cb = {
		.value_changed = kv_value_changed,
	};

	last_band = WIFI_FREQ_BAND_UNKNOWN;
	last_channel = UINT_MAX;
	wifi_if = binding->iface;
	kv_cb.user_ctx = wifi_if;

	kv_store_register_callback(&kv_cb);

	net_mgmt_init_event_callback(&wifi_mgmt_cb, wifi_mgmt_event_handler, WIFI_MGMT_EVENTS);
	net_mgmt_add_event_callback(&wifi_mgmt_cb);
#ifdef CONFIG_KV_STORE_KEY_WIFI_MAC
	/* Store the MAC address now and whenever the interface comes up. This function runs
	 * on the connection manager thread, which has minimal stack, so defer the KV write.
	 */
	k_work_init(&mac_store, mac_store_worker);
	net_mgmt_init_event_callback(&iface_mgmt_cb, iface_mgmt_event_handler, NET_EVENT_IF_UP);
	net_mgmt_add_event_callback(&iface_mgmt_cb);
	k_work_submit(&mac_store);
#endif /* CONFIG_KV_STORE_KEY_WIFI_MAC */
#ifdef CONFIG_NET_DHCPV4
	/* Log the IP address assigned by the network */
	net_mgmt_init_event_callback(&ipv4_mgmt_cb, ipv4_mgmt_event_handler,
				     NET_EVENT_IPV4_DHCP_BOUND);
	net_mgmt_add_event_callback(&ipv4_mgmt_cb);
#endif /* CONFIG_NET_DHCPV4 */

	k_work_init_delayable(&conn_create, conn_create_worker);
	k_work_init_delayable(&conn_timeout, conn_timeout_worker);
	k_work_init_delayable(&conn_config_changed, conn_config_changed_worker);
	k_work_init(&conn_terminate, conn_terminate_worker);

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
	net_mgmt_init_event_callback(&wpa_supp_cb, wpa_supp_event_handler,
				     NET_EVENT_SUPPLICANT_READY | NET_EVENT_SUPPLICANT_NOT_READY |
					     NET_EVENT_SUPPLICANT_IFACE_ADDED |
					     NET_EVENT_SUPPLICANT_IFACE_REMOVING);
	net_mgmt_add_event_callback(&wpa_supp_cb);
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT */

	/* Optional binding flags */
	conn_mgr_binding_set_flag(binding, CONN_MGR_IF_PERSISTENT,
				  IS_ENABLED(CONFIG_CONN_MGR_WIFI_KV_STORE_PERSISTENT));
	conn_mgr_binding_set_flag(binding, CONN_MGR_IF_NO_AUTO_CONNECT,
				  !IS_ENABLED(CONFIG_CONN_MGR_WIFI_KV_STORE_AUTO_CONNECT));
}

static struct conn_mgr_conn_api l2_wifi_conn_api = {
	.has_connection_config = wifi_mgmt_has_connection_config,
	.connect = wifi_mgmt_connect,
	.disconnect = wifi_mgmt_disconnect,
	.init = wifi_mgmt_init,
};

CONN_MGR_CONN_DEFINE(CONNECTIVITY_WIFI_MGMT, &l2_wifi_conn_api);
