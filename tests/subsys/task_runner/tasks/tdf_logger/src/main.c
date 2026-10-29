/**
 * @file
 * @copyright 2024 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <stdint.h>

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/crc.h>

#include <infuse/epacket/packet.h>
#include <infuse/epacket/interface/epacket_dummy.h>
#include <infuse/data_logger/logger.h>
#include <infuse/data_logger/backend/shim.h>
#include <infuse/data_logger/high_level/tdf.h>
#include <infuse/drivers/imu.h>
#include <infuse/lib/lte_modem_monitor.h>
#include <infuse/fs/kv_store.h>
#include <infuse/fs/kv_types.h>
#include <infuse/states.h>
#include <infuse/tdf/tdf.h>
#include <infuse/zbus/channels.h>

#include <infuse/task_runner/task.h>
#include <infuse/task_runner/runner.h>
#include <infuse/task_runner/tasks/tdf_logger.h>

static void custom_tdf_logger(uint8_t tdf_loggers, uint64_t timestamp);

TDF_LOGGER_TASK(1, 0, custom_tdf_logger);
struct task_config config = TDF_LOGGER_TASK(0, 1, custom_tdf_logger);
struct task_data data;
struct task_schedule schedule = {.task_id = TASK_ID_TDF_LOGGER};
struct task_schedule_state state;

INFUSE_ZBUS_CHAN_DEFINE(INFUSE_ZBUS_CHAN_BATTERY);
INFUSE_ZBUS_CHAN_DEFINE(INFUSE_ZBUS_CHAN_AMBIENT_ENV);
INFUSE_ZBUS_CHAN_DEFINE(INFUSE_ZBUS_CHAN_LOCATION);
INFUSE_ZBUS_CHAN_DEFINE(INFUSE_ZBUS_CHAN_SOC_TEMPERATURE);

IMU_SAMPLE_ARRAY_TYPE_DEFINE(imu_sample_container, 4);
ZBUS_CHAN_DEFINE_WITH_ID(INFUSE_ZBUS_NAME(INFUSE_ZBUS_CHAN_IMU), INFUSE_ZBUS_CHAN_IMU,
			 struct imu_sample_container, NULL, NULL, ZBUS_OBSERVERS_EMPTY,
			 ZBUS_MSG_INIT(0));

#if defined(CONFIG_TASK_TDF_LOGGER_BATTERY_TYPE_COMPLETE)
#define TDF_BATTERY_TYPE   TDF_BATTERY_STATE
#define TDF_BATTERY_STRUCT TDF_TYPE(TDF_BATTERY_STATE)
#elif defined(CONFIG_TASK_TDF_LOGGER_BATTERY_TYPE_VOLTAGE)
#define TDF_BATTERY_TYPE   TDF_BATTERY_VOLTAGE
#define TDF_BATTERY_STRUCT TDF_TYPE(TDF_BATTERY_VOLTAGE)
#elif defined(CONFIG_TASK_TDF_LOGGER_BATTERY_TYPE_SOC)
#define TDF_BATTERY_TYPE   TDF_BATTERY_SOC
#define TDF_BATTERY_STRUCT TDF_TYPE(TDF_BATTERY_SOC)
#else
#error Unknown battery logging type
#endif
#define TDF_BATTERY_SIZE sizeof(TDF_BATTERY_STRUCT)

#if DT_NODE_EXISTS(DT_NODELABEL(tdf_logger_removable)) &&                                          \
	(defined(CONFIG_TASK_TDF_LOGGER_ANNOUNCE_BLOCKS_AUTO) ||                                   \
	 defined(CONFIG_TASK_TDF_LOGGER_ANNOUNCE_BLOCKS_REMOVABLE))
#define ANNOUNCE_BASE_FLAGS BIT(0)
#else
#define ANNOUNCE_BASE_FLAGS 0x00
#endif

static void task_schedule(struct task_data *data)
{
	data->schedule_idx = 0;
	data->executor.workqueue.reschedule_counter = 0;
	k_poll_signal_init(&data->terminate_signal);
	k_work_reschedule(&data->executor.workqueue.work, K_NO_WAIT);
}

static void task_terminate(struct task_data *data)
{
	k_poll_signal_raise(&data->terminate_signal, 0);
	k_work_reschedule(&data->executor.workqueue.work, K_NO_WAIT);
}

ZTEST(task_tdf_logger, test_log_before_data)
{
	const struct zbus_channel *chan_bat = INFUSE_ZBUS_CHAN_GET(INFUSE_ZBUS_CHAN_BATTERY);
	const struct zbus_channel *chan_env = INFUSE_ZBUS_CHAN_GET(INFUSE_ZBUS_CHAN_AMBIENT_ENV);
	const struct zbus_channel *chan_loc = INFUSE_ZBUS_CHAN_GET(INFUSE_ZBUS_CHAN_LOCATION);
	const struct zbus_channel *chan_imu = INFUSE_ZBUS_CHAN_GET(INFUSE_ZBUS_CHAN_IMU);
	struct k_fifo *tx_queue = epacket_dummmy_transmit_fifo_get();
	struct tdf_parsed tdf;
	struct net_buf *pkt;

	zassert_not_null(tx_queue);

	/* Reset channel stats */
	chan_bat->data->publish_count = 0;
	chan_env->data->publish_count = 0;
	chan_loc->data->publish_count = 0;
	chan_imu->data->publish_count = 0;

	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_BATTERY | TASK_TDF_LOGGER_LOG_AMBIENT_ENV |
			TASK_TDF_LOGGER_LOG_LOCATION | TASK_TDF_LOGGER_LOG_ACCEL,
	};
	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
