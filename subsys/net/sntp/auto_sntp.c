/**
 * @file
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>

#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/sntp.h>
#include <zephyr/net/socket_service.h>

#include <infuse/net/dns.h>
#include <infuse/time/epoch.h>
#include <infuse/fs/kv_store.h>
#include <infuse/fs/kv_types.h>

#define SNTP_PORT   CONFIG_SNTP_AUTO_SERVER_PORT
/* Prefer IPv4 servers, unless IPv4 is not enabled */
#define SNTP_FAMILY (IS_ENABLED(CONFIG_NET_IPV4) ? NET_AF_INET : NET_AF_INET6)

/* Retry period doubles on each failure until it is at least the maximum */
#define SNTP_RETRY_BACKOFF_MAX_MS (60 * MSEC_PER_SEC)

enum sntp_query_state {
	/* No query running */
	QUERY_IDLE,
	/* Query is being set up (KV store, DNS, socket) */
	QUERY_SETUP,
	/* Request sent, waiting for response or timeout */
	QUERY_SENT,
	/* Response received, being processed */
	QUERY_READING,
};

static void sntp_service_handler(struct net_socket_service_event *sev);

static struct kv_store_cb sntp_kv_cb;
static struct net_mgmt_event_callback l4_callback;
static struct k_work_delayable sntp_worker;
static struct k_work_delayable sntp_timeout;
static struct net_sockaddr sntp_addr_cached;
static net_socklen_t sntp_addrlen_cached;
static struct sntp_ctx sntp_context;
static uint8_t sntp_failures;
static atomic_t query_state = ATOMIC_INIT(QUERY_IDLE);

#ifdef CONFIG_SNTP_AUTO_IMMEDIATELY
static struct epoch_time_cb time_callback;
#endif /* CONFIG_SNTP_AUTO_IMMEDIATELY */

#ifdef CONFIG_SNTP_AUTO_SYNC_POINTS
static bool l4_connected;
#endif /* CONFIG_SNTP_AUTO_SYNC_POINTS */

NET_SOCKET_SERVICE_SYNC_DEFINE_STATIC(service_auto_sntp, sntp_service_handler, 1);

LOG_MODULE_REGISTER(sntp_auto, CONFIG_SNTP_AUTO_LOG_LEVEL);

static uint32_t sntp_retry_delay_ms(void)
{
	uint32_t delay = CONFIG_SNTP_AUTO_RETRY_PERIOD_MS;

	/* Double the retry period for each consecutive failure after the first */
	for (int i = 1; (i < sntp_failures) && (delay < SNTP_RETRY_BACKOFF_MAX_MS); i++) {
		delay *= 2;
	}
	return delay;
}

/* Age of a time reference that can delay the next SNTP query, UINT32_MAX if there is none */
static uint32_t sntp_reference_age(void)
{
	enum epoch_time_source source = epoch_time_get_source();

	/* A reference recovered across a reboot assumes the reboot took no time, which is
	 * wrong by the reboot duration (several seconds when MCUboot swaps an image).
	 * Coarse sources are not a reason to avoid SNTP either.
	 */
	if (!epoch_time_precise_source(source) || (source & TIME_SOURCE_RECOVERED)) {
		return UINT32_MAX;
	}
	return epoch_time_reference_age();
}

static void sntp_error_handle(void)
{
	uint32_t delay;

	if (++sntp_failures < CONFIG_SNTP_AUTO_RETRY_LIMIT) {
		/* Failed to perform SNTP update, retry after the backoff period */
		delay = sntp_retry_delay_ms();
		LOG_INF("Retrying SNTP query in %u ms", delay);
		k_work_reschedule(&sntp_worker, K_MSEC(delay));
		return;
	}

	LOG_INF("Giving up SNTP queries after %d failures", CONFIG_SNTP_AUTO_RETRY_LIMIT);
	sntp_failures = 0;
#ifdef CONFIG_SNTP_AUTO_IMMEDIATELY
	/* Try again once the resync period has elapsed */
	k_work_reschedule(&sntp_worker, K_SECONDS(CONFIG_SNTP_AUTO_RESYNC_AGE));
#endif  /* CONFIG_SNTP_AUTO_IMMEDIATELY */
	/* For CONFIG_SNTP_AUTO_SYNC_POINTS, wait for the next sync point */
}

