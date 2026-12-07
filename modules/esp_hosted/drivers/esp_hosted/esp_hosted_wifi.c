/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * ESP-Hosted Wi-Fi offload driver for Zephyr (esp-hosted-mcu, RPC V2).
 *
 * The co-processor runs the Wi-Fi stack and Zephyr runs IP. This file is the
 * Zephyr side: two Ethernet-L2 net devices, "sta_if" and "sap_if", whose
 * wifi_mgmt operations and frames go through the co-processor API
 * (esp_hosted_cp.h).
 *
 * Bringing the co-processor up (reset, SDIO enumeration, handshake, Wi-Fi
 * start) takes seconds, so it runs on its own thread; the interfaces stay
 * down until it has completed and supplied the MAC addresses.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/wifi_nm.h>
#include <zephyr/net/conn_mgr/connectivity_wifi_mgmt.h>

#include "esp_hosted_cp.h"
#include "eh_zephyr_port.h"

LOG_MODULE_REGISTER(esp_hosted, CONFIG_WIFI_LOG_LEVEL);

#define BRINGUP_ATTEMPTS   3
#define BRINGUP_BACKOFF_MS 2000
#define BRINGUP_STACK_SIZE 4096
/* How long a connect issued during bring-up waits for it to finish. */
#define CONNECT_WAIT_MS    15000

/* bring_up_evt bits: bring-up finished, successfully or not. */
#define BRINGUP_DONE BIT(0)

struct esp_hosted_if {
	struct net_if *iface;
	uint8_t mac[WIFI_MAC_ADDR_LEN];
	enum wifi_iface_state state;
};

struct esp_hosted_data {
	struct esp_hosted_if ifs[ESP_HOSTED_CP_IF_NUM];
	struct k_mutex lock; /* serializes wifi_mgmt operations */
	bool up;             /* co-processor ready, Wi-Fi started */
	bool disconnecting;  /* STA disconnect requested through wifi_mgmt */
	scan_result_cb_t scan_cb;
	/* TX frames are flattened here; the transport copies them on send. */
	uint8_t tx_buf[NET_ETH_MAX_FRAME_SIZE];
	struct k_mutex tx_lock;
#if defined(CONFIG_NET_STATISTICS_WIFI)
	struct net_stats_wifi stats;
#endif
};

struct esp_hosted_cfg {
	enum esp_hosted_cp_if itf;
};

static struct esp_hosted_data esp_hosted_data;
static const struct esp_hosted_cfg sta_cfg = {.itf = ESP_HOSTED_CP_STA};
static const struct esp_hosted_cfg ap_cfg = {.itf = ESP_HOSTED_CP_AP};

static K_THREAD_STACK_DEFINE(bringup_stack, BRINGUP_STACK_SIZE);
static struct k_thread bringup_thread;
/* Given once per net_if init; bring-up touches the interfaces only after. */
static K_SEM_DEFINE(ifaces_ready, 0, ESP_HOSTED_CP_IF_NUM);
static K_EVENT_DEFINE(bring_up_evt);

static enum esp_hosted_cp_if dev_itf(const struct device *dev)
{
	return ((const struct esp_hosted_cfg *)dev->config)->itf;
}

/* ── Type mapping ──────────────────────────────────────────────────────── */

static enum wifi_security_type auth_to_security(enum esp_hosted_cp_auth auth)
{
	switch (auth) {
	case ESP_HOSTED_CP_AUTH_OPEN:
		return WIFI_SECURITY_TYPE_NONE;
	case ESP_HOSTED_CP_AUTH_WEP:
		return WIFI_SECURITY_TYPE_WEP;
	case ESP_HOSTED_CP_AUTH_WPA_PSK:
		return WIFI_SECURITY_TYPE_WPA_PSK;
	case ESP_HOSTED_CP_AUTH_WPA2_PSK:
		return WIFI_SECURITY_TYPE_PSK;
	case ESP_HOSTED_CP_AUTH_WPA_WPA2_PSK:
	case ESP_HOSTED_CP_AUTH_WPA2_WPA3_PSK:
		return WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL;
	case ESP_HOSTED_CP_AUTH_WPA3_PSK:
		return WIFI_SECURITY_TYPE_SAE;
	case ESP_HOSTED_CP_AUTH_WAPI_PSK:
		return WIFI_SECURITY_TYPE_WAPI;
	case ESP_HOSTED_CP_AUTH_ENTERPRISE:
		return WIFI_SECURITY_TYPE_EAP;
	case ESP_HOSTED_CP_AUTH_DPP:
		return WIFI_SECURITY_TYPE_DPP;
	default:
		return WIFI_SECURITY_TYPE_UNKNOWN;
	}
}

