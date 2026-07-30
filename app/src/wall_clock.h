#ifndef WALL_CLOCK_H
#define WALL_CLOCK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * The board has no battery-backed RTC, but the server requires an RFC3339
 * `sentAt` on every batch and `recordedAt` on every event. So wall-clock time
 * is learned at runtime -- from the server's `serverTime`, or from GNSS -- and
 * held as an offset against k_uptime_get().
 *
 * Events are therefore recorded as uptime and only converted to a real
 * timestamp when they are sent. An event that happened before we knew the time
 * still gets a correct timestamp, as long as the clock is known by send time.
 */

/**
 * @brief Adopt a wall-clock reference. Safe to call repeatedly; a later,
 *        more-trusted source simply replaces the offset.
 *
 * @param epoch_ms Unix time in milliseconds at the moment of the call.
 */
void wall_clock_set(int64_t epoch_ms);

/**
 * @brief Whether a reference has been adopted yet.
 */
bool wall_clock_is_valid(void);

/**
 * @brief Current Unix time in ms, or -1 if the clock is still unknown.
 */
int64_t wall_clock_now_ms(void);

/**
 * @brief Convert an uptime reading (from k_uptime_get()) to Unix ms,
 *        or -1 if the clock is still unknown.
 */
int64_t wall_clock_from_uptime(int64_t uptime_ms);

/**
 * @brief Format Unix ms as RFC3339 with second precision, e.g.
 *        "2026-07-30T02:25:28Z" -- the format the server parses.
 *
 * @return 0 on success, -EINVAL on a bad timestamp, -ENOSPC if buf is short.
 *         Needs at least WALL_CLOCK_RFC3339_LEN bytes.
 */
#define WALL_CLOCK_RFC3339_LEN 21
int wall_clock_format(int64_t epoch_ms, char *buf, size_t len);

#endif /* WALL_CLOCK_H */
