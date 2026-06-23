
#include <zephyr/logging/log.h>
#include <zephyr/net/socket.h>
#include <zephyr/random/rand32.h>
#include <string.h>
#include "mqtt_manager_priv.h"

LOG_MODULE_REGISTER(mqtt_mgr, CONFIG_MQTT_MANAGER_LOG_LEVEL);

/*===========================================================================*/
/*                           Global Context                                   */
/*===========================================================================*/

mqtt_mgr_ctx_t g_mqtt_ctx;

static K_THREAD_STACK_DEFINE(mqtt_stack, MQTT_MGR_THREAD_STACK_SIZE);
static char __aligned(4) evt_queue_buf[MQTT_MGR_EVENT_QUEUE_SIZE * sizeof(mqtt_mgr_internal_evt_t)];

/*===========================================================================*/
/*                         Queue Operations                                   */
/*===========================================================================*/

bool mqtt_mgr_queue_push(mqtt_mgr_ctx_t *ctx, const mqtt_mgr_msg_t *msg)
{
    if (ctx->pending_count >= MQTT_MGR_PENDING_QUEUE_SIZE) {
        return false;
    }
    
    memcpy(&ctx->pending[ctx->pending_tail].msg, msg, sizeof(mqtt_mgr_msg_t));
    ctx->pending[ctx->pending_tail].in_use = true;
    ctx->pending[ctx->pending_tail].timestamp = k_uptime_get();
    
    ctx->pending_tail = (ctx->pending_tail + 1) % MQTT_MGR_PENDING_QUEUE_SIZE;
    ctx->pending_count++;
    
    LOG_DBG("Queued, count=%d", ctx->pending_count);
    return true;
}

bool mqtt_mgr_queue_pop(mqtt_mgr_ctx_t *ctx, mqtt_mgr_msg_t *msg)
{
    if (ctx->pending_count == 0) {
        return false;
    }
    
    memcpy(msg, &ctx->pending[ctx->pending_head].msg, sizeof(mqtt_mgr_msg_t));
    ctx->pending[ctx->pending_head].in_use = false;
    
    ctx->pending_head = (ctx->pending_head + 1) % MQTT_MGR_PENDING_QUEUE_SIZE;
    ctx->pending_count--;
    
    LOG_DBG("Dequeued, count=%d", ctx->pending_count);
    return true;
}

bool mqtt_mgr_queue_peek(mqtt_mgr_ctx_t *ctx, mqtt_mgr_msg_t *msg)
{
    if (ctx->pending_count == 0) {
        return false;
    }
    
    memcpy(msg, &ctx->pending[ctx->pending_head].msg, sizeof(mqtt_mgr_msg_t));
    return true;
}

void mqtt_mgr_queue_clear(mqtt_mgr_ctx_t *ctx)
{
    ctx->pending_head = 0;
    ctx->pending_tail = 0;
    ctx->pending_count = 0;
    
    for (int i = 0; i < MQTT_MGR_PENDING_QUEUE_SIZE; i++) {
        ctx->pending[i].in_use = false;
    }
    
    LOG_DBG("Queue cleared");
}

bool mqtt_mgr_queue_empty(mqtt_mgr_ctx_t *ctx)
{
    return ctx->pending_count == 0;
}

bool mqtt_mgr_queue_full(mqtt_mgr_ctx_t *ctx)
{
    return ctx->pending_count >= MQTT_MGR_PENDING_QUEUE_SIZE;
}

/*===========================================================================*/
/*                          Notification                                      */
/*===========================================================================*/

void mqtt_mgr_notify(mqtt_mgr_ctx_t *ctx,
                     mqtt_mgr_notify_t type,
                     mqtt_mgr_err_t error,
                     const mqtt_mgr_msg_t *msg)
{
    if (ctx->config.notify_cb == NULL) {
        return;
    }
    
    mqtt_mgr_notification_t notif = {
        .type = type,
        .error = error
    };
    
    if (msg != NULL) {
        memcpy(&notif.msg, msg, sizeof(mqtt_mgr_msg_t));
    }
    
    ctx->config.notify_cb(&notif, ctx->config.user_data);
}

/*===========================================================================*/
/*                       MQTT Event Handler                                   */
/*===========================================================================*/

static void mqtt_evt_handler(struct mqtt_client *client,
                             const struct mqtt_evt *evt)
{
    mqtt_mgr_internal_evt_t internal_evt = {0};
    
    switch (evt->type) {
    case MQTT_EVT_CONNACK:
        if (evt->result == 0) {
            LOG_INF("MQTT CONNACK");
            internal_evt.event = MQTT_MGR_EVT_CONNECTED;
        } else {
            LOG_ERR("MQTT CONNACK failed: %d", evt->result);
            internal_evt.event = MQTT_MGR_EVT_ERROR;
            internal_evt.error_code = evt->result;
        }
        k_msgq_put(&g_mqtt_ctx.event_queue, &internal_evt, K_NO_WAIT);
        break;
        
    case MQTT_EVT_DISCONNECT:
        LOG_INF("MQTT DISCONNECT");
        internal_evt.event = MQTT_MGR_EVT_DISCONNECTED;
        k_msgq_put(&g_mqtt_ctx.event_queue, &internal_evt, K_NO_WAIT);
        break;
        
    case MQTT_EVT_PUBACK:
        LOG_DBG("MQTT PUBACK");
        internal_evt.event = MQTT_MGR_EVT_PUBLISH_DONE;
        k_msgq_put(&g_mqtt_ctx.event_queue, &internal_evt, K_NO_WAIT);
        break;
        
    case MQTT_EVT_PUBLISH:
        if (evt->result == 0) {
            /* Received message - handle if needed */
            LOG_DBG("MQTT message received");
        }
        break;
        
    default:
        LOG_DBG("MQTT event: %d", evt->type);
        break;
    }
}

/*===========================================================================*/
/*                        MQTT Operations                                     */
/*===========================================================================*/

static int broker_init(mqtt_mgr_ctx_t *ctx)
{
    struct sockaddr_in *broker = (struct sockaddr_in *)&ctx->broker_addr;
    
    broker->sin_family = AF_INET;
    broker->sin_port = htons(ctx->config.broker_port);
    
    int ret = zsock_inet_pton(AF_INET, ctx->config.broker_host, &broker->sin_addr);
    if (ret != 1) {
        LOG_ERR("Invalid broker address");
        return -EINVAL;
    }
    
    return 0;
}

static void client_init(mqtt_mgr_ctx_t *ctx)
{
    mqtt_client_init(&ctx->client);
    
    ctx->client.broker = &ctx->broker_addr;
    ctx->client.evt_cb = mqtt_evt_handler;
    ctx->client.client_id.utf8 = (uint8_t *)ctx->config.client_id;
    ctx->client.client_id.size = strlen(ctx->config.client_id);
    
    if (ctx->config.username != NULL) {
        ctx->client.user_name = &(struct mqtt_utf8_string){
            .utf8 = (uint8_t *)ctx->config.username,
            .size = strlen(ctx->config.username)
        };
    }
    
    if (ctx->config.password != NULL) {
        ctx->client.password = &(struct mqtt_utf8_string){
            .utf8 = (uint8_t *)ctx->config.password,
            .size = strlen(ctx->config.password)
        };
    }
    
    ctx->client.protocol_version = MQTT_VERSION_3_1_1;
    ctx->client.rx_buf = ctx->rx_buf;
    ctx->client.rx_buf_size = sizeof(ctx->rx_buf);
    ctx->client.tx_buf = ctx->tx_buf;
    ctx->client.tx_buf_size = sizeof(ctx->tx_buf);
    ctx->client.transport.type = MQTT_TRANSPORT_NON_SECURE;
}

int mqtt_mgr_do_connect(mqtt_mgr_ctx_t *ctx)
{
    client_init(ctx);
    
    int ret = mqtt_connect(&ctx->client);
    if (ret != 0) {
        LOG_ERR("mqtt_connect failed: %d", ret);
        return ret;
    }
    
    LOG_DBG("Connect initiated");
    return 0;
}

