
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <services/lte_service.h>
#include <zephyr/drivers/quectel-bg9x-api.h>

LOG_MODULE_REGISTER(lte_svc, CONFIG_NETWORK_MANAGER_LOG_LEVEL);

//LTE service state 
typedef struct {

    bool initialized;

    bool enabled;

    lte_event_callback_t callback;

    void *callback_user_data;

} lte_service_state_t;

static lte_service_state_t lte_state;

K_MUTEX_DEFINE(lte_mutex);

/*===========================================================================*/
/* Modem Event Handler                                                       */
/*===========================================================================*/

static void modem_event_handler(const modem_event_data_t *event_data,
                                 void *user_data)
{
    ARG_UNUSED(user_data);
    net_internal_event_t internal_event = NET_INTERNAL_EVENT_NONE;
    
    LOG_DBG("Modem event: %s", modem_event_str(event_data->event));
    
    switch (event_data->event) {
    case MODEM_EVENT_POWERED_ON:
        /* Modem powered on, wait for registration */
        LOG_INF("Modem powered on");
        break;
        
    case MODEM_EVENT_POWERED_OFF:
        LOG_INF("Modem powered off");
        internal_event = NET_INTERNAL_EVENT_LTE_DISCONNECTED;
        break;
        
    case MODEM_EVENT_REGISTERED:
        LOG_INF("Modem registered (%s)", 
                modem_reg_status_str(event_data->data.registration.status));
        if(!modem_is_connected()) {
       
            if(modem_connect() != 0) {

                LOG_ERR("Modem connection reqeust failed");
            }
        }
        internal_event = NET_INTERNAL_EVENT_LTE_REGISTERED;
        break;
        
    case MODEM_EVENT_REGISTRATION_LOST:
        LOG_WRN("Modem registration lost");
        internal_event = NET_INTERNAL_EVENT_LTE_DISCONNECTED;
        break;
        
    case MODEM_EVENT_PDP_ACTIVATED:
        LOG_INF("PDP activated, IP: %s", event_data->data.pdp.ip_address);
        internal_event = NET_INTERNAL_EVENT_LTE_CONNECTED;
        break;
        
    case MODEM_EVENT_PDP_DEACTIVATED:
        LOG_WRN("PDP deactivated");
        internal_event = NET_INTERNAL_EVENT_LTE_DISCONNECTED;
        break;
        
    case MODEM_EVENT_SIGNAL_UPDATE:
        LOG_DBG("Signal update: %d dBm", event_data->data.signal.rssi);
        break;
        
    case MODEM_EVENT_ERROR:
        LOG_ERR("Modem error");
        internal_event = NET_INTERNAL_EVENT_LTE_FAILED;
        break;
    default:
        break;
    }
    //Forward to Network Manager via registered callback 
    if (internal_event != NET_INTERNAL_EVENT_NONE && lte_state.callback) {

        lte_state.callback(internal_event, lte_state.callback_user_data);
    }
}

/*===========================================================================*/
/* Public API Implementation                                                 */
/*===========================================================================*/

int lte_service_init(void) {

    if(lte_state.initialized) {

        return -EALREADY;
    }
    LOG_INF("Initializing LTE service");
    memset(&lte_state, 0, sizeof(lte_state));
    //Register for modem events 
    modem_register_callback(modem_event_handler, NULL);
    lte_state.initialized = true;
    LOG_INF("LTE service initialized");
    return 0;
}

int lte_service_enable(void) {

    int ret;
    if(!lte_state.initialized) {

        return -ENODEV;
    }
    if(lte_state.enabled) {

        return -EALREADY;
    }
    LOG_INF("Enabling LTE");
    k_mutex_lock(&lte_mutex, K_FOREVER);
    modem_state_t state = modem_get_state();
    
    if (state == MODEM_STATE_OFF || state == MODEM_STATE_ERROR) {

        //Need to power on first 
        ret = modem_power_on();
        if(ret < 0) {

            LOG_ERR("Modem power on failed: %d", ret);
            k_mutex_unlock(&lte_mutex);
            return ret;
        }
        /* Wait for modem to be ready and registered */
        /* The modem_event_handler will receive registration events */
        /* and forward them to the Network Manager */
    } else if (state == MODEM_STATE_REGISTERED) {
        /* Already powered and registered, just connect */
        ret = modem_connect();
        if (ret < 0) {
            LOG_ERR("Modem connect failed: %d", ret);
            k_mutex_unlock(&lte_mutex);
            return ret;
        }
    } else if (state == MODEM_STATE_CONNECTED) {
        /* Already connected */
        k_mutex_unlock(&lte_mutex);
        return 0;
    }
    lte_state.enabled = true;
    /* Start RSSI monitoring */
    modem_rssi_monitor_start(CONFIG_NETWORK_MANAGER_SIGNAL_UPDATE_SEC);
    k_mutex_unlock(&lte_mutex);
    return 0;
}

