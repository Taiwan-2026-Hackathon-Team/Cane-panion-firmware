#ifndef WIFI_NET_H
#define WIFI_NET_H

#include <stdbool.h>

/**
 * @brief Start WiFi station: connect to CONFIG_CANE_WIFI_SSID and keep
 *        retrying in the background on failure/disconnect. Non-blocking.
 */
void wifi_net_init(void);

/**
 * @brief Whether we are connected and have an IPv4 address from DHCP.
 */
bool wifi_net_is_connected(void);

/**
 * @brief Turn off WiFi modem sleep for this connection.
 *
 * The radio otherwise parks between the AP's beacons and every packet waits
 * for the next wake-up, which costs far more throughput than the streaming
 * workload can spare. Call it after the link is up; power save is a property
 * of the association, so call it again after a reconnect.
 */
void wifi_net_disable_power_save(void);

/**
 * @brief Log RSSI, channel, band and negotiated link mode once.
 *
 * Tells a congested/weak radio link apart from a sender that is simply
 * pushing more than the link can carry -- the frame counters alone cannot.
 */
void wifi_net_log_status(void);

#endif /* WIFI_NET_H */
