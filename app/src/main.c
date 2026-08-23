/*
 * Cane-panion, camera only.
 *
 * Captures RGB565 frames from the OV5640 over DVP and streams them raw over
 * UDP (port 5000) to tools/cam_view.py on the dev machine.
 *
 * Two threads, because one thread cannot do both jobs at once: the capture
 * thread owns every call into the video driver, and main owns the socket.
 * They hand buffers back and forth through two small queues, so the sensor
 * keeps filling buffers while a frame is going out over WiFi instead of
 * idling until the send returns.
 *
 * UDP, not TCP, because this is live video. TCP made every frame wait on the
 * laptop's ACKs and capped the stream at ~5 fps while the sensor was
 * producing 43; a lost slice here just costs one frame, which is the right
 * trade for a viewfinder. The viewer announces itself by sending any packet
 * to port 5000 and keeps doing so once a second; the board streams to
 * whoever spoke last and stops when they go quiet.
 *
 * A frame is far larger than a datagram, so it goes out as slices. Every
 * slice carries the whole descriptor, so the viewer can reassemble without
 * having seen any particular earlier packet, all little-endian:
 *   "CAMU" | u32 frame | u16 width | u16 height | u32 fourcc
 *          | u32 offset | u32 total | u16 len
 * followed by len bytes of pixels belonging at `offset` in frame `frame`.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/video.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/net/socket.h>
#include <zephyr/sys/atomic.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>

#include <zephyr/sys/sys_heap.h>
#include <zephyr/linker/linker-defs.h>

#include "wifi_net.h"

#if defined(CONFIG_CANE_CAM_QVGA)
#define FRAME_WIDTH   320
#define FRAME_HEIGHT  240
#else
#define FRAME_WIDTH   160
#define FRAME_HEIGHT  120
#endif

/* Three, so one can be in flight on the network while the DVP driver still
 * has two. Two is the driver's floor: video_esp32_dma_rx_done stops the DMA
 * for good if a frame ever completes with no free buffer queued behind it
 * ("Frame dropped. No buffer available"), and enqueueing afterwards does not
 * revive it. Everything below about `outstanding` exists to hold that line. */
#define NUM_BUFFERS   3
#define FRAME_BYTES   (FRAME_WIDTH * FRAME_HEIGHT * 2)

/* Both of these are chosen in Kconfig independently of the resolution, so a
 * mismatch is easy to create and currently only shows up as a failed
 * allocation or an -ENOBUFS from the DVP driver at boot. */
BUILD_ASSERT(CONFIG_VIDEO_BUFFER_POOL_HEAP_SIZE >= NUM_BUFFERS * FRAME_BYTES,
	     "CONFIG_VIDEO_BUFFER_POOL_HEAP_SIZE is too small for NUM_BUFFERS "
	     "frames at the selected resolution");
BUILD_ASSERT(CONFIG_VIDEO_BUFFER_POOL_NUM_MAX >= NUM_BUFFERS,
	     "CONFIG_VIDEO_BUFFER_POOL_NUM_MAX caps the buffer count "
	     "independently of the heap size");
BUILD_ASSERT((uint64_t)CONFIG_DMA_ESP32_MAX_DESCRIPTOR_NUM * 4095 >= FRAME_BYTES,
	     "CONFIG_DMA_ESP32_MAX_DESCRIPTOR_NUM cannot describe a whole frame "
	     "at the selected resolution");
#define SERVER_PORT   5000
/* Consecutive capture restarts tolerated before we stop trying */
#define MAX_STALLS    5

/* Fits inside the 1500-byte Ethernet/WiFi MTU once IP+UDP headers are on. */
#define SLICE_PAYLOAD 1400
/* Viewer is considered gone after this long without a keepalive */
#define VIEWER_TIMEOUT_MS 5000

/* Frames the sender is allowed to put on the wire per second.
 *
 * The sensor produces 43 and the radio cannot carry them: at 38 kB a frame
 * that is 1.6 MB/s, and pushing that hard makes the WiFi driver drop most of
 * it ("esp32_wifi_adapter: memory allocation failed" by the thousand) while
 * the viewer reassembles almost nothing. Sending fewer frames intact beats
 * shredding every frame, so the sender skips whatever arrives early and the
 * capture side keeps running at full rate underneath. */
/* Slices are emitted in INTERLEAVE passes so packet loss spreads evenly
 * across the picture rather than eating one contiguous band of it. */
