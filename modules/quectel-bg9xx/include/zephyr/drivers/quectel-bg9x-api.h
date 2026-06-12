/* quectel-bg9x-api.h */

#ifndef QUECTEL_BG9X_API_H
#define QUECTEL_BG9X_API_H

#include <zephyr/kernel.h>
#include <stdbool.h>
#include <stdint.h>


/**
 * @defgroup quectel_bg9x_api Quectel BG9x Modem Control API
 * @brief Public API for controlling the Quectel BG9x modem
 * @{
 */

/*===========================================================================*/
/* Modem States                                                              */
/*===========================================================================*/

/**
 * @brief Modem operational states
 */
typedef enum {
    MODEM_STATE_OFF = 0,        /**< Hardware powered off */
    MODEM_STATE_POWERING_ON,    /**< Power sequence in progress */
    MODEM_STATE_INITIALIZED,    /**< AT commands working, not registered */
    MODEM_STATE_SEARCHING,      /**< Searching for network */
    MODEM_STATE_REGISTERED,     /**< Registered, no PDP context */
    MODEM_STATE_CONNECTING,     /**< PDP activation in progress */
    MODEM_STATE_CONNECTED,      /**< PDP active, IP acquired */
    MODEM_STATE_DISCONNECTING,  /**< PDP deactivation in progress */
    MODEM_STATE_POWERING_OFF,   /**< Power-off sequence in progress */
    MODEM_STATE_ERROR           /**< Error state */
} modem_state_t;

/**
 * @brief Network registration status
 */
typedef enum {
    MODEM_REG_NOT_REGISTERED = 0,
    MODEM_REG_REGISTERED_HOME,
    MODEM_REG_SEARCHING,
    MODEM_REG_DENIED,
    MODEM_REG_UNKNOWN,
    MODEM_REG_REGISTERED_ROAMING
} modem_reg_status_t;

/**
 * @brief Modem events sent via callback
 */
typedef enum {
    MODEM_EVENT_NONE = 0,
    MODEM_EVENT_POWERED_ON,         /**< Modem powered on and AT ready */
    MODEM_EVENT_POWERED_OFF,        /**< Modem powered off */
    MODEM_EVENT_REGISTERED,         /**< Registered to network */
    MODEM_EVENT_REGISTRATION_LOST,  /**< Lost network registration */
    MODEM_EVENT_PDP_ACTIVATED,      /**< PDP context activated, IP ready */
    MODEM_EVENT_PDP_DEACTIVATED,    /**< PDP context deactivated */
    MODEM_EVENT_SIGNAL_UPDATE,      /**< Signal strength updated */
    MODEM_EVENT_ERROR               /**< Error occurred */
} modem_event_t;

/**
 * @brief Error codes for modem operations
 */
typedef enum {
    MODEM_ERROR_NONE = 0,
    MODEM_ERROR_TIMEOUT,
    MODEM_ERROR_SIM_NOT_READY,
    MODEM_ERROR_REGISTRATION_FAILED,
    MODEM_ERROR_PDP_ACTIVATION_FAILED,
    MODEM_ERROR_COMMAND_FAILED,
    MODEM_ERROR_HARDWARE
} modem_error_t;

/*===========================================================================*/
/* Status Structures                                                         */
/*===========================================================================*/

/**
 * @brief Modem identification information
 */
typedef struct {
    char manufacturer[32];
    char model[32];
    char revision[64];
    char firmware[64];
    char imei[20];
} modem_info_t;

/**
 * @brief SIM card information
 */
typedef struct {
    bool ready;
    char status[16];
    char imsi[20];
    char iccid[24];
} modem_sim_info_t;

/**
 * @brief Network status information
 */
typedef struct {
    modem_reg_status_t registration;
    int16_t rssi;               /**< Signal strength in dBm */
    uint8_t signal_bars;        /**< Signal bars (0-5) */
    char operator_name[32];
} modem_network_info_t;

/**
 * @brief PDP context information
 */
typedef struct {
    bool active;
    int context_id;
    int type;                   /**< 1=IPv4, 2=IPv6 */
    char ip_address[46];
} modem_pdp_info_t;

/**
 * @brief Complete modem status
 */
typedef struct {
    modem_state_t state;
    modem_error_t last_error;
    modem_info_t info;
    modem_sim_info_t sim;
    modem_network_info_t network;
    modem_pdp_info_t pdp;
} modem_status_t;

/**
 * @brief Event data passed to callback
 */
typedef struct {
    modem_event_t event;
    modem_state_t state;
    modem_error_t error;
    union {
        struct {
            modem_reg_status_t status;
        } registration;
        struct {
            char ip_address[46];
        } pdp;
        struct {
            int16_t rssi;
        } signal;
    } data;
} modem_event_data_t;

