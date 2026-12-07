
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/zbus/zbus.h>

#include <services/network_manager.h>
#include <services/network_manager_types.h>
#include <services/lte_service.h>
#include <services/wifi_service.h>
#include <services/wifi_credentials.h>

LOG_MODULE_REGISTER(net_mgr, CONFIG_NETWORK_MANAGER_LOG_LEVEL);

#define NET_IFACE_NAME_LEN 8

/* ZBus channel definitions (same wire format external subscribers - e.g.
 * mqtt_manager.c - already depend on) */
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

/*===========================================================================*/
/* Internal States & Events                                                  */
/*                                                                            */
/* Deliberately NOT named/valued the same as net_state_t/net_internal_event_t*/
/* in network_manager_types.h - those are the public wire formats (net_state_t*/
/* is embedded in network_status_t and returned by network_manager_get_state,*/
/* net_internal_event_t is what wifi_service.c/lte_service.c already emit    */
/* through their registered callbacks). This machine is internal-only, more  */
/* granular, and maps down to the public enum at the reporting boundary.     */
/*===========================================================================*/

typedef enum {

    NMGR_STATE_OFF = 0,

    NMGR_STATE_WIFI_CONNECTING,

    NMGR_STATE_WIFI_ACTIVE,

    NMGR_STATE_LTE_CONNECTING,

    NMGR_STATE_LTE_REGISTERED,

    NMGR_STATE_LTE_ACTIVE,

    NMGR_STATE_WIFI_RECOVERY,   /* on LTE (backup), bringing WiFi (primary) up in background */

    NMGR_STATE_LTE_RECOVERY,    /* on WiFi (backup), bringing LTE (primary) up in background */

    NMGR_STATE_NO_NETWORK,

    NMGR_STATE_COUNT,

} nmgr_state_t;


typedef struct {

    nmgr_state_t state;

    bool initialized;
    bool running;

    network_policy_t policy;
    network_type_t active_transport;

    uint32_t client_refs;
    uint32_t failover_count;
    uint32_t start_time;

    struct k_timer connect_timer;   /* one-shot: bounds a single connect attempt */
    struct k_timer periodic_timer;  /* periodic: recovery probing OR NO_NETWORK retry */

    char active_iface_name[NET_IFACE_NAME_LEN];

} nmgr_ctx_t;

static nmgr_ctx_t ctx;

K_MUTEX_DEFINE(manager_mutex);

/*===========================================================================*/
/* Event Queue                                                               */
/*===========================================================================*/

K_MSGQ_DEFINE(nmgr_evt_q, sizeof(nmgr_ievt_t), 16, 4);

static void post_event(nmgr_ievt_t evt) {

    if(k_msgq_put(&nmgr_evt_q, &evt, K_NO_WAIT) != 0) {

        LOG_ERR("Event queue full! (evt=%d)", evt);
    }
}

static void connect_timer_handler(struct k_timer *t) {
    ARG_UNUSED(t);
    post_event(NMGR_IEVT_CONNECT_TIMEOUT);
}

static void periodic_timer_handler(struct k_timer *t) {
    ARG_UNUSED(t);
    post_event(NMGR_IEVT_RECOVERY_CHECK);
}

/*===========================================================================*/
/* Transport Service Callback Bridge                                        */
/*                                                                            */
/* wifi_service.c/lte_service.c emit net_internal_event_t (the existing,     */
/* unchanged wire format). Translate 1:1 onto this machine's own vocabulary  */
/* at the boundary - the pure-timer/public-API-driven events (START/STOP/    */
/* POLICY_CHANGED/CONNECT_TIMEOUT/RECOVERY_CHECK) never arrive this way.     */
/*===========================================================================*/

static void on_wifi_event(nmgr_ievt_t event) {

    post_event(event);
}

static void on_lte_event(nmgr_ievt_t event) {

    post_event(event); 
}


/*===========================================================================*/
/* Policy Engine                                                             */
/*===========================================================================*/

