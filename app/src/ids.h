#ifndef IDS_H
#define IDS_H

#include <stddef.h>
#include <stdint.h>

/*
 * Identifiers for the telemetry contract. The server validates messageId and
 * eventId only as non-empty strings of at most 100 characters, so these are
 * deliberately plain and human-readable rather than ULIDs.
 *
 * The important property is that they are REPRODUCIBLE: a retry after a reset
 * must reuse the identifier it was first assigned, or server-side dedupe
 * cannot recognise the replay and the event is stored twice. That rules out
 * anything random or derived from the current time, so identifiers are built
 * from a persisted boot counter plus a per-boot sequence, and are stored
 * alongside the queued event they belong to.
 */

#define IDS_MAX_LEN 48

/**
 * @brief Load the persisted boot counter and increment it for this boot.
 *        Call once at startup, after settings are loaded.
 */
void ids_init(void);

/**
 * @brief The boot counter for this boot.
 */
uint32_t ids_boot_count(void);

/**
 * @brief Allocate the next identifier, unique for this device across reboots.
 *
 * @param prefix Short tag, e.g. "evt" or "msg".
 * @param buf    Destination, at least IDS_MAX_LEN bytes.
 * @param len    Size of buf.
 */
void ids_next(const char *prefix, char *buf, size_t len);

#endif /* IDS_H */