int mqtt_mgr_do_disconnect(mqtt_mgr_ctx_t *ctx)
{
    int ret = mqtt_disconnect(&ctx->client);
    if (ret != 0) {
        LOG_WRN("mqtt_disconnect failed: %d", ret);
    }
    return ret;
}

int mqtt_mgr_do_publish(mqtt_mgr_ctx_t *ctx, const mqtt_mgr_msg_t *msg)
{
    struct mqtt_publish_param param = {
        .message = {
            .topic = {
                .topic = {
                    .utf8 = (uint8_t *)msg->topic,
                    .size = strlen(msg->topic)
                },
                .qos = msg->qos
            },
            .payload = {
                .data = (uint8_t *)msg->payload,
                .len = msg->payload_len
            }
        },
        .message_id = sys_rand32_get() & 0xFFFF,
        .dup_flag = 0,
        .retain_flag = msg->retain ? 1 : 0
    };
    
    int ret = mqtt_publish(&ctx->client, &param);
    if (ret != 0) {
        LOG_ERR("mqtt_publish failed: %d", ret);
        return ret;
    }
    
    /* For QoS 0, consider it done immediately */
    if (msg->qos == 0) {
        mqtt_mgr_internal_evt_t evt = { .event = MQTT_MGR_EVT_PUBLISH_DONE };
        k_msgq_put(&ctx->event_queue, &evt, K_NO_WAIT);
    }
    
    LOG_DBG("Publish initiated: %s", msg->topic);
    return 0;
}

/*===========================================================================*/
/*                          Main Thread                                       */
/*===========================================================================*/

static void mqtt_mgr_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);
    
    mqtt_mgr_ctx_t *ctx = &g_mqtt_ctx;
    mqtt_mgr_internal_evt_t evt;
    struct zsock_pollfd fds[1];
    int timeout;
    
    LOG_INF("MQTT manager thread started");
    
    while (ctx->running) {
        /* Check for events first */
        if (k_msgq_get(&ctx->event_queue, &evt, K_NO_WAIT) == 0) {
            mqtt_mgr_fsm_process(ctx, &evt);
            continue;
        }
        
        /* If connected, poll the socket */
        if (ctx->state == MQTT_MGR_STATE_CONNECTED ||
            ctx->state == MQTT_MGR_STATE_PUBLISHING ||
            ctx->state == MQTT_MGR_STATE_CONNECTING) {
            
            fds[0].fd = ctx->client.transport.tcp.sock;
            fds[0].events = ZSOCK_POLLIN;
            
            timeout = 100;
            
            int ret = zsock_poll(fds, 1, timeout);
            if (ret > 0 && (fds[0].revents & ZSOCK_POLLIN)) {
                mqtt_input(&ctx->client);
            }
            
            mqtt_live(&ctx->client);
        } else {
            /* Not connected, just wait for events */
            k_sleep(K_MSEC(100));
        }
    }
    
    LOG_INF("MQTT manager thread stopped");
}

/*===========================================================================*/
/*                           Public API                                       */
/*===========================================================================*/

mqtt_mgr_err_t mqtt_mgr_init(const mqtt_mgr_config_t *config)
{
    if (config == NULL || config->broker_host == NULL || config->client_id == NULL) {
        return MQTT_MGR_ERR_PARAM;
    }
    
    mqtt_mgr_ctx_t *ctx = &g_mqtt_ctx;
    
    memset(ctx, 0, sizeof(mqtt_mgr_ctx_t));
    memcpy(&ctx->config, config, sizeof(mqtt_mgr_config_t));
    
    /* Initialize broker address */
    if (broker_init(ctx) != 0) {
        return MQTT_MGR_ERR_PARAM;
    }
    
    /* Initialize mutex */
    k_mutex_init(&ctx->mutex);
    
    /* Initialize event queue */
    k_msgq_init(&ctx->event_queue, evt_queue_buf,
                sizeof(mqtt_mgr_internal_evt_t),
                MQTT_MGR_EVENT_QUEUE_SIZE);
    
    /* Initialize timer */
    extern void timer_expiry(struct k_timer *);
    k_timer_init(&ctx->timeout_timer, timer_expiry, NULL);
    
    /* Initialize FSM */
    mqtt_mgr_fsm_init(ctx);
    
    /* Clear pending queue */
    mqtt_mgr_queue_clear(ctx);
    
    ctx->initialized = true;
    ctx->network_available = true;  /* Assume network available initially */
    
    LOG_INF("MQTT manager initialized");
    
    return MQTT_MGR_OK;
}

mqtt_mgr_err_t mqtt_mgr_start(void)
{
    mqtt_mgr_ctx_t *ctx = &g_mqtt_ctx;
    
    if (!ctx->initialized) {
        return MQTT_MGR_ERR_STATE;
    }
    
    if (ctx->running) {
        return MQTT_MGR_OK;
    }
    
    ctx->running = true;
    
    k_thread_create(&ctx->thread, mqtt_stack,
                    K_THREAD_STACK_SIZEOF(mqtt_stack),
                    mqtt_mgr_thread,
                    NULL, NULL, NULL,
                    MQTT_MGR_THREAD_PRIORITY, 0, K_NO_WAIT);
    
    k_thread_name_set(&ctx->thread, "mqtt_mgr");
    
    LOG_INF("MQTT manager started");
    
    return MQTT_MGR_OK;
}

mqtt_mgr_err_t mqtt_mgr_stop(bool clear_pending)
{
    mqtt_mgr_ctx_t *ctx = &g_mqtt_ctx;
    
    if (!ctx->running) {
        return MQTT_MGR_OK;
    }
    
    /* Send disconnect event */
    mqtt_mgr_internal_evt_t evt = { .event = MQTT_MGR_EVT_DISCONNECT_REQ };
    k_msgq_put(&ctx->event_queue, &evt, K_NO_WAIT);
    
    ctx->running = false;
    
    if (clear_pending) {
        mqtt_mgr_queue_clear(ctx);
        ctx->has_current_msg = false;
    }
    
    k_thread_join(&ctx->thread, K_SECONDS(5));
    
    LOG_INF("MQTT manager stopped");
    
    return MQTT_MGR_OK;
}

mqtt_mgr_err_t mqtt_mgr_publish(const char *topic,
                                 const uint8_t *payload,
                                 uint16_t len,
                                 uint8_t qos,
                                 bool retain)
{
    mqtt_mgr_ctx_t *ctx = &g_mqtt_ctx;
    
    if (!ctx->initialized || topic == NULL) {
        return MQTT_MGR_ERR_PARAM;
    }
    
    if (len > MQTT_MGR_MAX_PAYLOAD_LEN) {
        return MQTT_MGR_ERR_PARAM;
    }
    
    mqtt_mgr_internal_evt_t evt = {
        .event = MQTT_MGR_EVT_PUBLISH_REQ
    };
    
    /* Copy topic */
    size_t topic_len = strlen(topic);
    if (topic_len >= MQTT_MGR_MAX_TOPIC_LEN) {
        return MQTT_MGR_ERR_PARAM;
    }
    memcpy(evt.msg.topic, topic, topic_len + 1);
    
    /* Copy payload */
    if (payload != NULL && len > 0) {
        memcpy(evt.msg.payload, payload, len);
    }
    evt.msg.payload_len = len;
    evt.msg.qos = qos;
    evt.msg.retain = retain;
    
    if (k_msgq_put(&ctx->event_queue, &evt, K_MSEC(100)) != 0) {
        LOG_WRN("Event queue full");
        return MQTT_MGR_ERR_QUEUE_FULL;
    }
    
    LOG_DBG("Publish queued: %s", topic);
    
    return MQTT_MGR_OK;
}

mqtt_mgr_state_t mqtt_mgr_get_state(void)
{
    return g_mqtt_ctx.state;
}

bool mqtt_mgr_is_connected(void)
{
    mqtt_mgr_state_t state = g_mqtt_ctx.state;
    return state == MQTT_MGR_STATE_CONNECTED ||
           state == MQTT_MGR_STATE_PUBLISHING;
}