#ifdef CONFIG_TASK_TDF_LOGGER_BATTERY_LOG_ZERO_ON_TIMEOUT
	/* Battery TDF will be logged */
	zassert_not_null(pkt);
	net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
	zassert_equal(0, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_BATTERY_TYPE, &tdf));
	zassert_equal(0, tdf.time);
	net_buf_unref(pkt);
#else
	/* No data, no packets */
	zassert_is_null(pkt);
#endif /* CONFIG_TASK_TDF_LOGGER_BATTERY_LOG_ZERO_ON_TIMEOUT */

	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_ANNOUNCE,
	};
	/* Announce will send */
	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
	zassert_not_null(pkt);
	net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
	zassert_equal(0, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_ANNOUNCE_V2, &tdf));
	zassert_equal(0, tdf.time);
	zassert_equal(-ENOMEM, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_BATTERY_TYPE, &tdf));
	zassert_equal(-ENOMEM,
		      tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_AMBIENT_TEMP_PRES_HUM, &tdf));
	net_buf_unref(pkt);
}

ZTEST(task_tdf_logger, test_no_flush)
{
	struct k_fifo *tx_queue = epacket_dummmy_transmit_fifo_get();
	struct tdf_parsed tdf;
	struct net_buf *pkt;

	zassert_not_null(tx_queue);

	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_ANNOUNCE,
		.flags = TASK_TDF_LOGGER_FLAGS_NO_FLUSH,
	};
	/* No data should be sent yet */
	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
	zassert_is_null(pkt);

	/* Manually flush the logger */
	tdf_data_logger_flush(TDF_DATA_LOGGER_SERIAL);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
	zassert_not_null(pkt);
	net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
	zassert_equal(0, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_ANNOUNCE_V2, &tdf));
	zassert_not_equal(0, tdf.time);
	zassert_equal(sizeof(struct tdf_announce_v2), tdf.tdf_len);
	zassert_equal(-ENOMEM, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_BATTERY_TYPE, &tdf));
	zassert_equal(-ENOMEM,
		      tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_AMBIENT_TEMP_PRES_HUM, &tdf));
	net_buf_unref(pkt);
}

ZTEST(task_tdf_logger, test_terminate)
{
	struct k_fifo *tx_queue = epacket_dummmy_transmit_fifo_get();

	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_ANNOUNCE,
		.random_delay_ms = 50000,
	};

	/* Schedule with large delay */
	task_schedule(&data);
	k_sleep(K_MSEC(100));
	/* Terminate task early */
	zassert_equal(BIT(K_WORK_DELAYED_BIT),
		      k_work_delayable_busy_get(&data.executor.workqueue.work));
	task_terminate(&data);
	k_sleep(K_MSEC(100));
	/* Task should be terminated */
	zassert_equal(0, k_work_delayable_busy_get(&data.executor.workqueue.work));
	/* Should be no data sent */
	zassert_is_null(k_fifo_get(tx_queue, K_MSEC(500)));
}

