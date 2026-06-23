
#ifndef MQTT_MANAGER_PRIV_H
#define MQTT_MANAGER_PRIV_H

#include <zephyr/net/socket.h>
#include <zephyr/net/mqtt.h>
#include "mqtt_manager.h"

/*===========================================================================*/
/*                            Internal Config                                 */
/*===========================================================================*/

#define MQTT_MGR_THREAD_STACK_SIZE  2048
#define MQTT_MGR_THREAD_PRIORITY    7
#define MQTT_MGR_EVENT_QUEUE_SIZE   10
#define MQTT_MGR_RX_BUFFER_SIZE     256
#define MQTT_MGR_TX_BUFFER_SIZE     256

/*===========================================================================*/
/*                            Internal Types                                  */
/*===========================================================================*/

typedef struct {

    mqtt_mgr_msg_t msg;
    bool in_use;
    int64_t timestamp;

} mqtt_mgr_pending_t;

typedef struct {

    mqtt_mgr_event_t event;
    mqtt_mgr_msg_t   msg;
    int error_code;

} mqtt_mgr_internal_evt_t;

typedef struct mqtt_mgr_ctx {

    mqtt_mgr_state_t state;
    
    /* Network status */
    bool network_available;
    int64_t network_wait_start;
    
    /* Pending message queue */
    mqtt_mgr_pending_t pending[MQTT_MGR_PENDING_QUEUE_SIZE];
    uint8_t pending_head;
    uint8_t pending_tail;
    uint8_t pending_count;
    
    /* Current message being published */
    mqtt_mgr_msg_t current_msg;
    bool has_current_msg;
    
    /* Retry */
    uint8_t retry_count;
    int64_t operation_start;
    
    /* Zephyr MQTT client */
    struct mqtt_client client;
    struct sockaddr_storage broker_addr;
    uint8_t rx_buf[MQTT_MGR_RX_BUFFER_SIZE];
    uint8_t tx_buf[MQTT_MGR_TX_BUFFER_SIZE];
    
    /* Config */
    mqtt_mgr_config_t config;
    
    /* Threading */
    struct k_thread thread;
    struct k_msgq event_queue;
    struct k_timer timeout_timer;
    struct k_mutex mutex;
    
    /* State */
    bool initialized;
    bool running;
    
    /* Stats */
    uint32_t publish_ok_count;
    uint32_t publish_fail_count;
    uint32_t reconnect_count;
    
} mqtt_mgr_ctx_t;

/*===========================================================================*/
/*                           FSM Function Types                               */
/*===========================================================================*/

typedef mqtt_mgr_state_t (*mqtt_mgr_action_t)(mqtt_mgr_ctx_t *ctx, 
                                               const mqtt_mgr_internal_evt_t *evt);

typedef bool (*mqtt_mgr_guard_t)(mqtt_mgr_ctx_t *ctx, 
                                  const mqtt_mgr_internal_evt_t *evt);

typedef struct {
    mqtt_mgr_state_t  state;
    mqtt_mgr_event_t  event;
    mqtt_mgr_guard_t  guard;
    mqtt_mgr_action_t action;
    mqtt_mgr_state_t  next_state;
} mqtt_mgr_transition_t;

/*===========================================================================*/
/*                           FSM Functions                                    */
/*===========================================================================*/

void mqtt_mgr_fsm_init(mqtt_mgr_ctx_t *ctx);
void mqtt_mgr_fsm_process(mqtt_mgr_ctx_t *ctx, const mqtt_mgr_internal_evt_t *evt);

/*===========================================================================*/
/*                          Helper Functions                                  */
/*===========================================================================*/

/* Queue operations */
bool mqtt_mgr_queue_push(mqtt_mgr_ctx_t *ctx, const mqtt_mgr_msg_t *msg);
bool mqtt_mgr_queue_pop(mqtt_mgr_ctx_t *ctx, mqtt_mgr_msg_t *msg);
bool mqtt_mgr_queue_peek(mqtt_mgr_ctx_t *ctx, mqtt_mgr_msg_t *msg);
void mqtt_mgr_queue_clear(mqtt_mgr_ctx_t *ctx);
bool mqtt_mgr_queue_empty(mqtt_mgr_ctx_t *ctx);
bool mqtt_mgr_queue_full(mqtt_mgr_ctx_t *ctx);

/* Notification */
void mqtt_mgr_notify(mqtt_mgr_ctx_t *ctx, 
                     mqtt_mgr_notify_t type,
                     mqtt_mgr_err_t error,
                     const mqtt_mgr_msg_t *msg);

/* MQTT operations */
int mqtt_mgr_do_connect(mqtt_mgr_ctx_t *ctx);
int mqtt_mgr_do_disconnect(mqtt_mgr_ctx_t *ctx);
int mqtt_mgr_do_publish(mqtt_mgr_ctx_t *ctx, const mqtt_mgr_msg_t *msg);

#endif /* MQTT_MANAGER_PRIV_H */