static void sntp_query_abort(void)
{
	/* Only a sent request owns the socket and the timeout. Queries still being set up
	 * run to completion, and fail or time out on their own.
	 */
	if (atomic_cas(&query_state, QUERY_SENT, QUERY_IDLE)) {
		LOG_DBG("Aborting SNTP query");
		k_work_cancel_delayable(&sntp_timeout);
		sntp_close_async(&service_auto_sntp);
	}
}

static void l4_event_handler(struct net_mgmt_event_callback *cb, uint64_t event,
			     struct net_if *iface)
{
#ifdef CONFIG_SNTP_AUTO_SYNC_POINTS
	if (event == NET_EVENT_L4_CONNECTED) {
		l4_connected = true;
	} else if (event == NET_EVENT_L4_DISCONNECTED) {
		k_work_cancel_delayable(&sntp_worker);
		l4_connected = false;
		sntp_query_abort();
	}
#endif /* CONFIG_SNTP_AUTO_SYNC_POINTS */
#ifdef CONFIG_SNTP_AUTO_IMMEDIATELY
	k_timeout_t delay = K_NO_WAIT;
	uint32_t sync_age;

	if (event == NET_EVENT_L4_CONNECTED) {
		sync_age = sntp_reference_age();
		if (sync_age < CONFIG_SNTP_AUTO_RESYNC_AGE) {
			delay = K_SECONDS(CONFIG_SNTP_AUTO_RESYNC_AGE - sync_age);
		}
		sntp_failures = 0;
		k_work_reschedule(&sntp_worker, delay);
	} else if (event == NET_EVENT_L4_DISCONNECTED) {
		k_work_cancel_delayable(&sntp_worker);
		sntp_query_abort();
	}
#endif /* CONFIG_SNTP_AUTO_IMMEDIATELY */
}

static void sntp_service_handler(struct net_socket_service_event *sev)
{
	struct sntp_time s_time;
	k_ticks_t ticks = k_uptime_ticks();
	int rc;

	/* Claim the query, unless it has already timed out or been aborted */
	if (!atomic_cas(&query_state, QUERY_SENT, QUERY_READING)) {
		return;
	}

	/* Cancel timeout */
	k_work_cancel_delayable(&sntp_timeout);

	/* Read the response from the socket */
	rc = sntp_read_async(sev, &s_time);
	sntp_close_async(&service_auto_sntp);
	atomic_set(&query_state, QUERY_IDLE);
	if (rc != 0) {
		LOG_WRN("Read failure (%d)", rc);
		sntp_addrlen_cached = 0;
		sntp_error_handle();
		return;
	}

	sntp_failures = 0;
#ifdef CONFIG_SNTP_AUTO_IMMEDIATELY
	/* Reschedule worker */
	k_work_reschedule(&sntp_worker, K_SECONDS(CONFIG_SNTP_AUTO_RESYNC_AGE));
#endif /* CONFIG_SNTP_AUTO_IMMEDIATELY */

	LOG_INF("Unix time: %llu (delay %d us)", s_time.seconds, s_time.rsp_delay_us);

	/* Update reference instant */
	struct timeutil_sync_instant sync_point = {
		.local = ticks - k_us_to_ticks_near32(s_time.rsp_delay_us),
		/* SNTP seconds fraction is [0, UINT32_MAX] */
		.ref = epoch_time_from_unix(s_time.seconds, s_time.fraction >> 16),
	};
	rc = epoch_time_set_reference(TIME_SOURCE_NTP, &sync_point);
	if (rc < 0) {
		LOG_ERR("Failed to set reference (%d)", rc);
	}
}

static void sntp_timeout_work(struct k_work *work)
{
	/* Claim the query, unless the response has already arrived or it was aborted */
	if (!atomic_cas(&query_state, QUERY_SENT, QUERY_IDLE)) {
		return;
	}

	LOG_WRN("SNTP query timeout");
	sntp_close_async(&service_auto_sntp);

	/* Re-query the DNS */
	sntp_addrlen_cached = 0;

	sntp_error_handle();
}

