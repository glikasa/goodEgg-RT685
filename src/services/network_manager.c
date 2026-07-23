
#include "services/network_manager_types.h"
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/conn_mgr_monitor.h>
#include <zephyr/zbus/zbus.h>

#include <services/network_manager.h>
#include <services/lte_service.h>
#include <services/wifi_service.h>
#include <zephyr/net/wifi_mgmt.h>

LOG_MODULE_REGISTER(net_mgr, CONFIG_NETWORK_MANAGER_LOG_LEVEL);

#define NET_IFACE_NAME_LEN      8

/* Forward declarations */
static void process_internal_event(net_internal_event_t event);
static void on_lte_event(net_internal_event_t event, void *user_data);
static void on_wifi_event(net_internal_event_t event, void *user_data);
static void recovery_timer_handler(struct k_timer *timer);
static void connection_timeout_handler(struct k_timer *timer);

/* ZBus channel definitions */
ZBUS_CHAN_DEFINE(network_event_chan,
                 network_event_msg_t,
                 NULL,
                 NULL,
                 ZBUS_OBSERVERS_EMPTY,
                 ZBUS_MSG_INIT(0));

ZBUS_CHAN_DEFINE(network_state_chan,
                 network_state_msg_t,
                 NULL,
                 NULL,
                 ZBUS_OBSERVERS_EMPTY,
                 ZBUS_MSG_INIT(0));

K_MSGQ_DEFINE(event_queue, sizeof(net_internal_event_t), 16, 4);
K_MUTEX_DEFINE(manager_mutex);

/* Timers */
K_TIMER_DEFINE(recovery_timer, recovery_timer_handler, NULL);
K_TIMER_DEFINE(connection_timer, connection_timeout_handler, NULL);

/* Callback management */
#define MAX_CALLBACKS       8


static network_event_callback_t callbacks[MAX_CALLBACKS];

static uint8_t callback_count;

// Network Manager state 
typedef struct {

    bool initialized;

    bool running;
    
    net_state_t current_state;
    net_state_t previous_state;
    
    /* Policy */
    network_policy_t policy;
    
    /* Active transport */
    network_type_t active_transport;
    
    /* Reference counting */
    uint32_t client_refs;  /* Bitmask of active clients */
    
    /* Statistics */
    uint32_t failover_count;
    uint32_t start_time;
    
    /* Recovery tracking */
    bool recovery_pending;
    uint32_t recovery_start_time;

    char active_iface_name[NET_IFACE_NAME_LEN];
    
} network_manager_state_t;

static network_manager_state_t nm_state;

/* Zephyr network management callback */
//static struct net_mgmt_event_callback l4_cb;

/* String tables */
static const char *state_strings[] = {
    [NET_STATE_OFF] = "OFF",
    [NET_STATE_INITIALIZING] = "INITIALIZING",
    [NET_STATE_WIFI_CONNECTING] = "WIFI_CONNECTING",
    [NET_STATE_WIFI_ACTIVE] = "WIFI_ACTIVE",
    [NET_STATE_LTE_CONNECTING] = "LTE_CONNECTING",
    [NET_STATE_LTE_ACTIVE] = "LTE_ACTIVE",
    [NET_STATE_FAILOVER] = "FAILOVER",
    [NET_STATE_RECOVERY] = "RECOVERY",
    [NET_STATE_NO_NETWORK] = "NO_NETWORK",
};

static const char *event_strings[] = {
    [NETWORK_EVENT_NONE] = "NONE",
    [NETWORK_EVENT_ONLINE] = "ONLINE",
    [NETWORK_EVENT_OFFLINE] = "OFFLINE",
    // [NETWORK_EVENT_WIFI_ACTIVE] = "WIFI_ACTIVE",
    // [NETWORK_EVENT_LTE_ACTIVE] = "LTE_ACTIVE",
    [NETWORK_EVENT_TRANSPORT_CHANGED] = "TRANSPORT_CHANGED",
    // [NETWORK_EVENT_IP_ACQUIRED] = "IP_ACQUIRED",
    // [NETWORK_EVENT_IP_LOST] = "IP_LOST",
    [NETWORK_EVENT_FAILOVER_STARTED] = "FAILOVER_STARTED",
    [NETWORK_EVENT_RECOVERY_STARTED] = "RECOVERY_STARTED",
    [NETWORK_EVENT_ERROR] = "ERROR",
};

static const char *policy_strings[] = {
    [NETWORK_POLICY_WIFI_PREFERRED] = "WIFI_PREFERRED",
    [NETWORK_POLICY_LTE_PREFERRED] = "LTE_PREFERRED",
    [NETWORK_POLICY_WIFI_ONLY] = "WIFI_ONLY",
    [NETWORK_POLICY_LTE_ONLY] = "LTE_ONLY",
};

/*===========================================================================*/
/* Helper Functions                                                          */
/*===========================================================================*/

const char *network_manager_state_str(net_state_t state){

    if(state < NET_STATE_COUNT) {

        return state_strings[state];
    }
    return "UNKNOWN";
}

const char *network_manager_event_str(network_event_t event){

    if(event <= NETWORK_EVENT_ERROR) {

        return event_strings[event];
    }
    return "UNKNOWN";
}

const char *network_manager_policy_str(network_policy_t policy){

    if(policy < NETWORK_POLICY_COUNT) {

        return policy_strings[policy];
    }
    return "UNKNOWN";
}

