/*
 * Camera bring-up: capture QQVGA RGB565 frames from the OV2640 and serve
 * them raw over TCP (port 5000) to tools/cam_view.py on the dev machine.
 *
 * Per-frame wire format, all little-endian:
 *   "CAMF" | u32 payload_len | u16 width | u16 height | u32 fourcc
 * followed by payload_len bytes of pixels.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/video.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/net/socket.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>

#include "wifi_net.h"

#define FRAME_WIDTH   160
#define FRAME_HEIGHT  120
#define NUM_BUFFERS   2
#define SERVER_PORT   5000
/* Consecutive capture restarts tolerated before the viewer is dropped */
#define MAX_STALLS    5

struct frame_header {
	char magic[4];
	uint32_t len;
	uint16_t width;
	uint16_t height;
	uint32_t fourcc;
} __packed;

static struct video_buffer *bufs[NUM_BUFFERS];

/* Frames are copied out before being sent so the capture buffer goes back to
 * the driver immediately. With only NUM_BUFFERS in flight, holding one for
 * the whole duration of a TCP send leaves the DVP driver a single buffer; it
 * then reports "Frame dropped. No buffer available" and stops feeding the
 * pipeline altogether, which strands the stream until the board is reset.
 * The network is much slower than the sensor, so this decoupling matters. */
static uint8_t frame_copy[FRAME_WIDTH * FRAME_HEIGHT * 2];

static int capture_restart(const struct device *cam);

/* Hand the stack a frame in slices rather than one 38 kB push, so a slow
 * client throttles us instead of parking the whole send in the driver. */
#define SEND_CHUNK 2048
/* How long to wait for a viewer to become writable before giving up on it */
#define SEND_POLL_MS 3000

static int send_all(int sock, const void *buf, size_t len)
{
	const uint8_t *p = buf;

	while (len > 0) {
		size_t want = MIN(len, (size_t)SEND_CHUNK);
		struct zsock_pollfd pfd = {
			.fd = sock,
			.events = ZSOCK_POLLOUT,
		};
		ssize_t n;

		/* Wait for writability rather than diving into a blocking
		 * send. SO_SNDTIMEO does not bound zsock_send here, so a
		 * viewer that vanishes mid-frame would otherwise park this
		 * thread forever and the board would stop accepting new
		 * connections entirely -- silently, with no console output.
		 * poll() also surfaces the peer going away as POLLERR/HUP. */
		int pr = zsock_poll(&pfd, 1, SEND_POLL_MS);

		if (pr <= 0) {
			return -1;
		}
		if (pfd.revents & (ZSOCK_POLLERR | ZSOCK_POLLHUP)) {
			return -1;
		}

		n = zsock_send(sock, p, want, 0);
		if (n <= 0) {
			return -1;
		}
		p += n;
		len -= n;
	}
	return 0;
}

static void serve_client(int client, const struct device *cam,
			 const struct video_format *fmt)
{
	unsigned int sent = 0;
	unsigned int stalls = 0;

	while (1) {
		struct video_buffer *vbuf = &(struct video_buffer){
			.type = VIDEO_BUF_TYPE_OUTPUT,
		};
		struct frame_header hdr = {
			.magic = {'C', 'A', 'M', 'F'},
			.width = fmt->width,
			.height = fmt->height,
			.fourcc = fmt->pixelformat,
		};

		/* Never K_FOREVER. The ESP32 DVP driver stops its DMA for good
		 * if a frame ever completes with no free buffer queued (see
		 * video_esp32_dma_rx_done: it logs "Frame dropped" and returns
		 * without reloading), and enqueueing later does not revive it.
		 * So treat a dequeue timeout as "pipeline died" and rebuild it
		 * rather than dropping the viewer. */
		if (video_dequeue(cam, &vbuf, K_MSEC(2000)) != 0) {
			if (++stalls > MAX_STALLS) {
				printf("capture stalled %u times, giving up\n",
				       stalls);
				return;
			}
			printf("capture stalled, restarting (%u)\n", stalls);
			if (capture_restart(cam) != 0) {
				return;
			}
			continue;
		}
		stalls = 0;

		hdr.len = MIN(vbuf->bytesused, sizeof(frame_copy));
		memcpy(frame_copy, vbuf->buffer, hdr.len);

		/* Back to the driver before we touch the network at all. */
		if (video_enqueue(cam, vbuf) != 0) {
			printf("video_enqueue failed while streaming\n");
			return;
		}

		int rc = send_all(client, &hdr, sizeof(hdr));

		if (rc == 0) {
			rc = send_all(client, frame_copy, hdr.len);
		}

		if (rc != 0) {
			printf("send failed after %u frames (errno %d)\n",
			       sent, errno);
			return;
		}

		/* Periodic heartbeat: without it a stream that dies silently
		 * is indistinguishable from one that never started. */
		if ((++sent % 10) == 0) {
			printf("streamed %u frames\n", sent);
		}
	}
}

/* Put the pipeline back into a known state: stop, drop whatever the driver
 * still holds, requeue every buffer, start again. Called once at boot and
 * after each client goes away -- without it, a client that disconnects
 * mid-frame leaves a buffer stranded in the driver, and the next viewer
 * gets a connection that accepts and then never sends a byte. */
