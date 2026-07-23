/* include/lte_service.h */

#ifndef LTE_SERVICE_H
#define LTE_SERVICE_H

#include <zephyr/kernel.h>
#include "network_manager_types.h"


/**
 * @brief LTE service event callback type
 */
typedef void (*lte_event_callback_t)(nmgr_ievt_t event);

/**
 * @brief LTE registration status
 */
typedef enum {
    LTE_REG_NOT_REGISTERED = 0,
    LTE_REG_REGISTERED_HOME,
    LTE_REG_SEARCHING,
    LTE_REG_DENIED,
    LTE_REG_UNKNOWN,
    LTE_REG_REGISTERED_ROAMING
} lte_reg_status_t;

/**
 * @brief LTE detailed status
 */
typedef struct {
    bool modem_initialized;
    bool sim_ready;
    lte_reg_status_t registration;
    bool pdp_active;
    bool ip_acquired;
    int16_t rsrp;        /* Reference Signal Received Power */
    int16_t rsrq;        /* Reference Signal Received Quality */
    uint8_t signal_bars; /* 0-5 */
    char operator_name[32];
    char ip_address[16];
} lte_status_t;

/**
 * @brief Initialize LTE service
 *
 * @return 0 on success, negative errno on failure
 */
int lte_service_init(void);

/**
 * @brief Enable LTE radio and begin connection
 *
 * @return 0 on success, negative errno on failure
 */
int lte_service_enable(void);

/**
 * @brief Disable LTE radio
 *
 * @return 0 on success, negative errno on failure
 */
int lte_service_disable(void);

/**
 * @brief Check if LTE is connected
 *
 * @return true if connected with IP
 */
bool lte_service_is_connected(void);

/**
 * @brief Check if LTE radio is enabled
 *
 * @return true if enabled
 */
bool lte_service_is_enabled(void);

/**
 * @brief Get LTE status
 *
 * @param[out] status Status structure to fill
 * @return 0 on success, negative errno on failure
 */
int lte_service_get_status(lte_status_t *status);

/**
 * @brief Get transport status for Network Manager
 *
 * @param[out] status Transport status to fill
 * @return 0 on success, negative errno on failure
 */
int lte_service_get_transport_status(transport_status_t *status);

/**
 * @brief Register event callback
 *
 * @param callback Callback function
 * @param user_data User data
 * @return 0 on success, negative errno on failure
 */
int lte_service_register_callback(lte_event_callback_t callback);

/**
 * @brief Set low power mode
 *
 * @param enable Enable/disable low power mode
 * @return 0 on success, negative errno on failure
 */
int lte_service_set_low_power(bool enable);

/**
 * @brief Get the network interface for the modem
 * @return Pointer to net_if, or NULL if not initialized
 */
struct net_if *lte_modem_get_net_iface(void);


#endif /* LTE_SERVICE_H */
