
#ifndef NETWORK_MANAGER_TYPES_H
#define NETWORK_MANAGER_TYPES_H

#include <stdint.h>
#include <stdbool.h>




/**
 * @brief Network states as defined in specification
 */
typedef enum {

    NET_STATE_OFF = 0,

    NET_STATE_INITIALIZING,

    NET_STATE_WIFI_CONNECTING,

    NET_STATE_WIFI_ACTIVE,

    NET_STATE_LTE_CONNECTING,

    NET_STATE_LTE_ACTIVE,

    NET_STATE_FAILOVER,

    NET_STATE_RECOVERY,

    NET_STATE_NO_NETWORK,

    NET_STATE_COUNT

} net_state_t;

/**
 * @brief Network transport types
 */
typedef enum {

    NETWORK_TYPE_NONE = 0,
    
    NETWORK_TYPE_WIFI,

    NETWORK_TYPE_LTE

} network_type_t;

/**
 * @brief Network policies for transport selection
 */
typedef enum {

    NETWORK_POLICY_WIFI_PREFERRED = 0,

    NETWORK_POLICY_LTE_PREFERRED,

    NETWORK_POLICY_WIFI_ONLY,

    NETWORK_POLICY_LTE_ONLY,

    NETWORK_POLICY_COUNT

} network_policy_t;

/**
 * @brief Network events published to applications
 */
typedef enum {

    NETWORK_EVENT_NONE = 0,

    NETWORK_EVENT_ONLINE,

    NETWORK_EVENT_OFFLINE,

    //NETWORK_EVENT_WIFI_ACTIVE,

    //NETWORK_EVENT_LTE_ACTIVE,

    NETWORK_EVENT_TRANSPORT_CHANGED,

    //NETWORK_EVENT_IP_ACQUIRED,

    //NETWORK_EVENT_IP_LOST,

    NETWORK_EVENT_FAILOVER_STARTED,

    NETWORK_EVENT_RECOVERY_STARTED,

    NETWORK_EVENT_ERROR

} network_event_t;

/**
 * @brief Network client identifiers for reference counting
 */
typedef enum {

    NETWORK_CLIENT_MQTT = 0,

    NETWORK_CLIENT_OTA,

    NETWORK_CLIENT_TELEMETRY,

    NETWORK_CLIENT_NTP,

    NETWORK_CLIENT_CLOUD,

    NETWORK_CLIENT_USER_1,

    NETWORK_CLIENT_USER_2,

    NETWORK_CLIENT_USER_3,

    NETWORK_CLIENT_COUNT

} network_client_t;

/**
 * @brief Internal events for state machine
 */

typedef enum {

    NMGR_IEVT_NONE,

    NMGR_IEVT_START,

    NMGR_IEVT_STOP,

    NMGR_IEVT_WIFI_CONNECTED,

    NMGR_IEVT_WIFI_DISCONNECTED,

    NMGR_IEVT_WIFI_FAILED,

    NMGR_IEVT_IP_ACQUIRED,

    NMGR_IEVT_IP_LOST,

    NMGR_IEVT_LTE_REGISTERED,

    NMGR_IEVT_LTE_CONNECTED,

    NMGR_IEVT_LTE_DISCONNECTED,

    NMGR_IEVT_LTE_FAILED,

    NMGR_IEVT_CONNECT_TIMEOUT,

    NMGR_IEVT_POLICY_CHANGED,

    NMGR_IEVT_RECOVERY_CHECK,

    NMGR_IEVT_COUNT,

} nmgr_ievt_t;

typedef enum {

    NET_INTERNAL_EVENT_NONE = 0,

    NET_INTERNAL_EVENT_START,

    NET_INTERNAL_EVENT_STOP,

    NET_INTERNAL_EVENT_WIFI_AVAILABLE,

    NET_INTERNAL_EVENT_WIFI_CONNECTED,

    NET_INTERNAL_EVENT_WIFI_DISCONNECTED,

    NET_INTERNAL_EVENT_WIFI_FAILED,

    NET_INTERNAL_EVENT_LTE_REGISTERED,

    NET_INTERNAL_EVENT_LTE_CONNECTED,

    NET_INTERNAL_EVENT_LTE_DISCONNECTED,

    NET_INTERNAL_EVENT_LTE_FAILED,

    NET_INTERNAL_EVENT_IP_ACQUIRED,

    NET_INTERNAL_EVENT_IP_LOST,

    NET_INTERNAL_EVENT_TIMEOUT,

    NET_INTERNAL_EVENT_POLICY_CHANGED,

    NET_INTERNAL_EVENT_RECOVERY_CHECK

} net_internal_event_t;

/**
 * @brief Transport service status
 */
typedef struct {

    bool initialized;

    bool enabled;

    bool connected;

    bool ip_acquired;

    int8_t signal_strength;   /* RSSI for WiFi, dBm for LTE */

    uint8_t signal_quality;   /* 0-100% */

} transport_status_t;

/**
 * @brief Network status information
 */
typedef struct {

    net_state_t state;

    network_type_t active_transport;

    network_policy_t policy;

    bool online;

    transport_status_t wifi;

    transport_status_t lte;

    uint32_t uptime_seconds;

    uint32_t failover_count;

} network_status_t;

/**
 * @brief Event message structure for ZBus
 */
typedef struct {

    network_event_t event;

    network_type_t transport;

    net_state_t state;

    char ip_address[46];

    int error_code;

    uint32_t timestamp;

} network_event_msg_t;

/**
 * @brief State change message for ZBus
 */
typedef struct {

    net_state_t previous_state;

    net_state_t current_state;

    network_type_t transport;

    uint32_t timestamp;

} network_state_msg_t;


typedef void (*net_state_handler_t)(net_internal_event_t event);

/**
 * @brief State table entry
 */
typedef struct {

    net_state_t state;

    net_state_handler_t handler;

    const char *name;

} net_state_table_entry_t;

/**
 * @brief Callback function type for network events
 */
typedef void (*network_event_callback_t)(network_event_t event, network_type_t transport);


#endif /* NETWORK_MANAGER_TYPES_H */
