#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <errno.h>
#include <stdio.h>
#include <time.h>

#include "wall_clock.h"

LOG_MODULE_REGISTER(wall_clock, LOG_LEVEL_INF);

/* Unix ms - uptime ms. Written once per sync, read from other threads. */
static int64_t clock_offset_ms;
static bool clock_valid;
static struct k_spinlock clock_lock;

void wall_clock_set(int64_t epoch_ms)
{
	k_spinlock_key_t key = k_spin_lock(&clock_lock);
	bool first = !clock_valid;
	int64_t previous = clock_offset_ms;

	clock_offset_ms = epoch_ms - k_uptime_get();
	clock_valid = true;
	k_spin_unlock(&clock_lock, key);

	if (first) {
		LOG_INF("Wall clock acquired: %lld", epoch_ms);
	} else {
		/* A large jump means one of our sources is wrong; worth seeing
		 * because every event timestamp depends on it. */
		int64_t drift = clock_offset_ms - previous;

		if (drift > 5000 || drift < -5000) {
			LOG_WRN("Wall clock stepped by %lld ms", drift);
		}
	}
}

bool wall_clock_is_valid(void)
{
	k_spinlock_key_t key = k_spin_lock(&clock_lock);
	bool valid = clock_valid;

	k_spin_unlock(&clock_lock, key);
	return valid;
}

int64_t wall_clock_from_uptime(int64_t uptime_ms)
{
	k_spinlock_key_t key = k_spin_lock(&clock_lock);
	bool valid = clock_valid;
	int64_t offset = clock_offset_ms;

	k_spin_unlock(&clock_lock, key);

	if (!valid) {
		return -1;
	}
	return offset + uptime_ms;
}

int64_t wall_clock_now_ms(void)
{
	return wall_clock_from_uptime(k_uptime_get());
}

int wall_clock_format(int64_t epoch_ms, char *buf, size_t len)
{
	time_t seconds;
	struct tm tm_utc;

	if (epoch_ms < 0) {
		return -EINVAL;
	}
	if (len < WALL_CLOCK_RFC3339_LEN) {
		return -ENOSPC;
	}

	seconds = (time_t)(epoch_ms / 1000);
	if (gmtime_r(&seconds, &tm_utc) == NULL) {
		return -EINVAL;
	}

	/* Second precision on purpose: the server parses RFC3339 and we gain
	 * nothing from fractional seconds on a clock this approximate. */
	(void)snprintf(buf, len, "%04d-%02d-%02dT%02d:%02d:%02dZ",
		       tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
		       tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
	return 0;
}