static network_type_t get_primary_transport(void) {

    switch (ctx.policy) {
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

/* Whether `transport` may ever be brought up under the current policy.
 * *_ONLY is a hard constraint here: the non-selected transport is never
 * enabled, not even as an emergency failover/recovery candidate. */
static bool is_transport_allowed(network_type_t transport) {

    switch (ctx.policy) {
    case NETWORK_POLICY_WIFI_ONLY:
        return transport == NETWORK_TYPE_WIFI;
    case NETWORK_POLICY_LTE_ONLY:
        return transport == NETWORK_TYPE_LTE;
    case NETWORK_POLICY_WIFI_PREFERRED:
    case NETWORK_POLICY_LTE_PREFERRED:
        return true;
    default:
        return false;
    }
}

/*===========================================================================*/
/* Event Publishing                                                          */
/*===========================================================================*/

static const char *policy_strings[] = {
    [NETWORK_POLICY_WIFI_PREFERRED] = "WIFI_PREFERRED",
    [NETWORK_POLICY_LTE_PREFERRED]  = "LTE_PREFERRED",
    [NETWORK_POLICY_WIFI_ONLY]      = "WIFI_ONLY",
    [NETWORK_POLICY_LTE_ONLY]       = "LTE_ONLY",
};

static const char *event_strings[] = {
    [NETWORK_EVENT_NONE]               = "NONE",
    [NETWORK_EVENT_ONLINE]             = "ONLINE",
    [NETWORK_EVENT_OFFLINE]            = "OFFLINE",
    [NETWORK_EVENT_TRANSPORT_CHANGED]  = "TRANSPORT_CHANGED",
    [NETWORK_EVENT_FAILOVER_STARTED]   = "FAILOVER_STARTED",
    [NETWORK_EVENT_RECOVERY_STARTED]   = "RECOVERY_STARTED",
    [NETWORK_EVENT_ERROR]              = "ERROR",
};

const char *network_manager_policy_str(network_policy_t policy) {
    if (policy < NETWORK_POLICY_COUNT) {
        return policy_strings[policy];
    }
    return "UNKNOWN";
}

const char *network_manager_event_str(network_event_t event) {
    if (event <= NETWORK_EVENT_ERROR) {
        return event_strings[event];
    }
    return "UNKNOWN";
}

/* Internal granular state -> public net_state_t. Several internal states
 * collapse onto the same public value on purpose (upper layers don't need
 * the extra granularity - see nmgr_state_t's own doc comment). */
static net_state_t external_state(nmgr_state_t s) {

    switch (s) {
    case NMGR_STATE_OFF:            return NET_STATE_OFF;
    case NMGR_STATE_WIFI_CONNECTING:return NET_STATE_WIFI_CONNECTING;
    case NMGR_STATE_WIFI_ACTIVE:    return NET_STATE_WIFI_ACTIVE;
    case NMGR_STATE_LTE_CONNECTING:
    case NMGR_STATE_LTE_REGISTERED: return NET_STATE_LTE_CONNECTING;
    case NMGR_STATE_LTE_ACTIVE:     return NET_STATE_LTE_ACTIVE;
    case NMGR_STATE_WIFI_RECOVERY:
    case NMGR_STATE_LTE_RECOVERY:   return NET_STATE_RECOVERY;
    case NMGR_STATE_NO_NETWORK:     return NET_STATE_NO_NETWORK;
    default:                        return NET_STATE_OFF;
    }
}

const char *network_manager_state_str(net_state_t state) {

    static const char *names[] = {
        [NET_STATE_OFF]             = "OFF",
        [NET_STATE_INITIALIZING]    = "INITIALIZING",
        [NET_STATE_WIFI_CONNECTING] = "WIFI_CONNECTING",
        [NET_STATE_WIFI_ACTIVE]     = "WIFI_ACTIVE",
        [NET_STATE_LTE_CONNECTING]  = "LTE_CONNECTING",
        [NET_STATE_LTE_ACTIVE]      = "LTE_ACTIVE",
        [NET_STATE_FAILOVER]        = "FAILOVER",
        [NET_STATE_RECOVERY]        = "RECOVERY",
        [NET_STATE_NO_NETWORK]      = "NO_NETWORK",
    };
    if (state < NET_STATE_COUNT) {
        return names[state];
    }
    return "UNKNOWN";
}

static void publish_event(network_event_t event) {

    network_event_msg_t msg = {
        .event = event,
        .transport = ctx.active_transport,
        .state = external_state(ctx.state),
        .error_code = 0,
        .timestamp = k_uptime_get_32(),
    };

    int ret = zbus_chan_pub(&network_event_chan, &msg, K_MSEC(100));
    if (ret != 0) {
        LOG_WRN("Failed to publish event to ZBus: %d", ret);
    }
    LOG_INF("Event: %s (transport=%d)", network_manager_event_str(event), ctx.active_transport);
}

static void set_state(nmgr_state_t new_state, const char *name) {

    if (ctx.state == new_state) {
        return;
    }
    net_state_t old_ext = external_state(ctx.state);
    net_state_t new_ext = external_state(new_state);

    ctx.state = new_state;
    LOG_INF("State: -> %s", name);

    if (old_ext != new_ext) {
        network_state_msg_t msg = {
            .previous_state = old_ext,
            .current_state = new_ext,
            .transport = ctx.active_transport,
            .timestamp = k_uptime_get_32(),
        };
        zbus_chan_pub(&network_state_chan, &msg, K_MSEC(100));
    }
}

/*===========================================================================*/
/* Shared Transport-Control Helpers                                          */
/*                                                                            */
/* Handlers call these directly (rather than posting synthetic "start"      */
/* events back through the queue) to decide the real destination state -   */
/* see process_event()'s override rule below.                              */
/*===========================================================================*/

/* A transport that failed to even start will never report a result, so cut
 * its connect timeout short. Not zero: if both transports refuse to start,
 * failover would otherwise ping-pong between them without pause. */
#define START_FAILED_TIMEOUT_SEC 5

static void begin_wifi_connect(void) {

    int timeout_sec = CONFIG_NETWORK_MANAGER_CONN_TIMEOUT_SEC;
    int ret = wifi_service_enable();
    if (ret < 0 && ret != -EALREADY) {
        LOG_WRN("wifi_service_enable failed: %d", ret);
        timeout_sec = START_FAILED_TIMEOUT_SEC;
    }
    k_timer_start(&ctx.connect_timer, K_SECONDS(timeout_sec), K_NO_WAIT);
    set_state(NMGR_STATE_WIFI_CONNECTING, "WIFI_CONNECTING");
}

static void begin_lte_connect(void) {

    /* LTE registration + PDP activation routinely takes longer than WiFi
     * association + DHCP. */
    int timeout_sec = 600;
    int ret = lte_service_enable();
    if (ret < 0 && ret != -EALREADY) {
        LOG_WRN("lte_service_enable failed: %d", ret);
        timeout_sec = START_FAILED_TIMEOUT_SEC;
    }
    k_timer_start(&ctx.connect_timer, K_SECONDS(timeout_sec), K_NO_WAIT);
    set_state(NMGR_STATE_LTE_CONNECTING, "LTE_CONNECTING");
}

static void enter_no_network(void) {

    LOG_WRN("No transport available/allowed - will retry periodically");
    publish_event(NETWORK_EVENT_OFFLINE);
    k_timer_start(&ctx.periodic_timer,
                 K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC),
                 K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC));
    set_state(NMGR_STATE_NO_NETWORK, "NO_NETWORK");
}

