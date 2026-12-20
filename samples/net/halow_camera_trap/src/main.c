/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/pm/policy.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/conn_mgr_connectivity.h>
#include <zephyr/net/rtp.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/video/video.h>

#include <infuse/epacket/interface.h>
#include <infuse/epacket/packet.h>
#include <infuse/fs/kv_store.h>
#include <infuse/fs/kv_types.h>

#if !DT_NODE_HAS_STATUS_OKAY(DT_CHOSEN(zephyr_camera))
#error "Camera not enabled"
#endif

#define CAPTURE_PERIOD K_MSEC(200)
#define NETWORK_RETRY  K_SECONDS(1)
#define SENSOR_SETTLE  K_MSEC(250)
#define FRAME_WIDTH    320
#define FRAME_HEIGHT   240
#define FRAME_FORMAT   VIDEO_PIX_FMT_YUYV
#define FRAME_TIMEOUT  K_SECONDS(2)

#define RTP_PAYLOAD_TYPE          96
#define RTP_TICKS_PER_MS          90U
#define RTP_LINES_PER_PACKET      2
#define RFC4175_SEQUENCE_SIZE     2
#define RFC4175_LINE_HEADER_SIZE  6
#define RFC4175_LINE_CONTINUATION BIT(15)
#define RFC4175_HEADER_SIZE                                                                        \
	(RFC4175_SEQUENCE_SIZE + RTP_LINES_PER_PACKET * RFC4175_LINE_HEADER_SIZE)
#define YUYV_LINE_SIZE (FRAME_WIDTH * 2)

BUILD_ASSERT(FRAME_HEIGHT % RTP_LINES_PER_PACKET == 0);

LOG_MODULE_REGISTER(app, LOG_LEVEL_INF);

static const struct device *const camera = DEVICE_DT_GET(DT_CHOSEN(zephyr_camera));
static RTP_SESSION_DEFINE(video_session, 0);
static uint8_t rtp_payload[RFC4175_HEADER_SIZE + RTP_LINES_PER_PACKET * YUYV_LINE_SIZE];
static uint16_t rtp_sequence_high;
static uint32_t rtp_timestamp_base;

/* The camera XCLK (MCO1) is sourced from HSI48, which is switched off in the Stop modes.
 * The sensor needs the clock for its power-up sequence and SCCB register access, and DCMI
 * cannot capture without it, so block the Stop modes before the sensor driver initialises.
 */
static int camera_clock_pm_lock(void)
{
	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	return 0;
}

SYS_INIT(camera_clock_pm_lock, POST_KERNEL, 0);

static int camera_configure(uint32_t *pitch)
{
	struct video_format fmt = {
		.type = VIDEO_BUF_TYPE_OUTPUT,
		.pixelformat = FRAME_FORMAT,
		.width = FRAME_WIDTH,
		.height = FRAME_HEIGHT,
	};
	struct video_buffer *vbuf;
	int rc;

	if (!device_is_ready(camera)) {
		LOG_ERR("%s not ready", camera->name);
		return -ENODEV;
	}

	rc = video_set_compose_format(camera, &fmt);
	if (rc < 0) {
		LOG_ERR("Failed to set format (%d)", rc);
		return rc;
	}
	if (fmt.pixelformat != FRAME_FORMAT || fmt.width != FRAME_WIDTH ||
	    fmt.height != FRAME_HEIGHT || fmt.pitch < YUYV_LINE_SIZE) {
		LOG_ERR("Camera did not provide the requested capture format");
		return -ENOTSUP;
	}
	*pitch = fmt.pitch;
	LOG_INF("Format: %s %ux%u (%u bytes)", VIDEO_FOURCC_TO_STR(fmt.pixelformat), fmt.width,
		fmt.height, fmt.size);

	if (IS_ENABLED(CONFIG_HALOW_CAMERA_TRAP_TEST_PATTERN)) {
		struct video_control control = {.id = VIDEO_CID_TEST_PATTERN, .val = 1};

		rc = video_set_ctrl(camera, &control);
		if (rc < 0) {
			LOG_ERR("Failed to enable OV5640 color bars (%d)", rc);
			return rc;
		}
		LOG_INF("OV5640 color bars enabled");
	}

	vbuf = video_buffer_aligned_alloc(fmt.size, CONFIG_VIDEO_BUFFER_POOL_ALIGN, K_NO_WAIT);
	if (vbuf == NULL) {
		LOG_ERR("Failed to allocate %u byte frame buffer", fmt.size);
		return -ENOMEM;
	}
	vbuf->type = VIDEO_BUF_TYPE_OUTPUT;

	/* The driver owns the buffer except between a successful dequeue and the next enqueue.
	 * On a failed capture the driver returns the buffer to its own input queue.
	 */
	rc = video_enqueue(camera, vbuf);
	if (rc < 0) {
		LOG_ERR("Failed to enqueue buffer (%d)", rc);
	}
	return rc;
}

