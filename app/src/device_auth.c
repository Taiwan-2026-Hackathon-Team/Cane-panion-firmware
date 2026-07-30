#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "device_auth.h"
#include "http_client.h"
#include "jsonlite.h"
#include "wall_clock.h"

LOG_MODULE_REGISTER(device_auth, LOG_LEVEL_INF);

#define CRED_KEY "cane/dev/cred"
#define CRED_MAX 64      /* 32 random bytes, base64url -> 43 chars */
#define RESPONSE_MAX 1024 /* ~145 bytes of headers plus a ~300-byte JWT */

/* Renew this far ahead of expiry so a request cannot be rejected by a token
 * that lapsed between the check and the server receiving it. */
#define TOKEN_SKEW_MS 60000

#define ACTIVATE_PATH "/api/v1/firmware/devices/activate"
#define SESSION_PATH  "/api/v1/firmware/session"

static char credential[CRED_MAX];
static char token[DEVICE_AUTH_TOKEN_MAX];
static int64_t token_expires_uptime_ms;
static struct k_mutex auth_lock;

static int credential_load(const char *key, size_t len, settings_read_cb read_cb,
			   void *cb_arg)
{
	ssize_t got;

	/* The handler subtree is the whole key, so settings passes an empty
	 * remainder. Anything else is a deeper key that is not ours. */
	if (key != NULL && *key != '\0') {
		return -ENOENT;
	}
	if (len >= sizeof(credential)) {
		return -EINVAL;
	}

	got = read_cb(cb_arg, credential, len);
	if (got < 0) {
		return -EIO;
	}
	credential[got] = '\0';
	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(cane_cred, CRED_KEY, NULL, credential_load, NULL, NULL);

void device_auth_init(void)
{
	k_mutex_init(&auth_lock);

	if (credential[0] != '\0') {
		LOG_INF("Device credential restored from flash");
	} else {
		LOG_INF("No stored credential -- will activate on first report");
	}
}

/* Adopt the server's clock. This is the only trustworthy time source until
 * GNSS gets a fix, and every event timestamp depends on it. */
static void adopt_server_time(const char *body)
{
	char stamp[40];
	int64_t epoch_ms;

	if (json_get_string(body, "serverTime", stamp, sizeof(stamp)) != 0) {
		return;
	}
	if (rfc3339_to_epoch_ms(stamp, &epoch_ms) != 0) {
		LOG_WRN("Could not parse serverTime '%s'", stamp);
		return;
	}
	wall_clock_set(epoch_ms);
}

static int activate(void)
{
	char body[192];
	char response[RESPONSE_MAX];
	struct http_response result;
	int ret;

	(void)snprintf(body, sizeof(body),
		       "{\"deviceId\":\"%s\",\"batteryLevel\":%d,"
		       "\"firmwareVersion\":\"%s\"}",
		       CONFIG_CANE_DEVICE_UUID, 100, CONFIG_CANE_FIRMWARE_VERSION);

	ret = http_post_json(ACTIVATE_PATH, NULL, body, response,
			     sizeof(response), &result);
	if (ret != 0) {
		return ret;
	}

	if (result.status == 404) {
		/* The device row must be created first via POST /api/v1/devices
		 * with a user token; activation only provisions credentials for
		 * a device that already exists. */
		LOG_ERR("Server does not know device %s -- register it before "
			"activating", CONFIG_CANE_DEVICE_UUID);
		return -ENOENT;
	}
	if (result.status < 200 || result.status >= 300) {
		LOG_ERR("Activate failed: HTTP %d", result.status);
		return -EIO;
	}

	adopt_server_time(result.body);

	ret = json_get_string(result.body, "credential", credential,
			      sizeof(credential));
	if (ret != 0) {
		LOG_ERR("Activate response had no usable credential (%d)", ret);
		credential[0] = '\0';
		return -EBADMSG;
	}

	/* Persist immediately: this value is unrecoverable from the server. */
	ret = settings_save_one(CRED_KEY, credential, strlen(credential));
	if (ret != 0) {
		LOG_ERR("Could not persist device credential (%d) -- a reset "
			"will require re-activation", ret);
	}

	LOG_INF("Device activated");
	return 0;
}

static int create_session(void)
{
	char body[192];
	char response[RESPONSE_MAX];
	struct http_response result;
	int64_t expires_in_s;
	int ret;

	(void)snprintf(body, sizeof(body),
		       "{\"deviceId\":\"%s\",\"credential\":\"%s\"}",
		       CONFIG_CANE_DEVICE_UUID, credential);

	ret = http_post_json(SESSION_PATH, NULL, body, response,
			     sizeof(response), &result);
	if (ret != 0) {
		return ret;
	}

	if (result.status == 401) {
		/* The stored credential is stale -- most likely the device was
		 * re-activated elsewhere. Drop it so the next attempt starts
		 * from activation. */
		LOG_WRN("Stored credential rejected; discarding it");
		credential[0] = '\0';
		(void)settings_delete(CRED_KEY);
		return -EACCES;
	}
	if (result.status < 200 || result.status >= 300) {
		LOG_ERR("Session failed: HTTP %d", result.status);
		return -EIO;
	}

	ret = json_get_string(result.body, "accessToken", token, sizeof(token));
	if (ret != 0) {
		LOG_ERR("Session response had no accessToken (%d)", ret);
		token[0] = '\0';
		return -EBADMSG;
	}

	if (json_get_int(result.body, "expiresIn", &expires_in_s) != 0 ||
	    expires_in_s <= 0) {
		/* Fall back to the documented 15 minutes. */
		expires_in_s = 900;
	}
	token_expires_uptime_ms = k_uptime_get() + expires_in_s * 1000;

	LOG_INF("Device session established, valid for %llds", expires_in_s);
	return 0;
}

int device_auth_bearer(char *out, size_t out_len)
{
	int ret = 0;

	k_mutex_lock(&auth_lock, K_FOREVER);

	if (token[0] != '\0' &&
	    k_uptime_get() + TOKEN_SKEW_MS < token_expires_uptime_ms) {
		goto done;
	}

	if (credential[0] == '\0') {
		ret = activate();
		if (ret != 0) {
			goto done;
		}
	}

	ret = create_session();
	if (ret == -EACCES) {
		/* Credential was rejected and cleared; activate and retry once
		 * so a stale credential self-heals without a reflash. */
		ret = activate();
		if (ret == 0) {
			ret = create_session();
		}
	}

done:
	if (ret == 0) {
		if (strlen(token) >= out_len) {
			ret = -ENOSPC;
		} else {
			strcpy(out, token);
		}
	}
	k_mutex_unlock(&auth_lock);
	return ret;
}

void device_auth_invalidate(void)
{
	k_mutex_lock(&auth_lock, K_FOREVER);
	token[0] = '\0';
	token_expires_uptime_ms = 0;
	k_mutex_unlock(&auth_lock);
}