/* `failed` just stopped working (connect failed/timed out, or dropped while
 * active). Disable it, and either fail over to `other` (if policy allows -
 * *_ONLY blocks this unconditionally) or give up into NO_NETWORK. */
static void fail_transport_and_pick_next(network_type_t failed, network_type_t other) {

    if(failed == NETWORK_TYPE_WIFI) {

        wifi_service_disable();
    } else {

        lte_service_disable();
    }
    if(!is_transport_allowed(other)) {

        enter_no_network();
        return;
    }
    ctx.failover_count++;
    if(other == NETWORK_TYPE_WIFI) {

        begin_wifi_connect();
    } else {

        begin_lte_connect();
    }
}

static void try_primary(void) {

    if(get_primary_transport() == NETWORK_TYPE_WIFI) {
        begin_wifi_connect();
    } else {
        begin_lte_connect();
    }
}

/*===========================================================================*/
/* State Handlers                                                            */
/*===========================================================================*/

typedef void (*nmgr_handler_t)(void);

static void on_start(void) { try_primary(); }

static void on_wifi_connected(void) { LOG_INF("WiFi associated, waiting for IP"); }

static void on_wifi_ip_acquired(void) {

    LOG_INF("WiFi connected");
    k_timer_stop(&ctx.connect_timer);
    ctx.active_transport = NETWORK_TYPE_WIFI;
    set_state(NMGR_STATE_WIFI_ACTIVE, "WIFI_ACTIVE");
    publish_event(NETWORK_EVENT_ONLINE);

    if(get_primary_transport() != NETWORK_TYPE_WIFI) {
        k_timer_start(&ctx.periodic_timer,
                     K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC),
                     K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC));
    }
}

static void on_wifi_connect_failed(void) {

    LOG_ERR("WiFi connection failed");
    k_timer_stop(&ctx.connect_timer);
    fail_transport_and_pick_next(NETWORK_TYPE_WIFI, NETWORK_TYPE_LTE);
}

static void on_wifi_disconnected(void) {

    LOG_WRN("WiFi connection lost");
    ctx.active_transport = NETWORK_TYPE_NONE;
    fail_transport_and_pick_next(NETWORK_TYPE_WIFI, NETWORK_TYPE_LTE);
    publish_event(NETWORK_EVENT_OFFLINE);
}

static void on_wifi_ip_lost(void) {

    LOG_WRN("WiFi IP lost, retrying");
    ctx.active_transport = NETWORK_TYPE_NONE;
    wifi_service_disable();
    begin_wifi_connect();
}

static void on_wifi_policy_changed(void) {

    if(!is_transport_allowed(NETWORK_TYPE_WIFI)) {

        ctx.active_transport = NETWORK_TYPE_NONE;
        publish_event(NETWORK_EVENT_OFFLINE);
        wifi_service_disable();
        if(is_transport_allowed(NETWORK_TYPE_LTE)) {
            begin_lte_connect();
        } else {
            enter_no_network();
        }
    } else if (get_primary_transport() == NETWORK_TYPE_WIFI) {
        /* now primary and already active - no need to keep watching */
        k_timer_stop(&ctx.periodic_timer);
    }
}

