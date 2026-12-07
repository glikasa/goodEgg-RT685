/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Co-processor API (esp_hosted_cp.h) on top of the esp-hosted-mcu host stack:
 * eh_host_* RPCs, ESP-IDF Wi-Fi types and WIFI_EVENT/EH_HOST_EVENT events.
 * This is the only driver file that includes ESP headers.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/logging/log.h>

#include "esp_event.h"
#include "esp_wifi_types.h"
#include "eh_common_interface.h"
#include "eh_host_core.h"
#include "eh_host_event.h"
#include "eh_host_mcu_transport_channels.h"
#include "eh_host_sys.h"
#include "eh_host_wifi.h"
#include "esp_hosted_cp.h"

LOG_MODULE_DECLARE(esp_hosted, CONFIG_WIFI_LOG_LEVEL);

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

struct cp_chan {
	enum esp_hosted_cp_if itf;
	eh_host_channel_t *chan;
	eh_host_channel_tx_fn_t tx;
};

static struct {
	const struct esp_hosted_cp_events *ev;
	esp_hosted_cp_rx_cb_t rx;
	struct cp_chan chans[ESP_HOSTED_CP_IF_NUM];
} cp;

/* ── Type mapping ──────────────────────────────────────────────────────── */

static const struct {
	wifi_auth_mode_t esp;
	enum esp_hosted_cp_auth cp;
} auth_map[] = {
	{WIFI_AUTH_OPEN, ESP_HOSTED_CP_AUTH_OPEN},
	{WIFI_AUTH_WEP, ESP_HOSTED_CP_AUTH_WEP},
	{WIFI_AUTH_WPA_PSK, ESP_HOSTED_CP_AUTH_WPA_PSK},
	{WIFI_AUTH_WPA2_PSK, ESP_HOSTED_CP_AUTH_WPA2_PSK},
	{WIFI_AUTH_WPA_WPA2_PSK, ESP_HOSTED_CP_AUTH_WPA_WPA2_PSK},
	{WIFI_AUTH_WPA3_PSK, ESP_HOSTED_CP_AUTH_WPA3_PSK},
	{WIFI_AUTH_WPA2_WPA3_PSK, ESP_HOSTED_CP_AUTH_WPA2_WPA3_PSK},
	{WIFI_AUTH_WAPI_PSK, ESP_HOSTED_CP_AUTH_WAPI_PSK},
	{WIFI_AUTH_WPA2_ENTERPRISE, ESP_HOSTED_CP_AUTH_ENTERPRISE},
	{WIFI_AUTH_WPA3_ENTERPRISE, ESP_HOSTED_CP_AUTH_ENTERPRISE},
	{WIFI_AUTH_WPA2_WPA3_ENTERPRISE, ESP_HOSTED_CP_AUTH_ENTERPRISE},
	{WIFI_AUTH_WPA_ENTERPRISE, ESP_HOSTED_CP_AUTH_ENTERPRISE},
	{WIFI_AUTH_DPP, ESP_HOSTED_CP_AUTH_DPP},
};

static enum esp_hosted_cp_auth auth_from_esp(wifi_auth_mode_t esp)
{
	for (size_t i = 0; i < ARRAY_LEN(auth_map); i++) {
		if (auth_map[i].esp == esp) {
			return auth_map[i].cp;
		}
	}
	return ESP_HOSTED_CP_AUTH_OTHER;
}

/* First match, so PSK modes map back to themselves, not to ENTERPRISE. */
static int auth_to_esp(enum esp_hosted_cp_auth auth, wifi_auth_mode_t *esp)
{
	for (size_t i = 0; i < ARRAY_LEN(auth_map); i++) {
		if (auth_map[i].cp == auth) {
			*esp = auth_map[i].esp;
			return 0;
		}
	}
	return -ENOTSUP;
}

static uint8_t wifi_gen(const wifi_ap_record_t *ap)
{
	return ap->phy_11ax ? 6 : ap->phy_11ac ? 5 : ap->phy_11n ? 4
	     : (ap->phy_11g || ap->phy_11a) ? 3 : ap->phy_11b ? 1 : 0;
}

static void bss_from_record(struct esp_hosted_cp_bss *bss, const wifi_ap_record_t *ap)
{
	memset(bss, 0, sizeof(*bss));
	bss->ssid_len = strnlen((const char *)ap->ssid, ESP_HOSTED_CP_SSID_LEN);
	memcpy(bss->ssid, ap->ssid, bss->ssid_len);
	memcpy(bss->bssid, ap->bssid, ESP_HOSTED_CP_MAC_LEN);
	bss->channel = ap->primary;
	bss->rssi = ap->rssi;
	bss->auth = auth_from_esp(ap->authmode);
	bss->wifi_gen = wifi_gen(ap);
}

static enum esp_hosted_cp_disc disc_from_reason(uint8_t reason)
{
	switch (reason) {
	case WIFI_REASON_NO_AP_FOUND:
	case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
	case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
	case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
		return ESP_HOSTED_CP_DISC_AP_NOT_FOUND;
	case WIFI_REASON_AUTH_FAIL:
	case WIFI_REASON_HANDSHAKE_TIMEOUT:
	case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
		return ESP_HOSTED_CP_DISC_AUTH_FAILED;
	default:
		return ESP_HOSTED_CP_DISC_OTHER;
	}
}