ZTEST(task_tdf_logger, test_delay)
{
	struct k_fifo *tx_queue = epacket_dummmy_transmit_fifo_get();
	uint32_t time_start, time_end;
	struct net_buf *pkt;

	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_ANNOUNCE,
		.random_delay_ms = 1000,
	};

	zassert_is_null(k_fifo_get(tx_queue, K_MSEC(500)));

	/* Run 100 times */
	time_start = k_uptime_get_32();
	for (int i = 0; i < 100; i++) {
		task_schedule(&data);
		pkt = k_fifo_get(tx_queue, K_MSEC(1500));
		zassert_not_null(pkt);
		net_buf_unref(pkt);
	}
	time_end = k_uptime_get_32();
	/* Average delay should be 500ms */
	zassert_within(500 * 100, time_end - time_start, 10000);
}

ZTEST(task_tdf_logger, test_reschedule)
{
	struct k_fifo *tx_queue = epacket_dummmy_transmit_fifo_get();
	struct net_buf *pkt;
	uint32_t start, now, last;
	int cnt = 0;

	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_ANNOUNCE,
		.logging_period_ms = 500,
		.random_delay_ms = 1000,
	};

	task_schedule(&data);
	start = k_uptime_get_32();
	last = start;
	while (cnt++ < 100) {
		pkt = k_fifo_get(tx_queue, K_MSEC(1501));
		now = k_uptime_get_32();
		zassert_not_null(pkt);
		net_buf_unref(pkt);
		if (cnt > 1) {
			zassert_true(now - last >= 500);
		}
		last = now;
	}
	task_terminate(&data);

	/* 100 seconds, +- 10% */
	zassert_within(100 * MSEC_PER_SEC, last - start, 10 * MSEC_PER_SEC);
}

ZTEST(task_tdf_logger, test_reschedule_no_random_delay)
{
	struct k_fifo *tx_queue = epacket_dummmy_transmit_fifo_get();
	struct net_buf *pkt;
	uint32_t last, now;

	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_ANNOUNCE,
		.logging_period_ms = 500,
	};

	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
	zassert_not_null(pkt);
	net_buf_unref(pkt);
	last = k_uptime_get_32();
	for (int i = 0; i < 5; i++) {
		pkt = k_fifo_get(tx_queue, K_MSEC(600));
		now = k_uptime_get_32();
		zassert_not_null(pkt);
		net_buf_unref(pkt);
		/* Logging period without any random delay */
		zassert_true(now - last >= 500);
		zassert_true(now - last < 550);
		last = now;
	}
	task_terminate(&data);
}

ZTEST(task_tdf_logger, test_announce)
{
	struct k_fifo *tx_queue = epacket_dummmy_transmit_fifo_get();
	uint16_t board_crc = crc16_ccitt(0x0000, CONFIG_BOARD_TARGET, strlen(CONFIG_BOARD_TARGET));
	struct kv_reboots reboots;
	struct tdf_announce_v2 *parsed;
	struct net_buf *pkt;
	struct tdf_parsed tdf;

	zassert_not_null(tx_queue);

	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_ANNOUNCE,
	};

	zassert_true(infuse_state_get(INFUSE_STATE_APPLICATION_ACTIVE));

	/* Announce data should send */
	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
	zassert_not_null(pkt);
	net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
	zassert_equal(0, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_ANNOUNCE_V2, &tdf));
	zassert_equal(0, tdf.time);
	zassert_equal(sizeof(*parsed), tdf.tdf_len);
	parsed = (void *)tdf.data;
	zassert_equal(CONFIG_INFUSE_APPLICATION_ID, parsed->application);
	zassert_equal(board_crc, parsed->board_crc);
	zassert_equal(k_uptime_seconds(), parsed->uptime);
	zassert_equal(kv_store_reflect_crc(), parsed->kv_crc);
	zassert_equal(1, parsed->reboots);
	zassert_equal(ANNOUNCE_BASE_FLAGS, parsed->flags);
	net_buf_unref(pkt);

	/* Bump reboot count, set into shipping mode */
	reboots.count = 5;
	zassert_equal(sizeof(reboots), KV_STORE_WRITE(KV_KEY_REBOOTS, &reboots));
	infuse_state_clear(INFUSE_STATE_APPLICATION_ACTIVE);

	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
	zassert_not_null(pkt);
	net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
	zassert_equal(0, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_ANNOUNCE_V2, &tdf));
	zassert_equal(0, tdf.time);
	zassert_equal(sizeof(*parsed), tdf.tdf_len);
	parsed = (void *)tdf.data;
	zassert_equal(CONFIG_INFUSE_APPLICATION_ID, parsed->application);
	zassert_equal(board_crc, parsed->board_crc);
	zassert_equal(k_uptime_seconds(), parsed->uptime);
	zassert_equal(kv_store_reflect_crc(), parsed->kv_crc);
	zassert_equal(5, parsed->reboots);
	zassert_equal(ANNOUNCE_BASE_FLAGS | BIT(7), parsed->flags);
	net_buf_unref(pkt);
}