static inline uint32_t get_uptime_seconds(void){

    return k_uptime_get_32() / 1000;
}

static void submit_internal_event(net_internal_event_t event){

    int ret = k_msgq_put(&event_queue, &event, K_NO_WAIT);
    if(ret != 0) {
        LOG_ERR("Failed to queue internal event %d: %d", event, ret);
    }
}

/*===========================================================================*/
/* Event Publishing                                                          */
/*===========================================================================*/

static void publish_event(network_event_t event) {

    network_event_msg_t msg = {
        .event = event,
        .transport = nm_state.active_transport,
        .state = nm_state.current_state,
        .error_code = 0,
        .timestamp = k_uptime_get_32()
    };
    
    // Publish to ZBus 
    int ret = zbus_chan_pub(&network_event_chan, &msg, K_MSEC(100));
    if(ret != 0) {

        LOG_WRN("Failed to publish event to ZBus: %d", ret);
    }
    LOG_INF("Event: %s (transport=%d)", 
            network_manager_event_str(event),
            nm_state.active_transport);
    
    //Notify registered callbacks 
    k_mutex_lock(&manager_mutex, K_FOREVER);
    for(int i = 0; i < callback_count; i++) {

        if(callbacks[i]) {

            callbacks[i](event, nm_state.active_transport);
        }
    }
    k_mutex_unlock(&manager_mutex);
}

static void publish_state_change(net_state_t old_state, net_state_t new_state) {

    network_state_msg_t msg = {
        .previous_state = old_state,
        .current_state = new_state,
        .transport = nm_state.active_transport,
        .timestamp = k_uptime_get_32()
    };
    zbus_chan_pub(&network_state_chan, &msg, K_MSEC(100));
    LOG_INF("State: %s -> %s",
            network_manager_state_str(old_state),
            network_manager_state_str(new_state));
}

/*===========================================================================*/
/* State Transitions                                                         */
/*===========================================================================*/

static void set_state(net_state_t new_state){

    if(nm_state.current_state == new_state) {
        return;
    }
    nm_state.previous_state = nm_state.current_state;
    nm_state.current_state = new_state;
    publish_state_change(nm_state.previous_state, new_state);
}

/*===========================================================================*/
/* Zephyr Network Management Events                                          */
/*===========================================================================*/

// static void l4_event_handler(struct net_mgmt_event_callback *cb,
//                              uint64_t mgmt_event,
//                              struct net_if *iface){
//
//     switch (mgmt_event) {
//
//     case NET_EVENT_L4_CONNECTED:
//
//         LOG_INF("NET_EVENT_L4_CONNECTED");
//         submit_internal_event(NET_INTERNAL_EVENT_IP_ACQUIRED);
//         break;
//
//     case NET_EVENT_L4_DISCONNECTED:
//
//         LOG_INF("NET_EVENT_L4_DISCONNECTED");
//         submit_internal_event(NET_INTERNAL_EVENT_IP_LOST);
//         break;
//
//     default:
//         break;
//     }
// }

/*===========================================================================*/
/* Timer Handlers                                                            */
/*===========================================================================*/

static void recovery_timer_handler(struct k_timer *timer){

    ARG_UNUSED(timer);
    submit_internal_event(NET_INTERNAL_EVENT_RECOVERY_CHECK);
}

static void connection_timeout_handler(struct k_timer *timer){

    ARG_UNUSED(timer);
    submit_internal_event(NET_INTERNAL_EVENT_TIMEOUT);
}

/*===========================================================================*/
/* Transport Service Callbacks                                               */
/*===========================================================================*/

static void on_wifi_event(net_internal_event_t event, void *user_data){

    ARG_UNUSED(user_data);
    LOG_DBG("WiFi event: %d", event);
    submit_internal_event(event);
}

static void on_lte_event(net_internal_event_t event, void *user_data){

    ARG_UNUSED(user_data);
    LOG_DBG("LTE event: %d", event);
    submit_internal_event(event);
}

/*===========================================================================*/
/* Policy Engine                                                             */
/*===========================================================================*/

static network_type_t get_primary_transport(void){

    switch (nm_state.policy) {
    case NETWORK_POLICY_WIFI_PREFERRED:
    case NETWORK_POLICY_WIFI_ONLY:
        return NETWORK_TYPE_WIFI;
        
    case NETWORK_POLICY_LTE_PREFERRED:
    case NETWORK_POLICY_LTE_ONLY:
        return NETWORK_TYPE_LTE;
        
    default:
        return NETWORK_TYPE_WIFI;
    }
}

static network_type_t get_secondary_transport(void) {

    switch (nm_state.policy) {
    case NETWORK_POLICY_WIFI_PREFERRED:
        return NETWORK_TYPE_LTE;
        
    case NETWORK_POLICY_LTE_PREFERRED:
        return NETWORK_TYPE_WIFI;
        
    case NETWORK_POLICY_WIFI_ONLY:
    case NETWORK_POLICY_LTE_ONLY:
        return NETWORK_TYPE_NONE;
        
    default:
        return NETWORK_TYPE_LTE;
    }
}

static bool is_transport_allowed(network_type_t transport){

    switch (nm_state.policy) {

    case NETWORK_POLICY_WIFI_ONLY:
        return (transport == NETWORK_TYPE_WIFI);
        
    case NETWORK_POLICY_LTE_ONLY:
        return (transport == NETWORK_TYPE_LTE);
        
    case NETWORK_POLICY_WIFI_PREFERRED:
    case NETWORK_POLICY_LTE_PREFERRED:
        return true;
        
    default:
        return false;
    }
}

