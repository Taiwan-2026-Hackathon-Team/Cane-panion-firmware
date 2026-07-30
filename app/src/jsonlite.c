#include <zephyr/kernel.h>
#include <zephyr/sys/timeutil.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "jsonlite.h"

/* Locate the value that follows "key": , or NULL. */
static const char *find_value(const char *json, const char *key)
{
	char pattern[64];
	const char *at;

	if (snprintf(pattern, sizeof(pattern), "\"%s\"", key) >= (int)sizeof(pattern)) {
		return NULL;
	}

	at = strstr(json, pattern);
	if (at == NULL) {
		return NULL;
	}

	at += strlen(pattern);
	while (*at == ' ' || *at == '\t' || *at == '\n' || *at == '\r') {
		at++;
	}
	if (*at != ':') {
		return NULL;
	}
	at++;
	while (*at == ' ' || *at == '\t' || *at == '\n' || *at == '\r') {
		at++;
	}
	return at;
}

int json_get_string(const char *json, const char *key, char *out, size_t len)
{
	const char *value = find_value(json, key);
	size_t written = 0;

	if (value == NULL) {
		return -ENOENT;
	}
	if (*value != '"') {
		return -EINVAL;
	}
	value++;

	while (*value != '"') {
		if (*value == '\0') {
			return -EINVAL;
		}
		/* The fields we read (tokens, timestamps, UUIDs, enum names)
		 * never contain escapes, so an escape means we mis-parsed. */
		if (*value == '\\') {
			return -EINVAL;
		}
		if (written + 1 >= len) {
			return -ENOSPC;
		}
		out[written++] = *value++;
	}

	out[written] = '\0';
	return 0;
}

int json_get_int(const char *json, const char *key, int64_t *out)
{
	const char *value = find_value(json, key);
	char *end;
	long long parsed;

	if (value == NULL) {
		return -ENOENT;
	}

	parsed = strtoll(value, &end, 10);
	if (end == value) {
		return -EINVAL;
	}

	*out = (int64_t)parsed;
	return 0;
}

int rfc3339_to_epoch_ms(const char *text, int64_t *epoch_ms)
{
	struct tm tm_utc = { 0 };
	int year, month, day, hour, minute, second;

	if (text == NULL) {
		return -EINVAL;
	}

	/* Fractional seconds and the trailing Z are ignored: Go's default
	 * time.Time marshaller emits nanoseconds on some endpoints and not
	 * others, and we only need second precision. */
	if (sscanf(text, "%4d-%2d-%2dT%2d:%2d:%2d",
		   &year, &month, &day, &hour, &minute, &second) != 6) {
		return -EINVAL;
	}

	tm_utc.tm_year = year - 1900;
	tm_utc.tm_mon = month - 1;
	tm_utc.tm_mday = day;
	tm_utc.tm_hour = hour;
	tm_utc.tm_min = minute;
	tm_utc.tm_sec = second;

	*epoch_ms = (int64_t)timeutil_timegm64(&tm_utc) * 1000;
	return 0;
}