static void announce_run(struct tdf_announce_v2 *announce)
{
	struct k_fifo *tx_queue = epacket_dummmy_transmit_fifo_get();
	struct net_buf *pkt;
	struct tdf_parsed tdf;

	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_ANNOUNCE,
	};

	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
	zassert_not_null(pkt);
	net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
	zassert_equal(0, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_ANNOUNCE_V2, &tdf));
	zassert_equal(sizeof(*announce), tdf.tdf_len);
	memcpy(announce, tdf.data, sizeof(*announce));
	net_buf_unref(pkt);
}

ZTEST(task_tdf_logger, test_announce_blocks)
{
	struct tdf_announce_v2 announce;

#if DT_NODE_EXISTS(DT_NODELABEL(tdf_logger_removable))
	const struct device *flash = DEVICE_DT_GET(DT_NODELABEL(data_logger_flash));
	const struct device *removable = DEVICE_DT_GET(DT_NODELABEL(data_logger_removable));
	bool removable_used = IS_ENABLED(CONFIG_TASK_TDF_LOGGER_ANNOUNCE_BLOCKS_AUTO) ||
			      IS_ENABLED(CONFIG_TASK_TDF_LOGGER_ANNOUNCE_BLOCKS_REMOVABLE);
	bool flash_used = IS_ENABLED(CONFIG_TASK_TDF_LOGGER_ANNOUNCE_BLOCKS_AUTO) ||
			  IS_ENABLED(CONFIG_TASK_TDF_LOGGER_ANNOUNCE_BLOCKS_FLASH);

	logger_shim_set_current_block(flash, 10);
	logger_shim_set_current_block(removable, 20);

	/* Both loggers ready, removable logger is preferred */
	announce_run(&announce);
	if (removable_used) {
		zassert_equal(BIT(0), announce.flags & BIT(0));
		zassert_equal(20, announce.blocks);
	} else {
		zassert_equal(0, announce.flags & BIT(0));
		zassert_equal(flash_used ? 10 : UINT32_MAX, announce.blocks);
	}

	/* Removable logger not ready */
	removable->state->initialized = false;
	announce_run(&announce);
	zassert_equal(0, announce.flags & BIT(0));
	zassert_equal(flash_used ? 10 : UINT32_MAX, announce.blocks);

	/* Flash logger not ready */
	removable->state->initialized = true;
	flash->state->initialized = false;
	announce_run(&announce);
	zassert_equal(removable_used ? BIT(0) : 0, announce.flags & BIT(0));
	zassert_equal(removable_used ? 20 : UINT32_MAX, announce.blocks);

	/* Neither logger ready */
	removable->state->initialized = false;
	announce_run(&announce);
	zassert_equal(0, announce.flags & BIT(0));
	zassert_equal(UINT32_MAX, announce.blocks);
	flash->state->initialized = true;
	removable->state->initialized = true;
#else
	/* No storage loggers */
	announce_run(&announce);
	zassert_equal(0, announce.flags & BIT(0));
	zassert_equal(UINT32_MAX, announce.blocks);
#endif
}