/*===========================================================================*/
/* Callback Type                                                             */
/*===========================================================================*/

/**
 * @brief Callback function type for modem events
 *
 * @param event_data Event information
 * @param user_data User data passed during registration
 */
typedef void (*modem_event_callback_t)(const modem_event_data_t *event_data,
                                        void *user_data);

/*===========================================================================*/
/* Control Functions                                                         */
/*===========================================================================*/

/**
 * @brief Power on the modem
 *
 * Initiates the power-on sequence. This is asynchronous - completion
 * is signaled via MODEM_EVENT_POWERED_ON callback.
 *
 * @return 0 on sequence started, negative errno on failure
 */
int modem_power_on(void);

/**
 * @brief Power off the modem
 *
 * Initiates graceful power-off. Completion signaled via
 * MODEM_EVENT_POWERED_OFF callback.
 *
 * @return 0 on sequence started, negative errno on failure
 */
int modem_power_off(void);

/**
 * @brief Activate PDP context and connect to data network
 *
 * Requires modem to be in REGISTERED state. Completion signaled
 * via MODEM_EVENT_PDP_ACTIVATED callback.
 *
 * @return 0 on activation started, negative errno on failure
 */
int modem_connect(void);

/**
 * @brief Deactivate PDP context
 *
 * Tears down data connection while remaining registered.
 * Completion signaled via MODEM_EVENT_PDP_DEACTIVATED callback.
 *
 * @return 0 on deactivation started, negative errno on failure
 */
int modem_disconnect(void);

/**
 * @brief Enter airplane mode (disable radio, keep modem on)
 *
 * @return 0 on success, negative errno on failure
 */
int modem_airplane_mode(bool enable);

/*===========================================================================*/
/* Status Functions                                                          */
/*===========================================================================*/

/**
 * @brief Get current modem state
 *
 * @return Current state
 */
modem_state_t modem_get_state(void);

/**
 * @brief Get complete modem status
 *
 * @param[out] status Status structure to fill
 * @return 0 on success, negative errno on failure
 */
int modem_get_status(modem_status_t *status);

/**
 * @brief Get modem identification info
 *
 * @param[out] info Info structure to fill
 * @return 0 on success, negative errno on failure
 */
int modem_get_info(modem_info_t *info);

/**
 * @brief Get current signal strength
 *
 * @param[out] rssi Signal strength in dBm
 * @return 0 on success, negative errno on failure
 */
int modem_get_rssi(int16_t *rssi);

/**
 * @brief Get network registration status
 *
 * @return Registration status
 */
modem_reg_status_t modem_get_registration(void);

/**
 * @brief Check if modem has IP connectivity
 *
 * @return true if PDP context is active with IP
 */
bool modem_is_connected(void);

/**
 * @brief Get assigned IP address
 *
 * @param[out] ip_buf Buffer to store IP string
 * @param ip_buf_len Buffer length
 * @return 0 on success, negative errno on failure
 */
int modem_get_ip_address(char *ip_buf, size_t ip_buf_len);

/*===========================================================================*/
/* Signal Monitoring                                                         */
/*===========================================================================*/

/**
 * @brief Start periodic signal strength monitoring
 *
 * @param interval_sec Interval between measurements in seconds
 * @return 0 on success, negative errno on failure
 */
int modem_rssi_monitor_start(uint32_t interval_sec);

/**
 * @brief Stop signal strength monitoring
 *
 * @return 0 on success, negative errno on failure
 */
int modem_rssi_monitor_stop(void);

/*===========================================================================*/
/* Callback Registration                                                     */
/*===========================================================================*/

/**
 * @brief Register callback for modem events
 *
 * @param callback Callback function
 * @param user_data User data passed to callback
 * @return 0 on success, negative errno on failure
 */
int modem_register_callback(modem_event_callback_t callback, void *user_data);

/**
 * @brief Unregister callback
 *
 * @return 0 on success, negative errno on failure
 */
int modem_unregister_callback(void);

/*===========================================================================*/
/* Utility Functions                                                         */
/*===========================================================================*/

/**
 * @brief Get state name string
 *
 * @param state State value
 * @return State name string
 */
const char *modem_state_str(modem_state_t state);

/**
 * @brief Get event name string
 *
 * @param event Event value
 * @return Event name string
 */
const char *modem_event_str(modem_event_t event);

/**
 * @brief Get registration status string
 *
 * @param status Registration status
 * @return Status string
 */
const char *modem_reg_status_str(modem_reg_status_t status);


#endif /* QUECTEL_BG9X_API_H */