static bool should_recover_to_primary(void) {

    /*
     * Whether primary is "available" can't be answered passively here - the
     * primary's radio/modem may be fully powered off while it's the backup,
     * so there's nothing reliable to poll. The actual test is
     * enable_transport_keep_state() bringing it up in the background and
     * waiting for IP_ACQUIRED vs TIMEOUT (see handle_state_recovery()); this
     * just gates whether that attempt is worth making at all.
     */
    network_type_t primary = get_primary_transport();

    return nm_state.active_transport != primary;
}

/*===========================================================================*/
/* Transport Control                                                         */
/*===========================================================================*/

static int enable_transport(network_type_t transport){

    int ret = 0;
    LOG_INF("Enabling transport: %d", transport);
    switch (transport) {

    case NETWORK_TYPE_WIFI:

        ret = wifi_service_enable();
        if(ret == 0) {

            set_state(NET_STATE_WIFI_CONNECTING);
            k_timer_start(&connection_timer,
                         K_SECONDS(CONFIG_NETWORK_MANAGER_CONN_TIMEOUT_SEC),
                         K_NO_WAIT);
        }
        break;
    case NETWORK_TYPE_LTE:

        ret = lte_service_enable();
        if(ret == 0) {

            set_state(NET_STATE_LTE_CONNECTING);
            k_timer_start(&connection_timer,
                         K_SECONDS(240),
                         K_NO_WAIT);
        }
        break;
    default:
        ret = -EINVAL;
        break;
    }
    return ret;
}

/*
 * Used by NET_STATE_RECOVERY to bring the primary transport up in the
 * background while the backup stays active (make-before-break). Unlike
 * enable_transport(), this does NOT call set_state() - handle_state_recovery()
 * owns its own IP_ACQUIRED / TIMEOUT / *_FAILED handling and needs to still be
 * dispatching those events while the primary comes up. Calling
 * enable_transport() here would immediately switch state to
 * *_CONNECTING, so the eventual IP_ACQUIRED would land in the generic
 * handle_state_wifi_connecting()/handle_state_lte_connecting() handlers
 * instead - which never disable the backup transport, never publish
 * NETWORK_EVENT_TRANSPORT_CHANGED, and never clear recovery_pending or stop
 * recovery_timer.
 */
static int enable_transport_keep_state(network_type_t transport){

    int ret = 0;
    uint32_t timeout = CONFIG_NETWORK_MANAGER_CONN_TIMEOUT_SEC;
    LOG_INF("Enabling transport in background (recovery): %d", transport);
    switch (transport) {
    case NETWORK_TYPE_WIFI:
        ret = wifi_service_enable();
        break;
    case NETWORK_TYPE_LTE:
        ret = lte_service_enable();
        timeout = 240;
        break;
    default:
        ret = -EINVAL;
        break;
    }
    if(ret == 0) {
        k_timer_start(&connection_timer, K_SECONDS(timeout), K_NO_WAIT);
    }
    return ret;
}

static int disable_transport(network_type_t transport){

    LOG_INF("Disabling transport: %d", transport);
    switch (transport) {
    case NETWORK_TYPE_WIFI:
        return wifi_service_disable();
        
    case NETWORK_TYPE_LTE:
        return lte_service_disable();
        
    default:
        return -EINVAL;
    }
}

static void disable_all_transports(void){

    wifi_service_disable();
    lte_service_disable();
    nm_state.active_transport = NETWORK_TYPE_NONE;
}

/*===========================================================================*/
/* State Machine Implementation                                              */
/*===========================================================================*/

static void handle_state_off(net_internal_event_t event);
static void handle_state_initializing(net_internal_event_t event);
static void handle_state_wifi_connecting(net_internal_event_t event);
static void handle_state_wifi_active(net_internal_event_t event);
static void handle_state_lte_connecting(net_internal_event_t event);
static void handle_state_lte_active(net_internal_event_t event);
static void handle_state_failover(net_internal_event_t event);
static void handle_state_recovery(net_internal_event_t event);
static void handle_state_no_network(net_internal_event_t event);

/*===========================================================================*/
/* State Table                                                               */
/*===========================================================================*/

static const net_state_table_entry_t state_table[] = {

    { NET_STATE_OFF,              handle_state_off,              "OFF" },
    { NET_STATE_INITIALIZING,     handle_state_initializing,     "INITIALIZING" },
    { NET_STATE_WIFI_CONNECTING,  handle_state_wifi_connecting,  "WIFI_CONNECTING" },
    { NET_STATE_WIFI_ACTIVE,      handle_state_wifi_active,      "WIFI_ACTIVE" },
    { NET_STATE_LTE_CONNECTING,   handle_state_lte_connecting,   "LTE_CONNECTING" },
    { NET_STATE_LTE_ACTIVE,       handle_state_lte_active,       "LTE_ACTIVE" },
    { NET_STATE_FAILOVER,         handle_state_failover,         "FAILOVER" },
    { NET_STATE_RECOVERY,         handle_state_recovery,         "RECOVERY" },
    { NET_STATE_NO_NETWORK,       handle_state_no_network,       "NO_NETWORK" },
};

