#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/socket.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "http_client.h"

LOG_MODULE_REGISTER(http_client, LOG_LEVEL_INF);

/* The device JWT alone is ~300 bytes, so the old 512-byte request buffer would
 * have silently truncated the Authorization header. This is a stack local, so
 * the size costs no static RAM. */
#define REQUEST_MAX 1024
#define SOCKET_TIMEOUT_S 10

static int send_all(int sock, const char *data, size_t len)
{
	while (len > 0) {
		ssize_t sent = zsock_send(sock, data, len, 0);

		if (sent <= 0) {
			return -errno;
		}
		data += sent;
		len -= sent;
	}
	return 0;
}

/* Reads until the peer closes. Returns bytes read, or -E2BIG if the response
 * did not fit -- treated as a failure rather than parsed, since a truncated
 * body cannot be trusted. */
static int recv_until_close(int sock, char *buf, size_t buf_len)
{
	size_t total = 0;

	while (total < buf_len - 1) {
		ssize_t got = zsock_recv(sock, buf + total, buf_len - 1 - total, 0);

		if (got == 0) {
			break;
		}
		if (got < 0) {
			return -errno;
		}
		total += (size_t)got;
	}
	buf[total] = '\0';

	if (total >= buf_len - 1) {
		return -E2BIG;
	}
	return (int)total;
}

static int parse_response(char *buf, size_t len, struct http_response *out)
{
	char *separator;
	int major, minor, status;

	if (sscanf(buf, "HTTP/%d.%d %d", &major, &minor, &status) != 3) {
		return -EBADMSG;
	}

	out->status = status;

	/* Headers end at the first blank line; everything after is the body. */
	separator = strstr(buf, "\r\n\r\n");
	if (separator != NULL) {
		out->body = separator + 4;
	} else {
		separator = strstr(buf, "\n\n");
		out->body = (separator != NULL) ? separator + 2 : buf + len;
	}
	out->body_len = strlen(out->body);
	return 0;
}

int http_post_json(const char *path, const char *bearer, const char *body,
		   char *buf, size_t buf_len, struct http_response *out)
{
	char request[REQUEST_MAX];
	struct sockaddr_in addr = {
		.sin_family = AF_INET,
		.sin_port = htons(CONFIG_CANE_API_PORT),
	};
	struct timeval timeout = { .tv_sec = SOCKET_TIMEOUT_S };
	int sock;
	int ret;
	int written;

	if (zsock_inet_pton(AF_INET, CONFIG_CANE_API_HOST, &addr.sin_addr) != 1) {
		LOG_ERR("Invalid server address: %s", CONFIG_CANE_API_HOST);
		return -EINVAL;
	}

	written = snprintf(request, sizeof(request),
			   "POST %s HTTP/1.1\r\n"
			   "Host: %s:%d\r\n"
			   "Content-Type: application/json\r\n"
			   "Accept: application/json\r\n"
			   "%s%s%s"
			   "Content-Length: %zu\r\n"
			   "Connection: close\r\n"
			   "\r\n"
			   "%s",
			   path,
			   CONFIG_CANE_API_HOST, CONFIG_CANE_API_PORT,
			   bearer ? "Authorization: Bearer " : "",
			   bearer ? bearer : "",
			   bearer ? "\r\n" : "",
			   strlen(body),
			   body);
	if (written < 0 || written >= (int)sizeof(request)) {
		LOG_ERR("Request too large for %d-byte buffer (needed %d)",
			REQUEST_MAX, written);
		return -E2BIG;
	}

	sock = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (sock < 0) {
		return -errno;
	}

	(void)zsock_setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
	(void)zsock_setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

	if (zsock_connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		ret = -errno;
		LOG_WRN("connect() to %s:%d failed (%d)",
			CONFIG_CANE_API_HOST, CONFIG_CANE_API_PORT, ret);
		zsock_close(sock);
		return ret;
	}

	ret = send_all(sock, request, (size_t)written);
	if (ret != 0) {
		LOG_WRN("send() failed (%d)", ret);
		zsock_close(sock);
		return ret;
	}

	ret = recv_until_close(sock, buf, buf_len);
	zsock_close(sock);

	if (ret < 0) {
		LOG_WRN("recv() failed (%d)", ret);
		return ret;
	}
	if (ret == 0) {
		return -ENODATA;
	}

	return parse_response(buf, (size_t)ret, out);
}