#define INTERLEAVE 4

/* Send rate bounds for the controller below. */
#define MIN_FPS 2
#define MAX_FPS 30

/* Frames per second the controller moves by on each report. */
#define RATE_STEP 2

/* What the viewer reports back, once a second, in place of a bare keepalive.
 * Counts are deltas since its previous report. */
struct viewer_report {
	char magic[4];		/* "CAMR" */
	uint32_t slices;	/* slices it actually received */
	uint32_t frames;	/* frames it managed to complete */
} __packed;

struct slice_header {
	char magic[4];
	uint32_t frame;
	uint16_t width;
	uint16_t height;
	uint32_t fourcc;
	uint32_t offset;
	uint32_t total;
	uint16_t len;
} __packed;

static struct video_buffer *bufs[NUM_BUFFERS];
static const struct device *cam;
static struct video_format fmt;

/* capture -> sender. Depth 1: the sender should always be working on the
 * newest frame, not draining a backlog of stale ones. */
K_MSGQ_DEFINE(ready_q, sizeof(struct video_buffer *), 1, sizeof(void *));
/* sender -> capture, once the pixels are on the wire */
K_MSGQ_DEFINE(done_q, sizeof(struct video_buffer *), NUM_BUFFERS, sizeof(void *));

/* Whether a viewer is currently being streamed to. The capture thread only
 * ever reads it, to decide whether a frame is worth handing over. */
static atomic_t viewer_active = ATOMIC_INIT(0);

/* Latched when the capture thread gives up. main() keeps running and would
 * otherwise go on accepting viewers and reporting that it is streaming, while
 * every connection silently receives nothing. */
static atomic_t capture_dead = ATOMIC_INIT(0);

static atomic_t frames_sent;
/* Slices the WiFi driver refused outright, vs slices we handed it happily.
 * A frame missing even one slice is a frame the viewer cannot complete, so
 * these two numbers say whether losses happen before or after the antenna. */
static atomic_t slices_ok;
static atomic_t slices_failed;

/* Frames per second the sender is currently aiming for.
 *
 * This is a closed loop, not a constant, because the link will not hold
 * still: measured over one session the same firmware delivered anywhere from
 * 22% to 78% of what it sent, so any hardcoded rate is wrong most of the
 * time -- too high and most slices die in the radio taking whole frames with
 * them, too low and the picture is needlessly slow when the air is clear.
 * The viewer reports what it actually received once a second and the rate
 * follows it. CONFIG_CANE_CAM_TARGET_FPS is only the starting guess. */
static unsigned int target_fps = CONFIG_CANE_CAM_TARGET_FPS;
static unsigned int send_interval_ms = 1000 / CONFIG_CANE_CAM_TARGET_FPS;

static void frame_stats(unsigned int captured, unsigned int dropped);

/* ------------------------------------------------------------------ */
/* Capture thread: the only code that touches the video driver         */
/* ------------------------------------------------------------------ */

/* Buffers handed to the sender and not yet returned. Read and written only
 * by the capture thread, so it needs no locking -- and it is what keeps
 * NUM_BUFFERS - 1 buffers queued in the driver at all times. */
static unsigned int outstanding;

/* The one buffer the sender may hold, or NULL. Tracked by pointer, not just
 * counted, because a reclaim that times out has to know which buffer NOT to
 * hand back to the driver. */
static struct video_buffer *sender_buf;

/* Take back everything the sender holds. Restarting the pipeline while a
 * buffer is still being read out of would both tear that frame and, once
 * done_q delivered it, enqueue the same buffer twice -- which corrupts the
 * driver's FIFO and leaves the next viewer connected to a dead stream. */
static bool reclaim_outstanding(void)
{
	while (outstanding > 0) {
		struct video_buffer *vb;

		/* The sender's own poll timeout bounds this; if it really is
		 * wedged, carry on without the buffer rather than deadlock. */
		if (k_msgq_get(&done_q, &vb, K_SECONDS(5)) != 0) {
			printf("sender never returned %u buffer(s)\n", outstanding);
			return false;
		}
		outstanding--;
		sender_buf = NULL;
	}
	return true;
}

/* Put the pipeline back into a known state: stop, drop whatever the driver
 * still holds, requeue every buffer, start again. */