#define STATE_TABLE_SIZE ARRAY_SIZE(state_table)

/*===========================================================================*/
/* State Machine Dispatcher                                                  */
/*===========================================================================*/

static void process_internal_event(net_internal_event_t event){

    net_state_handler_t handler = NULL;
    for(int i = 0; i < STATE_TABLE_SIZE; i++) {

        if(state_table[i].state == nm_state.current_state) {

            handler = state_table[i].handler;
            break;
        }
    }
    if(handler) {

        LOG_DBG("Processing event %d in state %s", 
                event, network_manager_state_str(nm_state.current_state));
        handler(event);
    } else {

        LOG_ERR("No handler for state: %d", nm_state.current_state);
    }
}


static void handle_state_off(net_internal_event_t event){

    if(event == NET_INTERNAL_EVENT_START) {

        set_state(NET_STATE_INITIALIZING);
        enable_transport(get_primary_transport());
    }
}

static void handle_state_initializing(net_internal_event_t event){

    switch (event) {
    case NET_INTERNAL_EVENT_WIFI_CONNECTED:
    case NET_INTERNAL_EVENT_LTE_CONNECTED:
        break;
        
    case NET_INTERNAL_EVENT_IP_ACQUIRED:

        k_timer_stop(&connection_timer);
        if (nm_state.current_state == NET_STATE_WIFI_CONNECTING ||
            wifi_service_is_connected()) {

            set_state(NET_STATE_WIFI_ACTIVE);
            nm_state.active_transport = NETWORK_TYPE_WIFI;
            //publish_event(NETWORK_EVENT_WIFI_ACTIVE);
        } else if (nm_state.current_state == NET_STATE_LTE_CONNECTING ||
                   lte_service_is_connected()) {

            set_state(NET_STATE_LTE_ACTIVE);
            nm_state.active_transport = NETWORK_TYPE_LTE;
            //publish_event(NETWORK_EVENT_LTE_ACTIVE);
        }
        publish_event(NETWORK_EVENT_ONLINE);
        //publish_event(NETWORK_EVENT_IP_ACQUIRED);
        break;
        
    case NET_INTERNAL_EVENT_TIMEOUT:
    case NET_INTERNAL_EVENT_WIFI_FAILED:
    case NET_INTERNAL_EVENT_LTE_FAILED:
        /* Try secondary transport */
        {
            network_type_t secondary = get_secondary_transport();
            if (secondary != NETWORK_TYPE_NONE) {
                disable_transport(get_primary_transport());
                enable_transport(secondary);
            } else {
                set_state(NET_STATE_NO_NETWORK);
                publish_event(NETWORK_EVENT_OFFLINE);
            }
        }
        break;
        
    case NET_INTERNAL_EVENT_STOP:

        k_timer_stop(&connection_timer);
        disable_all_transports();
        set_state(NET_STATE_OFF);
        break;
        
    default:
        break;
    }
}

static void handle_state_wifi_connecting(net_internal_event_t event){

    switch (event) {

    case NET_INTERNAL_EVENT_WIFI_CONNECTED:
        LOG_INF("WiFi associated, waiting for IP");
        break;
        
    case NET_INTERNAL_EVENT_IP_ACQUIRED:

        k_timer_stop(&connection_timer);
        nm_state.active_transport = NETWORK_TYPE_WIFI;
        set_state(NET_STATE_WIFI_ACTIVE);
        publish_event(NETWORK_EVENT_ONLINE);
        //Start recovery monitoring if not on primary 
        if(get_primary_transport() != NETWORK_TYPE_WIFI) {

            k_timer_start(&recovery_timer,
                         K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC),
                         K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC));
        }
        break;
        
    case NET_INTERNAL_EVENT_TIMEOUT:
    case NET_INTERNAL_EVENT_WIFI_FAILED:
    //case NET_INTERNAL_EVENT_WIFI_DISCONNECTED:

        LOG_INF("ntw_mgr: WiFi Failed to connect");
        k_timer_stop(&connection_timer);
        wifi_service_disable();
        /* Try failover */
        if(is_transport_allowed(NETWORK_TYPE_LTE)) {

            set_state(NET_STATE_FAILOVER);
            nm_state.failover_count++;
            //publish_event(NETWORK_EVENT_FAILOVER_STARTED);
            enable_transport(NETWORK_TYPE_LTE);
        } else {

            set_state(NET_STATE_NO_NETWORK);
            publish_event(NETWORK_EVENT_OFFLINE);
        }
        break;
        
    case NET_INTERNAL_EVENT_STOP:
        k_timer_stop(&connection_timer);
        disable_all_transports();
        set_state(NET_STATE_OFF);
        break;
        
    default:
        break;
    }
}

