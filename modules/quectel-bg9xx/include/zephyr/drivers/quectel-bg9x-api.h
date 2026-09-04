/*
 * Copyright (c) 2020 Analog Life LLC
 * SPDX-License-Identifier: Apache-2.0
 *
 * Public API for Quectel BG9x Modem Driver
 * Include this in your application code.
 */

#ifndef QUECTEL_BG9X_API_H
#define QUECTEL_BG9X_API_H

#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Modem events (for application callback)
 */
typedef enum {

    MODEM_EVT_READY,
    MODEM_EVT_REGISTERED,
    MODEM_EVT_CONNECTED,
    MODEM_EVT_DISCONNECTED,
    MODEM_EVT_ERROR,
    MODEM_EVT_OFF,
} modem_evt_t;

/**
 * @brief Network registration status
 */
typedef enum {
    MODEM_REG_NOT_REGISTERED = 0,
    MODEM_REG_REGISTERED_HOME,
    MODEM_REG_SEARCHING,
    MODEM_REG_DENIED,
    MODEM_REG_UNKNOWN,
    MODEM_REG_REGISTERED_ROAMING,
} modem_reg_status_t;

/**
 * @brief Modem error codes
 */
typedef enum {
    MODEM_ERROR_NONE = 0,
    MODEM_ERROR_TIMEOUT,
    MODEM_ERROR_COMMAND_FAILED,
    MODEM_ERROR_SIM_NOT_READY,
    MODEM_ERROR_SIM_PIN_REQUIRED,
    MODEM_ERROR_REGISTRATION_DENIED,
    MODEM_ERROR_REGISTRATION_TIMEOUT,
    MODEM_ERROR_PDP_ACTIVATION_FAILED,
    MODEM_ERROR_HARDWARE,
} modem_error_t;


/*===========================================================================*/
/* Callback Type                                                             */
/*===========================================================================*/

/**
 * @brief Event callback function type
 * @param event The event that occurred
 */
typedef void (*modem_event_callback_t)(modem_evt_t event);

/*===========================================================================*/
/* Public API Functions                                                      */
/*===========================================================================*/


/**
 * @brief Start the modem (power on and initialize)
 * @return 0 on success, -EBUSY if already running, -ENODEV if not initialized
 */
int modem_start(void);

/**
 * @brief Stop the modem (graceful power off)
 * @return 0 on success, -EALREADY if already off
 */
int modem_stop(void);


/**
 * @brief Connect to network (activate PDP context)
 *
 * If modem is off, this will also start it.
 *
 * @return 0 on success, -EALREADY if connected, -EBUSY if operation pending
 */
int modem_connect(void);

/**
 * @brief Disconnect from network (deactivate PDP context)
 * @return 0 on success, -ENOTCONN if not connected
 */
int modem_disconnect(void);

/**
 * @brief Check if modem is connected and ready for sockets
 * @return true if connected with active PDP context
 */
bool modem_is_connected(void);

/**
 * @brief Check if the SIM card is ready
 * @return true if SIM is ready
 */
bool modem_is_sim_ready(void);

/**
 * @brief Get current network registration status
 * @return Registration status
 */
modem_reg_status_t modem_get_registration(void);

/**
 * @brief Get current RSSI
 * @param[out] rssi RSSI in dBm
 * @return 0 on success
 */
int modem_get_rssi(int16_t *rssi);

/**
 * @brief Get assigned IP address
 * @param[out] ip_buf Buffer to store IP string
 * @param[in] ip_buf_len Buffer length
 * @return 0 on success, -ENOTCONN if no IP assigned
 */
int modem_get_ip_address(char *ip_buf, size_t ip_buf_len);

/**
 * @brief Get network interface
 * @return Pointer to net_if or NULL
 */
struct net_if *modem_get_iface(void);

/**
 * @brief Get the network operator the modem is currently registered to
 * @param[out] name_buf Buffer to store operator name string
 * @param[in] name_buf_len Buffer length
 * @return 0 on success, -ENOTCONN if no operator known yet
 */
int modem_get_operator_name(char *name_buf, size_t name_buf_len);

/**
 * @brief Register event callback
 * @param callback Callback function
 * @return 0 on success
 */
int modem_register_callback(modem_event_callback_t callback);

/**
 * @brief Unregister event callback
 * @return 0 on success
 */
int modem_unregister_callback(void);


#endif /* QUECTEL_BG9X_API_H */
