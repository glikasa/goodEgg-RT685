
#include "mqtt_manager_priv.h"
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(mqtt_fsm, CONFIG_MQTT_MANAGER_LOG_LEVEL);

/*===========================================================================*/
/*                             String Tables                                  */
/*===========================================================================*/

static const char * const state_names[] = {
    [MQTT_MGR_STATE_IDLE]         = "IDLE",
    [MQTT_MGR_STATE_WAIT_NETWORK] = "WAIT_NETWORK",
    [MQTT_MGR_STATE_CONNECTING]   = "CONNECTING",
    [MQTT_MGR_STATE_CONNECTED]    = "CONNECTED",
    [MQTT_MGR_STATE_PUBLISHING]   = "PUBLISHING",
    [MQTT_MGR_STATE_DISCONNECTING]= "DISCONNECTING",
    [MQTT_MGR_STATE_ERROR]        = "ERROR"
};

static const char * const event_names[] = {
    [MQTT_MGR_EVT_PUBLISH_REQ]   = "PUBLISH_REQ",
    [MQTT_MGR_EVT_CONNECT_REQ]   = "CONNECT_REQ",
    [MQTT_MGR_EVT_DISCONNECT_REQ]= "DISCONNECT_REQ",
    [MQTT_MGR_EVT_CONNECTED]     = "CONNECTED",
    [MQTT_MGR_EVT_DISCONNECTED]  = "DISCONNECTED",
    [MQTT_MGR_EVT_PUBLISH_DONE]  = "PUBLISH_DONE",
    [MQTT_MGR_EVT_PUBLISH_FAIL]  = "PUBLISH_FAIL",
    [MQTT_MGR_EVT_NET_AVAILABLE] = "NET_AVAILABLE",
    [MQTT_MGR_EVT_NET_LOST]      = "NET_LOST",
    [MQTT_MGR_EVT_TIMEOUT]       = "TIMEOUT",
    [MQTT_MGR_EVT_ERROR]         = "ERROR"
};

const char *mqtt_mgr_state_str(mqtt_mgr_state_t state)
{
    if (state < MQTT_MGR_STATE_MAX) {
        return state_names[state];
    }
    return "UNKNOWN";
}

const char *mqtt_mgr_event_str(mqtt_mgr_event_t event)
{
    if (event < MQTT_MGR_EVT_MAX) {
        return event_names[event];
    }
    return "UNKNOWN";
}

/*===========================================================================*/
/*                            Guard Functions                                 */
/*===========================================================================*/

static bool guard_net_available(mqtt_mgr_ctx_t *ctx, 
                                 const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    return ctx->network_available;
}

static bool guard_has_pending(mqtt_mgr_ctx_t *ctx, 
                               const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    return !mqtt_mgr_queue_empty(ctx) || ctx->has_current_msg;
}

static bool guard_can_retry(mqtt_mgr_ctx_t *ctx, 
                             const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    return ctx->retry_count < MQTT_MGR_MAX_RETRIES;
}

static bool guard_net_timeout(mqtt_mgr_ctx_t *ctx, 
                               const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    int64_t elapsed = k_uptime_get() - ctx->network_wait_start;
    return elapsed >= MQTT_MGR_NETWORK_WAIT_MS;
}

/*===========================================================================*/
/*                           Action Functions                                 */
/*===========================================================================*/

/* Forward declarations */
static void start_timer(mqtt_mgr_ctx_t *ctx, uint32_t ms);
static void stop_timer(mqtt_mgr_ctx_t *ctx);

/*---------------------------------------------------------------------------*/
/* IDLE State Actions                                                        */
/*---------------------------------------------------------------------------*/

