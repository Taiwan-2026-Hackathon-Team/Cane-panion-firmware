#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "device_auth.h"
#include "event_queue.h"
#include "http_client.h"
#include "ids.h"
#include "jsonlite.h"
#include "telemetry.h"
#include "wall_clock.h"

LOG_MODULE_REGISTER(telemetry, LOG_LEVEL_INF);

#define TELEMETRY_PATH_MAX 96
/* A full queue of 8 located events runs to roughly 2.6 kB. Static rather than
 * stack: it is far too big for the work-queue thread, and this path is
 * serialized by that single work queue anyway. */
#define BODY_MAX 3072
#define RESPONSE_MAX 512

/* Appends to buf at *offset, keeping track of overflow. */
static void append(char *buf, size_t len, size_t *offset, const char *fmt, ...)
{
	va_list args;
	int written;

	if (*offset >= len) {
		return;
	}

	va_start(args, fmt);
	written = vsnprintf(buf + *offset, len - *offset, fmt, args);
	va_end(args);

	if (written < 0) {
		*offset = len;
		return;
	}
	*offset += (size_t)written;
}

static int build_batch(char *body, size_t len, const char *message_id,
		       size_t max_events, size_t *included)
{
	size_t offset = 0;
	size_t count = event_queue_count();
	struct cane_event event;
	char stamp[WALL_CLOCK_RFC3339_LEN];
	int64_t now_ms = wall_clock_now_ms();

	*included = 0;

	/* Cap at the count pinned when this messageId was allocated: a retry
	 * must replay the same contents under the same key, or server-side
	 * dedupe would swallow any event added in between. */
	if (count > max_events) {
		count = max_events;
	}
	if (count == 0) {
		return -ENOENT;
	}

	/* sentAt and recordedAt are mandatory server-side, and a batch with no
	 * clock would be rejected outright. Auth normally supplies the clock
	 * before we ever get here. */
	if (now_ms < 0 || wall_clock_format(now_ms, stamp, sizeof(stamp)) != 0) {
		LOG_ERR("No wall clock yet -- cannot timestamp a batch");
		return -EAGAIN;
	}

	append(body, len, &offset, "{\"messageId\":\"%s\",\"sentAt\":\"%s\","
	       "\"events\":[", message_id, stamp);

	for (size_t i = 0; i < count; i++) {
		size_t event_start = offset;
		int64_t recorded_ms;

		if (!event_queue_get(i, &event)) {
			break;
		}

		recorded_ms = wall_clock_from_uptime(event.uptime_ms);
		if (recorded_ms < 0 || recorded_ms > now_ms) {
			/* Never claim an event happened in the future: the
			 * server rejects anything more than 5 minutes ahead. */
			recorded_ms = now_ms;
		}
		(void)wall_clock_format(recorded_ms, stamp, sizeof(stamp));

		append(body, len, &offset,
		       "%s{\"eventId\":\"%s\",\"eventType\":\"%s\","
		       "\"severity\":\"%s\",\"recordedAt\":\"%s\","
		       "\"eventData\":%s",
		       (i > 0) ? "," : "",
		       event.event_id, event.event_type, event.severity,
		       stamp, event.data);

		if (event.has_location) {
			int64_t fix_ms = wall_clock_from_uptime(event.location_uptime_ms);

			if (fix_ms < 0 || fix_ms > now_ms) {
				fix_ms = recorded_ms;
			}
			(void)wall_clock_format(fix_ms, stamp, sizeof(stamp));

			append(body, len, &offset,
			       ",\"location\":{\"locationId\":\"loc-%s\","
			       "\"latitude\":%.6f,\"longitude\":%.6f,"
			       "\"accuracyMeters\":%.1f,\"recordedAt\":\"%s\"}",
			       event.event_id,
			       event.latitude, event.longitude,
			       event.accuracy_m, stamp);
		}

		append(body, len, &offset, "}");

		/* Reserve room for the closing "]}" too. If this event did not
		 * fit, roll it back and send what we have -- a valid batch of
		 * fewer events beats a truncated one, and the remainder stays
		 * queued for the next attempt. */
		if (offset + 2 >= len) {
			body[event_start] = '\0';
			offset = event_start;
			LOG_WRN("Batch full; sending %zu of %zu events", i, count);
			break;
		}

		*included = i + 1;
	}

	if (*included == 0) {
		/* Not even one event fit; nothing valid to send. */
		LOG_ERR("First event did not fit in %d bytes", BODY_MAX);
		return -E2BIG;
	}

	append(body, len, &offset, "]}");

	if (offset >= len) {
		LOG_ERR("Batch did not fit in %d bytes", BODY_MAX);
		return -E2BIG;
	}
	return 0;
}