static void on_recovery_check_try_lte(void) {

    if(!is_transport_allowed(NETWORK_TYPE_LTE) ||
        get_primary_transport() != NETWORK_TYPE_LTE) {
        return; /* not actually worth attempting; keep watching */
    }

    LOG_INF("Attempting recovery to LTE (primary) in background");
    k_timer_stop(&ctx.periodic_timer);

    int ret = lte_service_enable();
    if (ret < 0 && ret != -EALREADY) {
        LOG_WRN("Recovery attempt failed to start: %d", ret);
        k_timer_start(&ctx.periodic_timer,
                     K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC),
                     K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC));
        return;
    }
    k_timer_start(&ctx.connect_timer, K_SECONDS(240), K_NO_WAIT);
    set_state(NMGR_STATE_LTE_RECOVERY, "LTE_RECOVERY");
    publish_event(NETWORK_EVENT_RECOVERY_STARTED);
}

static void on_wifi_recovery_success(void) {

    k_timer_stop(&ctx.connect_timer);
    lte_service_disable();
    ctx.active_transport = NETWORK_TYPE_WIFI;
    set_state(NMGR_STATE_WIFI_ACTIVE, "WIFI_ACTIVE");
    publish_event(NETWORK_EVENT_TRANSPORT_CHANGED);
}

static void on_wifi_recovery_gave_up(void) {

    LOG_WRN("Recovery to WiFi failed, staying on LTE");
    k_timer_stop(&ctx.connect_timer);
    wifi_service_disable();
    set_state(NMGR_STATE_LTE_ACTIVE, "LTE_ACTIVE");
    k_timer_start(&ctx.periodic_timer,
                 K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC),
                 K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC));
}

static void on_wifi_recovery_backup_lost(void) {

    LOG_WRN("LTE (backup) lost while recovering to WiFi - continuing WiFi attempt alone");
    ctx.active_transport = NETWORK_TYPE_NONE;
    set_state(NMGR_STATE_WIFI_CONNECTING, "WIFI_CONNECTING");
    publish_event(NETWORK_EVENT_OFFLINE);
}

static void on_lte_registered(void) { LOG_INF("LTE registered, waiting for PDP context"); }

static void on_lte_connected(void) {

    LOG_INF("LTE connected");
    k_timer_stop(&ctx.connect_timer);
    ctx.active_transport = NETWORK_TYPE_LTE;
    set_state(NMGR_STATE_LTE_ACTIVE, "LTE_ACTIVE");
    publish_event(NETWORK_EVENT_ONLINE);
    if(get_primary_transport() != NETWORK_TYPE_LTE) {

        k_timer_start(&ctx.periodic_timer,
                     K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC),
                     K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC));
    }
}

static void on_lte_connect_failed(void) {

    LOG_INF("LTE connect failed");
    k_timer_stop(&ctx.connect_timer);
    fail_transport_and_pick_next(NETWORK_TYPE_LTE, NETWORK_TYPE_WIFI);
}

static void on_lte_disconnected(void) {

    LOG_WRN("LTE connection lost");
    ctx.active_transport = NETWORK_TYPE_NONE;
    fail_transport_and_pick_next(NETWORK_TYPE_LTE, NETWORK_TYPE_WIFI);
    publish_event(NETWORK_EVENT_OFFLINE);
}

static void on_lte_policy_changed(void) {

    if(!is_transport_allowed(NETWORK_TYPE_LTE)) {

        ctx.active_transport = NETWORK_TYPE_NONE;
        lte_service_disable();
        publish_event(NETWORK_EVENT_OFFLINE);
        if(is_transport_allowed(NETWORK_TYPE_WIFI)) {
            begin_wifi_connect();
        } else {
            enter_no_network();
        }
    } else if (get_primary_transport() == NETWORK_TYPE_LTE) {
        k_timer_stop(&ctx.periodic_timer);
    }
}

static void on_recovery_check_try_wifi(void) {

    if(!is_transport_allowed(NETWORK_TYPE_WIFI) ||
        get_primary_transport() != NETWORK_TYPE_WIFI) {
        return;
    }
    LOG_INF("Attempting recovery to WiFi (primary) in background");
    k_timer_stop(&ctx.periodic_timer);
    int ret = wifi_service_enable();
    if(ret < 0 && ret != -EALREADY) {

        LOG_WRN("Recovery attempt failed to start: %d", ret);
        k_timer_start(&ctx.periodic_timer,
                     K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC),
                     K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC));
        return;
    }
    k_timer_start(&ctx.connect_timer,
                 K_SECONDS(CONFIG_NETWORK_MANAGER_CONN_TIMEOUT_SEC), K_NO_WAIT);
    set_state(NMGR_STATE_WIFI_RECOVERY, "WIFI_RECOVERY");
    publish_event(NETWORK_EVENT_RECOVERY_STARTED);
}

static void on_lte_recovery_success(void) {

    k_timer_stop(&ctx.connect_timer);
    wifi_service_disable();
    ctx.active_transport = NETWORK_TYPE_LTE;
    set_state(NMGR_STATE_LTE_ACTIVE, "LTE_ACTIVE");
    publish_event(NETWORK_EVENT_TRANSPORT_CHANGED);
}