static void handle_state_wifi_active(net_internal_event_t event){

    switch (event) {
    case NET_INTERNAL_EVENT_WIFI_DISCONNECTED:
    case NET_INTERNAL_EVENT_IP_LOST:

        LOG_WRN("WiFi connection lost");
        nm_state.active_transport = NETWORK_TYPE_NONE;
        publish_event(NETWORK_EVENT_OFFLINE);
        /* Clear WiFi's enabled flag so a later wifi_service_enable() (recovery
         * or a future failover back to WiFi) doesn't silently no-op with
         * -EALREADY against a service that thinks it's still enabled. */
        wifi_service_disable();
        //Attempt failover
        if(is_transport_allowed(NETWORK_TYPE_LTE)) {

            set_state(NET_STATE_FAILOVER);
            nm_state.failover_count++;
            enable_transport(NETWORK_TYPE_LTE);
        } else {

            // Try to reconnect WiFi
            set_state(NET_STATE_WIFI_CONNECTING);
            //publish_event(NETWORK_EVENT_OFFLINE);
            wifi_service_enable();
            k_timer_start(&connection_timer,
                         K_SECONDS(CONFIG_NETWORK_MANAGER_CONN_TIMEOUT_SEC),
                         K_NO_WAIT);
        }
        break;
        
    case NET_INTERNAL_EVENT_RECOVERY_CHECK:

        // Check if we should switch to primary (LTE in LTE_PREFERRED) 
        if (should_recover_to_primary()) {
            set_state(NET_STATE_RECOVERY);
            publish_event(NETWORK_EVENT_RECOVERY_STARTED);
            nm_state.recovery_pending = true;
            nm_state.recovery_start_time = k_uptime_get_32();
        }
        break;
        
    case NET_INTERNAL_EVENT_POLICY_CHANGED:

        // Re-evaluate current connection 
        if(!is_transport_allowed(NETWORK_TYPE_WIFI)) {

            wifi_service_disable();
            nm_state.active_transport = NETWORK_TYPE_NONE;
            publish_event(NETWORK_EVENT_OFFLINE);
            //publish_event(NETWORK_EVENT_IP_LOST);
            if(is_transport_allowed(NETWORK_TYPE_LTE)) {

                enable_transport(NETWORK_TYPE_LTE);
            } else {

                set_state(NET_STATE_NO_NETWORK);
                publish_event(NETWORK_EVENT_OFFLINE);
            }
        }
        break;
        
    case NET_INTERNAL_EVENT_STOP:
        k_timer_stop(&recovery_timer);
        disable_all_transports();
        publish_event(NETWORK_EVENT_OFFLINE);
        set_state(NET_STATE_OFF);
        break;
        
    default:
        break;
    }
}

static void handle_state_lte_connecting(net_internal_event_t event){

    switch (event) {
    case NET_INTERNAL_EVENT_LTE_REGISTERED:
    case NET_INTERNAL_EVENT_LTE_CONNECTED:
        LOG_DBG("LTE registered, waiting for IP");
        break;
        
    case NET_INTERNAL_EVENT_IP_ACQUIRED:

        k_timer_stop(&connection_timer);
        nm_state.active_transport = NETWORK_TYPE_LTE;
        set_state(NET_STATE_LTE_ACTIVE);
        publish_event(NETWORK_EVENT_ONLINE);
        //Start recovery monitoring if not on primary 
        if(get_primary_transport() != NETWORK_TYPE_LTE) {
            k_timer_start(&recovery_timer,
                         K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC),
                         K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC));
        }
        break;
        
    case NET_INTERNAL_EVENT_TIMEOUT:
    case NET_INTERNAL_EVENT_LTE_FAILED:
    case NET_INTERNAL_EVENT_LTE_DISCONNECTED:

        k_timer_stop(&connection_timer);
        lte_service_disable();
        publish_event(NETWORK_EVENT_OFFLINE);
        /* Try failover */
        if(is_transport_allowed(NETWORK_TYPE_WIFI)) {
            set_state(NET_STATE_FAILOVER);
            nm_state.failover_count++;
            publish_event(NETWORK_EVENT_FAILOVER_STARTED);
            enable_transport(NETWORK_TYPE_WIFI);
        } else {
            set_state(NET_STATE_NO_NETWORK);
        }
        break;
        
    case NET_INTERNAL_EVENT_STOP:
        k_timer_stop(&connection_timer);
        disable_all_transports();
        set_state(NET_STATE_OFF);
        break;
        
    default:
        break;
    }
}

static void handle_state_lte_active(net_internal_event_t event){

    switch (event) {
    case NET_INTERNAL_EVENT_LTE_DISCONNECTED:
    case NET_INTERNAL_EVENT_IP_LOST:

        LOG_WRN("LTE connection lost");
        publish_event(NETWORK_EVENT_OFFLINE);
        nm_state.active_transport = NETWORK_TYPE_NONE;

        /* Clear LTE's enabled flag so a later lte_service_enable() (recovery
         * or a future failover back to LTE) doesn't silently no-op with
         * -EALREADY against a service that thinks it's still enabled. */
        lte_service_disable();

        /* Attempt failover */
        if(is_transport_allowed(NETWORK_TYPE_WIFI)) {

            set_state(NET_STATE_FAILOVER);
            nm_state.failover_count++;
            enable_transport(NETWORK_TYPE_WIFI);
        } else {
            /* Try to reconnect LTE */
            set_state(NET_STATE_LTE_CONNECTING);
            lte_service_enable();
            k_timer_start(&connection_timer, K_SECONDS(240), K_NO_WAIT);
        }
        break;
        
    case NET_INTERNAL_EVENT_RECOVERY_CHECK:
        /* Check if we should switch to primary (WiFi in WIFI_PREFERRED) */
        if(should_recover_to_primary()) {

            set_state(NET_STATE_RECOVERY);
            publish_event(NETWORK_EVENT_RECOVERY_STARTED);
            nm_state.recovery_pending = true;
            nm_state.recovery_start_time = k_uptime_get_32();
        }
        break;
        
    case NET_INTERNAL_EVENT_POLICY_CHANGED:
        /* Re-evaluate current connection */
        if(!is_transport_allowed(NETWORK_TYPE_LTE)) {

            lte_service_disable();
            nm_state.active_transport = NETWORK_TYPE_NONE;
            publish_event(NETWORK_EVENT_OFFLINE);
            if(is_transport_allowed(NETWORK_TYPE_WIFI)) {

                enable_transport(NETWORK_TYPE_WIFI);
            } else {

                set_state(NET_STATE_NO_NETWORK);
            }
        }
        break;
        
    case NET_INTERNAL_EVENT_STOP:
        k_timer_stop(&recovery_timer);
        disable_all_transports();
        publish_event(NETWORK_EVENT_OFFLINE);
        set_state(NET_STATE_OFF);
        break;
        
    default:
        break;
    }
}