/* Weakest mode a STA accepts, or the mode an AP advertises. */
static int security_to_auth(enum wifi_security_type sec, enum esp_hosted_cp_auth *auth)
{
	switch (sec) {
	case WIFI_SECURITY_TYPE_NONE:
		*auth = ESP_HOSTED_CP_AUTH_OPEN;
		return 0;
	case WIFI_SECURITY_TYPE_WEP:
		*auth = ESP_HOSTED_CP_AUTH_WEP;
		return 0;
	case WIFI_SECURITY_TYPE_WPA_PSK:
		*auth = ESP_HOSTED_CP_AUTH_WPA_PSK;
		return 0;
	case WIFI_SECURITY_TYPE_PSK:
	case WIFI_SECURITY_TYPE_PSK_SHA256:
		*auth = ESP_HOSTED_CP_AUTH_WPA2_PSK;
		return 0;
	case WIFI_SECURITY_TYPE_SAE: /* also SAE_HNP */
	case WIFI_SECURITY_TYPE_SAE_H2E:
	case WIFI_SECURITY_TYPE_SAE_AUTO:
		*auth = ESP_HOSTED_CP_AUTH_WPA3_PSK;
		return 0;
	case WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL:
		*auth = ESP_HOSTED_CP_AUTH_WPA2_WPA3_PSK;
		return 0;
	case WIFI_SECURITY_TYPE_WAPI:
		*auth = ESP_HOSTED_CP_AUTH_WAPI_PSK;
		return 0;
	default:
		return -ENOTSUP;
	}
}

static enum wifi_frequency_bands channel_to_band(uint8_t channel)
{
	return channel > 14 ? WIFI_FREQ_BAND_5_GHZ : WIFI_FREQ_BAND_2_4_GHZ;
}

static enum wifi_link_mode gen_to_link_mode(uint8_t gen)
{
	return gen ? (enum wifi_link_mode)gen : WIFI_LINK_MODE_UNKNOWN; /* WIFI_1..WIFI_6 */
}

/* ── Co-processor events (esp-hosted event thread) ─────────────────────── */

static void on_sta_connected(void)
{
	struct esp_hosted_if *sta = &esp_hosted_data.ifs[ESP_HOSTED_CP_STA];

	sta->state = WIFI_STATE_COMPLETED;
	net_if_dormant_off(sta->iface);
	wifi_mgmt_raise_connect_result_event(sta->iface, WIFI_STATUS_CONN_SUCCESS);
}

static void on_sta_disconnected(enum esp_hosted_cp_disc why, uint8_t reason)
{
	struct esp_hosted_data *data = &esp_hosted_data;
	struct esp_hosted_if *sta = &data->ifs[ESP_HOSTED_CP_STA];
	enum wifi_iface_state prev = sta->state;

	LOG_INF("STA disconnected, reason %u", reason);
	sta->state = WIFI_STATE_DISCONNECTED;
	net_if_dormant_on(sta->iface);

	if (prev == WIFI_STATE_COMPLETED || data->disconnecting) {
		wifi_mgmt_raise_disconnect_result_event(sta->iface,
							data->disconnecting
								? WIFI_REASON_DISCONN_USER_REQUEST
								: WIFI_REASON_DISCONN_UNSPECIFIED);
	} else if (prev != WIFI_STATE_DISCONNECTED) {
		/* Never associated: this ends the connect attempt. */
		wifi_mgmt_raise_connect_result_event(
			sta->iface, why == ESP_HOSTED_CP_DISC_AP_NOT_FOUND ? WIFI_STATUS_CONN_AP_NOT_FOUND
				    : why == ESP_HOSTED_CP_DISC_AUTH_FAILED
					    ? WIFI_STATUS_CONN_WRONG_PASSWORD
					    : WIFI_STATUS_CONN_FAIL);
	}
	data->disconnecting = false;
}