int lte_service_disable(void){

    int ret;
    if(!lte_state.initialized) {
        return -ENODEV;
    }
    if(!lte_state.enabled) {

        return 0;
    }
    LOG_INF("Disabling LTE");
    k_mutex_lock(&lte_mutex, K_FOREVER);
    /* Stop RSSI monitoring */
    modem_rssi_monitor_stop();
    modem_state_t state = modem_get_state();
    if (state == MODEM_STATE_CONNECTED) {
        /* Disconnect PDP */
        ret = modem_disconnect();
        if (ret < 0) {
            LOG_WRN("Modem disconnect failed: %d", ret);
        }
    }
    
    /* Optionally power off the modem entirely */
#if defined(CONFIG_LTE_SERVICE_POWER_OFF_ON_DISABLE)
    ret = modem_power_off();
    if (ret < 0) {
        LOG_WRN("Modem power off failed: %d", ret);
    }
#else
    /* Or just enter airplane mode to save power but keep modem ready */
    /* modem_airplane_mode(true); */
#endif
    
    lte_state.enabled = false;
    k_mutex_unlock(&lte_mutex);
    return 0;
}

bool lte_service_is_connected(void){

    return modem_is_connected();
}

bool lte_service_is_enabled(void){

    return lte_state.enabled;
}

int lte_service_get_status(lte_status_t *status) {

    modem_status_t modem_status;
    int ret = modem_get_status(&modem_status);
    if (ret < 0) {
        return ret;
    }
    k_mutex_lock(&lte_mutex, K_FOREVER);
    status->modem_initialized = (modem_status.state != MODEM_STATE_OFF);
    status->sim_ready = modem_status.sim.ready;
    /* Map registration status */
    switch (modem_status.network.registration) {
    case MODEM_REG_REGISTERED_HOME:
        status->registration = LTE_REG_REGISTERED_HOME;
        break;
    case MODEM_REG_REGISTERED_ROAMING:
        status->registration = LTE_REG_REGISTERED_ROAMING;
        break;
    case MODEM_REG_SEARCHING:
        status->registration = LTE_REG_SEARCHING;
        break;
    case MODEM_REG_DENIED:
        status->registration = LTE_REG_DENIED;
        break;
    default:
        status->registration = LTE_REG_NOT_REGISTERED;
        break;
    }
    
    status->pdp_active = modem_status.pdp.active;
    status->ip_acquired = modem_status.pdp.active && 
                          strlen(modem_status.pdp.ip_address) > 0;
    status->rsrp = modem_status.network.rssi;  /* Using RSSI as approximation */
    status->rsrq = 0;  /* Not available from CSQ */
    status->signal_bars = modem_status.network.signal_bars;
    
    strncpy(status->ip_address, modem_status.pdp.ip_address,
            sizeof(status->ip_address));
    
    k_mutex_unlock(&lte_mutex);
    return 0;
}

int lte_service_get_transport_status(transport_status_t *status) {

    modem_status_t modem_status;
    int ret = modem_get_status(&modem_status);
    if(ret < 0) {

        return ret;
    }
    k_mutex_lock(&lte_mutex, K_FOREVER);
    status->initialized = lte_state.initialized;
    status->enabled = lte_state.enabled;
    status->connected = modem_is_connected();
    status->ip_acquired = modem_status.pdp.active && 
                          strlen(modem_status.pdp.ip_address) > 0;
    status->signal_strength = modem_status.network.rssi;
    //Convert RSSI to percentage 
    if (modem_status.network.rssi >= -70) {

        status->signal_quality = 100;
    } else if (modem_status.network.rssi >= -120) {

        status->signal_quality = 
            ((modem_status.network.rssi + 120) * 100) / 50;
    } else {

        status->signal_quality = 0;
    }
    k_mutex_unlock(&lte_mutex);
    return 0;
}

int lte_service_register_callback(lte_event_callback_t callback,
                                   void *user_data) {
    lte_state.callback = callback;
    lte_state.callback_user_data = user_data;
    return 0;
}

int lte_service_set_low_power(bool enable) {

    return modem_airplane_mode(enable);
}