uint8_t mqtt_mgr_get_pending_count(void)
{
    return g_mqtt_ctx.pending_count + (g_mqtt_ctx.has_current_msg ? 1 : 0);
}

void mqtt_mgr_notify_network(bool available)
{
    mqtt_mgr_ctx_t *ctx = &g_mqtt_ctx;
    
    if (!ctx->initialized) {
        return;
    }
    
    mqtt_mgr_internal_evt_t evt = {
        .event = available ? MQTT_MGR_EVT_NET_AVAILABLE : MQTT_MGR_EVT_NET_LOST
    };
    
    k_msgq_put(&ctx->event_queue, &evt, K_NO_WAIT);
    
    LOG_INF("Network %s", available ? "available" : "lost");
}













































/* mqtt_manager.c - Production Ready, Static Memory Only */

#include <zephyr/kernel.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/mqtt.h>
#include <zephyr/posix/arpa/inet.h>
#include <zephyr/logging/log.h>
#include <zephyr/zbus/zbus.h>
#include <zephyr/random/random.h>
#include "network_manager.h"
#include "mqtt_manager.h"

LOG_MODULE_REGISTER(mqtt_mgr, LOG_LEVEL_INF);

/*===========================================================================*/
/* Configuration                                                             */
/*===========================================================================*/

#ifndef CONFIG_MQTT_BROKER_ADDRESS
#define CONFIG_MQTT_BROKER_ADDRESS  "44.232.241.40"
#endif

#ifndef CONFIG_MQTT_BROKER_PORT
#define CONFIG_MQTT_BROKER_PORT     1883
#endif

#ifndef CONFIG_MQTT_CLIENT_ID
#define CONFIG_MQTT_CLIENT_ID       "goodEgg_client"
#endif

#define MQTT_IDLE_TIMEOUT_SEC       30
#define MQTT_CONNECT_TIMEOUT_SEC    10
#define MQTT_RECONNECT_MIN_SEC      5
#define MQTT_RECONNECT_MAX_SEC      300

#define MQTT_RX_BUFFER_SIZE         512
#define MQTT_TX_BUFFER_SIZE         512

#define MQTT_MAX_TOPIC_LEN          128
#define MQTT_MAX_PAYLOAD_LEN        256
#define MQTT_MAX_PENDING_MSGS       8
#define MQTT_MAX_SUBSCRIPTIONS      4

#define MQTT_CMD_QUEUE_SIZE         8

/*===========================================================================*/
/* Types                                                                     */
/*===========================================================================*/

typedef enum {
    MQTT_CMD_NONE = 0,
    MQTT_CMD_PUBLISH,
    MQTT_CMD_NETWORK_ONLINE,
    MQTT_CMD_NETWORK_OFFLINE,
    MQTT_CMD_IDLE_TIMEOUT,
    MQTT_CMD_DISCONNECT,
    MQTT_CMD_SHUTDOWN,
} mqtt_cmd_t;

typedef enum {
    MQTT_STATE_IDLE = 0,
    MQTT_STATE_CONNECTING,
    MQTT_STATE_CONNECTED,
    MQTT_STATE_BACKOFF,
    MQTT_STATE_SHUTDOWN,
} mqtt_state_t;

/* Publish message structure - fixed size, no dynamic allocation */
struct mqtt_pending_msg {
    void *fifo_reserved;
    bool in_use;
    char topic[MQTT_MAX_TOPIC_LEN];
    uint8_t payload[MQTT_MAX_PAYLOAD_LEN];
    size_t payload_len;
    uint8_t qos;
    uint16_t msg_id;
    mqtt_publish_cb_t callback;
    void *user_data;
};

/* Subscription entry - fixed size */
struct mqtt_subscription {
    bool active;
    char topic[MQTT_MAX_TOPIC_LEN];
    uint8_t qos;
};

/* MQTT Manager state */
typedef struct {
    /* MQTT client */
    struct mqtt_client client;
    uint8_t rx_buffer[MQTT_RX_BUFFER_SIZE];
    uint8_t tx_buffer[MQTT_TX_BUFFER_SIZE];
    struct sockaddr_storage broker;
    
    /* State */
    mqtt_state_t state;
    bool network_online;
    
    /* Backoff */
    uint32_t backoff_sec;
    int64_t backoff_until;
    
    /* Activity tracking */
    int64_t last_activity_ms;
    
    /* Synchronization */
    struct k_mutex lock;
    struct k_sem shutdown_sem;
    
    /* Command queue */
    struct k_msgq cmd_queue;
    uint8_t cmd_queue_buffer[MQTT_CMD_QUEUE_SIZE * sizeof(mqtt_cmd_t)];
    
    /* Message pool and FIFO */
    struct mqtt_pending_msg msg_pool[MQTT_MAX_PENDING_MSGS];
    struct k_fifo publish_fifo;
    
    /* Subscriptions */
    struct mqtt_subscription subscriptions[MQTT_MAX_SUBSCRIPTIONS];
    
    /* Incoming message callback */
    mqtt_message_cb_t message_cb;
    void *message_cb_user_data;
    
    /* Statistics */
    struct {
        uint32_t messages_sent;
        uint32_t messages_failed;
        uint32_t connects;
        uint32_t disconnects;
    } stats;
    
} mqtt_manager_t;

static mqtt_manager_t mqtt;

/* Declare Network Manager event channel */
ZBUS_CHAN_DECLARE(network_event_chan);

/*===========================================================================*/
/* Forward Declarations                                                      */
/*===========================================================================*/

static void mqtt_send_cmd(mqtt_cmd_t cmd);

/*===========================================================================*/
/* State Helpers                                                             */
/*===========================================================================*/

static const char *mqtt_state_str(mqtt_state_t state)
{
    static const char * const names[] = {
        [MQTT_STATE_IDLE] = "IDLE",
        [MQTT_STATE_CONNECTING] = "CONNECTING",
        [MQTT_STATE_CONNECTED] = "CONNECTED",
        [MQTT_STATE_BACKOFF] = "BACKOFF",
        [MQTT_STATE_SHUTDOWN] = "SHUTDOWN",
    };
    return (state < ARRAY_SIZE(names)) ? names[state] : "UNKNOWN";
}

static void mqtt_set_state_locked(mqtt_state_t new_state)
{
    if (mqtt.state != new_state) {
        LOG_INF("MQTT: %s -> %s", 
                mqtt_state_str(mqtt.state), 
                mqtt_state_str(new_state));
        mqtt.state = new_state;
    }
}

static void mqtt_update_activity(void)
{
    mqtt.last_activity_ms = k_uptime_get();
}

/*===========================================================================*/
/* Message Pool Management (Static Allocation)                               */
/*===========================================================================*/

static struct mqtt_pending_msg *mqtt_msg_alloc(void)
{
    struct mqtt_pending_msg *msg = NULL;
    
    k_mutex_lock(&mqtt.lock, K_FOREVER);
    
    for (int i = 0; i < MQTT_MAX_PENDING_MSGS; i++) {
        if (!mqtt.msg_pool[i].in_use) {
            msg = &mqtt.msg_pool[i];
            memset(msg, 0, sizeof(*msg));
            msg->in_use = true;
            break;
        }
    }
    
    k_mutex_unlock(&mqtt.lock);
    
    return msg;
}

static void mqtt_msg_free(struct mqtt_pending_msg *msg)
{
    if (msg) {
        k_mutex_lock(&mqtt.lock, K_FOREVER);
        msg->in_use = false;
        k_mutex_unlock(&mqtt.lock);
    }
}

static bool mqtt_has_pending_messages(void)
{
    return !k_fifo_is_empty(&mqtt.publish_fifo);
}

static int mqtt_pending_count(void)
{
    int count = 0;
    
    k_mutex_lock(&mqtt.lock, K_FOREVER);
    for (int i = 0; i < MQTT_MAX_PENDING_MSGS; i++) {
        if (mqtt.msg_pool[i].in_use) {
            count++;
        }
    }
    k_mutex_unlock(&mqtt.lock);
    
    return count;
}

