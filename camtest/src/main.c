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
#include <zephyr/net/socket.h>
#include <string.h>
#include <stdio.h>

#include "wifi_net.h"

#define FRAME_WIDTH   160
#define FRAME_HEIGHT  120
#define NUM_BUFFERS   2
#define SERVER_PORT   5000

struct frame_header {
	char magic[4];
	uint32_t len;
	uint16_t width;
	uint16_t height;
	uint32_t fourcc;
} __packed;

static int send_all(int sock, const void *buf, size_t len)
{
	const uint8_t *p = buf;

	while (len > 0) {
		ssize_t n = zsock_send(sock, p, len, 0);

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

		if (video_dequeue(cam, &vbuf, K_FOREVER) != 0) {
			printf("video_dequeue failed\n");
			return;
		}

		hdr.len = vbuf->bytesused;

		int rc = send_all(client, &hdr, sizeof(hdr));

		if (rc == 0) {
			rc = send_all(client, vbuf->buffer, vbuf->bytesused);
		}

		video_enqueue(cam, vbuf);

		if (rc != 0) {
			printf("client disconnected\n");
			return;
		}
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

	if (!device_is_ready(cam)) {
		printf("Camera interface not ready -- is the FPC cable seated"
		       " (contacts facing the board) and the latch closed?\n");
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
		struct video_buffer *vbuf = video_buffer_aligned_alloc(
			fmt.size, CONFIG_VIDEO_BUFFER_POOL_ALIGN, K_NO_WAIT);

		if (vbuf == NULL) {
			printf("frame buffer alloc failed\n");
			return 0;
		}
		vbuf->type = VIDEO_BUF_TYPE_OUTPUT;
		if (video_enqueue(cam, vbuf) != 0) {
			printf("video_enqueue failed\n");
			return 0;
		}
	}

	ret = video_stream_start(cam, VIDEO_BUF_TYPE_OUTPUT);
	if (ret != 0) {
		printf("video_stream_start failed: %d\n", ret);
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
		printf("viewer connected\n");
		serve_client(client, cam, &fmt);
		zsock_close(client);
	}

	return 0;
}