static int capture_restart(void)
{
	int ret;
	bool reclaimed = reclaim_outstanding();

	(void)video_stream_stop(cam, VIDEO_BUF_TYPE_OUTPUT);
	(void)video_flush(cam, true);

	/* Take back every buffer the driver still holds before re-queueing.
	 * Enqueueing a buffer that is already linked into one of the driver's
	 * FIFOs corrupts that list. */
	while (1) {
		struct video_buffer *stale = &(struct video_buffer){
			.type = VIDEO_BUF_TYPE_OUTPUT,
		};

		if (video_dequeue(cam, &stale, K_NO_WAIT) != 0) {
			break;
		}
	}

	for (int i = 0; i < NUM_BUFFERS; i++) {
		/* Skip the buffer the sender never gave back. Handing it to the
		 * driver now would enqueue a buffer that is still linked
		 * elsewhere, and driver_data doubles as the FIFO node -- which
		 * corrupts the list and leaves the next viewer connected to a
		 * dead stream. Running two-deep is the driver's documented
		 * floor, so the pipeline still works until the sender returns
		 * it and the normal drain re-queues it. */
		if (!reclaimed && bufs[i] == sender_buf) {
			printf("restarting without the buffer the sender holds\n");
			continue;
		}
		bufs[i]->type = VIDEO_BUF_TYPE_OUTPUT;
		ret = video_enqueue(cam, bufs[i]);
		if (ret != 0) {
			printf("video_enqueue failed: %d\n", ret);
			return ret;
		}
	}

	/* Whatever happened above, the driver now holds everything except at
	 * most sender_buf. Without this the count stays stuck above zero and
	 * the "outstanding == 0" guard blocks every future frame. */
	outstanding = (!reclaimed && sender_buf != NULL) ? 1 : 0;

	ret = video_stream_start(cam, VIDEO_BUF_TYPE_OUTPUT);
	if (ret != 0) {
		printf("video_stream_start failed: %d\n", ret);
	}
	return ret;
}

static void capture_thread(void *a, void *b, void *c)
{
	unsigned int captured = 0;
	unsigned int dropped = 0;
	unsigned int stalls = 0;

	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);

	if (capture_restart() != 0) {
		atomic_set(&capture_dead, 1);
		return;
	}
	printf("Capture running\n");

	while (1) {
		struct video_buffer *vbuf = &(struct video_buffer){
			.type = VIDEO_BUF_TYPE_OUTPUT,
		};
		struct video_buffer *back;

		/* Anything the sender has finished with goes back to the
		 * driver first, before we ask for another frame. */
		while (k_msgq_get(&done_q, &back, K_NO_WAIT) == 0) {
			if (video_enqueue(cam, back) != 0) {
				printf("video_enqueue failed while streaming\n");
			}
			if (back == sender_buf) {
				sender_buf = NULL;
			}
			outstanding--;
		}

		/* Never K_FOREVER: a dequeue that times out means the driver's
		 * DMA has stopped, which no amount of waiting will fix. */
		if (video_dequeue(cam, &vbuf, K_MSEC(2000)) != 0) {
			if (++stalls > MAX_STALLS) {
				printf("capture stalled %u times, giving up\n",
				       stalls);
				atomic_set(&capture_dead, 1);
				return;
			}
			printf("capture stalled, restarting (%u)\n", stalls);
			if (capture_restart() != 0) {
				atomic_set(&capture_dead, 1);
				return;
			}
			continue;
		}
		stalls = 0;
		captured++;


		/* Hand it to the sender only if the sender is free. Holding a
		 * second buffer outside the driver would leave it just one,
		 * and one is not enough to survive a frame completion. A frame
		 * the sender cannot take is dropped, not queued: the stream is
		 * live video, and a stale frame is worth less than latency. */
		if (atomic_get(&viewer_active) && outstanding == 0 &&
		    k_msgq_put(&ready_q, &vbuf, K_NO_WAIT) == 0) {
			sender_buf = vbuf;
			outstanding++;
		} else {
			if (atomic_get(&viewer_active)) {
				dropped++;
			}
			if (video_enqueue(cam, vbuf) != 0) {
				printf("video_enqueue failed while streaming\n");
			}
		}

		frame_stats(captured, dropped);
	}
}

/* Prints capture rate and send rate side by side every 5 s. The two numbers
 * are the whole diagnosis: if captured is low the sensor or XCLK is the
 * limit, if captured is high and sent is low the network is. */
