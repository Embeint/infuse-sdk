/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 *
 * KV store WiFi connection manager against a real WPA supplicant and hostapd,
 * connected through the Zephyr hwsim virtual radio medium.
 */

#include <string.h>

#include <zephyr/ztest.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/conn_mgr_connectivity.h>

#include <supp_events.h>

#include <infuse/fs/kv_store.h>
#include <infuse/fs/kv_types.h>

#define TEST_SSID     "InfuseHwsim"
#define TEST_PSK      "InfusePass123"
#define TEST_PSK_ALT  "InfusePass456"
#define TEST_CHANNEL  6
/* Supplicant scans, authentication and real crypto all take time */
#define CONNECT_LIMIT K_SECONDS(30)

static struct net_if *iface_sta;
static struct net_if *iface_ap;

static struct net_mgmt_event_callback sta_cb;
static K_SEM_DEFINE(sta_connected, 0, K_SEM_MAX_LIMIT);
static K_SEM_DEFINE(sta_disconnected, 0, K_SEM_MAX_LIMIT);
static atomic_t connect_failures;

static struct net_mgmt_event_callback ap_cb;
static K_SEM_DEFINE(ap_result, 0, 1);
static int ap_status;

static struct net_mgmt_event_callback supp_cb;
static K_SEM_DEFINE(supp_ready, 0, K_SEM_MAX_LIMIT);

static void supp_event_handler(struct net_mgmt_event_callback *cb, uint64_t event,
			       struct net_if *iface)
{
	k_sem_give(&supp_ready);
}

static int supp_event_register(void)
{
	/* Registered before the supplicant thread starts so no event is missed */
	net_mgmt_init_event_callback(&supp_cb, supp_event_handler,
				     NET_EVENT_SUPPLICANT_IFACE_ADDED);
	net_mgmt_add_event_callback(&supp_cb);
	return 0;
}

SYS_INIT(supp_event_register, APPLICATION, 0);

static void sta_event_handler(struct net_mgmt_event_callback *cb, uint64_t event,
			      struct net_if *iface)
{
	const struct wifi_status *status = cb->info;

	if (iface != iface_sta) {
		return;
	}
	if (event == NET_EVENT_WIFI_CONNECT_RESULT) {
		if (status->conn_status == WIFI_STATUS_CONN_SUCCESS) {
			k_sem_give(&sta_connected);
		} else {
			atomic_inc(&connect_failures);
		}
	} else if (event == NET_EVENT_WIFI_DISCONNECT_RESULT) {
		k_sem_give(&sta_disconnected);
	}
}

static void ap_event_handler(struct net_mgmt_event_callback *cb, uint64_t event,
			     struct net_if *iface)
{
	const struct wifi_status *status = cb->info;

	if (iface != iface_ap) {
		return;
	}
	ap_status = status->status;
	k_sem_give(&ap_result);
}

static void ap_start(const char *psk, uint8_t channel)
{
	struct wifi_connect_req_params params = {
		.ssid = (const uint8_t *)TEST_SSID,
		.ssid_length = strlen(TEST_SSID),
		.psk = (const uint8_t *)psk,
		.psk_length = strlen(psk),
		.channel = channel,
		.security = WIFI_SECURITY_TYPE_PSK,
		.band = WIFI_FREQ_BAND_2_4_GHZ,
		.mfp = WIFI_MFP_OPTIONAL,
	};

	k_sem_reset(&ap_result);
	zassert_equal(0, net_mgmt(NET_REQUEST_WIFI_AP_ENABLE, iface_ap, &params, sizeof(params)));
	zassert_equal(0, k_sem_take(&ap_result, K_SECONDS(5)), "AP enable result missing");
	zassert_equal(WIFI_STATUS_AP_SUCCESS, ap_status);
}

static void ap_stop(void)
{
	k_sem_reset(&ap_result);
	if (net_mgmt(NET_REQUEST_WIFI_AP_DISABLE, iface_ap, NULL, 0) == 0) {
		(void)k_sem_take(&ap_result, K_SECONDS(5));
	}
}