/*===========================================================================*/
/* Backoff Management                                                        */
/*===========================================================================*/

static void mqtt_reset_backoff(void)
{
    mqtt.backoff_sec = 0;
    mqtt.backoff_until = 0;
}

static void mqtt_increase_backoff(void)
{
    if (mqtt.backoff_sec == 0) {
        mqtt.backoff_sec = MQTT_RECONNECT_MIN_SEC;
    } else {
        mqtt.backoff_sec = MIN(mqtt.backoff_sec * 2, MQTT_RECONNECT_MAX_SEC);
    }
    
    /* Add jitter (±25%) */
    uint32_t jitter = (mqtt.backoff_sec * (sys_rand32_get() % 50)) / 100;
    int32_t offset = (int32_t)jitter - (int32_t)(mqtt.backoff_sec / 4);
    mqtt.backoff_until = k_uptime_get() + ((mqtt.backoff_sec + offset) * 1000);
    
    LOG_INF("MQTT: Backoff for %u seconds", mqtt.backoff_sec);
}

static bool mqtt_in_backoff(void)
{
    if (mqtt.backoff_until == 0) {
        return false;
    }
    return (k_uptime_get() < mqtt.backoff_until);
}

static int64_t mqtt_backoff_remaining_ms(void)
{
    if (mqtt.backoff_until == 0) {
        return 0;
    }
    int64_t remaining = mqtt.backoff_until - k_uptime_get();
    return MAX(remaining, 0);
}

/*===========================================================================*/
/* Subscription Management (Static)                                          */
/*===========================================================================*/

static int mqtt_store_subscription(const char *topic, uint8_t qos)
{
    k_mutex_lock(&mqtt.lock, K_FOREVER);
    
    /* Check if already exists */
    for (int i = 0; i < MQTT_MAX_SUBSCRIPTIONS; i++) {
        if (mqtt.subscriptions[i].active &&
            strcmp(mqtt.subscriptions[i].topic, topic) == 0) {
            mqtt.subscriptions[i].qos = qos;
            k_mutex_unlock(&mqtt.lock);
            return 0;
        }
    }
    
    /* Find empty slot */
    for (int i = 0; i < MQTT_MAX_SUBSCRIPTIONS; i++) {
        if (!mqtt.subscriptions[i].active) {
            mqtt.subscriptions[i].active = true;
            strncpy(mqtt.subscriptions[i].topic, topic, 
                    sizeof(mqtt.subscriptions[i].topic) - 1);
            mqtt.subscriptions[i].qos = qos;
            k_mutex_unlock(&mqtt.lock);
            return 0;
        }
    }
    
    k_mutex_unlock(&mqtt.lock);
    LOG_ERR("Subscription table full");
    return -ENOMEM;
}

static int mqtt_resubscribe_all(void)
{
    int err = 0;
    
    k_mutex_lock(&mqtt.lock, K_FOREVER);
    
    for (int i = 0; i < MQTT_MAX_SUBSCRIPTIONS; i++) {
        if (!mqtt.subscriptions[i].active) {
            continue;
        }
        
        struct mqtt_topic topic = {
            .topic.utf8 = (uint8_t *)mqtt.subscriptions[i].topic,
            .topic.size = strlen(mqtt.subscriptions[i].topic),
            .qos = mqtt.subscriptions[i].qos,
        };
        
        struct mqtt_subscription_list list = {
            .list = &topic,
            .list_count = 1,
            .message_id = sys_rand32_get() & 0xFFFF,
        };
        
        int ret = mqtt_subscribe(&mqtt.client, &list);
        if (ret) {
            LOG_ERR("Resubscribe to %s failed: %d", 
                    mqtt.subscriptions[i].topic, ret);
            err = ret;
        } else {
            LOG_INF("Resubscribed to %s", mqtt.subscriptions[i].topic);
        }
    }
    
    k_mutex_unlock(&mqtt.lock);
    return err;
}

/*===========================================================================*/
/* Command Queue                                                             */
/*===========================================================================*/

static void mqtt_send_cmd(mqtt_cmd_t cmd)
{
    if (k_msgq_put(&mqtt.cmd_queue, &cmd, K_NO_WAIT) != 0) {
        LOG_WRN("Command queue full, cmd=%d", cmd);
    }
}

static mqtt_cmd_t mqtt_wait_cmd(k_timeout_t timeout)
{
    mqtt_cmd_t cmd = MQTT_CMD_NONE;
    k_msgq_get(&mqtt.cmd_queue, &cmd, timeout);
    return cmd;
}

static void mqtt_flush_cmds(void)
{
    k_msgq_purge(&mqtt.cmd_queue);
}

/*===========================================================================*/
/* Network Event Listener                                                    */
/*===========================================================================*/

static void network_event_listener(const struct zbus_channel *chan)
{
    network_event_msg_t msg;
    
    if (zbus_chan_read(chan, &msg, K_NO_WAIT) != 0) {
        return;
    }
    
    switch (msg.event) {
    case NETWORK_EVENT_ONLINE:
        LOG_INF("MQTT: Network ONLINE");
        k_mutex_lock(&mqtt.lock, K_FOREVER);
        mqtt.network_online = true;
        k_mutex_unlock(&mqtt.lock);
        mqtt_send_cmd(MQTT_CMD_NETWORK_ONLINE);
        break;
        
    case NETWORK_EVENT_OFFLINE:
        LOG_WRN("MQTT: Network OFFLINE");
        k_mutex_lock(&mqtt.lock, K_FOREVER);
        mqtt.network_online = false;
        k_mutex_unlock(&mqtt.lock);
        mqtt_send_cmd(MQTT_CMD_NETWORK_OFFLINE);
        break;
        
    default:
        break;
    }
}

ZBUS_LISTENER_DEFINE(mqtt_network_listener, network_event_listener);
ZBUS_CHAN_ADD_OBS(network_event_chan, mqtt_network_listener, 0);

/*===========================================================================*/
/* Idle Timer                                                                */
/*===========================================================================*/

static void mqtt_idle_timer_handler(struct k_timer *timer)
{
    ARG_UNUSED(timer);
    mqtt_send_cmd(MQTT_CMD_IDLE_TIMEOUT);
}

K_TIMER_DEFINE(mqtt_idle_timer, mqtt_idle_timer_handler, NULL);

static void mqtt_start_idle_timer(void){

    mqtt_update_activity();
    k_timer_start(&mqtt_idle_timer, 
                  K_SECONDS(MQTT_IDLE_TIMEOUT_SEC),
                  K_NO_WAIT);
}

static void mqtt_stop_idle_timer(void){

    k_timer_stop(&mqtt_idle_timer);
}

/*===========================================================================*/
/* MQTT Event Handler                                                        */
/*===========================================================================*/

