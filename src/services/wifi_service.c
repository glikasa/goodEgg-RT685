
#include "zephyr/device.h"
#include "zephyr/net/net_ip.h"
#include "zephyr/net/wifi.h"
#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/net_event.h>
#include <services/wifi_service.h>
#include <services/wifi_credentials.h>

LOG_MODULE_REGISTER(wifi_svc, CONFIG_NETWORK_MANAGER_LOG_LEVEL);

// WiFi service state 
typedef struct {

    bool initialized;

    bool enabled;

    bool connected;

    wifi_conn_state_t state;
    
    struct net_if *iface;
    
    wifi_event_callback_t callback;

    void *callback_user_data;
    
    //Credentials 
    wifi_credentials_t credentials;

    bool credentials_set;
    
    int8_t rssi;

    uint8_t channel;

    char ssid[33];

    char ip_address[16];
    
} wifi_service_state_t;

static wifi_service_state_t wifi_state;

//Network management callbacks 
static struct net_mgmt_event_callback wifi_cb;
static struct net_mgmt_event_callback ipv4_cb;

K_MUTEX_DEFINE(wifi_mutex);

/*===========================================================================*/
/* Helper Functions                                                          */
/*===========================================================================*/

static void notify_event(net_internal_event_t event){

    if(wifi_state.callback) {

        wifi_state.callback(event, wifi_state.callback_user_data);
    }
}

static void update_connection_state(wifi_conn_state_t new_state){

    if(wifi_state.state != new_state) {

        LOG_DBG("WiFi state: %d -> %d", wifi_state.state, new_state);
        wifi_state.state = new_state;
    }
}

/*===========================================================================*/
/* Event Handlers                                                            */
/*===========================================================================*/

static void wifi_mgmt_event_handler(struct net_mgmt_event_callback *cb,
                                     uint64_t mgmt_event,
                                     struct net_if *iface) {
    if(iface != wifi_state.iface) {

        return;
    }
    switch (mgmt_event) {

    case NET_EVENT_WIFI_SCAN_RESULT:
        LOG_DBG("WiFi scan result");
        break;
    case NET_EVENT_WIFI_SCAN_DONE:
        LOG_DBG("WiFi scan done");
        break;
    case NET_EVENT_WIFI_CONNECT_RESULT: {

            if(wifi_state.connected) {

                break;
            }
            const struct wifi_status *status = (const struct wifi_status *)cb->info;
            if(status->status == 0) {

                LOG_INF("WiFi connected");
                wifi_state.connected = true; 
                net_dhcpv4_start(iface);
                update_connection_state(WIFI_CONN_CONNECTED);
                notify_event(NET_INTERNAL_EVENT_WIFI_CONNECTED);
            } else {

                LOG_ERR("WiFi connection failed: %d", status->status);
                update_connection_state(WIFI_CONN_DISCONNECTED);
                notify_event(NET_INTERNAL_EVENT_WIFI_FAILED);
            }
        }
        break;
    case NET_EVENT_WIFI_DISCONNECT_RESULT:

        LOG_INF("WiFi disconnected");
        wifi_state.connected = false;
        update_connection_state(WIFI_CONN_DISCONNECTED);
        wifi_state.rssi = 0;
        memset(wifi_state.ip_address, 0, sizeof(wifi_state.ip_address));
        notify_event(NET_INTERNAL_EVENT_WIFI_DISCONNECTED);
        break;
        
    default:
        break;
    }
}

static void ipv4_mgmt_event_handler(struct net_mgmt_event_callback *cb,
                                     uint64_t mgmt_event,
                                     struct net_if *iface) {
    if(iface != wifi_state.iface) {
        return;
    }
    switch (mgmt_event) {

    case NET_EVENT_IPV4_ADDR_ADD:

        LOG_INF("WiFi IPv4 address acquired");
        update_connection_state(WIFI_CONN_READY);

        struct net_if_ipv4 *ipv4 = iface->config.ip.ipv4;
        if(ipv4) {

            for (int i = 0; i < NET_IF_MAX_IPV4_ADDR; i++) {

                struct net_if_addr_ipv4 *if_addr = &ipv4->unicast[i];
                //struct net_if_addr *if_addr = &iface->config.ip.ipv4->unicast[i];
                if(if_addr->ipv4.addr_state == NET_ADDR_PREFERRED) {//  && if_addr->addr_type == NET_ADDR_DHCP) {
                    net_addr_ntop(AF_INET, &if_addr->ipv4.address.in_addr,
                                 wifi_state.ip_address, sizeof(wifi_state.ip_address));
                    LOG_INF("WiFi IP: %s", wifi_state.ip_address);
                    break;
                }
            }
        }
        notify_event(NET_INTERNAL_EVENT_IP_ACQUIRED);
        break;
        
    case NET_EVENT_IPV4_ADDR_DEL:

        LOG_INF("WiFi IPv4 address lost");
        memset(wifi_state.ip_address, 0, sizeof(wifi_state.ip_address));
        if(wifi_state.state == WIFI_CONN_READY) {

            update_connection_state(WIFI_CONN_CONNECTED);
        }
        notify_event(NET_INTERNAL_EVENT_IP_LOST);
        break;
        
    default:
        break;
    }
}