static mqtt_mgr_state_t action_queue_and_connect(mqtt_mgr_ctx_t *ctx,
                                                   const mqtt_mgr_internal_evt_t *evt)
{
    LOG_INF("Queuing message and connecting");
    
    if (evt->event == MQTT_MGR_EVT_PUBLISH_REQ) {
        if (!mqtt_mgr_queue_push(ctx, &evt->msg)) {
            LOG_WRN("Queue full");
            mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_PUBLISH_FAIL, 
                           MQTT_MGR_ERR_QUEUE_FULL, &evt->msg);
            return MQTT_MGR_STATE_IDLE;
        }
    }
    
    ctx->retry_count = 0;
    ctx->operation_start = k_uptime_get();
    
    if (mqtt_mgr_do_connect(ctx) != 0) {
        LOG_ERR("Connect failed");
        return MQTT_MGR_STATE_ERROR;
    }
    
    start_timer(ctx, MQTT_MGR_CONNECT_TIMEOUT_MS);
    return MQTT_MGR_STATE_CONNECTING;
}

static mqtt_mgr_state_t action_start_connect(mqtt_mgr_ctx_t *ctx,
                                              const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    LOG_INF("Starting connection");
    
    ctx->retry_count = 0;
    ctx->operation_start = k_uptime_get();
    
    if (mqtt_mgr_do_connect(ctx) != 0) {
        LOG_ERR("Connect failed");
        return MQTT_MGR_STATE_ERROR;
    }
    
    start_timer(ctx, MQTT_MGR_CONNECT_TIMEOUT_MS);
    return MQTT_MGR_STATE_CONNECTING;
}

static mqtt_mgr_state_t action_go_wait_network(mqtt_mgr_ctx_t *ctx,
                                                const mqtt_mgr_internal_evt_t *evt)
{
    LOG_INF("Network unavailable, waiting");
    
    if (evt->event == MQTT_MGR_EVT_PUBLISH_REQ) {
        if (!mqtt_mgr_queue_push(ctx, &evt->msg)) {
            LOG_WRN("Queue full");
            mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_PUBLISH_FAIL,
                           MQTT_MGR_ERR_QUEUE_FULL, &evt->msg);
            return MQTT_MGR_STATE_IDLE;
        }
    }
    
    ctx->network_available = false;
    ctx->network_wait_start = k_uptime_get();
    
    mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_WAITING_NETWORK, MQTT_MGR_OK, NULL);
    start_timer(ctx, MQTT_MGR_NETWORK_WAIT_MS);
    
    return MQTT_MGR_STATE_WAIT_NETWORK;
}

static mqtt_mgr_state_t action_ignore(mqtt_mgr_ctx_t *ctx,
                                       const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(ctx);
    ARG_UNUSED(evt);
    return MQTT_MGR_STATE_MAX; /* Stay in current state */
}

/*---------------------------------------------------------------------------*/
/* WAIT_NETWORK State Actions                                                */
/*---------------------------------------------------------------------------*/

static mqtt_mgr_state_t action_network_restored(mqtt_mgr_ctx_t *ctx,
                                                 const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    LOG_INF("Network restored, connecting");
    
    stop_timer(ctx);
    ctx->network_available = true;
    ctx->retry_count = 0;
    ctx->operation_start = k_uptime_get();
    
    if (mqtt_mgr_do_connect(ctx) != 0) {
        LOG_ERR("Connect failed");
        return MQTT_MGR_STATE_ERROR;
    }
    
    start_timer(ctx, MQTT_MGR_CONNECT_TIMEOUT_MS);
    return MQTT_MGR_STATE_CONNECTING;
}

static mqtt_mgr_state_t action_queue_while_waiting(mqtt_mgr_ctx_t *ctx,
                                                    const mqtt_mgr_internal_evt_t *evt)
{
    LOG_DBG("Queuing while waiting for network");
    
    if (!mqtt_mgr_queue_push(ctx, &evt->msg)) {
        LOG_WRN("Queue full");
        mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_PUBLISH_FAIL,
                       MQTT_MGR_ERR_QUEUE_FULL, &evt->msg);
    }
    
    return MQTT_MGR_STATE_MAX;
}

static mqtt_mgr_state_t action_network_timeout(mqtt_mgr_ctx_t *ctx,
                                                const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    LOG_WRN("Network wait timeout, clearing pending");
    
    stop_timer(ctx);
    
    /* Notify about data loss */
    mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_DATA_LOST, MQTT_MGR_ERR_TIMEOUT, NULL);
    
    /* Clear all pending */
    mqtt_mgr_queue_clear(ctx);
    ctx->has_current_msg = false;
    
    return MQTT_MGR_STATE_IDLE;
}

