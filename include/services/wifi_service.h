/* include/wifi_service.h */

#ifndef WIFI_SERVICE_H
#define WIFI_SERVICE_H

#include "zephyr/net/net_if.h"
#include <zephyr/kernel.h>
#include <services/network_manager_types.h>


/**
 * @brief WiFi service event callback type
 */
typedef void (*wifi_event_callback_t)(nmgr_ievt_t event);

/**
 * @brief WiFi connection state
 */
typedef enum {

    WIFI_CONN_DISCONNECTED = 0,

    WIFI_CONN_SCANNING,

    WIFI_CONN_ASSOCIATING,

    WIFI_CONN_CONNECTED,

    WIFI_CONN_OBTAINING_IP,

    WIFI_CONN_READY

} wifi_conn_state_t;

/**
 * @brief WiFi detailed status
 */
typedef struct {

    bool esp_initialized;

    wifi_conn_state_t state;

    bool connected;

    bool ip_acquired;

    int8_t rssi;

    uint8_t channel;

    char ssid[33];

    char ip_address[16];

    uint8_t bssid[6];

} wifi_status_t;

/**
 * @brief WiFi credentials
 */
typedef struct {
    char ssid[33];
    char password[65];
    uint8_t security_type;
} wifi_credentials_t;

/**
 * @brief Initialize WiFi service
 *
 * @return 0 on success, negative errno on failure
 */
int wifi_service_init(void);

/**
 * @brief Enable WiFi radio and begin connection
 *
 * @return 0 on success, negative errno on failure
 */
int wifi_service_enable(void);

/**
 * @brief Disable WiFi radio
 *
 * @return 0 on success, negative errno on failure
 */
int wifi_service_disable(void);

/**
 * @brief Check if WiFi is connected
 *
 * @return true if connected with IP
 */
bool wifi_service_is_connected(void);

/**
 * @brief Check if WiFi radio is enabled
 *
 * @return true if enabled
 */
bool wifi_service_is_enabled(void);

/**
 * @brief Check if WiFi network is available
 *
 * @return true if configured network is visible
 */
bool wifi_service_is_available(void);

/**
 * @brief Get WiFi status
 *
 * @param[out] status Status structure to fill
 * @return 0 on success, negative errno on failure
 */
int wifi_service_get_status(wifi_status_t *status);

/**
 * @brief Get transport status for Network Manager
 *
 * @param[out] status Transport status to fill
 * @return 0 on success, negative errno on failure
 */
int wifi_service_get_transport_status(transport_status_t *status);

/**
 * @brief Set WiFi credentials
 *
 * @param creds Credentials to set
 * @return 0 on success, negative errno on failure
 */
int wifi_service_set_credentials(const wifi_credentials_t *creds);

/**
 * @brief Register event callback
 *
 * @param callback Callback function
 * @return 0 on success, negative errno on failure
 */
int wifi_service_register_callback(wifi_event_callback_t callback);

/**
 * @brief Trigger network scan
 *
 * @return 0 on success, negative errno on failure
 */
int wifi_service_scan(void);

/**
 * @brief Get the network interface for the wifi
 * @return Pointer to net_if, or NULL if not initialized
 */
struct net_if *wifi_get_net_iface(void);

#endif /* WIFI_SERVICE_H */
