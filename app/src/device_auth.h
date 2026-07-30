#ifndef DEVICE_AUTH_H
#define DEVICE_AUTH_H

#include <stddef.h>

/*
 * Device authentication against the firmware API.
 *
 *   POST /api/v1/firmware/devices/activate  -> credential (issued ONCE)
 *   POST /api/v1/firmware/session           -> accessToken (15-minute TTL)
 *
 * The credential is stored server-side only as a bcrypt hash, so it can never
 * be retrieved again; losing it means the device must be re-activated. It is
 * therefore written to flash (settings) as soon as it arrives.
 *
 * The 15-minute token TTL matters more than it looks: a cane can sit idle for
 * hours and then need to report a fall immediately. Rather than waking the
 * radio to refresh on a timer, the token is renewed lazily -- whoever needs to
 * send something asks for a bearer and pays the refresh cost then.
 */

/**
 * @brief Load any persisted credential. Call once at startup after settings
 *        are loaded.
 */
void device_auth_init(void);

/**
 * @brief Obtain a usable bearer token, activating and/or creating a session as
 *        required. Blocking: performs HTTP requests. Requires a network.
 *
 * @param out     Buffer for the token.
 * @param out_len Size of @p out; a device JWT is around 300 bytes, so allow
 *                DEVICE_AUTH_TOKEN_MAX.
 *
 * @return 0 on success, or a negative errno.
 */
#define DEVICE_AUTH_TOKEN_MAX 512
int device_auth_bearer(char *out, size_t out_len);

/**
 * @brief Discard the cached token, forcing a new session on the next call.
 *        Used when the server answers 401.
 */
void device_auth_invalidate(void);

#endif /* DEVICE_AUTH_H */
