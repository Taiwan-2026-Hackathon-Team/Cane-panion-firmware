#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "device_auth.h"
#include "event_queue.h"
#include "gnss.h"
#include "ids.h"
#include "sos_report.h"
#include "telemetry.h"
#include "wifi_net.h"

LOG_MODULE_REGISTER(sos_report, LOG_LEVEL_INF);

/*
 * The firmware detects one thing: a fall happened, or it did not. There is no
 * graded severity to report and no decision to make here.
 *
 * The server's contract nevertheless requires an eventType and a severity on
 * every event, and its newAlertForEvent() raises the caregiver-visible FALL
 * alert only for FALL_DETECTED at CRITICAL. So these are fixed constants, not
 * parameters -- nothing in this firmware may vary them, because any other pair
 * would store the event and silently create no alert.
 */
#define FALL_EVENT_TYPE "FALL_DETECTED"
#define FALL_SEVERITY   "CRITICAL"

/* Delivery is retried on this schedule while anything is queued. A fall is
 * worth far more persistence than ordinary telemetry, but not a hot loop. */
static const int32_t backoff_s[] = { 2, 5, 15, 60, 300 };

#define MAX_LOCATION_AGE_MS (5 * 60 * 1000)

static K_THREAD_STACK_DEFINE(sos_wq_stack, 6144);
static struct k_work_q sos_wq;
static struct k_work sos_work;

static void attach_location(struct cane_event *event)
{
	struct gnss_fix fix;

	if (!gnss_get_fix(&fix, MAX_LOCATION_AGE_MS)) {
		/* No fix, or too old. The location object is optional in the
		 * contract, and a wrong position on a fall alert is worse than
		 * none -- it would send help to the wrong place. */
		LOG_WRN("No recent GNSS fix; reporting the fall without a "
			"location");
		event->has_location = false;
		return;
	}

	event->has_location = true;
	event->latitude = fix.latitude;
	event->longitude = fix.longitude;
	event->accuracy_m = gnss_hdop_to_accuracy_m(fix.hdop);
	event->location_uptime_ms = fix.uptime_ms;

	(void)snprintf(event->data, sizeof(event->data),
		       "{\"source\":\"imu\",\"hdop\":%.1f,"
		       "\"satellites\":%d,\"bootCount\":%u}",
		       fix.hdop, fix.satellites, ids_boot_count());
}

static void sos_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	size_t attempt = 0;

	while (event_queue_count() > 0) {
		if (!wifi_net_is_connected()) {
			LOG_WRN("Waiting for WiFi before reporting");
		} else {
			int ret = telemetry_submit_pending();

			if (ret == 0 || ret == -EPERM) {
				/* Either delivered or permanently rejected --
				 * that batch is gone from the queue. Events
				 * that did not fit in it, or arrived while it
				 * was in flight, are still queued: go again
				 * without backing off. */
				if (ret == 0) {
					LOG_INF("Fall report delivered");
				} else {
					LOG_ERR("Fall report rejected outright "
						"-- dropped");
				}
				if (event_queue_count() == 0) {
					return;
				}
				attempt = 0;
				continue;
			}
		}

		int32_t delay = backoff_s[MIN(attempt, ARRAY_SIZE(backoff_s) - 1)];

		attempt++;
		LOG_INF("Retrying fall report in %ds (attempt %zu)",
			delay, attempt + 1);
		k_sleep(K_SECONDS(delay));
	}
}

void sos_report_init(void)
{
	int ret;

	/* Everything persistent -- the device credential, the boot counter and
	 * any undelivered events -- comes from here, so it must load first. */
	ret = settings_subsys_init();
	if (ret != 0) {
		LOG_ERR("settings init failed (%d); credentials and queued "
			"events will not survive a reset", ret);
	} else {
		ret = settings_load();
		if (ret != 0) {
			LOG_ERR("settings load failed (%d)", ret);
		}
	}

	ids_init();
	device_auth_init();
	event_queue_init();

	k_work_queue_init(&sos_wq);
	k_work_queue_start(&sos_wq, sos_wq_stack, K_THREAD_STACK_SIZEOF(sos_wq_stack),
			   K_PRIO_PREEMPT(10), NULL);
	k_work_init(&sos_work, sos_work_handler);

	/* Events recovered from flash mean a previous boot never delivered a
	 * fall. Push them out as soon as the network is up. */
	if (event_queue_count() > 0) {
		k_work_submit_to_queue(&sos_wq, &sos_work);
	}
}

void sos_report_trigger(void)
{
	struct cane_event event = { 0 };

	strncpy(event.event_type, FALL_EVENT_TYPE, sizeof(event.event_type) - 1);
	strncpy(event.severity, FALL_SEVERITY, sizeof(event.severity) - 1);
	event.uptime_ms = k_uptime_get();

	ids_next("evt", event.event_id, sizeof(event.event_id));

	/* eventData must be a non-empty JSON object or the server rejects the
	 * event outright. attach_location() fills in the GNSS-derived version
	 * when a fix exists; this is the fallback. */
	(void)snprintf(event.data, sizeof(event.data),
		       "{\"source\":\"imu\",\"locationAvailable\":false,"
		       "\"bootCount\":%u}", ids_boot_count());

	attach_location(&event);

	/* Persist before any network attempt: a hard fall can reset the board,
	 * and the event must outlive that. */
	(void)event_queue_push(&event);

	LOG_INF("Fall event %s queued", event.event_id);
	k_work_submit_to_queue(&sos_wq, &sos_work);
}