/* Called in QUERY_SETUP, always leaves QUERY_SENT on success or QUERY_IDLE on failure */
static int sntp_start_async_query(struct net_sockaddr *addr, net_socklen_t addrlen)
{
	int rc;

	rc = sntp_init_async(&sntp_context, addr, addrlen, &service_auto_sntp);
	if (rc < 0) {
		LOG_ERR("Failed to init ctx (%d)", rc);
		atomic_set(&query_state, QUERY_IDLE);
		return rc;
	}

	/* Timeout is started before sending so that it can't outlive a fast response */
	k_work_reschedule(&sntp_timeout, K_MSEC(CONFIG_SNTP_AUTO_QUERY_TIMEOUT_MS));
	atomic_set(&query_state, QUERY_SENT);

	LOG_INF("Sending request...");
	rc = sntp_send_async(&sntp_context);
	if (rc == 0) {
		return 0;
	}

	LOG_ERR("Failed to send request (%d)", rc);
	if (atomic_cas(&query_state, QUERY_SENT, QUERY_IDLE)) {
		k_work_cancel_delayable(&sntp_timeout);
		sntp_close_async(&service_auto_sntp);
	}
	return rc;
}

#ifdef CONFIG_INFUSE_DNS_ASYNC

/* DNS query is running and no result has been used yet */
static bool dns_waiting;

static void async_dns_cb(int result, struct net_sockaddr *addr, net_socklen_t addrlen,
			 struct infuse_async_dns_context *ctx)
{
	struct net_sockaddr_in *saddr_in;

	/* Only the first result is used, ignore everything after it */
	if (!dns_waiting) {
		return;
	}
	dns_waiting = false;

	if (result != INFUSE_ASYNC_DNS_RESULT) {
		if (result == INFUSE_ASYNC_DNS_COMPLETE) {
			LOG_ERR("SNTP DNS query returned no results");
		} else {
			LOG_ERR("SNTP DNS query failed (%d)", result);
		}
		atomic_set(&query_state, QUERY_IDLE);
		sntp_error_handle();
		return;
	}

	/* Async DNS doesn't populate the port */
	BUILD_ASSERT(offsetof(struct net_sockaddr_in, sin_port) ==
		     offsetof(struct net_sockaddr_in6, sin6_port));
	saddr_in = (struct net_sockaddr_in *)addr;
	saddr_in->sin_port = htons(SNTP_PORT);

	/* Cache the address for future runs */
	memcpy(&sntp_addr_cached, addr, sizeof(*addr));
	sntp_addrlen_cached = addrlen;

	/* Start the async SNTP query */
	if (sntp_start_async_query(&sntp_addr_cached, sntp_addrlen_cached) < 0) {
		sntp_error_handle();
	}
}

#endif /* CONFIG_INFUSE_DNS_ASYNC */

static void sntp_work(struct k_work *work)
{
	KV_STRING_CONST(ntp_default, CONFIG_SNTP_AUTO_DEFAULT_SERVER);
	KV_KEY_TYPE_VAR(KV_KEY_NTP_SERVER_URL, 64) ntp_server;
	int rc;

	/* Only one query at a time */
	if (!atomic_cas(&query_state, QUERY_IDLE, QUERY_SETUP)) {
		LOG_DBG("SNTP query already running");
		return;
	}

	if (sntp_addrlen_cached > 0) {
		/* We still have a valid cached SNTP server address */
		LOG_INF("Using cached SNTP address");
		rc = sntp_start_async_query(&sntp_addr_cached, sntp_addrlen_cached);
		if (rc < 0) {
			/* Failed to start the query, re-query the DNS on the retry */
			sntp_addrlen_cached = 0;
			sntp_error_handle();
		}
		return;
	}

	/* Pull NTP server address from KV store */
	rc = KV_STORE_READ_FALLBACK(KV_KEY_NTP_SERVER_URL, &ntp_server, &ntp_default);
	if (rc < 0) {
		/* Something very bad has happened, try to recover for next run */
		LOG_ERR("Failed to read NTP server url (%d)", rc);
		(void)kv_store_delete(KV_KEY_NTP_SERVER_URL);
		goto error;
	}

#ifdef CONFIG_INFUSE_DNS_ASYNC
	static struct infuse_async_dns_context sntp_dns_ctx = {
		.cb = async_dns_cb,
	};

	/* Results can be delivered before infuse_async_dns returns */
	dns_waiting = true;
	rc = infuse_async_dns(ntp_server.url.value, SNTP_FAMILY, &sntp_dns_ctx, 10000);
	if (rc < 0) {
		LOG_ERR("DNS failed to start query for %s (%d)", ntp_server.url.value, rc);
		if (dns_waiting) {
			dns_waiting = false;
			goto error;
		}
	}
	return;
#else
	/* Get IP address from DNS */
	rc = infuse_sync_dns(ntp_server.url.value, SNTP_PORT, SNTP_FAMILY, NET_SOCK_DGRAM,
			     &sntp_addr_cached, &sntp_addrlen_cached);
	if (rc < 0) {
		LOG_ERR("DNS query failed for %s (%d)", ntp_server.url.value, rc);
		sntp_addrlen_cached = 0;
		goto error;
	}

	/* Start the async SNTP query */
	if (sntp_start_async_query(&sntp_addr_cached, sntp_addrlen_cached) < 0) {
		sntp_error_handle();
	}
	return;
#endif /* CONFIG_INFUSE_DNS_ASYNC */

error:
	atomic_set(&query_state, QUERY_IDLE);
	sntp_error_handle();
}

