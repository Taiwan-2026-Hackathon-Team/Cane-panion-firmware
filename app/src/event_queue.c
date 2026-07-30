#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "event_queue.h"

LOG_MODULE_REGISTER(event_queue, LOG_LEVEL_INF);

#define QUEUE_SUBTREE "cane/q"

static struct cane_event slots[EVENT_QUEUE_SLOTS];
static size_t slot_count;
static struct k_mutex queue_lock;

static void slot_key(size_t index, char *buf, size_t len)
{
	(void)snprintf(buf, len, QUEUE_SUBTREE "/%u", (unsigned int)index);
}

static int queue_load(const char *key, size_t len, settings_read_cb read_cb,
		      void *cb_arg)
{
	const char *next;
	size_t index;

	if (settings_name_next(key, &next) == 0) {
		return -ENOENT;
	}
	if (len != sizeof(struct cane_event)) {
		/* A struct layout change between firmware builds -- discard
		 * rather than reinterpret stale bytes as an event. */
		LOG_WRN("Ignoring queued event of unexpected size %zu", len);
		return 0;
	}

	index = (size_t)strtoul(key, NULL, 10);
	if (index >= EVENT_QUEUE_SLOTS) {
		return 0;
	}
	if (read_cb(cb_arg, &slots[index], len) < 0) {
		return -EIO;
	}
	if (index + 1 > slot_count) {
		slot_count = index + 1;
	}
	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(cane_queue, QUEUE_SUBTREE, NULL, queue_load, NULL, NULL);

/* Drop the @p n oldest events, rewrite the survivors under their new indices
 * and erase the now-unused tail keys. Caller holds queue_lock. */
static void drop_oldest_locked(size_t n)
{
	char key[32];

	if (n > slot_count) {
		n = slot_count;
	}
	if (n == 0) {
		return;
	}

	memmove(&slots[0], &slots[n], sizeof(slots[0]) * (slot_count - n));

	for (size_t i = 0; i < slot_count - n; i++) {
		slot_key(i, key, sizeof(key));
		(void)settings_save_one(key, &slots[i], sizeof(slots[i]));
	}
	for (size_t i = slot_count - n; i < slot_count; i++) {
		slot_key(i, key, sizeof(key));
		(void)settings_delete(key);
	}

	slot_count -= n;
}

void event_queue_init(void)
{
	char key[32];
	size_t kept = 0;

	k_mutex_init(&queue_lock);

	/* Compact out empty slots. A hole appears when one persisted record was
	 * discarded (size mismatch after a layout change) while a later index
	 * loaded fine; the zeroed gap would otherwise be sent as an event with
	 * an empty eventType and eventData, which the server rejects -- taking
	 * the real events in the batch down with it. */
	for (size_t i = 0; i < slot_count; i++) {
		if (slots[i].event_type[0] == '\0') {
			continue;
		}
		if (kept != i) {
			slots[kept] = slots[i];
		}
		kept++;
	}
	if (kept != slot_count) {
		LOG_WRN("Compacted %zu empty slot(s) out of the recovered queue",
			slot_count - kept);
		for (size_t i = 0; i < kept; i++) {
			slot_key(i, key, sizeof(key));
			(void)settings_save_one(key, &slots[i], sizeof(slots[i]));
		}
		for (size_t i = kept; i < slot_count; i++) {
			slot_key(i, key, sizeof(key));
			(void)settings_delete(key);
		}
		slot_count = kept;
	}

	if (slot_count > 0) {
		/* Events recorded before a reset: their uptime stamps refer to
		 * a previous boot, so they are no longer meaningful. Treat them
		 * as having happened at boot -- late, but the server bounds only
		 * future timestamps, so a slightly late one is accepted. */
		for (size_t i = 0; i < slot_count; i++) {
			slots[i].uptime_ms = 0;
			slots[i].location_uptime_ms = 0;
		}
		LOG_WRN("%zu event(s) recovered from flash after reset",
			slot_count);
	}
}

int event_queue_push(struct cane_event *event)
{
	char key[32];
	int ret;

	k_mutex_lock(&queue_lock, K_FOREVER);

	if (slot_count == EVENT_QUEUE_SLOTS) {
		/* Full: drop the oldest. Shifting rewrites every slot, but this
		 * only happens after 8 undelivered events, which means the
		 * network has been down for a long time already. */
		LOG_WRN("Event queue full -- dropping the oldest entry");
		drop_oldest_locked(1);
	}

	slots[slot_count] = *event;
	slot_key(slot_count, key, sizeof(key));

	ret = settings_save_one(key, &slots[slot_count], sizeof(slots[slot_count]));
	if (ret != 0) {
		/* Keep it in RAM regardless -- an unpersisted event can still be
		 * delivered, it just will not survive a reset. */
		LOG_ERR("Could not persist event %s (%d); it will be lost if "
			"the board resets before delivery",
			event->event_id, ret);
	}

	slot_count++;
	k_mutex_unlock(&queue_lock);
	return ret;
}

size_t event_queue_count(void)
{
	size_t count;

	k_mutex_lock(&queue_lock, K_FOREVER);
	count = slot_count;
	k_mutex_unlock(&queue_lock);
	return count;
}

bool event_queue_get(size_t index, struct cane_event *out)
{
	bool valid = false;

	k_mutex_lock(&queue_lock, K_FOREVER);
	if (index < slot_count) {
		*out = slots[index];
		valid = true;
	}
	k_mutex_unlock(&queue_lock);
	return valid;
}

void event_queue_remove(size_t n)
{
	k_mutex_lock(&queue_lock, K_FOREVER);
	drop_oldest_locked(n);
	k_mutex_unlock(&queue_lock);
}