static int submit_once(const char *message_id, const char *bearer,
		       size_t max_events, size_t *included)
{
	static char body[BODY_MAX];
	char path[TELEMETRY_PATH_MAX];
	char response[RESPONSE_MAX];
	char status[32];
	struct http_response result;
	int ret;

	ret = build_batch(body, sizeof(body), message_id, max_events, included);
	if (ret != 0) {
		return ret;
	}

	(void)snprintf(path, sizeof(path),
		       "/api/v1/firmware/devices/%s/telemetry",
		       CONFIG_CANE_DEVICE_UUID);

	ret = http_post_json(path, bearer, body, response, sizeof(response),
			     &result);
	if (ret != 0) {
		return ret;
	}

	if (result.status == 401) {
		return -EACCES;
	}
	if (result.status == 200 || result.status == 207) {
		if (json_get_string(result.body, "status", status,
				    sizeof(status)) == 0) {
			/* PARTIALLY_ACCEPTED means some item was rejected.
			 * Retrying cannot help -- the payload is what it is --
			 * so the batch is still considered delivered. */
			LOG_INF("Batch %s: %s", message_id, status);
			if (strcmp(status, "ACCEPTED") != 0) {
				LOG_WRN("Server rejected part of the batch; "
					"check the payload against its enums");
			}
		}

		/* Adopt serverTime: cheap, and keeps the clock honest. */
		if (json_get_string(result.body, "serverTime", status,
				    sizeof(status)) == 0) {
			int64_t epoch_ms;

			if (rfc3339_to_epoch_ms(status, &epoch_ms) == 0) {
				wall_clock_set(epoch_ms);
			}
		}
		return 0;
	}
	if (result.status >= 400 && result.status < 500) {
		LOG_ERR("Batch permanently rejected: HTTP %d -- %s",
			result.status, result.body);
		return -EPERM;
	}

	LOG_WRN("Server error HTTP %d; will retry", result.status);
	return -EIO;
}

int telemetry_submit_pending(void)
{
	/* One messageId per delivery attempt sequence, allocated once and held
	 * for every retry: the whole point of the server's dedupe is that a
	 * replay carries the SAME key. The batch size is pinned at the same
	 * moment, so a retry replays exactly the events the key was minted
	 * for -- anything queued later waits for the next messageId. */
	static char message_id[IDS_MAX_LEN];
	static size_t batch_target;
	char bearer[DEVICE_AUTH_TOKEN_MAX];
	size_t included = 0;
	int ret;

	if (event_queue_count() == 0) {
		return 0;
	}

	if (message_id[0] == '\0') {
		ids_next("msg", message_id, sizeof(message_id));
		batch_target = event_queue_count();
	}

	ret = device_auth_bearer(bearer, sizeof(bearer));
	if (ret != 0) {
		LOG_WRN("No device token available (%d)", ret);
		return -EACCES;
	}

	ret = submit_once(message_id, bearer, batch_target, &included);

	if (ret == -EACCES) {
		/* Token lapsed -- likely idle longer than its 15-minute life.
		 * Re-authenticate and try the same messageId once more. */
		LOG_INF("Device token rejected; re-authenticating");
		device_auth_invalidate();

		ret = device_auth_bearer(bearer, sizeof(bearer));
		if (ret == 0) {
			ret = submit_once(message_id, bearer, batch_target,
					  &included);
		} else {
			ret = -EACCES;
		}
	}

	if (ret == 0 || ret == -EPERM) {
		/* Delivered, or never deliverable. Drop exactly the events
		 * that were in the batch: anything rolled back for size, or
		 * queued while this delivery was in flight, stays for the
		 * next batch. */
		event_queue_remove(included);
		message_id[0] = '\0';
		batch_target = 0;
	}

	return ret;
}