static mqtt_mgr_state_t action_user_stop(mqtt_mgr_ctx_t *ctx,
                                          const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    LOG_INF("User stop requested");
    
    stop_timer(ctx);
    mqtt_mgr_queue_clear(ctx);
    ctx->has_current_msg = false;
    
    return MQTT_MGR_STATE_IDLE;
}

/*---------------------------------------------------------------------------*/
/* CONNECTING State Actions                                                  */
/*---------------------------------------------------------------------------*/

static mqtt_mgr_state_t action_connect_ok(mqtt_mgr_ctx_t *ctx,
                                           const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    LOG_INF("Connected");
    
    stop_timer(ctx);
    ctx->retry_count = 0;
    
    mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_CONNECTED, MQTT_MGR_OK, NULL);
    
    /* Check for pending data */
    if (!mqtt_mgr_queue_empty(ctx)) {
        mqtt_mgr_queue_pop(ctx, &ctx->current_msg);
        ctx->has_current_msg = true;
        
        if (mqtt_mgr_do_publish(ctx, &ctx->current_msg) != 0) {
            LOG_ERR("Publish start failed");
            ctx->has_current_msg = false;
            return MQTT_MGR_STATE_CONNECTED;
        }
        
        ctx->operation_start = k_uptime_get();
        start_timer(ctx, MQTT_MGR_PUBLISH_TIMEOUT_MS);
        return MQTT_MGR_STATE_PUBLISHING;
    }
    
    return MQTT_MGR_STATE_CONNECTED;
}

static mqtt_mgr_state_t action_connect_retry(mqtt_mgr_ctx_t *ctx,
                                              const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    
    stop_timer(ctx);
    ctx->retry_count++;
    ctx->reconnect_count++;
    
    LOG_WRN("Connect failed, retry %d/%d", ctx->retry_count, MQTT_MGR_MAX_RETRIES);
    
    k_sleep(K_MSEC(MQTT_MGR_RETRY_DELAY_MS));
    
    if (mqtt_mgr_do_connect(ctx) != 0) {
        LOG_ERR("Retry connect failed");
        return MQTT_MGR_STATE_ERROR;
    }
    
    ctx->operation_start = k_uptime_get();
    start_timer(ctx, MQTT_MGR_CONNECT_TIMEOUT_MS);
    
    return MQTT_MGR_STATE_CONNECTING;
}

static mqtt_mgr_state_t action_connect_failed(mqtt_mgr_ctx_t *ctx,
                                               const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    LOG_ERR("Connect failed after retries");
    
    stop_timer(ctx);
    mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_ERROR, MQTT_MGR_ERR_FAILED, NULL);
    
    return MQTT_MGR_STATE_ERROR;
}

static mqtt_mgr_state_t action_connect_net_lost(mqtt_mgr_ctx_t *ctx,
                                                 const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    LOG_WRN("Network lost while connecting");
    
    stop_timer(ctx);
    ctx->network_available = false;
    ctx->network_wait_start = k_uptime_get();
    
    mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_WAITING_NETWORK, MQTT_MGR_OK, NULL);
    start_timer(ctx, MQTT_MGR_NETWORK_WAIT_MS);
    
    return MQTT_MGR_STATE_WAIT_NETWORK;
}

/*---------------------------------------------------------------------------*/
/* CONNECTED State Actions                                                   */
/*---------------------------------------------------------------------------*/