static void camera_stop(bool *streaming)
{
	int rc;

	if (!*streaming) {
		return;
	}
	rc = video_stream_stop(camera, VIDEO_BUF_TYPE_OUTPUT);
	if (rc < 0) {
		LOG_ERR("Failed to stop stream (%d)", rc);
	} else {
		*streaming = false;
	}
}

static int camera_capture(struct video_buffer **vbuf, bool *streaming)
{
	int rc;

	if (!*streaming) {
		rc = video_stream_start(camera, VIDEO_BUF_TYPE_OUTPUT);
		if (rc < 0) {
			LOG_ERR("Failed to start stream (%d)", rc);
			return rc;
		}
		*streaming = true;
		/* Let auto exposure and gain settle before the first snapshot after wake. */
		k_sleep(SENSOR_SETTLE);
	}

	/* DCMI is in snapshot mode, dequeue triggers the single frame capture.
	 * FRAME_TIMEOUT exceeds the DCMI snapshot timeout, so the driver has
	 * cleaned up the capture by the time this returns an error.
	 */
	rc = video_dequeue(camera, vbuf, FRAME_TIMEOUT);
	if (rc < 0) {
		LOG_ERR("Failed to capture frame (%d)", rc);
	}

	if (IS_ENABLED(CONFIG_HALOW_CAMERA_TRAP_SENSOR_STANDBY) || rc < 0) {
		camera_stop(streaming);
	}
	return rc;
}

static int video_rtp_start(struct net_if *iface, struct net_sockaddr_in *destination)
{
	int rc = rtp_session_init_tx(&video_session, iface, (struct net_sockaddr *)destination,
				     RTP_PAYLOAD_TYPE, RTP_TRANSPORT_SOCKET);

	if (rc == 0) {
		rc = rtp_session_start(&video_session);
	}
	if (rc == 0) {
		rtp_timestamp_base = video_session.timestamp;
		rtp_sequence_high = 0;
		LOG_INF("Sending RTP video to %s:%d", CONFIG_HALOW_CAMERA_TRAP_RTP_ADDRESS,
			CONFIG_HALOW_CAMERA_TRAP_RTP_PORT);
	}
	return rc;
}

static int video_rtp_send(const struct video_buffer *vbuf, uint32_t pitch, int64_t capture_ms)
{
	if (vbuf->bytesused < pitch * (FRAME_HEIGHT - 1) + YUYV_LINE_SIZE) {
		return -EMSGSIZE;
	}

	/* This thread owns the TX session. Base the frame timestamp on capture time so skipped
	 * or partially sent frames leave the correct gap in the stream.
	 */
	video_session.timestamp = rtp_timestamp_base + (uint32_t)capture_ms * RTP_TICKS_PER_MS;
	for (uint16_t line = 0; line < FRAME_HEIGHT; line += RTP_LINES_PER_PACKET) {
		bool last = line + RTP_LINES_PER_PACKET == FRAME_HEIGHT;
		uint16_t sequence = video_session.sequence_number;
		int rc;

		/* RFC 4175 puts all scan-line headers before the pixel data. */
		sys_put_be16(rtp_sequence_high, rtp_payload);
		for (uint16_t row = 0; row < RTP_LINES_PER_PACKET; row++) {
			uint8_t *header = rtp_payload + RFC4175_SEQUENCE_SIZE +
					  row * RFC4175_LINE_HEADER_SIZE;
			const uint8_t *src = vbuf->buffer + (line + row) * pitch;
			uint8_t *dst = rtp_payload + RFC4175_HEADER_SIZE + row * YUYV_LINE_SIZE;

			sys_put_be16(YUYV_LINE_SIZE, header);
			sys_put_be16(line + row, header + 2);
			/* The pixel offset is zero. Set C if another line header follows. */
			sys_put_be16(row + 1 < RTP_LINES_PER_PACKET ? RFC4175_LINE_CONTINUATION : 0,
				     header + 4);
			/* Convert YUYV to the UYVY byte order used on the wire. */
			for (size_t i = 0; i < YUYV_LINE_SIZE; i += 4) {
				dst[i] = src[i + 1];
				dst[i + 1] = src[i];
				dst[i + 2] = src[i + 3];
				dst[i + 3] = src[i + 2];
			}
		}
		rc = rtp_session_send(&video_session, rtp_payload, sizeof(rtp_payload), 0, 0,
				      last ? RTP_MARKER : 0, NULL, NULL);
		if (video_session.sequence_number < sequence) {
			rtp_sequence_high++;
		}
		if (rc < 0) {
			return rc;
		}
	}
	return 0;
}