static void frame_stats(unsigned int captured, unsigned int dropped)
{
	static int64_t window_start;
	static unsigned int last_captured, last_dropped, last_sent;
	static unsigned int last_ok, last_failed;
	int64_t now = k_uptime_get();

	if (window_start == 0) {
		window_start = now;
		return;
	}
	if (now - window_start < 5000) {
		return;
	}

	unsigned int sent = (unsigned int)atomic_get(&frames_sent);
	unsigned int ms = (unsigned int)(now - window_start);

	printf("cam: %u.%u fps captured, %u.%u fps sent, %u dropped, "
	       "%u slices ok / %u refused\n",
	       (captured - last_captured) * 1000 / ms,
	       ((captured - last_captured) * 10000 / ms) % 10,
	       (sent - last_sent) * 1000 / ms,
	       ((sent - last_sent) * 10000 / ms) % 10,
	       dropped - last_dropped,
	       (unsigned int)atomic_get(&slices_ok) - last_ok,
	       (unsigned int)atomic_get(&slices_failed) - last_failed);
	printf("     target %u fps\n", target_fps);
	if (atomic_get(&capture_dead)) {
		printf("     CAPTURE PIPELINE IS DEAD -- reset the board\n");
	}

	last_ok = (unsigned int)atomic_get(&slices_ok);
	last_failed = (unsigned int)atomic_get(&slices_failed);

	window_start = now;
	last_captured = captured;
	last_dropped = dropped;
	last_sent = sent;
}

K_THREAD_STACK_DEFINE(capture_stack, 3072);
static struct k_thread capture_tid;

/* ------------------------------------------------------------------ */
/* Sender: runs on the main thread                                     */
/* ------------------------------------------------------------------ */

static int sock = -1;
static struct sockaddr_in viewer;
static socklen_t viewer_len;
static int64_t viewer_last_seen;

/* Header and payload staged contiguously so each slice is a single sendto.
 * The copy costs a frame-sized memcpy overall, which is nothing next to what
 * the radio takes, and it avoids depending on scatter-gather sendmsg. */
static uint8_t slice_buf[sizeof(struct slice_header) + SLICE_PAYLOAD];

/* Adjust the send rate from one viewer report.
 *
 * Hill-climbs on *whole frames delivered per second*, which is the only
 * number that matters, and deliberately not on delivery ratio. Those two
 * disagree: measured on this link, sending 14 fps got 4.5-7.9 whole frames
 * per second through at a ~30% success rate, while backing off to 3 fps
 * raised the success rate to 81% and delivered only 2.4. Optimising the
 * ratio makes the picture worse. Losses here behave like a roughly fixed
 * per-packet probability rather than a cliff at some rate, so pushing harder
 * genuinely wins until it stops winning -- which is exactly what a hill
 * climb finds without needing to know where that point is.
 *
 * Reverses direction only on a decrease worth believing, so that the normal
 * jitter of this link does not send it oscillating.
 */
/* Set when a viewer arrives, so the controller starts from a clean slate
 * rather than hill-climbing against a sample from whoever was watching
 * before -- a stale comparison sends it off in an arbitrary direction, and
 * the rate it inherits may have been tuned for a link that has since
 * changed. Cleared by adapt_rate() on the first report of the new session. */
static bool rate_restart = true;

static void adapt_rate(const struct viewer_report *rep)
{
	static uint32_t prev_delivered;
	static bool have_prev;
	static int direction = 1;
	unsigned int was = target_fps;

	if (rate_restart) {
		rate_restart = false;
		have_prev = false;
		direction = 1;
		target_fps = CONFIG_CANE_CAM_TARGET_FPS;
		send_interval_ms = 1000 / target_fps;
	}

	/* Warm-up: the first report has nothing to compare against. */
	if (!have_prev) {
		prev_delivered = rep->frames;
		have_prev = true;
		return;
	}

	/* Against the previous sample, not an all-time best. A high-water mark
	 * never decays, so once one lucky second sets it, every later sample
	 * looks like a regression and the rate just oscillates instead of
	 * settling. Comparing with the last step is what makes this a hill
	 * climb rather than a memory of better days. */
	if (rep->frames + rep->frames / 10 < prev_delivered) {
		direction = -direction;
	}
	prev_delivered = rep->frames;

	if (direction > 0) {
		target_fps = MIN(target_fps + RATE_STEP, MAX_FPS);
	} else {
		target_fps = MAX(target_fps - RATE_STEP, MIN_FPS);
	}

	if (target_fps != was) {
		send_interval_ms = 1000 / target_fps;
		printf("rate: %u -> %u fps (%u frames/s delivered)\n",
		       was, target_fps, rep->frames);
	}
}