static int rc(esp_err_t err)
{
	return err == ESP_OK ? 0 : -EIO;
}

/* ── Events ────────────────────────────────────────────────────────────── */

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
	const struct esp_hosted_cp_events *ev = cp.ev;

	ARG_UNUSED(arg);
	ARG_UNUSED(base);

	switch (id) {
	case WIFI_EVENT_STA_CONNECTED:
		ev->sta_connected();
		break;
	case WIFI_EVENT_STA_DISCONNECTED: {
		const wifi_event_sta_disconnected_t *e = data;
		uint8_t reason = e ? e->reason : 0;

		ev->sta_disconnected(disc_from_reason(reason), reason);
		break;
	}
	case WIFI_EVENT_SCAN_DONE: {
		const wifi_event_sta_scan_done_t *e = data;

		ev->scan_done(e && e->status == 0, e ? e->number : 0);
		break;
	}
	case WIFI_EVENT_AP_STACONNECTED:
		ev->ap_client_joined(((const wifi_event_ap_staconnected_t *)data)->mac);
		break;
	case WIFI_EVENT_AP_STADISCONNECTED:
		ev->ap_client_left(((const wifi_event_ap_stadisconnected_t *)data)->mac);
		break;
	default:
		break;
	}
}

static void on_host_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
	ARG_UNUSED(arg);
	ARG_UNUSED(base);
	ARG_UNUSED(data);

	if (id == EH_HOST_EVENT_TRANSPORT_FAILURE || id == EH_HOST_EVENT_TRANSPORT_DOWN) {
		cp.ev->link_lost();
	}
}

/* ── Data path ─────────────────────────────────────────────────────────── */

/* Transport RX thread; the callee owns buff_to_free in every case. */
static esp_err_t channel_rx(void *h, void *buf, void *buff_to_free, size_t len)
{
	const struct cp_chan *c = h;

	cp.rx(c->itf, buf, len);
	free(buff_to_free);
	return ESP_OK;
}

int esp_hosted_cp_tx(enum esp_hosted_cp_if itf, const void *frame, size_t len)
{
	struct cp_chan *c = &cp.chans[itf];

	/* The transport copies the frame into its own DMA buffer. */
	return c->tx(c->chan, (void *)frame, len) == ESP_OK ? 0 : -ENOBUFS;
}

/* ── Lifecycle ─────────────────────────────────────────────────────────── */

int esp_hosted_cp_init(const struct esp_hosted_cp_events *events, esp_hosted_cp_rx_cb_t rx)
{
	static const uint8_t if_types[ESP_HOSTED_CP_IF_NUM] = {ESP_STA_IF, ESP_AP_IF};

	cp.ev = events;
	cp.rx = rx;

	esp_event_loop_create_default();
	if (esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL) ||
	    esp_event_handler_register(EH_HOST_EVENT, ESP_EVENT_ANY_ID, on_host_event, NULL)) {
		return -ENOMEM;
	}

	for (int i = 0; i < ESP_HOSTED_CP_IF_NUM; i++) {
		struct cp_chan *c = &cp.chans[i];

		c->itf = i;
		c->chan = eh_host_transport_add_channel(c, if_types[i], false, &c->tx, channel_rx);
		if (!c->chan) {
			return -ENOMEM;
		}
	}
	return 0;
}

int esp_hosted_cp_start(uint8_t sta_mac[ESP_HOSTED_CP_MAC_LEN],
			uint8_t ap_mac[ESP_HOSTED_CP_MAC_LEN])
{
	int ret = eh_host_init(NULL);

	if (ret == 0) {
		/* Reset, SDIO enumeration, capability handshake. */
		ret = eh_host_connect_to_slave();
	}
	if (ret) {
		LOG_ERR("co-processor bring-up failed: %d", ret);
		return ret;
	}

	if (eh_host_wifi_init(NULL) != ESP_OK || eh_host_wifi_set_mode(WIFI_MODE_STA) != ESP_OK ||
	    eh_host_wifi_start() != ESP_OK) {
		LOG_ERR("co-processor Wi-Fi start failed");
		return -EIO;
	}

	if (eh_host_sys_get_mac(WIFI_IF_STA, sta_mac) != ESP_OK ||
	    eh_host_sys_get_mac(WIFI_IF_AP, ap_mac) != ESP_OK) {
		LOG_ERR("could not read co-processor MAC addresses");
		return -EIO;
	}
	return 0;
}

void esp_hosted_cp_stop(void)
{
	eh_host_deinit();
}

/* ── Station ───────────────────────────────────────────────────────────── */