static mqtt_mgr_state_t action_start_publish(mqtt_mgr_ctx_t *ctx,
                                              const mqtt_mgr_internal_evt_t *evt)
{
    LOG_INF("Starting publish");
    
    /* Copy message */
    memcpy(&ctx->current_msg, &evt->msg, sizeof(mqtt_mgr_msg_t));
    ctx->has_current_msg = true;
    ctx->retry_count = 0;
    
    if (mqtt_mgr_do_publish(ctx, &ctx->current_msg) != 0) {
        LOG_ERR("Publish failed");
        mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_PUBLISH_FAIL,
                       MQTT_MGR_ERR_FAILED, &ctx->current_msg);
        ctx->has_current_msg = false;
        return MQTT_MGR_STATE_CONNECTED;
    }
    
    ctx->operation_start = k_uptime_get();
    start_timer(ctx, MQTT_MGR_PUBLISH_TIMEOUT_MS);
    
    return MQTT_MGR_STATE_PUBLISHING;
}

static mqtt_mgr_state_t action_connected_net_lost(mqtt_mgr_ctx_t *ctx,
                                                   const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    LOG_WRN("Network lost while connected");
    
    ctx->network_available = false;
    ctx->network_wait_start = k_uptime_get();
    
    mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_DISCONNECTED, MQTT_MGR_ERR_NETWORK, NULL);
    mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_WAITING_NETWORK, MQTT_MGR_OK, NULL);
    
    start_timer(ctx, MQTT_MGR_NETWORK_WAIT_MS);
    
    return MQTT_MGR_STATE_WAIT_NETWORK;
}

static mqtt_mgr_state_t action_broker_disconnect(mqtt_mgr_ctx_t *ctx,
                                                  const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    LOG_WRN("Broker disconnected");
    
    ctx->reconnect_count++;
    mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_DISCONNECTED, MQTT_MGR_OK, NULL);
    
    /* Reconnect if pending data and network available */
    if (guard_has_pending(ctx, evt) && ctx->network_available) {
        LOG_INF("Reconnecting for pending data");
        ctx->retry_count = 0;
        
        if (mqtt_mgr_do_connect(ctx) != 0) {
            return MQTT_MGR_STATE_ERROR;
        }
        
        ctx->operation_start = k_uptime_get();
        start_timer(ctx, MQTT_MGR_CONNECT_TIMEOUT_MS);
        return MQTT_MGR_STATE_CONNECTING;
    }
    
    return MQTT_MGR_STATE_IDLE;
}

static mqtt_mgr_state_t action_user_disconnect(mqtt_mgr_ctx_t *ctx,
                                                const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    LOG_INF("User disconnect");
    
    stop_timer(ctx);
    mqtt_mgr_do_disconnect(ctx);
    
    start_timer(ctx, 5000);
    return MQTT_MGR_STATE_DISCONNECTING;
}

/*---------------------------------------------------------------------------*/
/* PUBLISHING State Actions                                                  */
/*---------------------------------------------------------------------------*/

static mqtt_mgr_state_t action_publish_ok(mqtt_mgr_ctx_t *ctx,
                                           const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    LOG_INF("Publish success");
    
    stop_timer(ctx);
    ctx->publish_ok_count++;
    ctx->retry_count = 0;
    
    mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_PUBLISH_OK, MQTT_MGR_OK, &ctx->current_msg);
    ctx->has_current_msg = false;
    
    /* Check for more pending */
    if (!mqtt_mgr_queue_empty(ctx)) {
        LOG_DBG("More pending, continuing");
        
        mqtt_mgr_queue_pop(ctx, &ctx->current_msg);
        ctx->has_current_msg = true;
        
        if (mqtt_mgr_do_publish(ctx, &ctx->current_msg) != 0) {
            ctx->has_current_msg = false;
            return MQTT_MGR_STATE_CONNECTED;
        }
        
        ctx->operation_start = k_uptime_get();
        start_timer(ctx, MQTT_MGR_PUBLISH_TIMEOUT_MS);
        return MQTT_MGR_STATE_PUBLISHING;
    }
    
    return MQTT_MGR_STATE_CONNECTED;
}

