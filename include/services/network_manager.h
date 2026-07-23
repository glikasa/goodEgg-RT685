/* include/network_manager.h */

#ifndef NETWORK_MANAGER_H
#define NETWORK_MANAGER_H

#include <zephyr/kernel.h>
#include <services/network_manager_types.h>


/**
 * @defgroup network_manager Network Manager API
 * @brief Centralized network connectivity management
 * @{
 */

/**
 * @brief Initialize the Network Manager subsystem
 *
 * Must be called before any other Network Manager functions.
 * Initializes state machine, transport services, and event system.
 *
 * @return 0 on success, negative errno on failure
 */
//int network_manager_init(void);

/**
 * @brief Start the Network Manager
 *
 * Begins network operations according to configured policy.
 *
 * @return 0 on success, negative errno on failure
 */
int network_manager_start(void);

/**
 * @brief Stop the Network Manager
 *
 * Disconnects all transports and enters OFF state.
 *
 * @return 0 on success, negative errno on failure
 */
int network_manager_stop(void);

/**
 * @brief Check if network is online
 *
 * Applications should use this instead of checking transport states.
 *
 * @return true if network connectivity is available
 */
bool network_manager_is_online(void);

/**
 * @brief Get the currently active transport type
 *
 * @return Active transport type or NETWORK_TYPE_NONE
 */
network_type_t network_manager_get_active_transport(void);

/**
 * @brief Get current network state
 *
 * @return Current state machine state
 */
net_state_t network_manager_get_state(void);

/**
 * @brief Get detailed network status
 *
 * @param[out] status Pointer to status structure to fill
 * @return 0 on success, negative errno on failure
 */
int network_manager_get_status(network_status_t *status);

/**
 * @brief Set network selection policy
 *
 * @param policy The desired network policy
 * @return 0 on success, negative errno on failure
 */
int network_manager_set_policy(network_policy_t policy);

/**
 * @brief Get current network policy
 *
 * @return Current policy
 */
network_policy_t network_manager_get_policy(void);

/**
 * @brief Acquire network resources
 *
 * Increments reference count for the specified client.
 * Network will remain active while any client holds a reference.
 *
 * @param client Client identifier
 * @return 0 on success, negative errno on failure
 */
int network_manager_acquire(network_client_t client);

/**
 * @brief Release network resources
 *
 * Decrements reference count for the specified client.
 * When all clients release, network may enter low power state.
 *
 * @param client Client identifier
 * @return 0 on success, negative errno on failure
 */
int network_manager_release(network_client_t client);

/**
 * @brief Check if client has active network reference
 *
 * @param client Client identifier
 * @return true if client holds a reference
 */
bool network_manager_client_is_active(network_client_t client);

/**
 * @brief Get count of active network clients
 *
 * @return Number of clients holding references
 */
uint32_t network_manager_get_active_client_count(void);

// /**
//  * @brief Register callback for network events
//  *
//  * @param callback Callback function
//  * @return 0 on success, negative errno on failure
//  */
// int network_manager_register_callback(network_event_callback_t callback);
//
// /**
//  * @brief Unregister callback for network events
//  *
//  * @param callback Previously registered callback
//  * @return 0 on success, negative errno on failure
//  */
// int network_manager_unregister_callback(network_event_callback_t callback);

/**
 * @brief Force a specific transport (for testing/debugging)
 *
 * @param transport Transport to force
 * @return 0 on success, negative errno on failure
 */
int network_manager_force_transport(network_type_t transport);

/**
 * @brief Trigger manual failover
 *
 * @return 0 on success, negative errno on failure
 */
int network_manager_trigger_failover(void);

/**
 * @brief Get state name string
 *
 * @param state State value
 * @return State name string
 */
const char *network_manager_state_str(net_state_t state);

/**
 * @brief Get event name string
 *
 * @param event Event value
 * @return Event name string
 */
const char *network_manager_event_str(network_event_t event);

/**
 * @brief Get policy name string
 *
 * @param policy Policy value
 * @return Policy name string
 */
const char *network_manager_policy_str(network_policy_t policy);

/**
 * @brief Get the network interface for name of the active netork
 * @return Pointer to net_if, or NULL if not initialized
 */

const char* network_get_active_iface_name();

#endif /* NETWORK_MANAGER_H */