/*===========================================================================*/
/* Public API Implementation                                                 */
/*===========================================================================*/

struct iface_search_ctx {
    const char *name;
    struct net_if *result;
};

static void find_iface_cb(struct net_if *iface, void *user_data){

    struct iface_search_ctx *ctx = user_data;
    char name[32];
    if(net_if_get_name(iface, name, sizeof(name)) == 0) {

        if(strcmp(name, ctx->name) == 0) {
            ctx->result = iface;
        }
    }
}

struct net_if *find_iface_by_name(const char *name){

    struct iface_search_ctx ctx = {
        .name = name,
        .result = NULL,
    };

    net_if_foreach(find_iface_cb, &ctx);
    return ctx.result;
}

static void iface_cb(struct net_if *iface, void *user_data){

    struct net_if **result = user_data;
    const struct device *dev = net_if_get_device(iface);

    if(dev && strcmp(dev->name, "sta_if") == 0) {
        *result = iface;
    }
}

struct net_if *get_wifi_iface(void){

    struct net_if *iface = NULL;
    net_if_foreach(iface_cb, &iface);
    return iface;
}


int wifi_service_init(void){

    if(wifi_state.initialized) {

        return -EALREADY;
    }
    LOG_INF("Initializing WiFi service");
    memset(&wifi_state, 0, sizeof(wifi_state));

    wifi_state.iface = get_wifi_iface();

    if(!wifi_state.iface) {

        LOG_ERR("No WiFi interface found");
        return -ENODEV;
    }
    
    //Register for WiFi events 
    net_mgmt_init_event_callback(&wifi_cb, wifi_mgmt_event_handler,
                                  NET_EVENT_WIFI_SCAN_RESULT |
                                  NET_EVENT_WIFI_SCAN_DONE |
                                  NET_EVENT_WIFI_CONNECT_RESULT |
                                  NET_EVENT_WIFI_DISCONNECT_RESULT);
    net_mgmt_add_event_callback(&wifi_cb);
    
    //Register for IPv4 events 
    net_mgmt_init_event_callback(&ipv4_cb, ipv4_mgmt_event_handler,
                                  NET_EVENT_IPV4_ADDR_ADD |
                                  NET_EVENT_IPV4_ADDR_DEL);
    net_mgmt_add_event_callback(&ipv4_cb);
    
    /* Load credentials from settings if available */
    // if(wifi_credentials_init() < 0) {
    //
    //     LOG_ERR("Credentials init failed");
    //     return -1;
    // }
    // /* Load stored credentials */
    // wifi_stored_network_t networks[WIFI_MAX_STORED_NETWORKS];
    // size_t count;
    //
    // if(wifi_credentials_load(networks, WIFI_MAX_STORED_NETWORKS, &count) == 0 && count > 0) {
    //
    //     LOG_INF("Loaded %zu WiFi networks", count);
    //     /* Use first network as default */
    //     wifi_credentials_t creds = {
    //         .security_type = networks[0].security_type,
    //     };
    //     strncpy(creds.ssid, networks[0].ssid, sizeof(creds.ssid));
    //     strncpy(creds.password, networks[0].psk, sizeof(creds.password));
    //     wifi_service_set_credentials(&creds);
    // }
    wifi_state.initialized = true;
    wifi_state.connected = false;
    wifi_state.state = WIFI_CONN_DISCONNECTED;
    LOG_INF("WiFi service initialized");
    return 0;
}