/* Pick up viewer reports without blocking the frame loop. Any packet counts
 * as "still watching"; one carrying a viewer_report also steers the rate. */
static void poll_viewer(void)
{
	uint8_t buf[64];
	struct sockaddr_in from;
	socklen_t from_len = sizeof(from);
	ssize_t n;

	while ((n = zsock_recvfrom(sock, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT,
				   (struct sockaddr *)&from, &from_len)) > 0) {
		if (!atomic_get(&viewer_active)) {
			char ip[16];

			zsock_inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
			printf("viewer %s:%u connected\n", ip,
			       ntohs(from.sin_port));
			rate_restart = true;
		}
		viewer = from;
		viewer_len = from_len;
		viewer_last_seen = k_uptime_get();
		atomic_set(&viewer_active, 1);

		if (n >= (ssize_t)sizeof(struct viewer_report) &&
		    memcmp(buf, "CAMR", 4) == 0) {
			adapt_rate((const struct viewer_report *)buf);
		}

		from_len = sizeof(from);
	}
}

static void send_frame(struct video_buffer *vbuf)
{
	static uint32_t seq;
	struct slice_header *hdr = (struct slice_header *)slice_buf;
	uint32_t total = vbuf->bytesused;
	uint32_t slices = (total + SLICE_PAYLOAD - 1) / SLICE_PAYLOAD;

	seq++;
	memcpy(hdr->magic, "CAMU", 4);
	hdr->frame = seq;
	hdr->width = fmt.width;
	hdr->height = fmt.height;
	hdr->fourcc = fmt.pixelformat;
	hdr->total = total;

	/* Interleaved, not top to bottom.
	 *
	 * The radio drops well over half the slices, and the viewer paints
	 * what arrives into a persistent canvas. Sending slices in address
	 * order therefore makes the losses land as one contiguous stale
	 * region, which reads as a slow wipe down the picture. Emitting every
	 * INTERLEAVE'th slice per pass spreads the same number of survivors
	 * evenly over the frame, so the whole image refreshes at once and
	 * degrades uniformly instead of sweeping.
	 *
	 * Slices still go out back to back within a pass, which is what lets
	 * 802.11 aggregate them -- only the order changed, not the timing.
	 * Each slice carries its own offset, so the viewer needs no notion of
	 * what order they were sent in.
	 */
	for (uint32_t pass = 0; pass < INTERLEAVE; pass++) {
		for (uint32_t i = pass; i < slices; i += INTERLEAVE) {
			uint32_t off = i * SLICE_PAYLOAD;
			uint16_t len = MIN((uint32_t)SLICE_PAYLOAD, total - off);
			unsigned int retries = 0;

			hdr->offset = off;
			hdr->len = len;
			memcpy(slice_buf + sizeof(*hdr),
			       (uint8_t *)vbuf->buffer + off, len);

			while (zsock_sendto(sock, slice_buf, sizeof(*hdr) + len,
					    0, (struct sockaddr *)&viewer,
					    viewer_len) < 0) {
				/* A full TX pool shows up here as ENOMEM.
				 * Backing off briefly is right; abandoning the
				 * rest of the frame after that keeps one
				 * congested moment from stalling the stream. */
				if (errno != ENOMEM && errno != EAGAIN &&
				    errno != ENOBUFS) {
					atomic_inc(&slices_failed);
					return;
				}
				if (++retries > 20) {
					atomic_inc(&slices_failed);
					return;
				}
				k_sleep(K_MSEC(2));
			}
			atomic_inc(&slices_ok);
		}
	}
	atomic_inc(&frames_sent);
}

/* ------------------------------------------------------------------ */

/* Distinguishes "camera rail is off" from "camera is broken/unseated".
 *
 * The OV5640 sits at 0x3c on the SCCB bus; the MAX17048 fuel gauge shares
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
			       addr == 0x3c ? "  <- OV5640 camera" :
			       addr == 0x36 ? "  <- MAX17048 fuel gauge" : "");
			found++;
		}
	}
	if (found == 0) {
		printf("  nothing on the bus at all\n");
	}
}

/* What is left for the peripherals still to come back.
 *
 * Printed at boot on purpose: the camera is only the first subsystem, and
 * every one added after it competes for the same internal DRAM. Having the
 * board say what it has spare turns "will the IMU fit?" into a number rather
 * than an argument.
 */