static void kv_configure(const char *psk)
{
	KV_STRING_CONST(ssid, TEST_SSID);
	KV_KEY_TYPE_VAR(KV_KEY_WIFI_PSK, WIFI_PSK_MAX_LEN) kv_psk;
	size_t psk_len = strlen(psk) + 1;
	size_t kv_psk_len = sizeof(kv_psk.psk.value_num) + psk_len;

	kv_psk.psk.value_num = psk_len;
	memcpy(kv_psk.psk.value, psk, psk_len);

	int rc;

	/* 0 is returned when the stored value already matches */
	rc = kv_store_write(KV_KEY_WIFI_SSID, &ssid, sizeof(ssid));
	zassert_true((rc == 0) || (rc == sizeof(ssid)), "SSID write failed (%d)", rc);
	rc = kv_store_write(KV_KEY_WIFI_PSK, &kv_psk, kv_psk_len);
	zassert_true((rc == 0) || (rc == kv_psk_len), "PSK write failed (%d)", rc);
}

static bool sta_wait_dormant(void)
{
	/* The supplicant deauthorizes the port just after reporting the disconnect */
	for (int i = 0; i < 100; i++) {
		if (net_if_is_dormant(iface_sta)) {
			return true;
		}
		k_sleep(K_MSEC(10));
	}
	return false;
}

static void sta_request_connection(void)
{
	/* hwsim interfaces are brought up by the stack at boot */
	if (!net_if_is_admin_up(iface_sta)) {
		zassert_equal(0, net_if_up(iface_sta));
	}
	zassert_equal(0, conn_mgr_if_connect(iface_sta));
}

static void sta_wait_connected(void)
{
	struct wifi_iface_status status = {0};

	zassert_equal(0, k_sem_take(&sta_connected, CONNECT_LIMIT), "STA did not connect");
	zassert_false(net_if_is_dormant(iface_sta));

	zassert_equal(0,
		      net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface_sta, &status, sizeof(status)));
	zassert_equal(WIFI_STATE_COMPLETED, status.state);
	zassert_equal(strlen(TEST_SSID), status.ssid_len);
	zassert_mem_equal(TEST_SSID, status.ssid, status.ssid_len);
	zassert_equal(WIFI_SECURITY_TYPE_PSK, status.security);
}

ZTEST(wifi_kv_store_hwsim, test_connect_wpa2)
{
	ap_start(TEST_PSK, TEST_CHANNEL);
	kv_configure(TEST_PSK);

	sta_request_connection();
	sta_wait_connected();
	zassert_equal(0, atomic_get(&connect_failures));

	/* Connection is stable, no stale connection attempts disturb it */
	zassert_equal(-EAGAIN, k_sem_take(&sta_disconnected, K_SECONDS(3)));
	zassert_false(net_if_is_dormant(iface_sta));
	zassert_equal(0, atomic_get(&connect_failures));
}

ZTEST(wifi_kv_store_hwsim, test_connect_wrong_psk)
{
	ap_start(TEST_PSK, TEST_CHANNEL);
	kv_configure(TEST_PSK_ALT);

	/* The 4-way handshake can never complete */
	sta_request_connection();
	zassert_equal(-EAGAIN, k_sem_take(&sta_connected, K_SECONDS(20)));
	zassert_true(sta_wait_dormant());
}

ZTEST(wifi_kv_store_hwsim, test_psk_change_reconnects)
{
	conn_mgr_if_set_flag(iface_sta, CONN_MGR_IF_PERSISTENT, true);

	ap_start(TEST_PSK, TEST_CHANNEL);
	kv_configure(TEST_PSK);
	sta_request_connection();
	sta_wait_connected();

	/* Network credentials rotated */
	ap_stop();
	zassert_equal(0, k_sem_take(&sta_disconnected, K_SECONDS(10)));
	ap_start(TEST_PSK_ALT, TEST_CHANNEL);

	/* New PSK must invalidate any cached PBKDF2 key and reconnect */
	kv_configure(TEST_PSK_ALT);
	sta_wait_connected();
}