int wifi_service_enable(void) {

    if(!wifi_state.initialized) {

        return -ENODEV;
    }
    if(wifi_state.enabled) {

        return -EALREADY;
    }
    LOG_INF("Enabling WiFi");
    k_mutex_lock(&wifi_mutex, K_FOREVER);
    //Bring up interface 
    net_if_up(wifi_state.iface);
    //Connect to configured network 
    if(wifi_state.credentials_set) {

        struct wifi_connect_req_params params = {
            .ssid = wifi_state.credentials.ssid,
            .ssid_length = strlen(wifi_state.credentials.ssid),
            .psk = wifi_state.credentials.password,
            .psk_length = strlen(wifi_state.credentials.password),
            .channel = WIFI_CHANNEL_ANY,
            .security = wifi_state.credentials.security_type,
            .mfp = WIFI_MFP_OPTIONAL
        };
        update_connection_state(WIFI_CONN_ASSOCIATING);
        int ret = net_mgmt(NET_REQUEST_WIFI_CONNECT, wifi_state.iface,
                          &params, sizeof(params));
        if(ret != 0) {

            LOG_ERR("WiFi connect request failed: %d", ret);
            k_mutex_unlock(&wifi_mutex);
            return ret;
        }
    } else {
        LOG_WRN("No WiFi credentials configured");
        k_mutex_unlock(&wifi_mutex);
        return -ENOENT;
    }
    wifi_state.enabled = true;
    k_mutex_unlock(&wifi_mutex);
    return 0;
}

int wifi_service_disable(void) {

    if(!wifi_state.initialized) {

        return -ENODEV;
    }
    if(!wifi_state.enabled) {

        return 0;
    }
    LOG_INF("Disabling WiFi");
    k_mutex_lock(&wifi_mutex, K_FOREVER);

    net_mgmt(NET_REQUEST_WIFI_DISCONNECT, wifi_state.iface, NULL, 0);
    net_if_down(wifi_state.iface);
    
    wifi_state.enabled = false;
    wifi_state.state = WIFI_CONN_DISCONNECTED;
    wifi_state.rssi = 0;
    memset(wifi_state.ip_address, 0, sizeof(wifi_state.ip_address));
    k_mutex_unlock(&wifi_mutex);
    return 0;
}

bool wifi_service_is_connected(void){

    return wifi_state.state == WIFI_CONN_READY;
}

bool wifi_service_is_enabled(void){

    return wifi_state.enabled;
}

bool wifi_service_is_available(void){

    /* In real implementation, this would check scan results */
    /* For now, return true if we were connected before */
    return wifi_state.credentials_set;
}

int wifi_service_get_status(wifi_status_t *status){

    k_mutex_lock(&wifi_mutex, K_FOREVER);
    status->esp_initialized = wifi_state.initialized;
    status->state = wifi_state.state;
    status->connected = (wifi_state.state >= WIFI_CONN_CONNECTED);
    status->ip_acquired = (wifi_state.state == WIFI_CONN_READY);
    status->rssi = wifi_state.rssi;
    status->channel = wifi_state.channel;
    strncpy(status->ssid, wifi_state.ssid, sizeof(status->ssid));
    strncpy(status->ip_address, wifi_state.ip_address, 
            sizeof(status->ip_address));
    k_mutex_unlock(&wifi_mutex);
    return 0;
}

int wifi_service_get_transport_status(transport_status_t *status){

    k_mutex_lock(&wifi_mutex, K_FOREVER);
    status->initialized = wifi_state.initialized;
    status->enabled = wifi_state.enabled;
    status->connected = (wifi_state.state >= WIFI_CONN_CONNECTED);
    status->ip_acquired = (wifi_state.state == WIFI_CONN_READY);
    status->signal_strength = wifi_state.rssi;
    
    /* Convert RSSI to percentage (approximate) */
    if(wifi_state.rssi >= -50) {

        status->signal_quality = 100;
    } else if (wifi_state.rssi >= -80) {

        status->signal_quality = 2 * (wifi_state.rssi + 80);
    } else {

        status->signal_quality = 0;
    }
    k_mutex_unlock(&wifi_mutex);
    return 0;
}

int wifi_service_set_credentials(const wifi_credentials_t *creds) {

    k_mutex_lock(&wifi_mutex, K_FOREVER);
    memcpy(&wifi_state.credentials, creds, sizeof(wifi_credentials_t));
    wifi_state.credentials_set = true;
    LOG_INF("WiFi credentials set for SSID: %s", creds->ssid);
    k_mutex_unlock(&wifi_mutex);
    return 0;
}

int wifi_service_register_callback(wifi_event_callback_t callback, 
                                    void *user_data) {
    wifi_state.callback = callback;
    wifi_state.callback_user_data = user_data;
    return 0;
}

int wifi_service_scan(void){

    if(!wifi_state.initialized) {

        return -ENODEV;
    }
    LOG_DBG("Starting WiFi scan");
    struct wifi_scan_params params = {0};
    return net_mgmt(NET_REQUEST_WIFI_SCAN, wifi_state.iface,
                   &params, sizeof(params));
}