static void report_memory(void)
{
	extern struct k_heap _system_heap;
	struct sys_memory_stats stats;

	if (sys_heap_runtime_stats_get(&_system_heap.heap, &stats) == 0) {
		printf("system heap: %zu of %zu bytes free\n",
		       stats.free_bytes,
		       stats.free_bytes + stats.allocated_bytes);
	}
	printf("frame buffers: %u x %u bytes\n", NUM_BUFFERS,
	       (unsigned int)fmt.size);
}

int main(void)
{
	int ret;

	cam = DEVICE_DT_GET(DT_CHOSEN(zephyr_camera));
	fmt = (struct video_format){
		.type = VIDEO_BUF_TYPE_OUTPUT,
		.pixelformat = VIDEO_PIX_FMT_RGB565,
		.width = FRAME_WIDTH,
		.height = FRAME_HEIGHT,
	};

	printf("=== Cane-panion camera ===\n");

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
			printf("frame buffer alloc failed (%d of %d) -- raise"
			       " CONFIG_VIDEO_BUFFER_POOL_HEAP_SIZE\n",
			       i + 1, NUM_BUFFERS);
			return 0;
		}
		bufs[i]->type = VIDEO_BUF_TYPE_OUTPUT;
	}

	report_memory();

	/* Capture starts now and keeps running whether or not anyone is
	 * watching. Frames go nowhere until a viewer connects, but the DMA
	 * never stops, so there is no dead pipeline to rebuild on connect. */
	k_thread_create(&capture_tid, capture_stack,
			K_THREAD_STACK_SIZEOF(capture_stack),
			capture_thread, NULL, NULL, NULL,
			5, 0, K_NO_WAIT);
	k_thread_name_set(&capture_tid, "capture");

	wifi_net_init();
	while (!wifi_net_is_connected()) {
		k_sleep(K_MSEC(200));
	}
	/* The radio defaults to modem sleep: it parks between the AP's beacons
	 * and every packet waits for the next wake-up. Fine for a device that
	 * sends an SOS now and then, ruinous for a video stream. */
	wifi_net_disable_power_save();
	wifi_net_log_status();

	sock = zsock_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	struct sockaddr_in addr = {
		.sin_family = AF_INET,
		.sin_port = htons(SERVER_PORT),
		.sin_addr.s_addr = htonl(INADDR_ANY),
	};

	if (sock < 0 || zsock_bind(sock, (struct sockaddr *)&addr,
				   sizeof(addr)) < 0) {
		printf("UDP socket setup failed (errno %d)\n", errno);
		return 0;
	}
	printf("Streaming on UDP port %d -- run tools/cam_view.py\n", SERVER_PORT);

	int64_t last_send = 0;

	while (1) {
		struct video_buffer *vbuf;

		poll_viewer();

		if (atomic_get(&viewer_active) &&
		    k_uptime_get() - viewer_last_seen > VIEWER_TIMEOUT_MS) {
			struct video_buffer *stranded;

			atomic_set(&viewer_active, 0);
			printf("viewer gone\n");

			/* Capture may have posted a frame in the moment before
			 * this fired. Nobody will collect it now, and leaving
			 * it queued keeps the driver one buffer short for the
			 * rest of the session. */
			while (k_msgq_get(&ready_q, &stranded, K_NO_WAIT) == 0) {
				(void)k_msgq_put(&done_q, &stranded, K_FOREVER);
			}
		}

		if (!atomic_get(&viewer_active)) {
			k_sleep(K_MSEC(100));
			continue;
		}

		/* Short timeout rather than K_FOREVER so keepalives keep being
		 * polled even if capture goes quiet. */
		if (k_msgq_get(&ready_q, &vbuf, K_MSEC(500)) != 0) {
			continue;
		}

		if (k_uptime_get() - last_send >= send_interval_ms) {
			last_send = k_uptime_get();
			send_frame(vbuf);
		}

		/* Home either way: a buffer that never goes back leaves the
		 * pipeline permanently one short. */
		(void)k_msgq_put(&done_q, &vbuf, K_FOREVER);
	}

	return 0;
}
