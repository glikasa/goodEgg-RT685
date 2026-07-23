
#include "services/network_manager_types.h"
#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/logging/log.h>
#include <services/lte_service.h>
#include <zephyr/drivers/quectel-bg9x-api.h>

LOG_MODULE_REGISTER(lte_svc, CONFIG_NETWORK_MANAGER_LOG_LEVEL);

#define LTE_IFACE_NAME_LEN      8


//LTE service state
typedef struct {

    bool initialized;

    bool enabled;

    struct net_if *iface;

    char iface_name[LTE_IFACE_NAME_LEN];

    lte_event_callback_t callback;

    void *callback_user_data;

} lte_service_state_t;

static lte_service_state_t lte_state;

K_MUTEX_DEFINE(lte_mutex);

/*===========================================================================*/
/* Helpers                                                                    */
/*===========================================================================*/

static const char *modem_get_ip_addr_or_unknown(void){

    static char ip_buf[46];
    if(modem_get_ip_address(ip_buf, sizeof(ip_buf)) == 0) {

        return ip_buf;
    }
    return "unknown";
}

static uint8_t rssi_to_percent(int16_t rssi){

    if (rssi >= -70) {
        return 100;
    }
    if (rssi >= -120) {
        return (uint8_t)(((rssi + 120) * 100) / 50);
    }
    return 0;
}

/*===========================================================================*/
/* Modem Event Handler                                                       */
/*===========================================================================*/

static void modem_event_handler(modem_evt_t event){

    nmgr_ievt_t e = NMGR_IEVT_NONE;

    switch (event) {
    case MODEM_EVT_READY:

        LOG_INF("Modem ready, waiting for registration");
        break;

    case MODEM_EVT_OFF:

        LOG_INF("Modem powered off");
        e = NMGR_IEVT_LTE_DISCONNECTED;
        break;

    case MODEM_EVT_REGISTERED:

        LOG_INF("Modem registered");
        e = NMGR_IEVT_LTE_REGISTERED;
        break;

    case MODEM_EVT_CONNECTED:

        LOG_INF("PDP activated, IP: %s", modem_get_ip_addr_or_unknown());
        /* network_manager's state handlers only transition to *_ACTIVE on
         * IP_ACQUIRED (LTE_CONNECTED is treated as a pre-IP intermediate
         * signal and just logged) - this is the "we have an IP" moment. */
        e = NMGR_IEVT_LTE_CONNECTED;
        break;

    case MODEM_EVT_DISCONNECTED:

        LOG_WRN("Modem disconnected (PDP deactivated or registration lost)");
        e = NMGR_IEVT_LTE_DISCONNECTED;
        break;

    case MODEM_EVT_ERROR:

        LOG_ERR("Modem error");
        e = NMGR_IEVT_LTE_FAILED;
        break;

    default:
        break;
    }

    if(e != NMGR_IEVT_NONE && lte_state.callback) {

        lte_state.callback(e);
    }
}

/*===========================================================================*/
/* Public API Implementation                                                 */
/*===========================================================================*/

static void iface_lte_cb(struct net_if *iface, void *user_data){

    struct net_if **result = user_data;
    const struct device *dev = net_if_get_device(iface);

    if(dev && strcmp(dev->name, "sta_if") == 0) {
        *result = iface;
    }
}

static struct net_if *get_lte_iface(void){

    struct net_if *iface = NULL;
    net_if_foreach(iface_lte_cb, &iface);
    return iface;
}

int lte_service_init(void) {

    if(lte_state.initialized) {

        return -EALREADY;
    }
    LOG_INF("Initializing LTE service");
    memset(&lte_state, 0, sizeof(lte_state));
    lte_state.iface = get_lte_iface();
    //Register for modem events
    modem_register_callback(modem_event_handler);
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

    if (modem_is_connected()) {
        /* Already powered, registered and connected */
        lte_state.enabled = true;
        k_mutex_unlock(&lte_mutex);
        return 0;
    }

    /* modem_connect() auto-starts the modem if it's off, or activates the
     * PDP context if it's already registered; the registration/connected
     * events land asynchronously via modem_event_handler(). */
    ret = modem_connect();
    if (ret < 0) {
        LOG_ERR("Modem connect request failed: %d", ret);
        k_mutex_unlock(&lte_mutex);
        return ret;
    }

    lte_state.enabled = true;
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

    modem_stop();
//     if(modem_is_connected()) {
//         ret = modem_disconnect();
//         if (ret < 0) {
//             LOG_WRN("Modem disconnect failed: %d", ret);
//         }
//     }
//
//     /* Optionally power off the modem entirely */
// #if defined(CONFIG_LTE_SERVICE_POWER_OFF_ON_DISABLE)
//     ret = modem_stop();
//     if (ret < 0) {
//         LOG_WRN("Modem stop failed: %d", ret);
//     }
// #endif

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

    int16_t rssi = -1000;
    char ip_buf[sizeof(status->ip_address)] = {0};
    bool ip_acquired;
    if(!status) {
        return -EINVAL;
    }
    k_mutex_lock(&lte_mutex, K_FOREVER);
    modem_get_rssi(&rssi);
    ip_acquired = (modem_get_ip_address(ip_buf, sizeof(ip_buf)) == 0);

    status->modem_initialized = lte_state.initialized;
    status->sim_ready = modem_is_sim_ready();

    /* Map registration status */
    switch (modem_get_registration()) {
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

    status->pdp_active = modem_is_connected();
    status->ip_acquired = ip_acquired;
    status->rsrp = rssi;  /* Using RSSI as approximation */
    status->rsrq = 0;     /* Not available from CSQ */
    status->signal_bars = rssi_to_percent(rssi) / 20;
    status->operator_name[0] = '\0';

    if (ip_acquired) {
        strncpy(status->ip_address, ip_buf, sizeof(status->ip_address) - 1);
        status->ip_address[sizeof(status->ip_address) - 1] = '\0';
    } else {
        status->ip_address[0] = '\0';
    }

    k_mutex_unlock(&lte_mutex);
    return 0;
}

int lte_service_get_transport_status(transport_status_t *status) {

    int16_t rssi = -1000;

    if (!status) {
        return -EINVAL;
    }

    k_mutex_lock(&lte_mutex, K_FOREVER);

    modem_get_rssi(&rssi);

    status->initialized = lte_state.initialized;
    status->enabled = lte_state.enabled;
    status->connected = modem_is_connected();
    status->ip_acquired = modem_is_connected();
    status->signal_strength = (int8_t)rssi;
    status->signal_quality = rssi_to_percent(rssi);

    k_mutex_unlock(&lte_mutex);
    return 0;
}

int lte_service_register_callback(lte_event_callback_t callback) {

    lte_state.callback = callback;
    return 0;
}

int lte_service_set_low_power(bool enable) {

    /* No radio-only low-power mode in the current driver API; stopping the
     * modem entirely is handled via lte_service_disable(). */
    ARG_UNUSED(enable);
    return -ENOTSUP;
}

struct net_if *lte_modem_get_net_iface(void) {

    return modem_get_iface();
}
