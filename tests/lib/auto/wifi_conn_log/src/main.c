/*
 * Copyright (c) 2026 Embeint Holdings Pty Ltd
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/ztest.h>

#include <infuse/auto/wifi_conn_log.h>
#include <infuse/data_logger/high_level/tdf.h>
#include <infuse/epacket/interface/epacket_dummy.h>
#include <infuse/tdf/definitions.h>
#include <infuse/tdf/tdf.h>
#include <infuse/types.h>

static void expect_failure(const struct wifi_status *status, bool expect_detail)
{
	struct k_fifo *sent_queue = epacket_dummmy_transmit_fifo_get();
	struct tdf_buffer_state state;
	struct tdf_parsed parsed;
	struct net_buf *buf;

	wifi_mgmt_raise_connect_result_status_event(net_if_get_default(), status);
	buf = k_fifo_get(sent_queue, K_SECONDS(1));
	zassert_not_null(buf);

	const struct epacket_dummy_frame *frame = (const void *)buf->data;

	zassert_equal(INFUSE_TDF, frame->type);
	tdf_parse_start(&state, frame->payload, buf->len - sizeof(*frame));
	zassert_equal(0, tdf_parse(&state, &parsed));
	if (expect_detail) {
		zassert_equal(TDF_WIFI_CONNECTION_FAILED_DETAIL, parsed.tdf_id);
		zassert_equal(4, parsed.tdf_len);

		const struct tdf_wifi_connection_failed_detail *detail = parsed.data;

		zassert_equal(status->status_code, detail->status_code);
		zassert_equal(status->reason_code, detail->reason_code);
	} else {
		zassert_equal(TDF_WIFI_CONNECTION_FAILED, parsed.tdf_id);
		zassert_equal(sizeof(struct tdf_wifi_connection_failed), parsed.tdf_len);

		const struct tdf_wifi_connection_failed *failure = parsed.data;

		zassert_equal(status->conn_status, failure->reason);
	}
	zassert_equal(-ENOMEM, tdf_parse(&state, &parsed));
	net_buf_unref(buf);
}

ZTEST(wifi_conn_log, test_connection_failure_detail)
{
	struct wifi_status status = {
		.conn_status = WIFI_STATUS_CONN_ASSOC_REJECT,
		.status_code = 0x1234,
		.reason_code = 0x5678,
	};

	auto_wifi_conn_log_configure(TDF_DATA_LOGGER_SERIAL,
				     AUTO_WIFI_LOG_FAILURES | AUTO_WIFI_LOG_EVENTS_FLUSH);

	expect_failure(&status, true);
	status.reason_code = 0;
	expect_failure(&status, true);
	status.reason_code = 0x5678;
	status.status_code = 0;
	expect_failure(&status, true);
	status.reason_code = 0;
	expect_failure(&status, false);
}

ZTEST_SUITE(wifi_conn_log, NULL, NULL, NULL, NULL, NULL);
