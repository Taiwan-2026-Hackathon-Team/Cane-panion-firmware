#ifndef EVENT_QUEUE_H
#define EVENT_QUEUE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ids.h"

/*
 * Pending sensor events, held in flash so a fall is never lost.
 *
 * A hard fall is exactly the kind of event that can brown out or reset the
 * board, and the server's dedupe only helps if a retry reuses the original
 * identifiers. So an event is written here -- with the identifiers it will be
 * sent under -- BEFORE the first delivery attempt, and removed only once the
 * server has accepted it.
 *
 * Times are stored as uptime, not wall clock, because a fall can happen before
 * the device has ever reached the server and learned what time it is. The
 * conversion happens at send time (see wall_clock.h).
 */

#define EVENT_QUEUE_SLOTS 8
#define EVENT_DATA_MAX 160

/* Written to flash verbatim, so every field is inline -- no pointers. */
struct cane_event {
	char event_id[IDS_MAX_LEN];
	char event_type[24];       /* Server enum, e.g. "FALL_DETECTED" */
	char severity[12];         /* "INFO" | "WARNING" | "CRITICAL" */
	int64_t uptime_ms;         /* k_uptime_get() when it happened */
	char data[EVENT_DATA_MAX]; /* JSON object, must not be empty */

	bool has_location;
	double latitude;
	double longitude;
	double accuracy_m;
	int64_t location_uptime_ms;
};

/**
 * @brief Load persisted events. Call once at startup after settings are loaded.
 */
void event_queue_init(void);

/**
 * @brief Append an event (with its event_id already assigned by the caller)
 *        and persist it before returning. When the queue is full the oldest
 *        entry is dropped, on the grounds that the newest event is the most
 *        actionable.
 *
 * @return 0 on success, negative errno if it could not be stored.
 */
int event_queue_push(struct cane_event *event);

/**
 * @brief Number of events awaiting delivery.
 */
size_t event_queue_count(void);

/**
 * @brief Copy the event at @p index (0 is oldest) into @p out.
 *
 * A copy rather than a borrowed pointer: a concurrent push into a full queue
 * shifts the whole array, so a pointer would not stay valid once the lock is
 * released.
 *
 * @return true if @p index was in range and @p out was filled.
 */
bool event_queue_get(size_t index, struct cane_event *out);

/**
 * @brief Drop the @p n oldest events and erase them from flash. Called with
 *        the number of events the server has accepted (or permanently
 *        rejected) -- never more, so events queued while a delivery was in
 *        flight survive to the next batch.
 */
void event_queue_remove(size_t n);

#endif /* EVENT_QUEUE_H */
