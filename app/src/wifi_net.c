#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/net_event.h>
#include <string.h>

#include "wifi_net.h"

LOG_MODULE_REGISTER(wifi_net, LOG_LEVEL_INF);

#define WIFI_RETRY_DELAY K_SECONDS(10)

static struct net_if *sta_iface;
static struct net_mgmt_event_callback wifi_cb;
static struct net_mgmt_event_callback ipv4_cb;
static struct k_work_delayable connect_work;
static bool connected;
static bool have_ipv4;

bool wifi_net_is_connected(void)
{
	return connected && have_ipv4;
}

void wifi_net_log_status(void)
{
	struct wifi_iface_status st = { 0 };

	if (net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, sta_iface, &st,
		     sizeof(st)) != 0) {
		LOG_WRN("Could not read WiFi status");
		return;
	}

	/* RSSI and the negotiated link mode are the difference between "the
	 * firmware is pushing too hard" and "the radio link is simply poor",
	 * which look identical from the frame counters alone. */
	LOG_INF("WiFi: RSSI %d dBm, ch %u, %s, %s, beacon %u",
		st.rssi, st.channel,
		wifi_band_txt(st.band), wifi_link_mode_txt(st.link_mode),
		st.beacon_interval);
}

void wifi_net_disable_power_save(void)
{
	struct wifi_ps_params params = {
		.enabled = WIFI_PS_DISABLED,
		.type = WIFI_PS_PARAM_STATE,
	};
	int ret = net_mgmt(NET_REQUEST_WIFI_PS, sta_iface, &params, sizeof(params));

	if (ret != 0) {
		LOG_WRN("Could not disable WiFi power save: %d", ret);
		return;
	}
	LOG_INF("WiFi power save off");
}

static void do_connect(struct k_work *work)
{
	ARG_UNUSED(work);

	struct wifi_connect_req_params params = {
		.ssid = (const uint8_t *)CONFIG_CANE_WIFI_SSID,
		.ssid_length = strlen(CONFIG_CANE_WIFI_SSID),
		.psk = (const uint8_t *)CONFIG_CANE_WIFI_PSK,
		.psk_length = strlen(CONFIG_CANE_WIFI_PSK),
		.security = WIFI_SECURITY_TYPE_PSK,
		.channel = WIFI_CHANNEL_ANY,
		.band = WIFI_FREQ_BAND_2_4_GHZ,
	};

	LOG_INF("Connecting to WiFi \"%s\"...", CONFIG_CANE_WIFI_SSID);
	int ret = net_mgmt(NET_REQUEST_WIFI_CONNECT, sta_iface, &params, sizeof(params));

	if (ret != 0 && ret != -EALREADY && ret != -EINPROGRESS) {
		LOG_ERR("WiFi connect request failed: %d, retrying", ret);
		k_work_schedule(&connect_work, WIFI_RETRY_DELAY);
	}
}

static void wifi_event_handler(struct net_mgmt_event_callback *cb, uint64_t mgmt_event,
			       struct net_if *iface)
{
	ARG_UNUSED(iface);

	switch (mgmt_event) {
	case NET_EVENT_WIFI_CONNECT_RESULT: {
		const struct wifi_status *status = cb->info;

		if (status->status == 0) {
			connected = true;
			LOG_INF("Connected to \"%s\"", CONFIG_CANE_WIFI_SSID);
			/* Power save is a property of the association, so it
			 * comes back every time we reassociate. Without this a
			 * single AP drop silently returns the radio to modem
			 * sleep and throughput collapses for the rest of the
			 * session with nothing in the log to explain it. */
			wifi_net_disable_power_save();
		} else {
			connected = false;
			LOG_WRN("WiFi connect failed (%d), retrying in 10s "
				"(check CONFIG_CANE_WIFI_SSID/PSK)", status->status);
			k_work_schedule(&connect_work, WIFI_RETRY_DELAY);
		}
		break;
	}
	case NET_EVENT_WIFI_DISCONNECT_RESULT:
		if (connected) {
			LOG_WRN("WiFi disconnected, reconnecting in 10s");
		}
		connected = false;
		have_ipv4 = false;
		k_work_schedule(&connect_work, WIFI_RETRY_DELAY);
		break;
	default:
		break;
	}
}

static void ipv4_event_handler(struct net_mgmt_event_callback *cb, uint64_t mgmt_event,
			       struct net_if *iface)
{
	ARG_UNUSED(cb);

	if (mgmt_event == NET_EVENT_IPV4_ADDR_ADD) {
		char buf[NET_IPV4_ADDR_LEN];
		const struct in_addr *addr =
			&iface->config.ip.ipv4->unicast[0].ipv4.address.in_addr;

		have_ipv4 = true;
		LOG_INF("Got IPv4 address: %s",
			net_addr_ntop(AF_INET, addr, buf, sizeof(buf)));
	}
}

void wifi_net_init(void)
{
	sta_iface = net_if_get_wifi_sta();
	if (sta_iface == NULL) {
		LOG_ERR("No WiFi station interface found");
		return;
	}

	net_mgmt_init_event_callback(&wifi_cb, wifi_event_handler,
				     NET_EVENT_WIFI_CONNECT_RESULT |
				     NET_EVENT_WIFI_DISCONNECT_RESULT);
	net_mgmt_add_event_callback(&wifi_cb);

	net_mgmt_init_event_callback(&ipv4_cb, ipv4_event_handler, NET_EVENT_IPV4_ADDR_ADD);
	net_mgmt_add_event_callback(&ipv4_cb);

	k_work_init_delayable(&connect_work, do_connect);
	/* Give the WiFi driver a moment to finish bringing the interface up */
	k_work_schedule(&connect_work, K_SECONDS(2));
}