static void on_scan_done(bool ok, uint16_t count)
{
	struct esp_hosted_data *data = &esp_hosted_data;
	struct net_if *iface = data->ifs[ESP_HOSTED_CP_STA].iface;
	scan_result_cb_t cb = data->scan_cb;
	struct esp_hosted_cp_bss *bss = NULL;
	uint16_t n = MIN(count, CONFIG_WIFI_ESP_HOSTED_SCAN_MAX_APS);

	data->scan_cb = NULL;
	if (!cb) {
		return;
	}

	if (ok && n) {
		bss = malloc(n * sizeof(*bss));
		if (!bss || esp_hosted_cp_scan_results(bss, &n)) {
			LOG_ERR("could not read %u scan results", n);
			n = 0;
		}
	} else {
		n = 0;
	}

	for (uint16_t i = 0; i < n; i++) {
		struct wifi_scan_result res = {
			.ssid_length = bss[i].ssid_len,
			.channel = bss[i].channel,
			.band = channel_to_band(bss[i].channel),
			.rssi = bss[i].rssi,
			.security = auth_to_security(bss[i].auth),
			.mfp = WIFI_MFP_UNKNOWN,
			.mac_length = WIFI_MAC_ADDR_LEN,
		};

		memcpy(res.ssid, bss[i].ssid, bss[i].ssid_len);
		memcpy(res.mac, bss[i].bssid, WIFI_MAC_ADDR_LEN);
		cb(iface, 0, &res);
	}
	free(bss);

	cb(iface, ok ? 0 : -EIO, NULL); /* end of scan */
}

static void raise_ap_client(const uint8_t mac[ESP_HOSTED_CP_MAC_LEN], bool joined)
{
	struct net_if *iface = esp_hosted_data.ifs[ESP_HOSTED_CP_AP].iface;
	struct wifi_ap_sta_info info = {
		.link_mode = WIFI_LINK_MODE_UNKNOWN,
		.mac_length = WIFI_MAC_ADDR_LEN,
	};

	memcpy(info.mac, mac, WIFI_MAC_ADDR_LEN);
	if (joined) {
		wifi_mgmt_raise_ap_sta_connected_event(iface, &info);
	} else {
		wifi_mgmt_raise_ap_sta_disconnected_event(iface, &info);
	}
}

static void on_ap_client_joined(const uint8_t mac[ESP_HOSTED_CP_MAC_LEN])
{
	raise_ap_client(mac, true);
}

static void on_ap_client_left(const uint8_t mac[ESP_HOSTED_CP_MAC_LEN])
{
	raise_ap_client(mac, false);
}

static void on_link_lost(void)
{
	struct esp_hosted_data *data = &esp_hosted_data;

	if (!data->up) {
		return; /* during bring-up: the bring-up thread retries */
	}

	LOG_ERR("co-processor link lost");
	data->up = false;
	if (data->ifs[ESP_HOSTED_CP_STA].state != WIFI_STATE_DISCONNECTED) {
		on_sta_disconnected(ESP_HOSTED_CP_DISC_OTHER, 0);
	}
	for (int i = 0; i < ESP_HOSTED_CP_IF_NUM; i++) {
		data->ifs[i].state = WIFI_STATE_INTERFACE_DISABLED;
		net_if_carrier_off(data->ifs[i].iface);
	}
}