static mqtt_mgr_state_t action_publish_retry(mqtt_mgr_ctx_t *ctx,
                                              const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    
    stop_timer(ctx);
    ctx->retry_count++;
    
    LOG_WRN("Publish failed, retry %d/%d", ctx->retry_count, MQTT_MGR_MAX_RETRIES);
    
    k_sleep(K_MSEC(MQTT_MGR_RETRY_DELAY_MS));
    
    if (mqtt_mgr_do_publish(ctx, &ctx->current_msg) != 0) {
        ctx->publish_fail_count++;
        mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_PUBLISH_FAIL,
                       MQTT_MGR_ERR_FAILED, &ctx->current_msg);
        ctx->has_current_msg = false;
        return MQTT_MGR_STATE_CONNECTED;
    }
    
    ctx->operation_start = k_uptime_get();
    start_timer(ctx, MQTT_MGR_PUBLISH_TIMEOUT_MS);
    
    return MQTT_MGR_STATE_PUBLISHING;
}

static mqtt_mgr_state_t action_publish_failed(mqtt_mgr_ctx_t *ctx,
                                               const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    LOG_ERR("Publish failed after retries");
    
    stop_timer(ctx);
    ctx->publish_fail_count++;
    
    mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_PUBLISH_FAIL,
                   MQTT_MGR_ERR_FAILED, &ctx->current_msg);
    ctx->has_current_msg = false;
    
    return MQTT_MGR_STATE_CONNECTED;
}

static mqtt_mgr_state_t action_publish_net_lost(mqtt_mgr_ctx_t *ctx,
                                                 const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    LOG_WRN("Network lost during publish");
    
    stop_timer(ctx);
    ctx->network_available = false;
    ctx->network_wait_start = k_uptime_get();
    
    /* Keep current message for retry */
    mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_DISCONNECTED, MQTT_MGR_ERR_NETWORK, NULL);
    mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_WAITING_NETWORK, MQTT_MGR_OK, NULL);
    
    start_timer(ctx, MQTT_MGR_NETWORK_WAIT_MS);
    
    return MQTT_MGR_STATE_WAIT_NETWORK;
}

/*---------------------------------------------------------------------------*/
/* DISCONNECTING State Actions                                               */
/*---------------------------------------------------------------------------*/

static mqtt_mgr_state_t action_disconnect_done(mqtt_mgr_ctx_t *ctx,
                                                const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    LOG_INF("Disconnect complete");
    
    stop_timer(ctx);
    mqtt_mgr_notify(ctx, MQTT_MGR_NOTIFY_DISCONNECTED, MQTT_MGR_OK, NULL);
    
    return MQTT_MGR_STATE_IDLE;
}

/*---------------------------------------------------------------------------*/
/* ERROR State Actions                                                       */
/*---------------------------------------------------------------------------*/

static mqtt_mgr_state_t action_error_recover(mqtt_mgr_ctx_t *ctx,
                                              const mqtt_mgr_internal_evt_t *evt)
{
    ARG_UNUSED(evt);
    LOG_INF("Error recovery");
    
    ctx->retry_count = 0;
    
    if (ctx->network_available) {
        if (mqtt_mgr_do_connect(ctx) != 0) {
            return MQTT_MGR_STATE_ERROR;
        }
        
        ctx->operation_start = k_uptime_get();
        start_timer(ctx, MQTT_MGR_CONNECT_TIMEOUT_MS);
        return MQTT_MGR_STATE_CONNECTING;
    }
    
    ctx->network_wait_start = k_uptime_get();
    start_timer(ctx, MQTT_MGR_NETWORK_WAIT_MS);
    return MQTT_MGR_STATE_WAIT_NETWORK;
}

/*===========================================================================*/
/*                          Transition Table                                  */
/*===========================================================================*/