static void handle_state_failover(net_internal_event_t event){

    switch (event) {
    case NET_INTERNAL_EVENT_WIFI_CONNECTED:
    case NET_INTERNAL_EVENT_LTE_CONNECTED:
        break;
        
    case NET_INTERNAL_EVENT_IP_ACQUIRED:

        k_timer_stop(&connection_timer);
        if(wifi_service_is_connected()) {

            nm_state.active_transport = NETWORK_TYPE_WIFI;
            set_state(NET_STATE_WIFI_ACTIVE);
            // Disable LTE if it was the failed transport 
            lte_service_disable();
        } else if (lte_service_is_connected()) {

            set_state(NET_STATE_LTE_ACTIVE);
            nm_state.active_transport = NETWORK_TYPE_LTE;
            // Disable WiFi if it was the failed transport 
            wifi_service_disable();
        }
        
        publish_event(NETWORK_EVENT_TRANSPORT_CHANGED);
        //Start recovery timer to check for primary 
        k_timer_start(&recovery_timer,
                     K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC),
                     K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC));
        break;
        
    case NET_INTERNAL_EVENT_TIMEOUT:
    case NET_INTERNAL_EVENT_WIFI_FAILED:
    case NET_INTERNAL_EVENT_LTE_FAILED:
        k_timer_stop(&connection_timer);
        disable_all_transports();
        set_state(NET_STATE_NO_NETWORK);
        publish_event(NETWORK_EVENT_OFFLINE);
        break;
        
    case NET_INTERNAL_EVENT_STOP:
        k_timer_stop(&connection_timer);
        disable_all_transports();
        set_state(NET_STATE_OFF);
        break;
        
    default:
        break;
    }
}

static void handle_state_recovery(net_internal_event_t event){

    network_type_t primary = get_primary_transport();
    uint32_t elapsed = k_uptime_get_32() - nm_state.recovery_start_time;

    switch(event) {
    case NET_INTERNAL_EVENT_RECOVERY_CHECK:

        // Check hysteresis timer 
        if (elapsed >= (CONFIG_NETWORK_MANAGER_RECOVERY_HYSTERESIS_SEC * 1000)) {

            // Primary still available, perform switch 
            if (should_recover_to_primary()) {
                LOG_INF("Recovering to primary transport");

                // Enable primary while keeping current active
                enable_transport_keep_state(primary);
            } else {
                // Primary no longer available, cancel recovery 
                nm_state.recovery_pending = false;
                // Return to previous active state 
                if(nm_state.active_transport == NETWORK_TYPE_WIFI) {

                    set_state(NET_STATE_WIFI_ACTIVE);
                } else if (nm_state.active_transport == NETWORK_TYPE_LTE) {

                    set_state(NET_STATE_LTE_ACTIVE);
                }
            }
        }
        break;
        
    case NET_INTERNAL_EVENT_IP_ACQUIRED:

        k_timer_stop(&connection_timer);
        /* Check which transport connected */
        if(primary == NETWORK_TYPE_WIFI && wifi_service_is_connected()) {

            lte_service_disable();
            nm_state.active_transport = NETWORK_TYPE_WIFI;
            set_state(NET_STATE_WIFI_ACTIVE);
        } else if (primary == NETWORK_TYPE_LTE && lte_service_is_connected()) {

            wifi_service_disable();
            nm_state.active_transport = NETWORK_TYPE_LTE;
            set_state(NET_STATE_LTE_ACTIVE);
        }
        publish_event(NETWORK_EVENT_TRANSPORT_CHANGED);
        nm_state.recovery_pending = false;
        k_timer_stop(&recovery_timer);
        break;
        
    case NET_INTERNAL_EVENT_TIMEOUT:
    case NET_INTERNAL_EVENT_WIFI_FAILED:
    case NET_INTERNAL_EVENT_LTE_FAILED:
        /* Recovery failed, stay on current transport */
        LOG_WRN("Recovery to primary failed, staying on backup");
        nm_state.recovery_pending = false;
        if(nm_state.active_transport == NETWORK_TYPE_WIFI) {

            set_state(NET_STATE_WIFI_ACTIVE);
        } else if(nm_state.active_transport == NETWORK_TYPE_LTE) {

            set_state(NET_STATE_LTE_ACTIVE);
        }
        break;
    case NET_INTERNAL_EVENT_WIFI_DISCONNECTED:
    case NET_INTERNAL_EVENT_LTE_DISCONNECTED:
    case NET_INTERNAL_EVENT_IP_LOST:
        /* Current transport lost during recovery */
        k_timer_stop(&recovery_timer);
        nm_state.recovery_pending = false;
        nm_state.active_transport = NETWORK_TYPE_NONE;
        publish_event(NETWORK_EVENT_OFFLINE);
        set_state(NET_STATE_FAILOVER);
        nm_state.failover_count++;
        enable_transport(primary);
        break;
        
    case NET_INTERNAL_EVENT_STOP:

        k_timer_stop(&recovery_timer);
        k_timer_stop(&connection_timer);
        nm_state.recovery_pending = false;
        disable_all_transports();
        set_state(NET_STATE_OFF);
        break;
        
    default:
        break;
    }
}

