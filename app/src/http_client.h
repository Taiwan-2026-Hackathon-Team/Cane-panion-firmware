#ifndef HTTP_CLIENT_H
#define HTTP_CLIENT_H

#include <stddef.h>

/*
 * A deliberately small HTTP/1.1 POST helper -- just enough for the firmware
 * API, without pulling in Zephyr's full HTTP client.
 *
 * Requests carry `Connection: close`, so responses are read until the peer
 * closes rather than by parsing Content-Length. That cannot disagree with the
 * bytes actually received, and the server closes anyway.
 */

struct http_response {
	int status;        /* HTTP status code, e.g. 200 */
	const char *body;  /* Points into the caller's buffer, NUL-terminated */
	size_t body_len;
};

/**
 * @brief POST a JSON body and read the response.
 *
 * @param path    Request path, e.g. "/api/v1/firmware/session".
 * @param bearer  Bearer token for the Authorization header, or NULL to omit.
 * @param body    JSON request body.
 * @param buf     Scratch buffer receiving the raw response; the returned body
 *                pointer refers into it, so it must outlive @p out.
 * @param buf_len Size of @p buf. Allow for headers as well as the body:
 *                the server's own headers are ~145 bytes.
 * @param out     Parsed result on success.
 *
 * @return 0 on a complete exchange -- check out->status for the HTTP result --
 *         or a negative errno if the request never completed (no route to the
 *         host, timeout, truncated response).
 */
int http_post_json(const char *path, const char *bearer, const char *body,
		   char *buf, size_t buf_len, struct http_response *out);

#endif /* HTTP_CLIENT_H */