static const mqtt_mgr_transition_t transitions[] = {
    /*=======================================================================
     * IDLE
     *=====================================================================*/
    { MQTT_MGR_STATE_IDLE, MQTT_MGR_EVT_PUBLISH_REQ, 
      guard_net_available, action_queue_and_connect, MQTT_MGR_STATE_CONNECTING },
      
    { MQTT_MGR_STATE_IDLE, MQTT_MGR_EVT_PUBLISH_REQ,
      NULL, action_go_wait_network, MQTT_MGR_STATE_WAIT_NETWORK },
      
    { MQTT_MGR_STATE_IDLE, MQTT_MGR_EVT_CONNECT_REQ,
      guard_net_available, action_start_connect, MQTT_MGR_STATE_CONNECTING },
      
    { MQTT_MGR_STATE_IDLE, MQTT_MGR_EVT_CONNECT_REQ,
      NULL, action_go_wait_network, MQTT_MGR_STATE_WAIT_NETWORK },
      
    { MQTT_MGR_STATE_IDLE, MQTT_MGR_EVT_NET_AVAILABLE,
      NULL, action_ignore, MQTT_MGR_STATE_IDLE },
      
    { MQTT_MGR_STATE_IDLE, MQTT_MGR_EVT_NET_LOST,
      NULL, action_ignore, MQTT_MGR_STATE_IDLE },

    /*=======================================================================
     * WAIT_NETWORK
     *=====================================================================*/
    { MQTT_MGR_STATE_WAIT_NETWORK, MQTT_MGR_EVT_NET_AVAILABLE,
      NULL, action_network_restored, MQTT_MGR_STATE_CONNECTING },
      
    { MQTT_MGR_STATE_WAIT_NETWORK, MQTT_MGR_EVT_PUBLISH_REQ,
      NULL, action_queue_while_waiting, MQTT_MGR_STATE_MAX },
      
    { MQTT_MGR_STATE_WAIT_NETWORK, MQTT_MGR_EVT_DISCONNECT_REQ,
      NULL, action_user_stop, MQTT_MGR_STATE_IDLE },
      
    { MQTT_MGR_STATE_WAIT_NETWORK, MQTT_MGR_EVT_TIMEOUT,
      guard_net_timeout, action_network_timeout, MQTT_MGR_STATE_IDLE },
      
    { MQTT_MGR_STATE_WAIT_NETWORK, MQTT_MGR_EVT_TIMEOUT,
      NULL, action_ignore, MQTT_MGR_STATE_MAX },

    /*=======================================================================
     * CONNECTING
     *=====================================================================*/
    { MQTT_MGR_STATE_CONNECTING, MQTT_MGR_EVT_CONNECTED,
      guard_has_pending, action_connect_ok, MQTT_MGR_STATE_PUBLISHING },
      
    { MQTT_MGR_STATE_CONNECTING, MQTT_MGR_EVT_CONNECTED,
      NULL, action_connect_ok, MQTT_MGR_STATE_CONNECTED },
      
    { MQTT_MGR_STATE_CONNECTING, MQTT_MGR_EVT_NET_LOST,
      NULL, action_connect_net_lost, MQTT_MGR_STATE_WAIT_NETWORK },
      
    { MQTT_MGR_STATE_CONNECTING, MQTT_MGR_EVT_TIMEOUT,
      guard_can_retry, action_connect_retry, MQTT_MGR_STATE_CONNECTING },
      
    { MQTT_MGR_STATE_CONNECTING, MQTT_MGR_EVT_TIMEOUT,
      guard_net_available, action_connect_failed, MQTT_MGR_STATE_ERROR },
      
    { MQTT_MGR_STATE_CONNECTING, MQTT_MGR_EVT_TIMEOUT,
      NULL, action_connect_net_lost, MQTT_MGR_STATE_WAIT_NETWORK },
      
    { MQTT_MGR_STATE_CONNECTING, MQTT_MGR_EVT_ERROR,
      guard_can_retry, action_connect_retry, MQTT_MGR_STATE_CONNECTING },
      
    { MQTT_MGR_STATE_CONNECTING, MQTT_MGR_EVT_ERROR,
      NULL, action_connect_failed, MQTT_MGR_STATE_ERROR },
      
    { MQTT_MGR_STATE_CONNECTING, MQTT_MGR_EVT_DISCONNECT_REQ,
      NULL, action_user_stop, MQTT_MGR_STATE_IDLE },

    /*=======================================================================
     * CONNECTED
     *=====================================================================*/
    { MQTT_MGR_STATE_CONNECTED, MQTT_MGR_EVT_PUBLISH_REQ,
      NULL, action_start_publish, MQTT_MGR_STATE_PUBLISHING },
      
    { MQTT_MGR_STATE_CONNECTED, MQTT_MGR_EVT_NET_LOST,
      NULL, action_connected_net_lost, MQTT_MGR_STATE_WAIT_NETWORK },
      
    { MQTT_MGR_STATE_CONNECTED, MQTT_MGR_EVT_DISCONNECTED,
      guard_has_pending, action_broker_disconnect, MQTT_MGR_STATE_CONNECTING },
      
    { MQTT_MGR_STATE_CONNECTED, MQTT_MGR_EVT_DISCONNECTED,
      NULL, action_broker_disconnect, MQTT_MGR_STATE_IDLE },
      
    { MQTT_MGR_STATE_CONNECTED, MQTT_MGR_EVT_DISCONNECT_REQ,
      NULL, action_user_disconnect, MQTT_MGR_STATE_DISCONNECTING },
      
    { MQTT_MGR_STATE_CONNECTED, MQTT_MGR_EVT_ERROR,
      NULL, action_broker_disconnect, MQTT_MGR_STATE_ERROR },

    /*=======================================================================
     * PUBLISHING
     *=====================================================================*/
    { MQTT_MGR_STATE_PUBLISHING, MQTT_MGR_EVT_PUBLISH_DONE,
      guard_has_pending, action_publish_ok, MQTT_MGR_STATE_PUBLISHING },
      
    { MQTT_MGR_STATE_PUBLISHING, MQTT_MGR_EVT_PUBLISH_DONE,
      NULL, action_publish_ok, MQTT_MGR_STATE_CONNECTED },
      
    { MQTT_MGR_STATE_PUBLISHING, MQTT_MGR_EVT_PUBLISH_FAIL,
      guard_can_retry, action_publish_retry, MQTT_MGR_STATE_PUBLISHING },
      
    { MQTT_MGR_STATE_PUBLISHING, MQTT_MGR_EVT_PUBLISH_FAIL,
      NULL, action_publish_failed, MQTT_MGR_STATE_CONNECTED },
      
    { MQTT_MGR_STATE_PUBLISHING, MQTT_MGR_EVT_NET_LOST,
      NULL, action_publish_net_lost, MQTT_MGR_STATE_WAIT_NETWORK },
      
    { MQTT_MGR_STATE_PUBLISHING, MQTT_MGR_EVT_DISCONNECTED,
      guard_net_available, action_broker_disconnect, MQTT_MGR_STATE_CONNECTING },
      
    { MQTT_MGR_STATE_PUBLISHING, MQTT_MGR_EVT_DISCONNECTED,
      NULL, action_publish_net_lost, MQTT_MGR_STATE_WAIT_NETWORK },
      
    { MQTT_MGR_STATE_PUBLISHING, MQTT_MGR_EVT_TIMEOUT,
      guard_can_retry, action_publish_retry, MQTT_MGR_STATE_PUBLISHING },
      
    { MQTT_MGR_STATE_PUBLISHING, MQTT_MGR_EVT_TIMEOUT,
      NULL, action_publish_failed, MQTT_MGR_STATE_CONNECTED },
      
    { MQTT_MGR_STATE_PUBLISHING, MQTT_MGR_EVT_PUBLISH_REQ,
      NULL, action_queue_while_waiting, MQTT_MGR_STATE_MAX },

    /*=======================================================================
     * DISCONNECTING
     *=====================================================================*/
    { MQTT_MGR_STATE_DISCONNECTING, MQTT_MGR_EVT_DISCONNECTED,
      NULL, action_disconnect_done, MQTT_MGR_STATE_IDLE },
      
    { MQTT_MGR_STATE_DISCONNECTING, MQTT_MGR_EVT_NET_LOST,
      NULL, action_disconnect_done, MQTT_MGR_STATE_IDLE },
      
    { MQTT_MGR_STATE_DISCONNECTING, MQTT_MGR_EVT_TIMEOUT,
      NULL, action_disconnect_done, MQTT_MGR_STATE_IDLE },

    /*=======================================================================
     * ERROR
     *=====================================================================*/
    { MQTT_MGR_STATE_ERROR, MQTT_MGR_EVT_CONNECT_REQ,
      guard_net_available, action_error_recover, MQTT_MGR_STATE_CONNECTING },
      
    { MQTT_MGR_STATE_ERROR, MQTT_MGR_EVT_CONNECT_REQ,
      NULL, action_error_recover, MQTT_MGR_STATE_WAIT_NETWORK },
      
    { MQTT_MGR_STATE_ERROR, MQTT_MGR_EVT_NET_AVAILABLE,
      guard_has_pending, action_error_recover, MQTT_MGR_STATE_CONNECTING },
      
    { MQTT_MGR_STATE_ERROR, MQTT_MGR_EVT_DISCONNECT_REQ,
      NULL, action_user_stop, MQTT_MGR_STATE_IDLE },
};