static const struct esp_hosted_cp_events cp_events = {
	.sta_connected = on_sta_connected,
	.sta_disconnected = on_sta_disconnected,
	.scan_done = on_scan_done,
	.ap_client_joined = on_ap_client_joined,
	.ap_client_left = on_ap_client_left,
	.link_lost = on_link_lost,
};

/* ── Data path ─────────────────────────────────────────────────────────── */

static void on_rx(enum esp_hosted_cp_if itf, const void *frame, size_t len)
{
	struct net_if *iface = esp_hosted_data.ifs[itf].iface;
	struct net_pkt *pkt;

	if (!iface || !net_if_is_up(iface)) {
		return;
	}

	pkt = net_pkt_rx_alloc_with_buffer(iface, len, NET_AF_UNSPEC, 0, K_MSEC(100));
	if (!pkt) {
		LOG_WRN("RX drop: no net_pkt for %zu B", len);
		goto err;
	}
	if (net_pkt_write(pkt, frame, len) < 0 || net_recv_data(iface, pkt) < 0) {
		net_pkt_unref(pkt);
		goto err;
	}
#if defined(CONFIG_NET_STATISTICS_WIFI)
	esp_hosted_data.stats.pkts.rx++;
	esp_hosted_data.stats.bytes.received += len;
#endif
	return;

err:
#if defined(CONFIG_NET_STATISTICS_WIFI)
	esp_hosted_data.stats.errors.rx++;
#endif
	return;
}

static int esp_hosted_send(const struct device *dev, struct net_pkt *pkt)
{
	struct esp_hosted_data *data = &esp_hosted_data;
	size_t len = net_pkt_get_len(pkt);
	int ret;

	if (!data->up) {
		return -ENETDOWN;
	}
	if (len > sizeof(data->tx_buf)) {
		return -EMSGSIZE;
	}

	k_mutex_lock(&data->tx_lock, K_FOREVER);
	ret = net_pkt_read(pkt, data->tx_buf, len);
	if (ret == 0) {
		ret = esp_hosted_cp_tx(dev_itf(dev), data->tx_buf, len);
	}
	k_mutex_unlock(&data->tx_lock);

#if defined(CONFIG_NET_STATISTICS_WIFI)
	if (ret) {
		data->stats.errors.tx++;
	} else {
		data->stats.pkts.tx++;
		data->stats.bytes.sent += len;
	}
#endif
	return ret;
}

/* ── Bring-up ──────────────────────────────────────────────────────────── */

static void bringup(void *p1, void *p2, void *p3)
{
	struct esp_hosted_data *data = p1;
	struct esp_hosted_if *sta = &data->ifs[ESP_HOSTED_CP_STA];
	struct esp_hosted_if *ap = &data->ifs[ESP_HOSTED_CP_AP];
	int ret = -EIO;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (int attempt = 1; attempt <= BRINGUP_ATTEMPTS; attempt++) {
		ret = esp_hosted_cp_start(sta->mac, ap->mac);
		if (ret == 0) {
			break;
		}
		esp_hosted_cp_stop();
		k_msleep(BRINGUP_BACKOFF_MS);
	}
	if (ret) {
		LOG_ERR("co-processor unavailable after %d attempts", BRINGUP_ATTEMPTS);
		k_event_post(&bring_up_evt, BRINGUP_DONE);
		return;
	}

	for (int i = 0; i < ESP_HOSTED_CP_IF_NUM; i++) {
		k_sem_take(&ifaces_ready, K_FOREVER);
	}

	data->up = true;
	for (int i = 0; i < ESP_HOSTED_CP_IF_NUM; i++) {
		struct esp_hosted_if *eif = &data->ifs[i];

		net_if_set_link_addr(eif->iface, eif->mac, WIFI_MAC_ADDR_LEN, NET_LINK_ETHERNET);
		eif->state = WIFI_STATE_DISCONNECTED;
		net_if_carrier_on(eif->iface);
		net_if_up(eif->iface);
	}
	LOG_INF("co-processor ready, STA MAC %02x:%02x:%02x:%02x:%02x:%02x", sta->mac[0],
		sta->mac[1], sta->mac[2], sta->mac[3], sta->mac[4], sta->mac[5]);
	k_event_post(&bring_up_evt, BRINGUP_DONE);
}

