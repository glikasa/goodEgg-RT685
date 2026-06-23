
#ifndef MQTT_MANAGER_H
#define MQTT_MANAGER_H

#include <zephyr/kernel.h>
#include <zephyr/net/mqtt.h>
#include <stdbool.h>


#define MQTT_MGR_MAX_TOPIC_LEN          128
#define MQTT_MGR_MAX_PAYLOAD_LEN        512
#define MQTT_MGR_PENDING_QUEUE_SIZE     5
#define MQTT_MGR_MAX_RETRIES            3
#define MQTT_MGR_RETRY_DELAY_MS         5000
#define MQTT_MGR_CONNECT_TIMEOUT_MS     10000
#define MQTT_MGR_PUBLISH_TIMEOUT_MS     5000
#define MQTT_MGR_NETWORK_WAIT_MS        60000


typedef enum {
    MQTT_MGR_STATE_IDLE = 0,
    MQTT_MGR_STATE_WAIT_NETWORK,
    MQTT_MGR_STATE_CONNECTING,
    MQTT_MGR_STATE_CONNECTED,
    MQTT_MGR_STATE_PUBLISHING,
    MQTT_MGR_STATE_DISCONNECTING,
    MQTT_MGR_STATE_ERROR,
    MQTT_MGR_STATE_MAX
} mqtt_mgr_state_t;

typedef enum {
    MQTT_MGR_EVT_PUBLISH_REQ = 0,
    MQTT_MGR_EVT_CONNECT_REQ,
    MQTT_MGR_EVT_DISCONNECT_REQ,
    MQTT_MGR_EVT_CONNECTED,
    MQTT_MGR_EVT_DISCONNECTED,
    MQTT_MGR_EVT_PUBLISH_DONE,
    MQTT_MGR_EVT_PUBLISH_FAIL,
    MQTT_MGR_EVT_NET_AVAILABLE,
    MQTT_MGR_EVT_NET_LOST,
    MQTT_MGR_EVT_TIMEOUT,
    MQTT_MGR_EVT_ERROR,
    MQTT_MGR_EVT_MAX
} mqtt_mgr_event_t;

typedef enum {
    MQTT_MGR_OK = 0,
    MQTT_MGR_ERR_PARAM,
    MQTT_MGR_ERR_STATE,
    MQTT_MGR_ERR_QUEUE_FULL,
    MQTT_MGR_ERR_NETWORK,
    MQTT_MGR_ERR_TIMEOUT,
    MQTT_MGR_ERR_FAILED
} mqtt_mgr_err_t;

typedef enum {
    MQTT_MGR_NOTIFY_CONNECTED,
    MQTT_MGR_NOTIFY_DISCONNECTED,
    MQTT_MGR_NOTIFY_PUBLISH_OK,
    MQTT_MGR_NOTIFY_PUBLISH_FAIL,
    MQTT_MGR_NOTIFY_DATA_RECEIVED,
    MQTT_MGR_NOTIFY_WAITING_NETWORK,
    MQTT_MGR_NOTIFY_DATA_LOST,
    MQTT_MGR_NOTIFY_ERROR
} mqtt_mgr_notify_t;

typedef struct {
    char     topic[MQTT_MGR_MAX_TOPIC_LEN];
    uint8_t  payload[MQTT_MGR_MAX_PAYLOAD_LEN];
    uint16_t payload_len;
    uint8_t  qos;
    bool     retain;
} mqtt_mgr_msg_t;

typedef struct {

    mqtt_mgr_notify_t type;
    mqtt_mgr_err_t  error;
    mqtt_mgr_msg_t  msg;

} mqtt_mgr_notification_t;

typedef void (*mqtt_mgr_notify_cb_t)(const mqtt_mgr_notification_t *notif, 
                                      void *user_data);

typedef struct {

    const char *broker_host;
    uint16_t    broker_port;
    const char *client_id;
    const char *username;
    const char *password;
    mqtt_mgr_notify_cb_t notify_cb;
    void *user_data;

} mqtt_mgr_config_t;

/*===========================================================================*/
/*                               Public API                                   */
/*===========================================================================*/

mqtt_mgr_err_t mqtt_mgr_init(const mqtt_mgr_config_t *config);
mqtt_mgr_err_t mqtt_mgr_start(void);
mqtt_mgr_err_t mqtt_mgr_stop(bool clear_pending);

mqtt_mgr_err_t mqtt_mgr_publish(const char *topic,
                                 const uint8_t *payload,
                                 uint16_t len,
                                 uint8_t qos,
                                 bool retain);

mqtt_mgr_state_t mqtt_mgr_get_state(void);
bool mqtt_mgr_is_connected(void);
uint8_t mqtt_mgr_get_pending_count(void);

const char *mqtt_mgr_state_str(mqtt_mgr_state_t state);
const char *mqtt_mgr_event_str(mqtt_mgr_event_t event);

/* Called by network manager */
void mqtt_mgr_notify_network(bool available);


#endif /* MQTT_MANAGER_H */