static void mqtt_evt_handler(struct mqtt_client *client, const struct mqtt_evt *evt){

    switch (evt->type) {
    case MQTT_EVT_CONNACK:
        if (evt->result == 0) {
            LOG_INF("MQTT: Connected to broker");
            k_mutex_lock(&mqtt.lock, K_FOREVER);
            mqtt_set_state_locked(MQTT_STATE_CONNECTED);
            mqtt_reset_backoff();
            mqtt.stats.connects++;
            k_mutex_unlock(&mqtt.lock);
            mqtt_start_idle_timer();
            mqtt_resubscribe_all();
        } else {
            LOG_ERR("MQTT: CONNACK error: %d", evt->result);
            k_mutex_lock(&mqtt.lock, K_FOREVER);
            mqtt_set_state_locked(MQTT_STATE_IDLE);
            k_mutex_unlock(&mqtt.lock);
        }
        break;

    case MQTT_EVT_DISCONNECT:
        LOG_WRN("MQTT: Disconnected (result=%d)", evt->result);
        k_mutex_lock(&mqtt.lock, K_FOREVER);
        mqtt_set_state_locked(MQTT_STATE_IDLE);
        mqtt.stats.disconnects++;
        k_mutex_unlock(&mqtt.lock);
        mqtt_stop_idle_timer();
        break;

    case MQTT_EVT_PUBACK:
        LOG_DBG("MQTT: PUBACK id=%u", evt->param.puback.message_id);
        mqtt_update_activity();
        break;

    case MQTT_EVT_PUBLISH:
        {
            const struct mqtt_publish_param *pub = &evt->param.publish;
            uint8_t payload[256];
            size_t len = MIN(pub->message.payload.len, sizeof(payload) - 1);
            
            mqtt_read_publish_payload(client, payload, len);
            payload[len] = '\0';
            
            LOG_INF("MQTT RX [%.*s]: %zu bytes",
                    (int)pub->message.topic.topic.size,
                    pub->message.topic.topic.utf8,
                    len);
            
            if (mqtt.message_cb) {
                mqtt.message_cb(
                    (const char *)pub->message.topic.topic.utf8,
                    pub->message.topic.topic.size,
                    payload, len,
                    mqtt.message_cb_user_data);
            }
            
            mqtt_update_activity();
        }
        break;

    case MQTT_EVT_SUBACK:
        LOG_INF("MQTT: SUBACK id=%u", evt->param.suback.message_id);
        mqtt_update_activity();
        break;

    case MQTT_EVT_PINGRESP:
        LOG_DBG("MQTT: PINGRESP");
        mqtt_update_activity();
        break;

    default:
        LOG_DBG("MQTT: Event %d", evt->type);
        break;
    }
}

/*===========================================================================*/
/* Connection Management                                                     */
/*===========================================================================*/

static int mqtt_setup_client(void)
{
    struct sockaddr_in *broker4 = (struct sockaddr_in *)&mqtt.broker;

    if (zsock_inet_pton(AF_INET, CONFIG_MQTT_BROKER_ADDRESS, 
                        &broker4->sin_addr) != 1) {
        LOG_ERR("Invalid broker address: %s", CONFIG_MQTT_BROKER_ADDRESS);
        return -EINVAL;
    }
    broker4->sin_family = AF_INET;
    broker4->sin_port = htons(CONFIG_MQTT_BROKER_PORT);

    mqtt_client_init(&mqtt.client);

    mqtt.client.broker = &mqtt.broker;
    mqtt.client.evt_cb = mqtt_evt_handler;
    
    mqtt.client.client_id.utf8 = (uint8_t *)CONFIG_MQTT_CLIENT_ID;
    mqtt.client.client_id.size = strlen(CONFIG_MQTT_CLIENT_ID);
    
    mqtt.client.password = NULL;
    mqtt.client.user_name = NULL;
    
    mqtt.client.protocol_version = MQTT_VERSION_3_1_1;
    mqtt.client.transport.type = MQTT_TRANSPORT_NON_SECURE;

    mqtt.client.rx_buf = mqtt.rx_buffer;
    mqtt.client.rx_buf_size = sizeof(mqtt.rx_buffer);
    mqtt.client.tx_buf = mqtt.tx_buffer;
    mqtt.client.tx_buf_size = sizeof(mqtt.tx_buffer);

    mqtt.client.keepalive = 60;

    return 0;
}

static int mqtt_do_connect(void){

    int err;
    LOG_INF("MQTT: Connecting to %s:%d...", 
            CONFIG_MQTT_BROKER_ADDRESS, CONFIG_MQTT_BROKER_PORT);
    
    /* Acquire network */
    err = network_manager_acquire(NETWORK_CLIENT_MQTT);
    if (err < 0) {
        LOG_ERR("Failed to acquire network: %d", err);
        return err;
    }

    if(!network_manager_is_online()) {

        LOG_WRN("Network not online");
        network_manager_release(NETWORK_CLIENT_MQTT);
        return -ENETUNREACH;
    }

    k_mutex_lock(&mqtt.lock, K_FOREVER);
    mqtt_set_state_locked(MQTT_STATE_CONNECTING);
    k_mutex_unlock(&mqtt.lock);

    err = mqtt_setup_client();
    if (err) {
        LOG_ERR("Client setup failed: %d", err);
        goto fail;
    }

    err = mqtt_connect(&mqtt.client);
    if (err) {
        LOG_ERR("mqtt_connect failed: %d", err);
        goto fail;
    }

    /* Wait for CONNACK */
    struct zsock_pollfd fds = {
        .fd = mqtt.client.transport.tcp.sock,
        .events = ZSOCK_POLLIN,
    };

    for (int i = 0; i < MQTT_CONNECT_TIMEOUT_SEC; i++) {
        fds.revents = 0;
        err = zsock_poll(&fds, 1, 1000);
        
        if(err > 0 && (fds.revents & ZSOCK_POLLIN)) {

            mqtt_input(&mqtt.client);
            k_mutex_lock(&mqtt.lock, K_FOREVER);
            mqtt_state_t state = mqtt.state;
            k_mutex_unlock(&mqtt.lock);
            if(state == MQTT_STATE_CONNECTED) {
                return 0;
            }
        }
        if (fds.revents & (ZSOCK_POLLERR | ZSOCK_POLLHUP)) {
            LOG_ERR("Socket error during connect");
            err = -EIO;
            goto fail;
        }
    }

    LOG_ERR("Connection timeout");
    err = -ETIMEDOUT;

fail:
    mqtt_disconnect(&mqtt.client, NULL);
    network_manager_release(NETWORK_CLIENT_MQTT);
    
    k_mutex_lock(&mqtt.lock, K_FOREVER);
    mqtt_set_state_locked(MQTT_STATE_IDLE);
    k_mutex_unlock(&mqtt.lock);
    
    return err;
}

static void mqtt_do_disconnect(void)
{
    k_mutex_lock(&mqtt.lock, K_FOREVER);
    if (mqtt.state != MQTT_STATE_CONNECTED && 
        mqtt.state != MQTT_STATE_CONNECTING) {
        k_mutex_unlock(&mqtt.lock);
        return;
    }
    k_mutex_unlock(&mqtt.lock);

    LOG_INF("MQTT: Disconnecting...");
    
    mqtt_stop_idle_timer();
    mqtt_disconnect(&mqtt.client, NULL);
    network_manager_release(NETWORK_CLIENT_MQTT);
    
    k_mutex_lock(&mqtt.lock, K_FOREVER);
    mqtt_set_state_locked(MQTT_STATE_IDLE);
    k_mutex_unlock(&mqtt.lock);
}

/*===========================================================================*/
/* Publish Processing                                                        */
/*===========================================================================*/

static void mqtt_complete_publish(struct mqtt_pending_msg *msg, int result)
{
    /* Call user callback with result */
    if (msg->callback) {
        mqtt_publish_result_t pub_result = {
            .status = (result == 0) ? MQTT_PUBLISH_OK : MQTT_PUBLISH_FAILED,
            .error_code = result,
            .msg_id = msg->msg_id,
        };
        msg->callback(&pub_result, msg->user_data);
    }
    
    /* Update statistics */
    if (result == 0) {
        mqtt.stats.messages_sent++;
    } else {
        mqtt.stats.messages_failed++;
    }
    
    /* Free message back to pool */
    mqtt_msg_free(msg);
}

static void mqtt_process_publish_queue(void)
{
    struct mqtt_pending_msg *msg;
    
    while ((msg = k_fifo_get(&mqtt.publish_fifo, K_NO_WAIT)) != NULL) {
        
        struct mqtt_publish_param param = {
            .message.topic.qos = msg->qos,
            .message.topic.topic.utf8 = (uint8_t *)msg->topic,
            .message.topic.topic.size = strlen(msg->topic),
            .message.payload.data = msg->payload,
            .message.payload.len = msg->payload_len,
            .message_id = msg->msg_id,
            .dup_flag = 0,
            .retain_flag = 0,
        };

        int err = mqtt_publish(&mqtt.client, &param);
        
        if (err == 0) {
            LOG_INF("Published to %s (%zu bytes, id=%u)", 
                    msg->topic, msg->payload_len, msg->msg_id);
            mqtt_update_activity();
        } else {
            LOG_ERR("Publish failed: %d", err);
        }
        
        /* Complete the publish operation (success or failure) */
        mqtt_complete_publish(msg, err);
        
        /* If publish failed, connection might be bad */
        if (err != 0) {
            break;
        }
    }
}