/* ── net_if / wifi_mgmt API ────────────────────────────────────────────── */

static void esp_hosted_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	enum esp_hosted_cp_if itf = dev_itf(dev);
	struct esp_hosted_if *eif = &esp_hosted_data.ifs[itf];
	struct ethernet_context *eth_ctx = net_if_l2_data(iface);

	eif->iface = iface;
	eif->state = WIFI_STATE_INTERFACE_DISABLED;
	eth_ctx->eth_if_type = L2_ETH_IF_TYPE_WIFI;
	ethernet_init(iface);

	/* Down until the co-processor is up and has supplied the MAC. */
	net_if_flag_set(iface, NET_IF_NO_AUTO_START);
	net_if_dormant_on(iface);
	net_if_carrier_off(iface);

	wifi_nm_register_mgd_type_iface(wifi_nm_get_instance("esp_hosted_nm"),
					itf == ESP_HOSTED_CP_STA ? WIFI_TYPE_STA : WIFI_TYPE_SAP,
					iface);
	k_sem_give(&ifaces_ready);
}

static int esp_hosted_connect(const struct device *dev, struct wifi_connect_req_params *params)
{
	struct esp_hosted_data *data = &esp_hosted_data;
	struct esp_hosted_cp_sta_params p = {
		.ssid = params->ssid,
		.ssid_len = params->ssid_length,
		.pwd = params->psk,
		.pwd_len = params->psk_length,
		.channel = params->channel == WIFI_CHANNEL_ANY ? 0 : params->channel,
		.pmf_capable = params->mfp != WIFI_MFP_DISABLE,
		.pmf_required = params->mfp == WIFI_MFP_REQUIRED,
	};
	int ret;

	ARG_UNUSED(dev);

	/* Connect is often requested at boot, before bring-up (co-processor
	 * reset + SDIO init, a few seconds) is done: wait for it rather than
	 * fail a request the caller will not retry.
	 */
	if (!data->up) {
		k_event_wait(&bring_up_evt, BRINGUP_DONE, false, K_MSEC(CONNECT_WAIT_MS));
	}
	if (!data->up) {
		return -EAGAIN;
	}
	if (security_to_auth(params->security, &p.min_auth)) {
		return -ENOTSUP;
	}
	if (params->sae_password && params->sae_password_length) {
		p.pwd = params->sae_password;
		p.pwd_len = params->sae_password_length;
	}
	if (!net_eth_is_addr_unspecified((struct net_eth_addr *)params->bssid)) {
		p.bssid = params->bssid;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = esp_hosted_cp_sta_connect(&p);
	if (ret == 0) {
		/* The outcome arrives as a connected or disconnected event. */
		data->ifs[ESP_HOSTED_CP_STA].state = WIFI_STATE_ASSOCIATING;
		data->disconnecting = false;
	}
	k_mutex_unlock(&data->lock);
	return ret;
}

static int esp_hosted_disconnect(const struct device *dev)
{
	struct esp_hosted_data *data = &esp_hosted_data;
	int ret;

	ARG_UNUSED(dev);

	if (!data->up) {
		return -EAGAIN;
	}
	if (data->ifs[ESP_HOSTED_CP_STA].state == WIFI_STATE_DISCONNECTED) {
		return -EALREADY;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	data->disconnecting = true;
	ret = esp_hosted_cp_sta_disconnect();
	if (ret) {
		data->disconnecting = false;
	}
	k_mutex_unlock(&data->lock);
	return ret;
}

static int esp_hosted_scan(const struct device *dev, struct wifi_scan_params *params,
			   scan_result_cb_t cb)
{
	struct esp_hosted_data *data = &esp_hosted_data;
	struct esp_hosted_cp_scan_params p = {0};
	int ret;

	ARG_UNUSED(dev);

	if (!data->up) {
		return -EAGAIN;
	}
	if (data->scan_cb) {
		return -EINPROGRESS;
	}

	if (params) {
		p.passive = params->scan_type == WIFI_SCAN_TYPE_PASSIVE;
		p.dwell_active_ms = params->dwell_time_active;
		p.dwell_passive_ms = params->dwell_time_passive;
		if (params->ssids[0] && params->ssids[0][0]) {
			p.ssid = params->ssids[0];
		}
		for (int i = 0; i < WIFI_MGMT_SCAN_CHAN_MAX_MANUAL; i++) {
			const struct wifi_band_channel *bc = &params->band_chan[i];

			if (!bc->channel) {
				break;
			}
			if (bc->band == WIFI_FREQ_BAND_2_4_GHZ && bc->channel <= 14) {
				p.channels_2g |= BIT(bc->channel);
			}
		}
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	data->scan_cb = cb;
	ret = esp_hosted_cp_scan(&p);
	if (ret) {
		data->scan_cb = NULL;
	}
	k_mutex_unlock(&data->lock);
	return ret;
}

static int esp_hosted_ap_enable(const struct device *dev, struct wifi_connect_req_params *params)
{
	struct esp_hosted_data *data = &esp_hosted_data;
	struct esp_hosted_if *ap = &data->ifs[ESP_HOSTED_CP_AP];
	struct esp_hosted_cp_ap_params p = {
		.ssid = params->ssid,
		.ssid_len = params->ssid_length,
		.pwd = params->psk,
		.pwd_len = params->psk_length,
		.channel = params->channel == WIFI_CHANNEL_ANY ? CONFIG_WIFI_ESP_HOSTED_AP_CHANNEL_DEF
							       : params->channel,
		.max_clients = CONFIG_WIFI_ESP_HOSTED_AP_CLIENTS_MAX,
		.hidden = params->ignore_broadcast_ssid,
		.pmf_capable = params->mfp != WIFI_MFP_DISABLE,
		.pmf_required = params->mfp == WIFI_MFP_REQUIRED,
	};
	int ret;

	ARG_UNUSED(dev);

	if (!data->up) {
		return -EAGAIN;
	}
	if (security_to_auth(params->security, &p.auth)) {
		return -ENOTSUP;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = esp_hosted_cp_ap_start(&p);
	if (ret == 0) {
		ap->state = WIFI_STATE_COMPLETED;
		net_if_dormant_off(ap->iface);
	}
	k_mutex_unlock(&data->lock);

	wifi_mgmt_raise_ap_enable_result_event(ap->iface,
					       ret ? WIFI_STATUS_AP_FAIL : WIFI_STATUS_AP_SUCCESS);
	return ret;
}

static int esp_hosted_ap_disable(const struct device *dev)
{
	struct esp_hosted_data *data = &esp_hosted_data;
	struct esp_hosted_if *ap = &data->ifs[ESP_HOSTED_CP_AP];
	int ret;

	ARG_UNUSED(dev);

	if (!data->up) {
		return -EAGAIN;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = esp_hosted_cp_ap_stop();
	ap->state = WIFI_STATE_DISCONNECTED;
	net_if_dormant_on(ap->iface);
	k_mutex_unlock(&data->lock);

	wifi_mgmt_raise_ap_disable_result_event(ap->iface,
						ret ? WIFI_STATUS_AP_FAIL : WIFI_STATUS_AP_SUCCESS);
	return ret;
}

static int esp_hosted_iface_status(const struct device *dev, struct wifi_iface_status *status)
{
	enum esp_hosted_cp_if itf = dev_itf(dev);
	struct esp_hosted_if *eif = &esp_hosted_data.ifs[itf];
	struct esp_hosted_cp_bss bss;
	int ret;

	status->state = eif->state;
	status->iface_mode = itf == ESP_HOSTED_CP_STA ? WIFI_MODE_INFRA : WIFI_MODE_AP;
	status->link_mode = WIFI_LINK_MODE_UNKNOWN;
	status->wpa3_ent_type = WIFI_WPA3_ENTERPRISE_NA;
	status->mfp = WIFI_MFP_UNKNOWN;

	if (eif->state != WIFI_STATE_COMPLETED) {
		return 0;
	}

	ret = itf == ESP_HOSTED_CP_STA ? esp_hosted_cp_sta_bss(&bss) : esp_hosted_cp_ap_bss(&bss);
	if (ret) {
		return ret;
	}
	if (itf == ESP_HOSTED_CP_AP) {
		memcpy(bss.bssid, eif->mac, WIFI_MAC_ADDR_LEN);
	}

	status->ssid_len = MIN(bss.ssid_len, WIFI_SSID_MAX_LEN);
	memcpy(status->ssid, bss.ssid, status->ssid_len);
	memcpy(status->bssid, bss.bssid, WIFI_MAC_ADDR_LEN);
	status->channel = bss.channel;
	status->band = channel_to_band(bss.channel);
	status->rssi = bss.rssi;
	status->security = auth_to_security(bss.auth);
	status->link_mode = gen_to_link_mode(bss.wifi_gen);
	return 0;
}

#if defined(CONFIG_NET_STATISTICS_WIFI)
static int esp_hosted_stats(const struct device *dev, struct net_stats_wifi *stats)
{
	ARG_UNUSED(dev);
	*stats = esp_hosted_data.stats;
	return 0;
}
#endif

/* ── Device init ───────────────────────────────────────────────────────── */

static int esp_hosted_dev_init(const struct device *dev)
{
	struct esp_hosted_data *data = &esp_hosted_data;
	int ret;

	ARG_UNUSED(dev);

	k_mutex_init(&data->lock);
	k_mutex_init(&data->tx_lock);

	ret = eh_zephyr_port_hw_init();
	if (!ret) {
		ret = esp_hosted_cp_init(&cp_events, on_rx);
	}
	if (ret) {
		return ret;
	}

	k_thread_create(&bringup_thread, bringup_stack, K_THREAD_STACK_SIZEOF(bringup_stack),
			bringup, data, NULL, NULL, CONFIG_WIFI_ESP_HOSTED_THREAD_PRIORITY, 0,
			K_NO_WAIT);
	k_thread_name_set(&bringup_thread, "esp_hosted_up");
	return 0;
}

static const struct wifi_mgmt_ops esp_hosted_mgmt = {
	.scan = esp_hosted_scan,
	.connect = esp_hosted_connect,
	.disconnect = esp_hosted_disconnect,
	.ap_enable = esp_hosted_ap_enable,
	.ap_disable = esp_hosted_ap_disable,
	.iface_status = esp_hosted_iface_status,
#if defined(CONFIG_NET_STATISTICS_WIFI)
	.get_stats = esp_hosted_stats,
#endif
};

static const struct net_wifi_mgmt_offload esp_hosted_api = {
	.wifi_iface.iface_api.init = esp_hosted_iface_init,
	.wifi_iface.send = esp_hosted_send,
	.wifi_mgmt_api = &esp_hosted_mgmt,
};

NET_DEVICE_INIT_INSTANCE(esp_hosted_sta, "sta_if", 0, esp_hosted_dev_init, NULL,
			 &esp_hosted_data, &sta_cfg, CONFIG_WIFI_INIT_PRIORITY, &esp_hosted_api,
			 ETHERNET_L2, NET_L2_GET_CTX_TYPE(ETHERNET_L2), NET_ETH_MTU);

NET_DEVICE_INIT_INSTANCE(esp_hosted_ap, "sap_if", 1, NULL, NULL, &esp_hosted_data, &ap_cfg,
			 CONFIG_WIFI_INIT_PRIORITY, &esp_hosted_api, ETHERNET_L2,
			 NET_L2_GET_CTX_TYPE(ETHERNET_L2), NET_ETH_MTU);

DEFINE_WIFI_NM_INSTANCE(esp_hosted_nm, &esp_hosted_mgmt);
CONNECTIVITY_WIFI_MGMT_BIND(esp_hosted_sta);