static void handle_state_no_network(net_internal_event_t event){

    switch (event) {
    case NET_INTERNAL_EVENT_WIFI_AVAILABLE:
        if(is_transport_allowed(NETWORK_TYPE_WIFI)) {
            enable_transport(NETWORK_TYPE_WIFI);
        }
        break;
        
    case NET_INTERNAL_EVENT_START:
        enable_transport(get_primary_transport());
        break;
        
    case NET_INTERNAL_EVENT_POLICY_CHANGED:
        /* Retry with new policy */
        enable_transport(get_primary_transport());
        break;
        
    case NET_INTERNAL_EVENT_STOP:

        disable_all_transports();
        set_state(NET_STATE_OFF);
        break;
        
    default:
        break;
    }
}


/*===========================================================================*/
/* Public API Implementation                                                 */
/*===========================================================================*/

int network_manager_start(void){

    if(!nm_state.initialized) {
        return -ENODEV;
    }
    if(nm_state.running) {
        return -EALREADY;
    }
    LOG_INF("Starting Network Manager");
    nm_state.running = true;
    submit_internal_event(NET_INTERNAL_EVENT_START);
    return 0;
}

int network_manager_stop(void){

    if(!nm_state.initialized) {
        return -ENODEV;
    }
    if(!nm_state.running) {
        return -EALREADY;
    }
    LOG_INF("Stopping Network Manager");
    nm_state.running = false;
    submit_internal_event(NET_INTERNAL_EVENT_STOP);
    return 0;
}

const char* network_get_active_iface_name() {

    struct net_if * iface = NULL;
    if(nm_state.current_state == NET_STATE_WIFI_ACTIVE) {

        iface = wifi_get_net_iface();
    } else if(nm_state.current_state == NET_STATE_LTE_ACTIVE) {

        iface = lte_modem_get_net_iface();
    }
    if(iface) {

        memset(nm_state.active_iface_name, 0, sizeof(nm_state.active_iface_name));
        int len = net_if_get_name(iface, nm_state.active_iface_name, sizeof(nm_state.active_iface_name));
        if(len < 0) {
            /* Returns -ENOTSUP if CONFIG_NET_INTERFACE_NAME is disabled */

            LOG_ERR("ntw_mgr: Couldn't retrieve iface name");
            return NULL; 
        }
        LOG_INF("ntw_mgr: Active network interface name: %s", nm_state.active_iface_name);
        return nm_state.active_iface_name;
    }
    LOG_ERR("ntw_mgr: Failed to retrieve iface instance");
    return NULL;
}


bool network_manager_is_online(void){

    return (nm_state.current_state == NET_STATE_WIFI_ACTIVE ||
            nm_state.current_state == NET_STATE_LTE_ACTIVE);
}

network_type_t network_manager_get_active_transport(void){

    return nm_state.active_transport;
}

net_state_t network_manager_get_state(void){

    return nm_state.current_state;
}

int network_manager_get_status(network_status_t *status){

    if(!status) {
        return -EINVAL;
    }
    k_mutex_lock(&manager_mutex, K_FOREVER);
    status->state = nm_state.current_state;
    status->active_transport = nm_state.active_transport;
    status->policy = nm_state.policy;
    status->online = network_manager_is_online();
    status->failover_count = nm_state.failover_count;
    status->uptime_seconds = get_uptime_seconds() - nm_state.start_time;
    wifi_service_get_transport_status(&status->wifi);
    lte_service_get_transport_status(&status->lte);
    k_mutex_unlock(&manager_mutex);
    return 0;
}

int network_manager_set_policy(network_policy_t policy){

    if(policy >= NETWORK_POLICY_COUNT) {
        return -EINVAL;
    }
    LOG_INF("Setting policy: %s -> %s",
            network_manager_policy_str(nm_state.policy),
            network_manager_policy_str(policy));
    nm_state.policy = policy;
    if (nm_state.running) {
        submit_internal_event(NET_INTERNAL_EVENT_POLICY_CHANGED);
    }
    return 0;
}

network_policy_t network_manager_get_policy(void){

    return nm_state.policy;
}

int network_manager_acquire(network_client_t client){

    if(client >= NETWORK_CLIENT_COUNT) {
        return -EINVAL;
    }
    k_mutex_lock(&manager_mutex, K_FOREVER);
    uint32_t mask = BIT(client);
    if(nm_state.client_refs & mask) {

        k_mutex_unlock(&manager_mutex);
        return -EALREADY;
    }
    nm_state.client_refs |= mask;
    LOG_DBG("Client %d acquired network (refs=0x%08x)", 
            client, nm_state.client_refs);
    
    //If this is first client and not running, start 
    if(nm_state.initialized && !nm_state.running && nm_state.client_refs != 0) {

        k_mutex_unlock(&manager_mutex);
        return network_manager_start();
    }
    k_mutex_unlock(&manager_mutex);
    return 0;
}

