/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Co-processor API: the esp-hosted Wi-Fi control and data path expressed in
 * plain C types.
 *
 * ESP-IDF and Zephyr Wi-Fi headers define clashing names (WIFI_MODE_AP,
 * WIFI_SCAN_TYPE_ACTIVE, ...), so no file can include both. esp_hosted_cp.c
 * is the only file that sees ESP types; esp_hosted_wifi.c is the only one
 * that sees Zephyr net/Wi-Fi types; this header sits between them.
 */

#ifndef ESP_HOSTED_CP_H_
#define ESP_HOSTED_CP_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ESP_HOSTED_CP_MAC_LEN  6
#define ESP_HOSTED_CP_SSID_LEN 32
#define ESP_HOSTED_CP_PWD_LEN  64

enum esp_hosted_cp_if {
	ESP_HOSTED_CP_STA,
	ESP_HOSTED_CP_AP,
	ESP_HOSTED_CP_IF_NUM,
};

enum esp_hosted_cp_auth {
	ESP_HOSTED_CP_AUTH_OPEN,
	ESP_HOSTED_CP_AUTH_WEP,
	ESP_HOSTED_CP_AUTH_WPA_PSK,
	ESP_HOSTED_CP_AUTH_WPA2_PSK,
	ESP_HOSTED_CP_AUTH_WPA_WPA2_PSK,
	ESP_HOSTED_CP_AUTH_WPA3_PSK,
	ESP_HOSTED_CP_AUTH_WPA2_WPA3_PSK,
	ESP_HOSTED_CP_AUTH_WAPI_PSK,
	ESP_HOSTED_CP_AUTH_ENTERPRISE,
	ESP_HOSTED_CP_AUTH_DPP,
	ESP_HOSTED_CP_AUTH_OTHER,
};

/* Why a station link went down, coarsely. */
enum esp_hosted_cp_disc {
	ESP_HOSTED_CP_DISC_OTHER,
	ESP_HOSTED_CP_DISC_AP_NOT_FOUND,
	ESP_HOSTED_CP_DISC_AUTH_FAILED,
};

struct esp_hosted_cp_bss {
	uint8_t ssid[ESP_HOSTED_CP_SSID_LEN];
	uint8_t ssid_len;
	uint8_t bssid[ESP_HOSTED_CP_MAC_LEN];
	uint8_t channel;
	int8_t rssi;
	enum esp_hosted_cp_auth auth;
	uint8_t wifi_gen; /* 1..6 (802.11b .. ax), 0 if unknown */
};

struct esp_hosted_cp_sta_params {
	const uint8_t *ssid;
	size_t ssid_len;
	const uint8_t *pwd;
	size_t pwd_len;
	const uint8_t *bssid; /* NULL: any */
	uint8_t channel;      /* 0: any */
	enum esp_hosted_cp_auth min_auth;
	bool pmf_capable;
	bool pmf_required;
};

struct esp_hosted_cp_ap_params {
	const uint8_t *ssid;
	size_t ssid_len;
	const uint8_t *pwd;
	size_t pwd_len;
	uint8_t channel;
	enum esp_hosted_cp_auth auth;
	uint8_t max_clients;
	bool hidden;
	bool pmf_capable;
	bool pmf_required;
};

struct esp_hosted_cp_scan_params {
	bool passive;
	uint16_t dwell_active_ms;  /* 0: default */
	uint16_t dwell_passive_ms; /* 0: default */
	const char *ssid;          /* NULL: all */
	uint16_t channels_2g;      /* bit n = channel n; 0: all */
};

/* Called from the esp-hosted event thread. */
struct esp_hosted_cp_events {
	void (*sta_connected)(void);
	void (*sta_disconnected)(enum esp_hosted_cp_disc why, uint8_t reason);
	void (*scan_done)(bool ok, uint16_t count);
	void (*ap_client_joined)(const uint8_t mac[ESP_HOSTED_CP_MAC_LEN]);
	void (*ap_client_left)(const uint8_t mac[ESP_HOSTED_CP_MAC_LEN]);
	/* The SDIO link or the co-processor failed. */
	void (*link_lost)(void);
};

/*
 * Data path. rx runs on the transport's RX thread; the frame is valid only
 * for the duration of the call.
 */
typedef void (*esp_hosted_cp_rx_cb_t)(enum esp_hosted_cp_if itf, const void *frame, size_t len);

/* Event plumbing and data channels; call once before esp_hosted_cp_start(). */
int esp_hosted_cp_init(const struct esp_hosted_cp_events *events, esp_hosted_cp_rx_cb_t rx);

/*
 * Resets the co-processor, brings the link up and starts Wi-Fi in station
 * mode. Blocks for seconds. On success fills both MAC addresses.
 */
int esp_hosted_cp_start(uint8_t sta_mac[ESP_HOSTED_CP_MAC_LEN],
			uint8_t ap_mac[ESP_HOSTED_CP_MAC_LEN]);
void esp_hosted_cp_stop(void);

/* 0, or -ENOBUFS when the co-processor applies back-pressure. */
int esp_hosted_cp_tx(enum esp_hosted_cp_if itf, const void *frame, size_t len);

int esp_hosted_cp_sta_connect(const struct esp_hosted_cp_sta_params *params);
int esp_hosted_cp_sta_disconnect(void);
int esp_hosted_cp_sta_bss(struct esp_hosted_cp_bss *bss);

/* Completion is reported through events->scan_done. */
int esp_hosted_cp_scan(const struct esp_hosted_cp_scan_params *params);
/* *count: in, capacity of out; out, entries written. */
int esp_hosted_cp_scan_results(struct esp_hosted_cp_bss *out, uint16_t *count);

int esp_hosted_cp_ap_start(const struct esp_hosted_cp_ap_params *params);
int esp_hosted_cp_ap_stop(void);
int esp_hosted_cp_ap_bss(struct esp_hosted_cp_bss *bss);

#endif /* ESP_HOSTED_CP_H_ */
