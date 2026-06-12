
#ifndef WIFI_CREDENTIALS_H
#define WIFI_CREDENTIALS_H

#include <zephyr/kernel.h>
#include <stdbool.h>

#define WIFI_SSID_MAX_LEN           32

#define WIFI_PSK_MAX_LEN            64

#define WIFI_MAX_STORED_NETWORKS    3

typedef struct {

    char ssid[WIFI_SSID_MAX_LEN + 1];

    char psk[WIFI_PSK_MAX_LEN + 1];

    uint8_t security_type;  /* WIFI_SECURITY_TYPE_PSK, etc */

    bool valid;

    int8_t priority;        /* Higher = preferred */

} wifi_stored_network_t;

typedef struct {

    wifi_stored_network_t networks[WIFI_MAX_STORED_NETWORKS];
    
    uint8_t count;

    uint8_t active_index;   /* Currently connected network */

} wifi_credentials_storage_t;

/**
 * @brief Initialize WiFi credentials subsystem
 */
int wifi_credentials_init(void);

/**
 * @brief Store WiFi credentials
 */
int wifi_credentials_store(const char *ssid, const char *psk, 
                            uint8_t security_type);

/**
 * @brief Load WiFi credentials
 */
int wifi_credentials_load(wifi_stored_network_t *creds, size_t max_count,
                           size_t *loaded_count);

/**
 * @brief Delete specific network
 */
int wifi_credentials_delete(const char *ssid);

/**
 * @brief Clear all stored credentials
 */
int wifi_credentials_clear_all(void);

/**
 * @brief Get credential by index
 */
int wifi_credentials_get(uint8_t index, wifi_stored_network_t *cred);

#endif /* WIFI_CREDENTIALS_H */
