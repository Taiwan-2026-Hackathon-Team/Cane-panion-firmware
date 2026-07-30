#ifndef JSONLITE_H
#define JSONLITE_H

#include <stddef.h>
#include <stdint.h>

/*
 * Field extraction for the small, flat response bodies this firmware receives
 * (activate, session, telemetry). Zephyr's json_obj_parse() needs a descriptor
 * per message and rejects shapes it was not told about, which makes it brittle
 * against a server that adds a field; these two functions just look up a key.
 *
 * Only suitable for flat objects with distinct key names -- the lookup is a
 * substring search, so it would happily match a key name appearing inside a
 * string value. That holds for every response we consume.
 */

/**
 * @brief Copy the string value of @p key into @p out.
 *
 * @return 0 on success, -ENOENT if absent, -EINVAL if not a string,
 *         -ENOSPC if the value does not fit.
 */
int json_get_string(const char *json, const char *key, char *out, size_t len);

/**
 * @brief Read the integer value of @p key.
 *
 * @return 0 on success, -ENOENT if absent, -EINVAL if not a number.
 */
int json_get_int(const char *json, const char *key, int64_t *out);

/**
 * @brief Parse an RFC3339 UTC timestamp ("2026-07-30T02:25:28Z", with or
 *        without fractional seconds) into Unix milliseconds.
 *
 * @return 0 on success, -EINVAL if unparseable.
 */
int rfc3339_to_epoch_ms(const char *text, int64_t *epoch_ms);

#endif /* JSONLITE_H */