static void kv_value_changed(uint16_t key, const void *data, size_t data_len, void *user_ctx)
{
	if (key == KV_KEY_NTP_SERVER_URL) {
		LOG_DBG("NTP server changed");
		/* Reset cache knowledge */
		sntp_addrlen_cached = 0;
	}
}

#ifdef CONFIG_SNTP_AUTO_SYNC_POINTS

void sntp_auto_sync_point(void)
{
	uint32_t sync_age;

	if (!l4_connected) {
		/* No network connectivity */
		return;
	}

	if ((atomic_get(&query_state) != QUERY_IDLE) || k_work_delayable_is_pending(&sntp_worker)) {
		/* SNTP query already running */
		LOG_DBG("SNTP query already running");
		return;
	}

	sync_age = sntp_reference_age();
	if (sync_age < CONFIG_SNTP_AUTO_RESYNC_AGE) {
		/* SNTP not yet required */
		return;
	}

	/* Schedule the SNTP query */
	sntp_failures = 0;
	k_work_reschedule(&sntp_worker, K_NO_WAIT);
}

#endif /* CONFIG_SNTP_AUTO_SYNC_POINTS */

#ifdef CONFIG_SNTP_AUTO_IMMEDIATELY

static void reference_time_updated(enum epoch_time_source source, struct timeutil_sync_instant old,
				   struct timeutil_sync_instant new, void *user_ctx)
{
	struct k_work_delayable *worker = user_ctx;

	ARG_UNUSED(old);
	ARG_UNUSED(new);

	if (!epoch_time_precise_source(source) || (source & TIME_SOURCE_RECOVERED)) {
		/* SNTP is a precise source, don't reschedule because of a coarse or recovered
		 * reference
		 */
		return;
	}

	/* Reschedule time sync */
	if (k_work_delayable_is_pending(worker)) {
		k_work_reschedule(worker, K_SECONDS(CONFIG_SNTP_AUTO_RESYNC_AGE));
	}
}

#endif /* CONFIG_SNTP_AUTO_IMMEDIATELY */

int sntp_auto_init(void)
{
	k_work_init_delayable(&sntp_worker, sntp_work);
	k_work_init_delayable(&sntp_timeout, sntp_timeout_work);

	/* Register for callbacks on KV changes */
	sntp_kv_cb.value_changed = kv_value_changed;
	kv_store_register_callback(&sntp_kv_cb);

#ifdef CONFIG_SNTP_AUTO_IMMEDIATELY
	/* Register for callbacks on time updates */
	time_callback.reference_time_updated = reference_time_updated;
	time_callback.user_ctx = &sntp_worker;
	epoch_time_register_callback(&time_callback);
#endif /* CONFIG_SNTP_AUTO_IMMEDIATELY */

	/* Register for callbacks on network connectivity */
	net_mgmt_init_event_callback(&l4_callback, l4_event_handler,
				     NET_EVENT_L4_CONNECTED | NET_EVENT_L4_DISCONNECTED);
	net_mgmt_add_event_callback(&l4_callback);

	return 0;
}

SYS_INIT(sntp_auto_init, POST_KERNEL, 0);