static void mqtt_fail_all_pending(int error_code)
{
    struct mqtt_pending_msg *msg;
    
    while ((msg = k_fifo_get(&mqtt.publish_fifo, K_NO_WAIT)) != NULL) {
        mqtt_complete_publish(msg, error_code);
    }
}

/*===========================================================================*/
/* MQTT Thread                                                               */
/*===========================================================================*/

static void mqtt_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);
    
    int err;
    mqtt_cmd_t cmd;
    
    LOG_INF("MQTT Manager thread started");
    
    while (mqtt.state != MQTT_STATE_SHUTDOWN) {
        
        k_mutex_lock(&mqtt.lock, K_FOREVER);
        mqtt_state_t current_state = mqtt.state;
        bool network_online = mqtt.network_online;
        k_mutex_unlock(&mqtt.lock);
        
        switch (current_state) {
        
        /*===============================================================*/
        /* IDLE: Sleep until work arrives                                */
        /*===============================================================*/
        case MQTT_STATE_IDLE:
        {
            /* Wait indefinitely if no pending messages */
            k_timeout_t timeout = mqtt_has_pending_messages() ? 
                                  K_SECONDS(1) : K_FOREVER;
            
            cmd = mqtt_wait_cmd(timeout);
            
            switch (cmd) {
            case MQTT_CMD_PUBLISH:
            case MQTT_CMD_NETWORK_ONLINE:
                /* Connect if we have work and network is ready */
                if (mqtt_has_pending_messages() && 
                    network_online && 
                    !mqtt_in_backoff()) {
                    
                    err = mqtt_do_connect();
                    if (err) {
                        mqtt_increase_backoff();
                        k_mutex_lock(&mqtt.lock, K_FOREVER);
                        mqtt_set_state_locked(MQTT_STATE_BACKOFF);
                        k_mutex_unlock(&mqtt.lock);
                    }
                }
                break;
                
            case MQTT_CMD_NETWORK_OFFLINE:
                /* Fail all pending messages - network is gone */
                mqtt_fail_all_pending(-ENETUNREACH);
                break;
                
            case MQTT_CMD_SHUTDOWN:
                mqtt_fail_all_pending(-ECANCELED);
                k_mutex_lock(&mqtt.lock, K_FOREVER);
                mqtt_set_state_locked(MQTT_STATE_SHUTDOWN);
                k_mutex_unlock(&mqtt.lock);
                break;
                
            default:
                break;
            }
        }
        break;
        
        /*===============================================================*/
        /* BACKOFF: Wait before retry                                    */
        /*===============================================================*/
        case MQTT_STATE_BACKOFF:
        {
            int64_t remaining = mqtt_backoff_remaining_ms();
            
            if (remaining <= 0) {
                k_mutex_lock(&mqtt.lock, K_FOREVER);
                mqtt_set_state_locked(MQTT_STATE_IDLE);
                k_mutex_unlock(&mqtt.lock);
                break;
            }
            
            cmd = mqtt_wait_cmd(K_MSEC(MIN(remaining, 5000)));
            
            switch (cmd) {
            case MQTT_CMD_NETWORK_OFFLINE:
                mqtt_reset_backoff();
                mqtt_fail_all_pending(-ENETUNREACH);
                k_mutex_lock(&mqtt.lock, K_FOREVER);
                mqtt_set_state_locked(MQTT_STATE_IDLE);
                k_mutex_unlock(&mqtt.lock);
                break;
                
            case MQTT_CMD_SHUTDOWN:
                mqtt_fail_all_pending(-ECANCELED);
                k_mutex_lock(&mqtt.lock, K_FOREVER);
                mqtt_set_state_locked(MQTT_STATE_SHUTDOWN);
                k_mutex_unlock(&mqtt.lock);
                break;
                
            default:
                /* Stay in backoff, accumulate publish requests */
                break;
            }
        }
        break;
        
        /*===============================================================*/
        /* CONNECTED: Process MQTT I/O                                   */
        /*===============================================================*/
        case MQTT_STATE_CONNECTED:
        {
            struct zsock_pollfd fds = {
                .fd = mqtt.client.transport.tcp.sock,
                .events = ZSOCK_POLLIN,
            };
            
            int timeout_ms = MIN(mqtt_keepalive_time_left(&mqtt.client), 1000);
            
            fds.revents = 0;
            err = zsock_poll(&fds, 1, timeout_ms);
            
            /* Check for commands (non-blocking) */
            cmd = mqtt_wait_cmd(K_NO_WAIT);
            
            switch (cmd) {
            case MQTT_CMD_PUBLISH:
                mqtt_process_publish_queue();
                break;
                
            case MQTT_CMD_NETWORK_OFFLINE:
                LOG_WRN("Network offline, disconnecting");
                mqtt_do_disconnect();
                mqtt_fail_all_pending(-ENETUNREACH);
                continue;
                
            case MQTT_CMD_IDLE_TIMEOUT:
                if (!mqtt_has_pending_messages()) {
                    LOG_INF("Idle timeout, disconnecting");
                    mqtt_do_disconnect();
                    continue;
                }
                mqtt_start_idle_timer();
                break;
                
            case MQTT_CMD_DISCONNECT:
                mqtt_do_disconnect();
                continue;
                
            case MQTT_CMD_SHUTDOWN:
                mqtt_do_disconnect();
                mqtt_fail_all_pending(-ECANCELED);
                k_mutex_lock(&mqtt.lock, K_FOREVER);
                mqtt_set_state_locked(MQTT_STATE_SHUTDOWN);
                k_mutex_unlock(&mqtt.lock);
                continue;
                
            default:
                break;
            }
            
            /* Handle socket data */
            if (err > 0 && (fds.revents & ZSOCK_POLLIN)) {
                err = mqtt_input(&mqtt.client);
                if (err) {
                    LOG_ERR("mqtt_input error: %d", err);
                    mqtt_do_disconnect();
                    mqtt_increase_backoff();
                    k_mutex_lock(&mqtt.lock, K_FOREVER);
                    mqtt_set_state_locked(MQTT_STATE_BACKOFF);
                    k_mutex_unlock(&mqtt.lock);
                    continue;
                }
            }
            
            /* Handle socket errors */
            if (fds.revents & (ZSOCK_POLLERR | ZSOCK_POLLHUP | ZSOCK_POLLNVAL)) {
                LOG_ERR("Socket error: 0x%x", fds.revents);
                mqtt_do_disconnect();
                mqtt_increase_backoff();
                k_mutex_lock(&mqtt.lock, K_FOREVER);
                mqtt_set_state_locked(MQTT_STATE_BACKOFF);
                k_mutex_unlock(&mqtt.lock);
                continue;
            }
            
            /* Send keepalive */
            err = mqtt_live(&mqtt.client);
            if (err && err != -EAGAIN) {
                LOG_ERR("mqtt_live error: %d", err);
                mqtt_do_disconnect();
                mqtt_increase_backoff();
                k_mutex_lock(&mqtt.lock, K_FOREVER);
                mqtt_set_state_locked(MQTT_STATE_BACKOFF);
                k_mutex_unlock(&mqtt.lock);
            }
        }
        break;
            
        default:
            k_sleep(K_MSEC(100));
            break;
        }
    }
    
    LOG_INF("MQTT Manager thread exiting");
    k_sem_give(&mqtt.shutdown_sem);
}

K_THREAD_DEFINE(mqtt_tid, 4096, mqtt_thread, NULL, NULL, NULL, 7, 0, 0);

/*===========================================================================*/
/* Public API                                                                */
/*===========================================================================*/

