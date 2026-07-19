#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/socket.h>
#include <stdio.h>
#include <string.h>

#include "sos_report.h"
#include "wifi_net.h"

LOG_MODULE_REGISTER(sos_report, LOG_LEVEL_INF);

#define SOS_MAX_ATTEMPTS 3
#define SOS_RETRY_DELAY K_SECONDS(3)
#define SOS_SOCKET_TIMEOUT_S 5

static K_THREAD_STACK_DEFINE(sos_wq_stack, 4096);
static struct k_work_q sos_wq;
static struct k_work sos_work;

static int sos_post_once(void)
{
	char body[192];
	char request[512];
	char response[128];
	struct sockaddr_in addr = {
		.sin_family = AF_INET,
		.sin_port = htons(CONFIG_CANE_SOS_SERVER_PORT),
	};
	int sock;
	int ret;

	ret = zsock_inet_pton(AF_INET, CONFIG_CANE_SOS_SERVER_HOST, &addr.sin_addr);
	if (ret != 1) {
		LOG_ERR("Invalid server address: %s", CONFIG_CANE_SOS_SERVER_HOST);
		return -EINVAL;
	}

	int body_len = snprintf(body, sizeof(body),
		"{\"event\":\"fall_sos\",\"device\":\"%s\","
		"\"lat\":%s,\"lon\":%s,\"uptime_ms\":%lld}",
		CONFIG_CANE_DEVICE_ID,
		CONFIG_CANE_SOS_LATITUDE, CONFIG_CANE_SOS_LONGITUDE,
		k_uptime_get());

	int req_len = snprintf(request, sizeof(request),
		"POST %s HTTP/1.1\r\n"
		"Host: %s:%d\r\n"
		"Content-Type: application/json\r\n"
		"Content-Length: %d\r\n"
		"Connection: close\r\n"
		"\r\n"
		"%s",
		CONFIG_CANE_SOS_SERVER_PATH,
		CONFIG_CANE_SOS_SERVER_HOST, CONFIG_CANE_SOS_SERVER_PORT,
		body_len, body);

	sock = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (sock < 0) {
		LOG_ERR("socket() failed: %d", -errno);
		return -errno;
	}

	struct timeval timeout = { .tv_sec = SOS_SOCKET_TIMEOUT_S };

	zsock_setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
	zsock_setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

	ret = zsock_connect(sock, (struct sockaddr *)&addr, sizeof(addr));
	if (ret < 0) {
		LOG_ERR("connect() to %s:%d failed: %d",
			CONFIG_CANE_SOS_SERVER_HOST, CONFIG_CANE_SOS_SERVER_PORT, -errno);
		zsock_close(sock);
		return -errno;
	}

	ret = zsock_send(sock, request, req_len, 0);
	if (ret < 0) {
		LOG_ERR("send() failed: %d", -errno);
		zsock_close(sock);
		return -errno;
	}

	ret = zsock_recv(sock, response, sizeof(response) - 1, 0);
	zsock_close(sock);

	if (ret > 0) {
		response[ret] = '\0';
		char *eol = strstr(response, "\r\n");

		if (eol != NULL) {
			*eol = '\0';
		}
		LOG_INF("SOS report delivered, server replied: %s", response);
		return 0;
	}

	LOG_ERR("No response from server: %d", -errno);
	return -EIO;
}

static void sos_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	for (int attempt = 1; attempt <= SOS_MAX_ATTEMPTS; attempt++) {
		if (!wifi_net_is_connected()) {
			LOG_WRN("SOS attempt %d/%d: WiFi not connected",
				attempt, SOS_MAX_ATTEMPTS);
		} else if (sos_post_once() == 0) {
			return;
		}

		if (attempt < SOS_MAX_ATTEMPTS) {
			k_sleep(SOS_RETRY_DELAY);
		}
	}

	LOG_ERR("SOS report failed after %d attempts", SOS_MAX_ATTEMPTS);
}

void sos_report_init(void)
{
	k_work_queue_init(&sos_wq);
	k_work_queue_start(&sos_wq, sos_wq_stack, K_THREAD_STACK_SIZEOF(sos_wq_stack),
			   K_PRIO_PREEMPT(10), NULL);
	k_work_init(&sos_work, sos_work_handler);
}

void sos_report_trigger(void)
{
	k_work_submit_to_queue(&sos_wq, &sos_work);
}