ZTEST(wifi_kv_store_hwsim, test_ap_loss_persistent)
{
	conn_mgr_if_set_flag(iface_sta, CONN_MGR_IF_PERSISTENT, true);

	ap_start(TEST_PSK, TEST_CHANNEL);
	kv_configure(TEST_PSK);
	sta_request_connection();
	sta_wait_connected();

	/* Network goes away */
	ap_stop();
	zassert_equal(0, k_sem_take(&sta_disconnected, K_SECONDS(10)));
	zassert_true(sta_wait_dormant());

	/* Network returns, connection is restored without intervention */
	k_sleep(K_SECONDS(2));
	ap_start(TEST_PSK, TEST_CHANNEL);
	sta_wait_connected();
}

ZTEST(wifi_kv_store_hwsim, test_ap_loss_not_persistent)
{
	ap_start(TEST_PSK, TEST_CHANNEL);
	kv_configure(TEST_PSK);
	sta_request_connection();
	sta_wait_connected();

	/* Network goes away */
	ap_stop();
	zassert_equal(0, k_sem_take(&sta_disconnected, K_SECONDS(10)));

	/* Network returns, supplicant must not have been left reconnecting */
	k_sleep(K_SECONDS(2));
	ap_start(TEST_PSK, TEST_CHANNEL);
	zassert_equal(-EAGAIN, k_sem_take(&sta_connected, K_SECONDS(15)));
	zassert_true(sta_wait_dormant());
}

static void *suite_setup(void)
{
	STRUCT_SECTION_FOREACH(net_if, iface) {
		if (!net_if_is_wifi(iface)) {
			continue;
		}
		if (conn_mgr_if_is_bound(iface)) {
			iface_sta = iface;
		} else {
			iface_ap = iface;
		}
	}
	zassert_not_null(iface_sta, "No connection manager bound interface");
	zassert_not_null(iface_ap, "No access point interface");

	/* Until the supplicant manages both radios, requests bypass hostapd.
	 * NET_EVENT_SUPPLICANT_READY is only raised for the first interface.
	 */
	for (int i = 0; i < 2; i++) {
		zassert_equal(0, k_sem_take(&supp_ready, K_SECONDS(10)), "Supplicant not ready");
	}

	net_mgmt_init_event_callback(&sta_cb, sta_event_handler,
				     NET_EVENT_WIFI_CONNECT_RESULT |
					     NET_EVENT_WIFI_DISCONNECT_RESULT);
	net_mgmt_add_event_callback(&sta_cb);
	net_mgmt_init_event_callback(&ap_cb, ap_event_handler,
				     NET_EVENT_WIFI_AP_ENABLE_RESULT |
					     NET_EVENT_WIFI_AP_DISABLE_RESULT);
	net_mgmt_add_event_callback(&ap_cb);
	return NULL;
}

static void test_before(void *fixture)
{
	conn_mgr_if_set_flag(iface_sta, CONN_MGR_IF_NO_AUTO_CONNECT, true);
	conn_mgr_if_set_flag(iface_sta, CONN_MGR_IF_PERSISTENT, false);
	conn_mgr_if_set_timeout(iface_sta, CONN_MGR_IF_NO_TIMEOUT);
	kv_store_delete(KV_KEY_WIFI_SSID);
	kv_store_delete(KV_KEY_WIFI_PSK);
	k_sem_reset(&sta_connected);
	k_sem_reset(&sta_disconnected);
	atomic_set(&connect_failures, 0);
}

static void test_after(void *fixture)
{
	(void)conn_mgr_if_disconnect(iface_sta);
	ap_stop();
	/* Let the supplicant settle before the next test reconfigures it */
	k_sleep(K_SECONDS(2));
	zassert_true(sta_wait_dormant(), "STA still operational");
}

ZTEST_SUITE(wifi_kv_store_hwsim, NULL, suite_setup, test_before, test_after, NULL);