static int capture_restart(const struct device *cam)
{
	int ret;

	(void)video_stream_stop(cam, VIDEO_BUF_TYPE_OUTPUT);
	(void)video_flush(cam, true);

	/* Take back every buffer the driver still holds before re-queueing.
	 * Enqueueing a buffer that is already linked into one of the driver's
	 * FIFOs corrupts that list -- the symptom is a second viewer that
	 * connects fine and then receives nothing at all. */
	while (1) {
		struct video_buffer *stale = &(struct video_buffer){
			.type = VIDEO_BUF_TYPE_OUTPUT,
		};

		if (video_dequeue(cam, &stale, K_NO_WAIT) != 0) {
			break;
		}
	}

	for (int i = 0; i < NUM_BUFFERS; i++) {
		bufs[i]->type = VIDEO_BUF_TYPE_OUTPUT;
		ret = video_enqueue(cam, bufs[i]);
		if (ret != 0) {
			printf("video_enqueue failed: %d\n", ret);
			return ret;
		}
	}

	ret = video_stream_start(cam, VIDEO_BUF_TYPE_OUTPUT);
	if (ret != 0) {
		printf("video_stream_start failed: %d\n", ret);
	}
	return ret;
}

/* Distinguishes "camera rail is off" from "camera is broken/unseated".
 *
 * The OV2640 sits at 0x30 on the SCCB bus; the MAX17048 fuel gauge shares
 * that same bus at 0x36 but is powered from VCC3V3, which is always on.
 * So the gauge answering while the sensor stays silent means the bus and
 * the pins are fine and only the camera's CV3V3 rail is missing -- that
 * rail is gated by the "CAM" DIP switch (SW2-1 / net GVSET) on the back
 * of the board. Nothing answering at all means the bus itself is wrong.
 */
static void sccb_scan(void)
{
	const struct device *const bus = DEVICE_DT_GET(DT_NODELABEL(i2c1));
	unsigned int found = 0;

	if (!device_is_ready(bus)) {
		printf("SCCB bus (i2c1) not ready\n");
		return;
	}

	printf("SCCB scan (GPIO15=SDA, GPIO16=SCL):\n");
	for (uint16_t addr = 0x08; addr < 0x78; addr++) {
		uint8_t dummy;

		if (i2c_read(bus, &dummy, 1, addr) == 0) {
			printf("  0x%02x responds%s\n", addr,
			       addr == 0x30 ? "  <- OV2640 camera" :
			       addr == 0x36 ? "  <- MAX17048 fuel gauge" : "");
			found++;
		}
	}
	if (found == 0) {
		printf("  nothing on the bus at all\n");
	}
}

int main(void)
{
	const struct device *const cam = DEVICE_DT_GET(DT_CHOSEN(zephyr_camera));
	struct video_format fmt = {
		.type = VIDEO_BUF_TYPE_OUTPUT,
		.pixelformat = VIDEO_PIX_FMT_RGB565,
		.width = FRAME_WIDTH,
		.height = FRAME_HEIGHT,
	};
	int ret;

	printf("=== Cane-panion camera test ===\n");

	sccb_scan();

	if (!device_is_ready(cam)) {
		printf("Camera interface not ready -- is the FPC cable seated"
		       " (contacts facing the board) and the latch closed,"
		       " and is the CAM DIP switch on?\n");
		return 0;
	}

	fmt.pitch = fmt.width * 2;

	ret = video_set_format(cam, &fmt);
	if (ret != 0) {
		printf("video_set_format failed: %d\n", ret);
		return 0;
	}
	/* Let the driver report the final pitch/size */
	(void)video_get_format(cam, &fmt);
	if (fmt.size == 0) {
		fmt.size = fmt.pitch * fmt.height;
	}

	printf("Camera OK: %ux%u, pitch %u, frame %u bytes\n",
	       fmt.width, fmt.height, fmt.pitch, fmt.size);

	for (int i = 0; i < NUM_BUFFERS; i++) {
		bufs[i] = video_buffer_aligned_alloc(
			fmt.size, CONFIG_VIDEO_BUFFER_POOL_ALIGN, K_NO_WAIT);

		if (bufs[i] == NULL) {
			printf("frame buffer alloc failed\n");
			return 0;
		}
		bufs[i]->type = VIDEO_BUF_TYPE_OUTPUT;
	}

	if (capture_restart(cam) != 0) {
		return 0;
	}
	printf("Capture running\n");

	wifi_net_init();
	while (!wifi_net_is_connected()) {
		k_sleep(K_MSEC(200));
	}

	int server = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	struct sockaddr_in addr = {
		.sin_family = AF_INET,
		.sin_port = htons(SERVER_PORT),
		.sin_addr.s_addr = htonl(INADDR_ANY),
	};

	zsock_bind(server, (struct sockaddr *)&addr, sizeof(addr));
	zsock_listen(server, 1);
	printf("Streaming on TCP port %d -- run tools/cam_view.py\n", SERVER_PORT);

	while (1) {
		int client = zsock_accept(server, NULL, NULL);

		if (client < 0) {
			k_sleep(K_MSEC(500));
			continue;
		}
		/* Bound the send so one wedged viewer cannot hang the app. */
		struct zsock_timeval tv = { .tv_sec = 5, .tv_usec = 0 };

		(void)zsock_setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
				       &tv, sizeof(tv));

		printf("viewer connected\n");

		/* Rebuild the pipeline now rather than relying on the one
		 * started at boot: nothing consumed frames while we were
		 * joining WiFi and waiting here, so the driver will already
		 * have hit its no-free-buffer dead end long before this. */
		if (capture_restart(cam) != 0) {
			zsock_close(client);
			return 0;
		}

		serve_client(client, cam, &fmt);
		zsock_close(client);
		printf("viewer gone\n");
	}

	return 0;
}