static void on_lte_recovery_gave_up(void) {

    LOG_WRN("Recovery to LTE failed, staying on WiFi");
    k_timer_stop(&ctx.connect_timer);
    lte_service_disable();
    set_state(NMGR_STATE_WIFI_ACTIVE, "WIFI_ACTIVE");
    k_timer_start(&ctx.periodic_timer,
                 K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC),
                 K_SECONDS(CONFIG_NETWORK_MANAGER_RECOVERY_CHECK_SEC));
}

static void on_lte_recovery_backup_lost(void) {

    LOG_WRN("WiFi (backup) lost while recovering to LTE - continuing LTE attempt alone");
    ctx.active_transport = NETWORK_TYPE_NONE;
    set_state(NMGR_STATE_LTE_CONNECTING, "LTE_CONNECTING");
    publish_event(NETWORK_EVENT_OFFLINE);
}

static void on_no_network_retry(void) {

    k_timer_stop(&ctx.periodic_timer);
    try_primary();
}

static void on_stop_all(void) {

    k_timer_stop(&ctx.connect_timer);
    k_timer_stop(&ctx.periodic_timer);
    wifi_service_disable();
    lte_service_disable();
    ctx.active_transport = NETWORK_TYPE_NONE;
    set_state(NMGR_STATE_OFF, "OFF");
    publish_event(NETWORK_EVENT_OFFLINE);
}

/*===========================================================================*/
/* Transition Table                                                         */
/*                                                                           */
/* `next` is the DEFAULT destination applied only if the handler didn't     */
/* already move ctx.state itself (see process_event()). Most handlers here */
/* call set_state() directly for conditional routing (policy-gated start/   */
/* failover/recovery); `next` mainly matters for the unconditional rows.    */
/*===========================================================================*/

typedef struct {
    nmgr_state_t state;
    nmgr_ievt_t event;
    nmgr_state_t next;
    nmgr_handler_t handler;
} nmgr_transition_t;

