#ifndef TELEMETRY_H
#define TELEMETRY_H

/*
 * Batch submission to POST /api/v1/firmware/devices/{deviceId}/telemetry.
 *
 * The firmware never creates alerts. It reports a sensor event and the server
 * decides: FALL_DETECTED at CRITICAL severity is what makes it raise the FALL
 * alert a caregiver sees. That mapping lives in the server's newAlertForEvent(),
 * which is why the event type and severity strings here must match its enums
 * exactly rather than being anything the firmware invents.
 */

/**
 * @brief Attempt to deliver the queued events as one batch.
 *
 * Blocking: authenticates if needed and performs one HTTP request. On
 * acceptance the delivered events are removed from the queue; events that did
 * not fit in the batch, or arrived while it was in flight, stay queued -- so
 * a 0 return does not imply the queue is empty. Check event_queue_count().
 *
 * @return 0 if the server accepted the batch,
 *         -EACCES if authentication failed,
 *         -EPERM on a permanent rejection (4xx) -- do not retry,
 *         other negative errno for transient failures -- worth retrying.
 */
int telemetry_submit_pending(void);

#endif /* TELEMETRY_H */