ZTEST(task_tdf_logger, test_battery)
{
	const struct zbus_channel *chan_bat = INFUSE_ZBUS_CHAN_GET(INFUSE_ZBUS_CHAN_BATTERY);
	struct k_fifo *tx_queue = epacket_dummmy_transmit_fifo_get();
	struct tdf_battery_state battery = {.voltage_mv = 3300, .current_ua = 100, .soc = 80};
	struct tdf_parsed tdf;
	struct net_buf *pkt;

	TDF_BATTERY_STRUCT tdf_zero = {0};

	zassert_not_null(tx_queue);

	/* Publish data */
	zbus_chan_pub(chan_bat, &battery, K_FOREVER);

	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_BATTERY,
	};
	/* Battery data should send */
	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
	zassert_not_null(pkt);
	net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
	zassert_equal(0, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_BATTERY_TYPE, &tdf));
	zassert_equal(0, tdf.time);
	zassert_equal(TDF_BATTERY_SIZE, tdf.tdf_len);
	zassert_not_equal(0, memcmp(&tdf_zero, tdf.data, TDF_BATTERY_SIZE));
	net_buf_unref(pkt);

	/* Wait until data invalid, should not send */
	k_sleep(K_SECONDS(CONFIG_TASK_TDF_LOGGER_BATTERY_TIMEOUT_SEC));
	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));

#ifdef CONFIG_TASK_TDF_LOGGER_BATTERY_LOG_ZERO_ON_TIMEOUT
	/* All zero TDF should have sent */
	zassert_not_null(pkt);
	net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
	zassert_equal(0, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_BATTERY_TYPE, &tdf));
	zassert_equal(0, tdf.time);
	zassert_equal(TDF_BATTERY_SIZE, tdf.tdf_len);
	zassert_mem_equal(tdf.data, &tdf_zero, TDF_BATTERY_SIZE);
	net_buf_unref(pkt);
#else
	/* Data should not have sent */
	zassert_is_null(pkt);
#endif /* CONFIG_TASK_TDF_LOGGER_BATTERY_LOG_ZERO_ON_TIMEOUT */
}

ZTEST(task_tdf_logger, test_soc_temperature)
{
	const struct zbus_channel *chan_soc_temp =
		INFUSE_ZBUS_CHAN_GET(INFUSE_ZBUS_CHAN_SOC_TEMPERATURE);
	struct k_fifo *tx_queue = epacket_dummmy_transmit_fifo_get();
	struct tdf_soc_temperature soc_temperature = {.temperature = 251};
	struct tdf_parsed tdf;
	struct net_buf *pkt;

	zassert_not_null(tx_queue);

	/* Publish data */
	zbus_chan_pub(chan_soc_temp, &soc_temperature, K_FOREVER);

	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_SOC_TEMPERATURE,
	};
	/* SoC temperature data should send */
	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
	zassert_not_null(pkt);
	net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
	zassert_equal(0, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_SOC_TEMPERATURE, &tdf));
	zassert_equal(0, tdf.time);
	zassert_equal(sizeof(soc_temperature), tdf.tdf_len);
	net_buf_unref(pkt);
}

ZTEST(task_tdf_logger, test_ambient_env)
{
	const struct zbus_channel *chan_env = INFUSE_ZBUS_CHAN_GET(INFUSE_ZBUS_CHAN_AMBIENT_ENV);
	struct k_fifo *tx_queue = epacket_dummmy_transmit_fifo_get();
	struct tdf_ambient_temp_pres_hum ambient = {
		.temperature = 23000, .pressure = 101000, .humidity = 5000};
	struct tdf_parsed tdf;
	struct net_buf *pkt;

	zassert_not_null(tx_queue);

	/* Publish data */
	zbus_chan_pub(chan_env, &ambient, K_FOREVER);

	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_AMBIENT_ENV,
	};
	/* Ambient environmental data should send */
	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
	zassert_not_null(pkt);
	net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
	zassert_equal(0,
		      tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_AMBIENT_TEMP_PRES_HUM, &tdf));
	zassert_equal(0, tdf.time);
	zassert_equal(sizeof(struct tdf_ambient_temp_pres_hum), tdf.tdf_len);
	net_buf_unref(pkt);

	/* Humidity no pressure */
	ambient.pressure = 0;
	ambient.humidity = 50 * 100;
	zbus_chan_pub(chan_env, &ambient, K_FOREVER);
	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
	zassert_not_null(pkt);
	net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
	zassert_equal(0,
		      tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_AMBIENT_TEMP_PRES_HUM, &tdf));
	zassert_equal(0, tdf.time);
	zassert_equal(sizeof(struct tdf_ambient_temp_pres_hum), tdf.tdf_len);
	net_buf_unref(pkt);

	/* Pressure no humidity */
	ambient.pressure = 101000;
	ambient.humidity = 0;
	zbus_chan_pub(chan_env, &ambient, K_FOREVER);
	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
	zassert_not_null(pkt);
	net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
	zassert_equal(0,
		      tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_AMBIENT_TEMP_PRES_HUM, &tdf));
	zassert_equal(0, tdf.time);
	zassert_equal(sizeof(struct tdf_ambient_temp_pres_hum), tdf.tdf_len);
	net_buf_unref(pkt);

	/* No pressure no humidity */
	ambient.pressure = 0;
	ambient.humidity = 0;
	zbus_chan_pub(chan_env, &ambient, K_FOREVER);
	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
	zassert_not_null(pkt);
	net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
	zassert_equal(0, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_AMBIENT_TEMPERATURE, &tdf));
	zassert_equal(0, tdf.time);
	zassert_equal(sizeof(struct tdf_ambient_temperature), tdf.tdf_len);
	net_buf_unref(pkt);

	/* Wait until data invalid, should not send */
	k_sleep(K_SECONDS(CONFIG_TASK_TDF_LOGGER_ENVIRONMENTAL_TIMEOUT_SEC));
	task_schedule(&data);
	zassert_is_null(k_fifo_get(tx_queue, K_MSEC(100)));
}