#ifdef CONFIG_WIFI
static void wifi_credentials_store(void)
{
	KV_STRING_CONST(ssid, CONFIG_HALOW_CAMERA_TRAP_WIFI_SSID);
	KV_STRING_CONST(psk, CONFIG_HALOW_CAMERA_TRAP_WIFI_PSK);

	if (strlen(CONFIG_HALOW_CAMERA_TRAP_WIFI_SSID) == 0) {
		/* Use the network already in the KV store */
		return;
	}

	/* Writes are no-ops if the values are unchanged */
	(void)KV_STORE_WRITE(KV_KEY_WIFI_SSID, &ssid);
	if (strlen(CONFIG_HALOW_CAMERA_TRAP_WIFI_PSK) == 0) {
		/* Open network */
		(void)kv_store_delete(KV_KEY_WIFI_PSK);
	} else {
		(void)KV_STORE_WRITE(KV_KEY_WIFI_PSK, &psk);
	}
}
#endif /* CONFIG_WIFI */

int main(void)
{
	struct net_sockaddr_in destination = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(CONFIG_HALOW_CAMERA_TRAP_RTP_PORT),
	};
	struct net_if *iface = net_if_get_default();
	struct video_buffer *vbuf;
	uint32_t count = 0;
	uint32_t pitch;
	bool rtp_started = false;
	bool camera_streaming = false;
	int rc;

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(epacket_serial))
	const struct device *epacket_serial = DEVICE_DT_GET(DT_NODELABEL(epacket_serial));

	/* Always listening on serial */
	epacket_receive(epacket_serial, K_FOREVER);

	/* Send key identifiers on boot */
	epacket_send_key_ids(epacket_serial, K_FOREVER);
#endif

#ifdef CONFIG_WIFI
	/* Network to connect to */
	wifi_credentials_store();
#endif /* CONFIG_WIFI */

	/* Always want network connectivity */
	conn_mgr_all_if_up(true);
	conn_mgr_all_if_connect(true);

	if (net_addr_pton(NET_AF_INET, CONFIG_HALOW_CAMERA_TRAP_RTP_ADDRESS,
			  &destination.sin_addr) < 0 ||
	    net_ipv4_is_addr_unspecified(&destination.sin_addr)) {
		LOG_ERR("Invalid RTP destination IPv4 address");
		return 0;
	}
	if (camera_configure(&pitch) < 0) {
		return 0;
	}

	for (;;) {
		if (!net_if_is_up(iface) || net_if_is_dormant(iface) ||
		    net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED) == NULL) {
			camera_stop(&camera_streaming);
			if (rtp_started) {
				(void)rtp_session_stop(&video_session);
				rtp_started = false;
			}
			k_sleep(NETWORK_RETRY);
			continue;
		}
		if (!rtp_started) {
			rc = video_rtp_start(iface, &destination);
			if (rc < 0) {
				LOG_WRN("Failed to start RTP session (%d)", rc);
				k_sleep(NETWORK_RETRY);
				continue;
			}
			rtp_started = true;
		}

		k_timepoint_t next = sys_timepoint_calc(CAPTURE_PERIOD);
		int64_t start = k_uptime_get();

		if (camera_capture(&vbuf, &camera_streaming) == 0) {
			int64_t captured = k_uptime_get();

			LOG_INF("Image %u: %u bytes in %d ms", ++count, vbuf->bytesused,
				(int)(captured - start));

			rc = video_rtp_send(vbuf, pitch, captured);
			if (rc < 0) {
				LOG_WRN("Failed to send RTP frame (%d)", rc);
			}
			if (video_enqueue(camera, vbuf) < 0) {
				LOG_ERR("Failed to re-enqueue buffer");
				camera_stop(&camera_streaming);
				return 0;
			}
		}
		k_sleep(sys_timepoint_timeout(next));
	}
	return 0;
}