static const nmgr_transition_t transitions[] = {

    /* OFF */
    { NMGR_STATE_OFF, NMGR_IEVT_START, NMGR_STATE_OFF, on_start },

    /* WIFI_CONNECTING */
    { NMGR_STATE_WIFI_CONNECTING, NMGR_IEVT_WIFI_CONNECTED,   NMGR_STATE_WIFI_CONNECTING, on_wifi_connected },
    { NMGR_STATE_WIFI_CONNECTING, NMGR_IEVT_IP_ACQUIRED,      NMGR_STATE_WIFI_ACTIVE,     on_wifi_ip_acquired },
    { NMGR_STATE_WIFI_CONNECTING, NMGR_IEVT_WIFI_FAILED,      NMGR_STATE_WIFI_CONNECTING, on_wifi_connect_failed },
    { NMGR_STATE_WIFI_CONNECTING, NMGR_IEVT_CONNECT_TIMEOUT,  NMGR_STATE_WIFI_CONNECTING, on_wifi_connect_failed },
    { NMGR_STATE_WIFI_CONNECTING, NMGR_IEVT_RECOVERY_CHECK,   NMGR_STATE_WIFI_CONNECTING, NULL },
    { NMGR_STATE_WIFI_CONNECTING, NMGR_IEVT_STOP,             NMGR_STATE_OFF,             on_stop_all },

    /* WIFI_ACTIVE */
    { NMGR_STATE_WIFI_ACTIVE, NMGR_IEVT_WIFI_DISCONNECTED, NMGR_STATE_WIFI_ACTIVE, on_wifi_disconnected },
    { NMGR_STATE_WIFI_ACTIVE, NMGR_IEVT_IP_LOST,           NMGR_STATE_WIFI_ACTIVE, on_wifi_ip_lost },
    { NMGR_STATE_WIFI_ACTIVE, NMGR_IEVT_RECOVERY_CHECK,    NMGR_STATE_WIFI_ACTIVE, on_recovery_check_try_lte },
    { NMGR_STATE_WIFI_ACTIVE, NMGR_IEVT_POLICY_CHANGED,    NMGR_STATE_WIFI_ACTIVE, on_wifi_policy_changed },
    { NMGR_STATE_WIFI_ACTIVE, NMGR_IEVT_STOP,              NMGR_STATE_OFF,         on_stop_all },

    /* LTE_CONNECTING */
    { NMGR_STATE_LTE_CONNECTING, NMGR_IEVT_LTE_REGISTERED,   NMGR_STATE_LTE_REGISTERED, on_lte_registered },
    { NMGR_STATE_LTE_CONNECTING, NMGR_IEVT_LTE_CONNECTED,    NMGR_STATE_LTE_ACTIVE,     on_lte_connected },
    { NMGR_STATE_LTE_CONNECTING, NMGR_IEVT_LTE_FAILED,       NMGR_STATE_LTE_CONNECTING, on_lte_connect_failed },
    { NMGR_STATE_LTE_CONNECTING, NMGR_IEVT_CONNECT_TIMEOUT,  NMGR_STATE_LTE_CONNECTING, on_lte_connect_failed },
    { NMGR_STATE_LTE_CONNECTING, NMGR_IEVT_RECOVERY_CHECK,   NMGR_STATE_LTE_CONNECTING, NULL },
    { NMGR_STATE_LTE_CONNECTING, NMGR_IEVT_STOP,             NMGR_STATE_OFF,            on_stop_all },

    /* LTE_REGISTERED (registered, PDP context not active yet) */
    { NMGR_STATE_LTE_REGISTERED, NMGR_IEVT_LTE_CONNECTED,   NMGR_STATE_LTE_ACTIVE,     on_lte_connected },
    { NMGR_STATE_LTE_REGISTERED, NMGR_IEVT_LTE_FAILED,      NMGR_STATE_LTE_REGISTERED, on_lte_connect_failed },
    { NMGR_STATE_LTE_REGISTERED, NMGR_IEVT_LTE_DISCONNECTED,NMGR_STATE_LTE_REGISTERED, on_lte_connect_failed },
    { NMGR_STATE_LTE_REGISTERED, NMGR_IEVT_CONNECT_TIMEOUT, NMGR_STATE_LTE_REGISTERED, on_lte_connect_failed },
    { NMGR_STATE_LTE_REGISTERED, NMGR_IEVT_RECOVERY_CHECK,  NMGR_STATE_LTE_REGISTERED, NULL },
    { NMGR_STATE_LTE_REGISTERED, NMGR_IEVT_STOP,            NMGR_STATE_OFF,            on_stop_all },

    /* LTE_ACTIVE */
    { NMGR_STATE_LTE_ACTIVE, NMGR_IEVT_LTE_DISCONNECTED, NMGR_STATE_LTE_ACTIVE, on_lte_disconnected },
    { NMGR_STATE_LTE_ACTIVE, NMGR_IEVT_LTE_FAILED,        NMGR_STATE_LTE_ACTIVE, on_lte_disconnected },
    { NMGR_STATE_LTE_ACTIVE, NMGR_IEVT_RECOVERY_CHECK,    NMGR_STATE_LTE_ACTIVE, on_recovery_check_try_wifi },
    { NMGR_STATE_LTE_ACTIVE, NMGR_IEVT_POLICY_CHANGED,    NMGR_STATE_LTE_ACTIVE, on_lte_policy_changed },
    { NMGR_STATE_LTE_ACTIVE, NMGR_IEVT_STOP,              NMGR_STATE_OFF,        on_stop_all },

    /* WIFI_RECOVERY: on LTE, probing WiFi (primary) in the background */
    { NMGR_STATE_WIFI_RECOVERY, NMGR_IEVT_WIFI_CONNECTED,    NMGR_STATE_WIFI_RECOVERY, on_wifi_connected },
    { NMGR_STATE_WIFI_RECOVERY, NMGR_IEVT_IP_ACQUIRED,       NMGR_STATE_WIFI_ACTIVE,   on_wifi_recovery_success },
    { NMGR_STATE_WIFI_RECOVERY, NMGR_IEVT_WIFI_FAILED,       NMGR_STATE_LTE_ACTIVE,    on_wifi_recovery_gave_up },
    { NMGR_STATE_WIFI_RECOVERY, NMGR_IEVT_CONNECT_TIMEOUT,   NMGR_STATE_LTE_ACTIVE,    on_wifi_recovery_gave_up },
    { NMGR_STATE_WIFI_RECOVERY, NMGR_IEVT_LTE_DISCONNECTED,  NMGR_STATE_WIFI_CONNECTING, on_wifi_recovery_backup_lost },
    { NMGR_STATE_WIFI_RECOVERY, NMGR_IEVT_LTE_FAILED,        NMGR_STATE_WIFI_CONNECTING, on_wifi_recovery_backup_lost },
    { NMGR_STATE_WIFI_RECOVERY, NMGR_IEVT_RECOVERY_CHECK,    NMGR_STATE_WIFI_RECOVERY, NULL },
    { NMGR_STATE_WIFI_RECOVERY, NMGR_IEVT_STOP,              NMGR_STATE_OFF,           on_stop_all },

    /* LTE_RECOVERY: on WiFi, probing LTE (primary) in the background */
    { NMGR_STATE_LTE_RECOVERY, NMGR_IEVT_LTE_REGISTERED,    NMGR_STATE_LTE_RECOVERY, on_lte_registered },
    { NMGR_STATE_LTE_RECOVERY, NMGR_IEVT_LTE_CONNECTED,     NMGR_STATE_LTE_ACTIVE,   on_lte_recovery_success },
    { NMGR_STATE_LTE_RECOVERY, NMGR_IEVT_LTE_FAILED,        NMGR_STATE_WIFI_ACTIVE,  on_lte_recovery_gave_up },
    { NMGR_STATE_LTE_RECOVERY, NMGR_IEVT_CONNECT_TIMEOUT,   NMGR_STATE_WIFI_ACTIVE,  on_lte_recovery_gave_up },
    { NMGR_STATE_LTE_RECOVERY, NMGR_IEVT_WIFI_DISCONNECTED, NMGR_STATE_LTE_CONNECTING, on_lte_recovery_backup_lost },
    { NMGR_STATE_LTE_RECOVERY, NMGR_IEVT_IP_LOST,           NMGR_STATE_LTE_CONNECTING, on_lte_recovery_backup_lost },
    { NMGR_STATE_LTE_RECOVERY, NMGR_IEVT_RECOVERY_CHECK,    NMGR_STATE_LTE_RECOVERY, NULL },
    { NMGR_STATE_LTE_RECOVERY, NMGR_IEVT_STOP,              NMGR_STATE_OFF,          on_stop_all },

    /* NO_NETWORK */
    { NMGR_STATE_NO_NETWORK, NMGR_IEVT_RECOVERY_CHECK,  NMGR_STATE_NO_NETWORK, on_no_network_retry },
    { NMGR_STATE_NO_NETWORK, NMGR_IEVT_POLICY_CHANGED,  NMGR_STATE_NO_NETWORK, on_no_network_retry },
    { NMGR_STATE_NO_NETWORK, NMGR_IEVT_STOP,            NMGR_STATE_OFF,        on_stop_all },
};