struct tdf_accel_config {
	uint8_t range;
	uint16_t tdf_id;
};

ZTEST(task_tdf_logger, test_accelerometer)
{
	const struct zbus_channel *chan_imu = INFUSE_ZBUS_CHAN_GET(INFUSE_ZBUS_CHAN_IMU);
	struct k_fifo *tx_queue = epacket_dummmy_transmit_fifo_get();
	struct imu_sample_array *samples;
	struct tdf_parsed tdf;
	struct net_buf *pkt;

	zassert_not_null(tx_queue);

	/* Publish data with no accelerometer */
	zassert_equal(0, zbus_chan_claim(chan_imu, K_NO_WAIT));
	samples = chan_imu->message;
	samples->accelerometer.num = 0;
	samples->gyroscope.num = 1;
	samples->magnetometer.num = 0;
	zbus_chan_pub_stats_update(chan_imu);
	zassert_equal(0, zbus_chan_finish(chan_imu));

	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_ACCEL,
	};

	/* Accelerometer data should not send as it doesn't exist */
	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
	zassert_is_null(pkt);

	struct tdf_accel_config configs[] = {
		{2, TDF_ACC_2G},
		{4, TDF_ACC_4G},
		{8, TDF_ACC_8G},
		{16, TDF_ACC_16G},
	};

	for (int i = 0; i < ARRAY_SIZE(configs); i++) {
		/* Publish data with accelerometer */
		zassert_equal(0, zbus_chan_claim(chan_imu, K_NO_WAIT));
		samples = chan_imu->message;
		samples->accelerometer.num = 1;
		samples->accelerometer.full_scale_range = configs[i].range;
		samples->gyroscope.num = 0;
		samples->magnetometer.num = 0;
		zbus_chan_pub_stats_update(chan_imu);
		zassert_equal(0, zbus_chan_finish(chan_imu));

		/* Accelerometer data should send now */
		task_schedule(&data);
		pkt = k_fifo_get(tx_queue, K_MSEC(100));
		zassert_not_null(pkt);
		net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
		zassert_equal(0,
			      tdf_parse_find_in_buf(pkt->data, pkt->len, configs[i].tdf_id, &tdf));
		zassert_equal(0, tdf.time);
		zassert_equal(sizeof(struct tdf_acc_2g), tdf.tdf_len);
		net_buf_unref(pkt);
	}

	/* Trying to send while channel is held should fail */
	zassert_equal(0, zbus_chan_claim(chan_imu, K_NO_WAIT));
	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_SECONDS(1));
	zassert_is_null(pkt);
	zassert_equal(0, zbus_chan_finish(chan_imu));
	/* Task should have given up, not waited for over a second */
	pkt = k_fifo_get(tx_queue, K_SECONDS(1));
	zassert_is_null(pkt);

	/* Wait until data invalid, should not send */
	k_sleep(K_SECONDS(CONFIG_TASK_TDF_LOGGER_IMU_TIMEOUT_SEC));
	task_schedule(&data);
	zassert_is_null(k_fifo_get(tx_queue, K_MSEC(100)));
}