int mqtt_manager_init(void) {

    LOG_INF("Initializing MQTT Manager");
    memset(&mqtt, 0, sizeof(mqtt));
    k_mutex_init(&mqtt.lock);
    k_sem_init(&mqtt.shutdown_sem, 0, 1);
    k_fifo_init(&mqtt.publish_fifo);
    k_msgq_init(&mqtt.cmd_queue, mqtt.cmd_queue_buffer,
                sizeof(mqtt_cmd_t), MQTT_CMD_QUEUE_SIZE);
    mqtt.state = MQTT_STATE_IDLE;
    mqtt.network_online = network_manager_is_online();
    return 0;
}

int mqtt_manager_shutdown(void){

    LOG_INF("Shutting down MQTT Manager");
    mqtt_send_cmd(MQTT_CMD_SHUTDOWN);
    if(k_sem_take(&mqtt.shutdown_sem, K_SECONDS(10)) != 0) {
        LOG_ERR("Shutdown timeout");
        return -ETIMEDOUT;
    }
    return 0;
}

bool mqtt_manager_is_connected(void){

    k_mutex_lock(&mqtt.lock, K_FOREVER);
    bool connected = (mqtt.state == MQTT_STATE_CONNECTED);
    k_mutex_unlock(&mqtt.lock);
    return connected;
}

int mqtt_manager_publish(const char *topic, 
                          const void *payload, 
                          size_t len, 
                          uint8_t qos,
                          mqtt_publish_cb_t callback,
                          void *user_data)
{

    if(len > MQTT_MAX_PAYLOAD_LEN) {
        LOG_ERR("Payload too large: %zu (max %d)", len, MQTT_MAX_PAYLOAD_LEN);
        return -EMSGSIZE;
    }

    /* Allocate from static pool */
    struct mqtt_pending_msg *msg = mqtt_msg_alloc();
    if(!msg) {
        LOG_WRN("Message pool exhausted (%d pending)", mqtt_pending_count());
        return -ENOMEM;
    }
    
    /* Fill message */
    strncpy(msg->topic, topic, sizeof(msg->topic) - 1);
    if (payload && len > 0) {
        memcpy(msg->payload, payload, len);
        msg->payload_len = len;
    }
    msg->qos = qos;
    msg->msg_id = sys_rand32_get() & 0xFFFF;
    msg->callback = callback;
    msg->user_data = user_data;
    
    /* Queue message */
    k_fifo_put(&mqtt.publish_fifo, msg);
    LOG_DBG("Queued publish to %s (%zu bytes, id=%u)", topic, len, msg->msg_id);
    /* Wake up MQTT thread */
    mqtt_send_cmd(MQTT_CMD_PUBLISH);
    return 0;
}

int mqtt_manager_subscribe(const char *topic, uint8_t qos){

    int err = mqtt_store_subscription(topic, qos);
    if(err) {
        return err;
    }
    LOG_INF("Subscription stored: %s (QoS %d)", topic, qos);
    /* If already connected, subscribe immediately */
    if(mqtt_manager_is_connected()) {

        struct mqtt_topic sub_topic = {
            .topic.utf8 = (uint8_t *)topic,
            .topic.size = strlen(topic),
            .qos = qos,
        };
        struct mqtt_subscription_list list = {
            .list = &sub_topic,
            .list_count = 1,
            .message_id = sys_rand32_get() & 0xFFFF,
        };
        err = mqtt_subscribe(&mqtt.client, &list);
        if (err) {
            LOG_ERR("Subscribe failed: %d (will retry on reconnect)", err);
        }
    }
    return 0;
}

int mqtt_manager_set_message_callback(mqtt_message_cb_t cb, void *user_data){

    k_mutex_lock(&mqtt.lock, K_FOREVER);
    mqtt.message_cb = cb;
    mqtt.message_cb_user_data = user_data;
    k_mutex_unlock(&mqtt.lock);
    return 0;
}

void mqtt_manager_get_stats(mqtt_stats_t *stats){

    k_mutex_lock(&mqtt.lock, K_FOREVER);
    stats->messages_sent = mqtt.stats.messages_sent;
    stats->messages_failed = mqtt.stats.messages_failed;
    stats->connects = mqtt.stats.connects;
    stats->disconnects = mqtt.stats.disconnects;
    stats->pending_messages = mqtt_pending_count();
    k_mutex_unlock(&mqtt.lock);
}

/*===========================================================================*/
/* System Initialization                                                     */
/*===========================================================================*/

static int mqtt_manager_sys_init(void){
    return mqtt_manager_init();
}

SYS_INIT(mqtt_manager_sys_init, APPLICATION, 99);


























