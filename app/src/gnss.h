#ifndef GNSS_H
#define GNSS_H

#include <stdbool.h>
#include <stdint.h>

/*
 * GNSS position from the SIM7670G's integrated receiver, over uart1
 * (GPIO17 = ESP32 TX -> modem RX, GPIO18 = ESP32 RX).
 *
 * Note this is the SIM7670/A7670 AT set, NOT the SIM7600 one: power is
 * AT+CGNSSPWR=1 and position is AT+CGNSSINFO. GNSS power does not survive a
 * reset, so it is turned on at every boot.
 *
 * Cold fix takes ~35 s outdoors and never happens indoors, so callers must
 * cope with having no fix and should check how old one is before trusting it.
 */

struct gnss_fix {
	double latitude;
	double longitude;
	double hdop;
	int satellites;
	int64_t uptime_ms; /* when this fix was received */
};

/**
 * @brief Start the GNSS worker: power the receiver and poll for position.
 *        Non-blocking.
 */
void gnss_init(void);

/**
 * @brief Copy the most recent fix.
 *
 * @param out     Destination.
 * @param max_age_ms Reject a fix older than this. Pass 0 to accept any.
 *
 * @return true if a fix within @p max_age_ms was copied.
 */
bool gnss_get_fix(struct gnss_fix *out, int64_t max_age_ms);

/**
 * @brief Convert HDOP to the accuracyMeters figure the API expects.
 *
 * HDOP is dimensionless, so this multiplies by a nominal user-equivalent range
 * error. It is an approximation, not a measurement -- the raw HDOP is also
 * reported in eventData so nothing is lost.
 */
double gnss_hdop_to_accuracy_m(double hdop);

#endif /* GNSS_H */