ZTEST(task_tdf_logger, test_location)
{
	const struct zbus_channel *chan_loc = INFUSE_ZBUS_CHAN_GET(INFUSE_ZBUS_CHAN_LOCATION);
	struct k_fifo *tx_queue = epacket_dummmy_transmit_fifo_get();
	struct tdf_gcs_wgs84_llha location = {
		.location =
			{
				.latitude = 100,
				.longitude = -200,
				.height = 33,
			},
		.h_acc = 22,
		.v_acc = 11,
	};
	struct tdf_parsed tdf;
	struct net_buf *pkt;

	zassert_not_null(tx_queue);

	/* Publish data */
	zbus_chan_pub(chan_loc, &location, K_FOREVER);

	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_LOCATION,
	};
	/* Location data should send */
	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
	zassert_not_null(pkt);
	net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
	zassert_equal(0, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_GCS_WGS84_LLHA, &tdf));
	zassert_equal(0, tdf.time);
	zassert_equal(sizeof(struct tdf_gcs_wgs84_llha), tdf.tdf_len);
	net_buf_unref(pkt);

	/* Wait until data invalid, should not send */
	k_sleep(K_SECONDS(CONFIG_TASK_TDF_LOGGER_LOCATION_TIMEOUT_SEC));
	task_schedule(&data);
	zassert_is_null(k_fifo_get(tx_queue, K_MSEC(100)));
}

static struct signal_quality_info {
	int rc;
	int16_t rsrp;
	int8_t rsrq;
} signal_qual;

void lte_modem_monitor_network_state(struct lte_modem_network_state *state)
{
	*state = (struct lte_modem_network_state){0};
}

int lte_modem_monitor_signal_quality(int16_t *rsrp, int8_t *rsrq, bool cached)
{
	*rsrp = signal_qual.rsrp;
	*rsrq = signal_qual.rsrq;
	return signal_qual.rc;
}

ZTEST(task_tdf_logger, test_net_conn)
{
	struct k_fifo *tx_queue = epacket_dummmy_transmit_fifo_get();
	struct tdf_parsed tdf;
	struct net_buf *pkt;

	zassert_not_null(tx_queue);

	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_NET_CONN,
	};

	struct signal_quality_info iters[] = {
		{-EAGAIN, 0, 0},
		{0, INT16_MIN, INT8_MIN},
		{0, -100, 10},
		{0, -80, -10},
	};

	for (int i = 0; i < ARRAY_SIZE(iters); i++) {
		signal_qual = iters[i];

		/* Connection status should send */
		task_schedule(&data);
		pkt = k_fifo_get(tx_queue, K_MSEC(100));
		zassert_not_null(pkt);
		net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
		zassert_equal(
			0, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_LTE_CONN_STATUS, &tdf));
		zassert_equal(0, tdf.time);
		zassert_equal(sizeof(struct tdf_lte_conn_status), tdf.tdf_len);
		net_buf_unref(pkt);
	}
}

static void custom_tdf_logger(uint8_t tdf_loggers, uint64_t timestamp)
{
	struct tdf_acc_16g tdf = {.sample = {.x = 2, .y = 3, .z = 4}};

	TDF_DATA_LOGGER_LOG(tdf_loggers, TDF_ACC_16G, timestamp, &tdf);
}

ZTEST(task_tdf_logger, test_custom)
{
	struct k_fifo *tx_queue = epacket_dummmy_transmit_fifo_get();
	struct tdf_parsed tdf;
	struct net_buf *pkt;

	zassert_not_null(tx_queue);

	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_CUSTOM,
	};

	/* Connection status should send */
	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
	zassert_not_null(pkt);
	net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
	zassert_equal(0, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_ACC_16G, &tdf));
	zassert_equal(0, tdf.time);
	zassert_equal(sizeof(struct tdf_acc_16g), tdf.tdf_len);
	net_buf_unref(pkt);
}