// #include <zephyr/kernel.h>
// #include <zephyr/net/socket.h>
// #include <zephyr/net/net_event.h>
// #include <zephyr/net/net_if.h>
// #include <zephyr/net/net_mgmt.h>
// #include <zephyr/posix/arpa/inet.h> /* For inet_pton */
// #include <zephyr/posix/unistd.h>
// #include <zephyr/net/net_ip.h>
// #include <zephyr/net/mqtt.h>
// #include <zephyr/posix/sys/eventfd.h>
//
// #define MQTT_BROKER_ADDR    "44.232.241.40" //"broker.emqx.io"
// #define MQTT_BROKER_PORT    1883
// #define MQTT_CLIENT_ID      "goodEgg_client"
// //#define MQTT_PUBLISH_TOPIC  "goodEgg/data"
//
// /* Buffers */
// static uint8_t rx_buffer[256];
// static uint8_t tx_buffer[256];
//
// /* MQTT client context */
// static struct mqtt_client client;
//
// static struct sockaddr_storage broker;
//
//
// #define FDS_MQTT    0
// #define FDS_EVENT   1
// #define FDS_COUNT   2
//
// static bool mqtt_connected;
//
// /* Event FD to wake up poll */
// static int publish_event_fd;
//
// struct publish_msg {
//     char topic[64];
//     uint8_t payload[128];
//     size_t payload_len;
//     uint8_t qos;
//     uint16_t msg_id;
// };
//
// /* Message queue for publishing */
// K_MSGQ_DEFINE(publish_queue, sizeof(struct publish_msg), 10, 4);
//
// /* MQTT Event Handler */
// static void mqtt_evt_handler(struct mqtt_client *client, const struct mqtt_evt *evt)
// {
//     switch (evt->type) {
//     case MQTT_EVT_CONNACK:
//         if (evt->result == 0) {
//             printk("MQTT: Connected!\n");
//             mqtt_connected = true;
//         } else {
//             printk("MQTT: Connection failed: %d\n", evt->result);
//         }
//         break;
//
//     case MQTT_EVT_DISCONNECT:
//         printk("MQTT: Disconnected: %d\n", evt->result);
//         mqtt_connected = false;
//         break;
//
//     case MQTT_EVT_PUBACK:
//         if (evt->result == 0) {
//             printk("MQTT: PUBACK packet id: %u\n", evt->param.puback.message_id);
//         }
//         break;
//
//     case MQTT_EVT_PUBLISH:
//         /* Handle incoming messages */
//         {
//             const struct mqtt_publish_param *pub = &evt->param.publish;
//             printk("MQTT: Received on topic %s\n", pub->message.topic.topic.utf8);
//
//             /* Read payload */
//             uint8_t payload[128];
//             size_t len = MIN(pub->message.payload.len, sizeof(payload));
//             mqtt_read_publish_payload(client, payload, len);
//         }
//         break;
//
//     case MQTT_EVT_SUBACK:
//         printk("MQTT: Subscribed, packet id: %u\n", evt->param.suback.message_id);
//         break;
//
//     default:
//         printk("MQTT: Unhandled event: %d\n", evt->type);
//         break;
//     }
// }
// /* Broker address setup */
// static int broker_init(void)
// {
//     struct sockaddr_in *broker4 = (struct sockaddr_in *)&broker;
//     // struct zsock_addrinfo *result;
//     // struct zsock_addrinfo hints = {
//     //     .ai_family = AF_INET,
//     //     .ai_socktype = SOCK_STREAM,
//     // };
//     //
//     // int err = zsock_getaddrinfo(MQTT_BROKER_ADDR, NULL, &hints, &result);
//     // if (err) {
//     //     printk("getaddrinfo failed: %d\n", err);
//     //     return -ENOENT;
//     // }
//
//     zsock_inet_pton(AF_INET, MQTT_BROKER_ADDR, &broker4->sin_addr);
//     broker4->sin_family = AF_INET;
//     broker4->sin_port = htons(MQTT_BROKER_PORT);
//     //broker4->sin_addr = ((struct sockaddr_in *)result->ai_addr)->sin_addr;
//
//     //zsock_freeaddrinfo(result);
//     return 0;
// }
//
// /* Initialize MQTT client */
// static int mqtt_init(void){
//
//     int err;
//
//     err = broker_init();
//     if (err) {
//         return err;
//     }
//
//     mqtt_client_init(&client);
//
//     /* MQTT client configuration */
//     client.broker = &broker;
//     client.evt_cb = mqtt_evt_handler;
//
//     client.client_id.utf8 = (uint8_t *)MQTT_CLIENT_ID;
//     client.client_id.size = strlen(MQTT_CLIENT_ID);
//
//     client.password = NULL;
//     client.user_name = NULL;
//
//     client.protocol_version = MQTT_VERSION_3_1_1;
//     client.transport.type = MQTT_TRANSPORT_NON_SECURE;
//
//     /* Buffers */
//     client.rx_buf = rx_buffer;
//     client.rx_buf_size = sizeof(rx_buffer);
//     client.tx_buf = tx_buffer;
//     client.tx_buf_size = sizeof(tx_buffer);
//
//     return 0;
// }
//
//
// /* Initialize event fd */
// static int init_event_fd(void){
//
//     publish_event_fd = eventfd(0, EFD_NONBLOCK);
//     if (publish_event_fd < 0) {
//         printk("Failed to create eventfd: %d\n", errno);
//         return -errno;
//     }
//     return 0;
// }
//
// /* Signal the MQTT thread that new data is available */
// static void signal_publish_ready(void){
//
//     eventfd_t value = 1;
//     eventfd_write(publish_event_fd, value);
// }
//
// /* Clear the event after processing */
// static void clear_publish_event(void){
//
//     eventfd_t value;
//     eventfd_read(publish_event_fd, &value);
// }
//
// bool mqtt_is_connected() {
//
//   return mqtt_connected;
// }
//
// /* Public API: Queue a message for publishing (called from any thread) */
// int mqtt_publish_async(const char *topic, const uint8_t *data, size_t len, uint8_t qos){
//
//     struct publish_msg msg = {0};
//     int err;
//
//     if (len > sizeof(msg.payload)) {
//         return -ENOMEM;
//     }
//
//     strncpy(msg.topic, topic, sizeof(msg.topic) - 1);
//     memcpy(msg.payload, data, len);
//     msg.payload_len = len;
//     msg.qos = qos;
//     msg.msg_id = 23;//sys_rand32_get() & 0xFFFF;
//
//     err = k_msgq_put(&publish_queue, &msg, K_NO_WAIT);
//     if (err) {
//         printk("Publish queue full!\n");
//         return err;
//     }
//
//     /* Wake up the MQTT thread immediately */
//     signal_publish_ready();
//     return 0;
// }
//
// /* Process all pending publish messages */
// static void process_publish_queue(void){
//
//     struct publish_msg msg;
//     int err;
//
//     while (k_msgq_get(&publish_queue, &msg, K_NO_WAIT) == 0) {
//         struct mqtt_publish_param param = {
//             .message.topic.qos = msg.qos,
//             .message.topic.topic.utf8 = (uint8_t *)msg.topic,
//             .message.topic.topic.size = strlen(msg.topic),
//             .message.payload.data = msg.payload,
//             .message.payload.len = msg.payload_len,
//             .message_id = msg.msg_id,
//             .dup_flag = 0,
//             .retain_flag = 0,
//         };
//
//         err = mqtt_publish(&client, &param);
//         if (err) {
//             printk("Failed to publish: %d\n", err);
//             /* Optionally re-queue the message */
//         } else {
//             printk("Published to %s (msg_id: %u)\n", msg.topic, msg.msg_id);
//         }
//     }
// }
//
// /* MQTT processing thread */
// static void mqtt_thread(void *p1, void *p2, void *p3){
//
//     int err;
//     struct zsock_pollfd fds[FDS_COUNT];
//
//     /* Initialize event fd once */
//     err = init_event_fd();
//     if (err) {
//         printk("Failed to init eventfd\n");
//         return;
//     }
//
//     k_sleep(K_SECONDS(10));
//     while (1) {
//         printk("MQTT: Setting up connection...\n");
//
//         err = mqtt_init();
//         if (err) {
//             printk("MQTT setup failed: %d\n", err);
//             k_sleep(K_SECONDS(5));
//             continue;
//         }
//
//         err = mqtt_connect(&client);
//         if (err) {
//             printk("MQTT connect failed: %d\n", err);
//             k_sleep(K_SECONDS(5));
//             continue;
//         }
//
//         /* Setup poll for both MQTT socket and event fd */
//         fds[FDS_MQTT].fd = client.transport.tcp.sock;
//         fds[FDS_MQTT].events = ZSOCK_POLLIN;
//
//         fds[FDS_EVENT].fd = publish_event_fd;
//         fds[FDS_EVENT].events = ZSOCK_POLLIN;
//
//         printk("MQTT: Waiting for CONNACK...\n");
//
//         /* Wait for CONNACK */
//         int timeout_count = 0;
//         while (!mqtt_connected && timeout_count < 10) {
//
//             fds[FDS_MQTT].revents = 0;
//             err = zsock_poll(&fds[FDS_MQTT], 1, 1000);
//             if (err > 0 && (fds[FDS_MQTT].revents & ZSOCK_POLLIN)) {
//                 mqtt_input(&client);
//             } else if (err == 0) {
//                 timeout_count++;
//             } else if (err < 0) {
//                 break;
//             }
//         }
//
//         if (!mqtt_connected) {
//             printk("MQTT: Connection timeout\n");
//             mqtt_disconnect(&client, NULL);
//             k_sleep(K_SECONDS(5));
//             continue;
//         }
//
//         printk("MQTT: Entering main loop\n");
//
//         /* Main processing loop */
//         while (mqtt_connected) {
//
//             int timeout_ms = mqtt_keepalive_time_left(&client);
//
//             /* Reset revents */
//             fds[FDS_MQTT].revents = 0;
//             fds[FDS_EVENT].revents = 0;
//
//             /* Poll both socket and eventfd - blocks until either has data or timeout */
//             err = zsock_poll(fds, FDS_COUNT, timeout_ms);
//
//             if (err < 0) {
//                 printk("Poll error: %d\n", errno);
//                 break;
//             }
//
//             /* Handle MQTT socket - incoming data from broker */
//             if (fds[FDS_MQTT].revents & ZSOCK_POLLIN) {
//                 err = mqtt_input(&client);
//                 if (err) {
//                     printk("mqtt_input error: %d\n", err);
//                     break;
//                 }
//             }
//
//             /* Handle socket errors */
//             if (fds[FDS_MQTT].revents & (ZSOCK_POLLERR | ZSOCK_POLLHUP | ZSOCK_POLLNVAL)) {
//
//                 printk("Socket error: revents=0x%x\n", fds[FDS_MQTT].revents);
//                 break;
//             }
//
//             /* Handle publish event - woken up by mqtt_publish_async() */
//             if (fds[FDS_EVENT].revents & ZSOCK_POLLIN) {
//                 clear_publish_event();
//                 process_publish_queue();
//             }
//
//             /* Send keepalive if needed */
//             err = mqtt_live(&client);
//             if (err && err != -EAGAIN) {
//                 printk("mqtt_live error: %d\n", err);
//                 break;
//             }
//         }
//
//         printk("MQTT: Connection lost, reconnecting...\n");
//         mqtt_connected = false;
//         mqtt_disconnect(&client, NULL);
//         k_sleep(K_SECONDS(5));
//     }
// }
//
// K_THREAD_DEFINE(mqtt_tid, 4096, mqtt_thread, NULL, NULL, NULL, 7, 0, 0);