int network_manager_release(network_client_t client){

    if(client >= NETWORK_CLIENT_COUNT) {
        return -EINVAL;
    }
    k_mutex_lock(&manager_mutex, K_FOREVER);
    uint32_t mask = BIT(client);
    if(!(nm_state.client_refs & mask)) {

        k_mutex_unlock(&manager_mutex);
        return -ENOENT;
    }
    nm_state.client_refs &= ~mask;
    LOG_DBG("Client %d released network (refs=0x%08x)", 
            client, nm_state.client_refs);
    
    //If no more clients, consider stopping 
    if(nm_state.client_refs == 0 && 
        IS_ENABLED(CONFIG_NETWORK_MANAGER_AUTO_STOP)) {

        k_mutex_unlock(&manager_mutex);
        return network_manager_stop();
    }
    k_mutex_unlock(&manager_mutex);
    return 0;
}

bool network_manager_client_is_active(network_client_t client){

    if(client >= NETWORK_CLIENT_COUNT) {
        return false;
    }
    return (nm_state.client_refs & BIT(client)) != 0;
}

uint32_t network_manager_get_active_client_count(void){

    return POPCOUNT(nm_state.client_refs);
}

int network_manager_register_callback(network_event_callback_t callback) {
   
    k_mutex_lock(&manager_mutex, K_FOREVER);
    if(callback_count >= MAX_CALLBACKS) {

        k_mutex_unlock(&manager_mutex);
        return -ENOMEM;
    }
    callbacks[callback_count] = callback;
    callback_count++;
    k_mutex_unlock(&manager_mutex);
    return 0;
}

int network_manager_unregister_callback(network_event_callback_t callback) {

    if(!callback) {

        return -EINVAL;
    }
    k_mutex_lock(&manager_mutex, K_FOREVER);
    for (int i = 0; i < callback_count; i++) {

        if (callbacks[i] == callback) {

            // Shift remaining callbacks 
            for(int j = i; j < callback_count - 1; j++) {

                callbacks[j] = callbacks[j + 1];
            }
            callback_count--;
            k_mutex_unlock(&manager_mutex);
            return 0;
        }
    }
    k_mutex_unlock(&manager_mutex);
    return -ENOENT;
}

int network_manager_force_transport(network_type_t transport) {

    if(!nm_state.initialized) {

        return -ENODEV;
    }
    LOG_WRN("Forcing transport: %d", transport);
    disable_all_transports();
    if(transport != NETWORK_TYPE_NONE) {

        return enable_transport(transport);
    }
    return 0;
}

int network_manager_trigger_failover(void) {

    if(!nm_state.initialized || !nm_state.running) {

        return -ENODEV;
    }
    LOG_INF("Manual failover triggered");
    if(nm_state.active_transport == NETWORK_TYPE_WIFI) {

        submit_internal_event(NET_INTERNAL_EVENT_WIFI_DISCONNECTED);

    } else if (nm_state.active_transport == NETWORK_TYPE_LTE) {

        submit_internal_event(NET_INTERNAL_EVENT_LTE_DISCONNECTED);
    }
    return 0;
}

static int network_manager_init(void){

    if(nm_state.initialized) {
        return -EALREADY;
    }
    LOG_INF("Initializing Network Manager");

    memset(&nm_state, 0, sizeof(nm_state));
    nm_state.current_state = NET_STATE_OFF;
    nm_state.policy = CONFIG_NETWORK_MANAGER_DEFAULT_POLICY;
    
    //Initialize transport services 
    int ret = wifi_service_init();
    if(ret != 0) {

        LOG_ERR("WiFi service init failed: %d", ret);
        return ret;
    }

    wifi_credentials_t wifi_creds = {
        .ssid = CONFIG_TEST_WIFI_SSID,
        .password = CONFIG_TEST_WIFI_PASSWORD,
        .security_type = WIFI_SECURITY_TYPE_PSK,
    };
    wifi_service_set_credentials(&wifi_creds);

    ret = lte_service_init();
    if(ret != 0) {
        LOG_ERR("LTE service init failed: %d", ret);
        return ret;
    }
    //Register transport callbacks 
    wifi_service_register_callback(on_wifi_event, NULL);
    lte_service_register_callback(on_lte_event, NULL);
    nm_state.initialized = true;
    nm_state.start_time = get_uptime_seconds();
    LOG_INF("Network Manager initialized (policy=%s)",
            network_manager_policy_str(nm_state.policy));
    return 0;
}
static void net_manager_thread(void *p1, void *p2, void *p3){

    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);
    net_internal_event_t event;
    if(network_manager_init() != 0) {

        LOG_INF("Failed to start network manager state machine");
        while(1) {
            k_sleep(K_MSEC(1000));
        }
    }
    LOG_INF("Network Manager state machine started");
    while(1) {

        int ret = k_msgq_get(&event_queue, &event, K_FOREVER);
        if(ret == 0) {
            process_internal_event(event);
        }
    }
}

K_THREAD_DEFINE(net_mgr_tid, CONFIG_NETWORK_MANAGER_STACK_SIZE, net_manager_thread, NULL, NULL, NULL, CONFIG_NETWORK_MANAGER_THREAD_PRIORITY, 0, 0);