static void setup_multi(void)
{
	const struct zbus_channel *chan_bat = INFUSE_ZBUS_CHAN_GET(INFUSE_ZBUS_CHAN_BATTERY);
	const struct zbus_channel *chan_env = INFUSE_ZBUS_CHAN_GET(INFUSE_ZBUS_CHAN_AMBIENT_ENV);
	const struct zbus_channel *chan_loc = INFUSE_ZBUS_CHAN_GET(INFUSE_ZBUS_CHAN_LOCATION);

	struct tdf_battery_state battery = {.voltage_mv = 3300, .current_ua = 100, .soc = 80};
	struct tdf_ambient_temp_pres_hum ambient = {
		.temperature = 23000, .pressure = 101000, .humidity = 5000};
	struct tdf_gcs_wgs84_llha location = {
		.location =
			{
				.latitude = 100,
				.longitude = -200,
				.height = 33,
			},
		.h_acc = 22,
		.v_acc = 11,
	};

	/* Publish data */
	zbus_chan_pub(chan_bat, &battery, K_FOREVER);
	zbus_chan_pub(chan_env, &ambient, K_FOREVER);
	zbus_chan_pub(chan_loc, &location, K_FOREVER);
}

ZTEST(task_tdf_logger, test_multi)
{
	struct k_fifo *tx_queue = epacket_dummmy_transmit_fifo_get();
	struct tdf_parsed tdf;
	struct net_buf *pkt;

	zassert_not_null(tx_queue);

	setup_multi();

	/* Should log all 4 each run */
	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_BATTERY | TASK_TDF_LOGGER_LOG_AMBIENT_ENV |
			TASK_TDF_LOGGER_LOG_LOCATION | TASK_TDF_LOGGER_LOG_NET_CONN,
	};

	task_schedule(&data);
	pkt = k_fifo_get(tx_queue, K_MSEC(100));
	zassert_not_null(pkt);
	net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
	zassert_equal(0, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_BATTERY_TYPE, &tdf));
	zassert_equal(0,
		      tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_AMBIENT_TEMP_PRES_HUM, &tdf));
	zassert_equal(0, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_GCS_WGS84_LLHA, &tdf));
	zassert_equal(0, tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_LTE_CONN_STATUS, &tdf));
	net_buf_unref(pkt);
}

ZTEST(task_tdf_logger, test_multi_iteration)
{
	struct k_fifo *tx_queue = epacket_dummmy_transmit_fifo_get();
	struct tdf_parsed tdf;
	struct net_buf *pkt;

	zassert_not_null(tx_queue);

	setup_multi();

	/* Should log 3 of 4 each run */
	schedule.task_args.tdf_logger = (struct task_tdf_logger_args){
		.loggers = TDF_DATA_LOGGER_SERIAL,
		.tdfs = TASK_TDF_LOGGER_LOG_BATTERY | TASK_TDF_LOGGER_LOG_AMBIENT_ENV |
			TASK_TDF_LOGGER_LOG_LOCATION | TASK_TDF_LOGGER_LOG_NET_CONN,
		.per_run = 3,
	};

	/* Different TDF left out on each iteration */
	for (int i = 0; i < 16; i++) {
		uint8_t iter = i % 4;

		task_schedule(&data);
		pkt = k_fifo_get(tx_queue, K_MSEC(100));
		zassert_not_null(pkt);
		net_buf_pull(pkt, sizeof(struct epacket_dummy_frame));
		zassert_equal(iter == 3 ? -ENOMEM : 0,
			      tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_BATTERY_TYPE, &tdf));
		zassert_equal(iter == 2 ? -ENOMEM : 0,
			      tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_AMBIENT_TEMP_PRES_HUM,
						    &tdf));
		zassert_equal(iter == 1 ? -ENOMEM : 0,
			      tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_GCS_WGS84_LLHA, &tdf));
		zassert_equal(
			iter == 0 ? -ENOMEM : 0,
			tdf_parse_find_in_buf(pkt->data, pkt->len, TDF_LTE_CONN_STATUS, &tdf));
		net_buf_unref(pkt);
	}
}

static void logger_before(void *fixture)
{
	const struct zbus_channel *chan_bat = INFUSE_ZBUS_CHAN_GET(INFUSE_ZBUS_CHAN_BATTERY);
	const struct zbus_channel *chan_env = INFUSE_ZBUS_CHAN_GET(INFUSE_ZBUS_CHAN_AMBIENT_ENV);

	/* Reset statistics before each test */
	chan_bat->data->publish_timestamp = 0;
	chan_bat->data->publish_count = 0;
	chan_env->data->publish_timestamp = 0;
	chan_env->data->publish_count = 0;

	/* Setup links between task config and data */
	task_runner_init(&schedule, &state, 1, &config, &data, 1);
}

ZTEST_SUITE(task_tdf_logger, NULL, NULL, logger_before, NULL, NULL);