#define TRANSITION_COUNT ARRAY_SIZE(transitions)

/*===========================================================================*/
/*                          FSM Core Functions                                */
/*===========================================================================*/

static const mqtt_mgr_transition_t *find_transition(mqtt_mgr_ctx_t *ctx,
                                                     const mqtt_mgr_internal_evt_t *evt)
{
    for (size_t i = 0; i < TRANSITION_COUNT; i++) {
        const mqtt_mgr_transition_t *t = &transitions[i];
        
        if (t->state != ctx->state || t->event != evt->event) {
            continue;
        }
        
        if (t->guard != NULL) {
            if (t->guard(ctx, evt)) {
                return t;
            }
            /* Guard failed, continue looking */
        } else {
            return t;
        }
    }
    
    return NULL;
}

void mqtt_mgr_fsm_init(mqtt_mgr_ctx_t *ctx)
{
    ctx->state = MQTT_MGR_STATE_IDLE;
}

void mqtt_mgr_fsm_process(mqtt_mgr_ctx_t *ctx, const mqtt_mgr_internal_evt_t *evt)
{
    k_mutex_lock(&ctx->mutex, K_FOREVER);
    
    mqtt_mgr_state_t old_state = ctx->state;
    
    LOG_DBG("Event: %s in state: %s",
            mqtt_mgr_event_str(evt->event),
            mqtt_mgr_state_str(old_state));
    
    const mqtt_mgr_transition_t *t = find_transition(ctx, evt);
    
    if (t == NULL) {
        LOG_WRN("No transition for %s in %s",
                mqtt_mgr_event_str(evt->event),
                mqtt_mgr_state_str(old_state));
        k_mutex_unlock(&ctx->mutex);
        return;
    }
    
    mqtt_mgr_state_t new_state = t->next_state;
    
    if (t->action != NULL) {
        mqtt_mgr_state_t action_state = t->action(ctx, evt);
        if (action_state < MQTT_MGR_STATE_MAX) {
            new_state = action_state;
        }
    }
    
    if (new_state < MQTT_MGR_STATE_MAX && new_state != old_state) {
        ctx->state = new_state;
        LOG_INF("State: %s -> %s",
                mqtt_mgr_state_str(old_state),
                mqtt_mgr_state_str(new_state));
    }
    
    k_mutex_unlock(&ctx->mutex);
}

/*===========================================================================*/
/*                           Timer Helpers                                    */
/*===========================================================================*/

extern mqtt_mgr_ctx_t g_mqtt_ctx;

static void timer_expiry(struct k_timer *timer)
{
    ARG_UNUSED(timer);
    
    mqtt_mgr_internal_evt_t evt = {
        .event = MQTT_MGR_EVT_TIMEOUT
    };
    
    k_msgq_put(&g_mqtt_ctx.event_queue, &evt, K_NO_WAIT);
}

static void start_timer(mqtt_mgr_ctx_t *ctx, uint32_t ms)
{
    k_timer_start(&ctx->timeout_timer, K_MSEC(ms), K_NO_WAIT);
}

static void stop_timer(mqtt_mgr_ctx_t *ctx)
{
    k_timer_stop(&ctx->timeout_timer);
}

K_TIMER_DEFINE(mqtt_timeout_timer, timer_expiry, NULL);