#define TRANSITION_COUNT ARRAY_SIZE(transitions)

static void process_event(nmgr_ievt_t evt) {

    for (size_t i = 0; i < TRANSITION_COUNT; i++) {
        if (transitions[i].state == ctx.state && transitions[i].event == evt) {

            nmgr_state_t before = ctx.state;
            if(transitions[i].handler) {
                transitions[i].handler();
            }

            /* If the handler already moved us (most of them do, via
             * set_state(), for conditional routing based on policy), don't
             * clobber that with the table's default. Only apply `next`
             * when the handler left the state untouched. */
            if (ctx.state == before && transitions[i].next != before) {
                set_state(transitions[i].next, network_manager_state_str(external_state(transitions[i].next)));
            }
            return;
        }
    }
}

/*===========================================================================*/
/* Public API Implementation                                                */
/*===========================================================================*/

int network_manager_start(void) {

    if(!ctx.initialized) return -ENODEV;
    if(ctx.running) return -EALREADY;
    LOG_INF("Starting Network Manager");
    ctx.running = true;
    post_event(NMGR_IEVT_START);
    return 0;
}

int network_manager_stop(void) {

    if (!ctx.initialized) return -ENODEV;
    if (!ctx.running) return -EALREADY;
    LOG_INF("Stopping Network Manager");
    ctx.running = false;
    post_event(NMGR_IEVT_STOP);
    return 0;
}

const char *network_get_active_iface_name(void) {

    struct net_if *iface = NULL;
    if(ctx.state == NMGR_STATE_WIFI_ACTIVE) {
        iface = wifi_get_net_iface();
    } else if (ctx.state == NMGR_STATE_LTE_ACTIVE) {
        iface = lte_modem_get_net_iface();
    }

    if (!iface) {
        LOG_ERR("ntw_mgr: Failed to retrieve iface instance");
        return NULL;
    }
    memset(ctx.active_iface_name, 0, sizeof(ctx.active_iface_name));
    if (net_if_get_name(iface, ctx.active_iface_name, sizeof(ctx.active_iface_name)) < 0) {
        LOG_ERR("ntw_mgr: Couldn't retrieve iface name");
        return NULL;
    }
    return ctx.active_iface_name;
}

bool network_manager_is_online(void) {
    return ctx.state == NMGR_STATE_WIFI_ACTIVE || ctx.state == NMGR_STATE_LTE_ACTIVE;
}

network_type_t network_manager_get_active_transport(void) {
    return ctx.active_transport;
}

net_state_t network_manager_get_state(void) {
    return external_state(ctx.state);
}

int network_manager_get_status(network_status_t *status) {

    if (!status) return -EINVAL;

    k_mutex_lock(&manager_mutex, K_FOREVER);
    status->state = external_state(ctx.state);
    status->active_transport = ctx.active_transport;
    status->policy = ctx.policy;
    status->online = network_manager_is_online();
    status->failover_count = ctx.failover_count;
    status->uptime_seconds = (k_uptime_get_32() / 1000) - ctx.start_time;
    wifi_service_get_transport_status(&status->wifi);
    lte_service_get_transport_status(&status->lte);
    k_mutex_unlock(&manager_mutex);
    return 0;
}

