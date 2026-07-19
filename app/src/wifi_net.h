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

#endif /* WIFI_NET_H */