int esp_hosted_cp_sta_connect(const struct esp_hosted_cp_sta_params *p)
{
	wifi_config_t cfg = {0};

	if (p->ssid_len > sizeof(cfg.sta.ssid) || p->pwd_len >= sizeof(cfg.sta.password)) {
		return -EINVAL;
	}
	if (auth_to_esp(p->min_auth, &cfg.sta.threshold.authmode)) {
		return -ENOTSUP;
	}

	memcpy(cfg.sta.ssid, p->ssid, p->ssid_len);
	if (p->pwd) {
		memcpy(cfg.sta.password, p->pwd, p->pwd_len);
	}
	if (p->bssid) {
		cfg.sta.bssid_set = true;
		memcpy(cfg.sta.bssid, p->bssid, ESP_HOSTED_CP_MAC_LEN);
	}
	cfg.sta.channel = p->channel;
	cfg.sta.pmf_cfg.capable = p->pmf_capable;
	cfg.sta.pmf_cfg.required = p->pmf_required;
	cfg.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;

	if (eh_host_wifi_set_config(WIFI_IF_STA, &cfg) != ESP_OK) {
		return -EIO;
	}
	return rc(eh_host_wifi_connect());
}

int esp_hosted_cp_sta_disconnect(void)
{
	return rc(eh_host_wifi_disconnect());
}

int esp_hosted_cp_sta_bss(struct esp_hosted_cp_bss *bss)
{
	wifi_ap_record_t ap;

	if (eh_host_wifi_sta_get_ap_info(&ap) != ESP_OK) {
		return -EIO;
	}
	bss_from_record(bss, &ap);
	return 0;
}

/* ── Scan ──────────────────────────────────────────────────────────────── */

int esp_hosted_cp_scan(const struct esp_hosted_cp_scan_params *p)
{
	wifi_scan_config_t cfg = {0};

	if (p) {
		cfg.scan_type = p->passive ? WIFI_SCAN_TYPE_PASSIVE : WIFI_SCAN_TYPE_ACTIVE;
		cfg.scan_time.active.min = p->dwell_active_ms;
		cfg.scan_time.active.max = p->dwell_active_ms;
		cfg.scan_time.passive = p->dwell_passive_ms;
		cfg.ssid = (uint8_t *)p->ssid;
		cfg.channel_bitmap.ghz_2_channels = p->channels_2g;
	}
	/* Non-blocking: completion arrives as WIFI_EVENT_SCAN_DONE. */
	return rc(eh_host_wifi_scan_start(&cfg, false));
}

int esp_hosted_cp_scan_results(struct esp_hosted_cp_bss *out, uint16_t *count)
{
	uint16_t n = *count;
	wifi_ap_record_t *recs;
	int ret = 0;

	*count = 0;
	if (n == 0) {
		return 0;
	}

	recs = malloc(n * sizeof(*recs));
	if (!recs) {
		return -ENOMEM;
	}
	if (eh_host_wifi_scan_get_ap_records(&n, recs) != ESP_OK) {
		ret = -EIO;
	} else {
		for (uint16_t i = 0; i < n; i++) {
			bss_from_record(&out[i], &recs[i]);
		}
		*count = n;
	}
	free(recs);
	return ret;
}

/* ── Soft-AP ───────────────────────────────────────────────────────────── */

int esp_hosted_cp_ap_start(const struct esp_hosted_cp_ap_params *p)
{
	wifi_config_t cfg = {0};

	if (p->ssid_len > sizeof(cfg.ap.ssid) || p->pwd_len >= sizeof(cfg.ap.password)) {
		return -EINVAL;
	}
	if (auth_to_esp(p->auth, &cfg.ap.authmode)) {
		return -ENOTSUP;
	}

	memcpy(cfg.ap.ssid, p->ssid, p->ssid_len);
	cfg.ap.ssid_len = p->ssid_len;
	if (p->pwd) {
		memcpy(cfg.ap.password, p->pwd, p->pwd_len);
	}
	cfg.ap.channel = p->channel;
	cfg.ap.max_connection = p->max_clients;
	cfg.ap.ssid_hidden = p->hidden;
	cfg.ap.pmf_cfg.capable = p->pmf_capable;
	cfg.ap.pmf_cfg.required = p->pmf_required;

	/* Station stays up next to the AP. */
	if (eh_host_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK) {
		return -EIO;
	}
	return rc(eh_host_wifi_set_config(WIFI_IF_AP, &cfg));
}

int esp_hosted_cp_ap_stop(void)
{
	return rc(eh_host_wifi_set_mode(WIFI_MODE_STA));
}

int esp_hosted_cp_ap_bss(struct esp_hosted_cp_bss *bss)
{
	wifi_config_t cfg;

	if (eh_host_wifi_get_config(WIFI_IF_AP, &cfg) != ESP_OK) {
		return -EIO;
	}
	memset(bss, 0, sizeof(*bss));
	bss->ssid_len = cfg.ap.ssid_len ? cfg.ap.ssid_len
					: strnlen((const char *)cfg.ap.ssid, ESP_HOSTED_CP_SSID_LEN);
	memcpy(bss->ssid, cfg.ap.ssid, bss->ssid_len);
	bss->channel = cfg.ap.channel;
	bss->auth = auth_from_esp(cfg.ap.authmode);
	return 0;
}