int network_manager_set_policy(network_policy_t policy) {

    if (policy >= NETWORK_POLICY_COUNT) return -EINVAL;
    LOG_INF("Setting policy: %s -> %s",
            network_manager_policy_str(ctx.policy), network_manager_policy_str(policy));
    ctx.policy = policy;
    if (ctx.running) {
        post_event(NMGR_IEVT_POLICY_CHANGED);
    }
    return 0;
}

network_policy_t network_manager_get_policy(void) {
    return ctx.policy;
}

int network_manager_acquire(network_client_t client) {

    if (client >= NETWORK_CLIENT_COUNT) return -EINVAL;

    k_mutex_lock(&manager_mutex, K_FOREVER);
    uint32_t mask = BIT(client);
    if (ctx.client_refs & mask) {
        k_mutex_unlock(&manager_mutex);
        return -EALREADY;
    }
    ctx.client_refs |= mask;
    bool should_start = ctx.initialized && !ctx.running;
    k_mutex_unlock(&manager_mutex);

    if(should_start) {
        return network_manager_start();
    }
    return 0;
}

int network_manager_release(network_client_t client) {

    if (client >= NETWORK_CLIENT_COUNT) return -EINVAL;

    k_mutex_lock(&manager_mutex, K_FOREVER);
    uint32_t mask = BIT(client);
    if (!(ctx.client_refs & mask)) {
        k_mutex_unlock(&manager_mutex);
        return -ENOENT;
    }
    ctx.client_refs &= ~mask;
    bool should_stop = (ctx.client_refs == 0) && IS_ENABLED(CONFIG_NETWORK_MANAGER_AUTO_STOP);
    k_mutex_unlock(&manager_mutex);
    if(should_stop) {
        return network_manager_stop();
    }
    return 0;
}

bool network_manager_client_is_active(network_client_t client) {

    if (client >= NETWORK_CLIENT_COUNT) return false;
    return (ctx.client_refs & BIT(client)) != 0;
}

uint32_t network_manager_get_active_client_count(void) {
    return POPCOUNT(ctx.client_refs);
}

int network_manager_force_transport(network_type_t transport) {

    if (!ctx.initialized) return -ENODEV;
    LOG_WRN("Forcing transport: %d", transport);

    /* Testing/debug entry point only - bypasses the event queue and touches
     * shared state directly from the caller's thread, same as before. */
    k_mutex_lock(&manager_mutex, K_FOREVER);
    wifi_service_disable();
    lte_service_disable();
    ctx.active_transport = NETWORK_TYPE_NONE;
    k_mutex_unlock(&manager_mutex);

    if (transport == NETWORK_TYPE_WIFI) {
        begin_wifi_connect();
    } else if (transport == NETWORK_TYPE_LTE) {
        begin_lte_connect();
    }
    return 0;
}

int network_manager_trigger_failover(void) {

    if (!ctx.initialized || !ctx.running) return -ENODEV;
    LOG_INF("Manual failover triggered");

    if (ctx.active_transport == NETWORK_TYPE_WIFI) {
        post_event(NMGR_IEVT_WIFI_DISCONNECTED);
    } else if (ctx.active_transport == NETWORK_TYPE_LTE) {
        post_event(NMGR_IEVT_LTE_DISCONNECTED);
    }
    return 0;
}

/*===========================================================================*/
/* Init & Thread                                                            */
/*===========================================================================*/

static int network_manager_init(void) {

    if (ctx.initialized) return -EALREADY;
    LOG_INF("Initializing Network Manager");

    memset(&ctx, 0, sizeof(ctx));
    ctx.state = NMGR_STATE_OFF;
    ctx.policy = CONFIG_NETWORK_MANAGER_DEFAULT_POLICY;

    k_timer_init(&ctx.connect_timer, connect_timer_handler, NULL);
    k_timer_init(&ctx.periodic_timer, periodic_timer_handler, NULL);

    int ret = wifi_service_init();
    if (ret != 0) {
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
    if (ret != 0) {
        LOG_ERR("LTE service init failed: %d", ret);
        return ret;
    }

    wifi_service_register_callback(on_wifi_event);
    lte_service_register_callback(on_lte_event);

    ctx.initialized = true;
    ctx.start_time = k_uptime_get_32() / 1000;
    LOG_INF("Network Manager initialized (policy=%s)", network_manager_policy_str(ctx.policy));
    return 0;
}

static void net_manager_thread(void *p1, void *p2, void *p3) {

    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    if(network_manager_init() != 0) {
        LOG_ERR("Failed to start network manager state machine");
        while (1) {
            k_sleep(K_MSEC(1000));
        }
    }
    LOG_INF("Network Manager state machine started");
    nmgr_ievt_t evt;
    while (1) {
        if(k_msgq_get(&nmgr_evt_q, &evt, K_FOREVER) == 0) {

            process_event(evt);
        }
    }
}

K_THREAD_DEFINE(net_mgr_tid, CONFIG_NETWORK_MANAGER_STACK_SIZE, net_manager_thread,
                NULL, NULL, NULL, CONFIG_NETWORK_MANAGER_THREAD_PRIORITY, 0, 0);
