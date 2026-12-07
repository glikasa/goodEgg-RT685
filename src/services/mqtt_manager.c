
#include <services/mqtt_manager.h>
#include <services/network_manager.h>
#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/mqtt.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/socket.h>
#include <zephyr/posix/arpa/inet.h> /* For inet_pton */
#include <zephyr/posix/sys/eventfd.h>
#include <zephyr/posix/unistd.h>
#include <zephyr/random/random.h>
#include <zephyr/zbus/zbus.h>

LOG_MODULE_REGISTER(mqtt_mgr, CONFIG_NETWORK_MANAGER_LOG_LEVEL);

#define FDS_MQTT 0
#define FDS_EVENT 1
#define FDS_COUNT 2

#define CONFIG_MQTT_BROKER_ADDRESS  "broker.emqx.io" //"102.37.8.6"

#define CONFIG_MQTT_BROKER_PORT    1883 //8080

#ifndef CONFIG_MQTT_CLIENT_ID
#define CONFIG_MQTT_CLIENT_ID "goodEgg_client"
#endif

#define MQTT_IDLE_TIMEOUT_SEC 90
#define MQTT_CONNECT_TIMEOUT_SEC 10
#define MQTT_RECONNECT_MIN_SEC 5
#define MQTT_RECONNECT_MAX_SEC 300
#define CONFIG_MQTT_KEEPALIVE_SEC 20

#define MQTT_RX_BUFFER_SIZE 512
#define MQTT_TX_BUFFER_SIZE 512

#define MQTT_MAX_TOPIC_LEN 128
#define MQTT_MAX_PAYLOAD_LEN 512
#define MQTT_MAX_PENDING_MSGS 8
#define MQTT_MAX_SUBSCRIPTIONS 4

#define MQTT_CMD_QUEUE_SIZE 8

#define CONFIG_MQTT_IDLE_TIMEOUT_SEC 30

#define CONFIG_MQTT_BACKOFF_MIN_SEC 5

#define CONFIG_MQTT_BACKOFF_MAX_SEC 10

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

  MQTT_STATE_SHUTDOWN

} mqtt_state_t;

/**
 * @brief Application payload structure queued via mem_slab
 */
struct mqtt_pub_msg {

  sys_snode_t node; // Required for unacked linked list

  uint16_t message_id;

  bool dup;

  char topic[MQTT_MAX_TOPIC_LEN];

  uint8_t payload[MQTT_MAX_PAYLOAD_LEN];

  size_t payload_len;

  enum mqtt_qos qos;
};

/* -------------------------------------------------------------------------- */
/* Memory & Queue Definitions                                                 */
/* -------------------------------------------------------------------------- */
K_MEM_SLAB_DEFINE_STATIC(pub_msg_slab, sizeof(struct mqtt_pub_msg),
                         MQTT_MAX_PENDING_MSGS, 4);
K_MSGQ_DEFINE(pub_msgq, sizeof(struct mqtt_pub_msg *), MQTT_MAX_PENDING_MSGS,
              4);

/*===========================================================================*/
/* Network Event Listener                                                    */
/*===========================================================================*/
static void network_event_listener(const struct zbus_channel *chan);

ZBUS_CHAN_DECLARE(network_event_chan);
ZBUS_LISTENER_DEFINE(mqtt_network_listener, network_event_listener);
ZBUS_CHAN_ADD_OBS(network_event_chan, mqtt_network_listener, 0);

/**
 * Mqtt manager event types
 */
typedef enum {
  MQTT_EVT_CMD_PUBLISH,
  MQTT_EVT_NET_ONLINE,
  MQTT_EVT_NET_OFFLINE,
  MQTT_EVT_TRANSPORT_CHANGED,
  MQTT_EVT_CONNACK_OK,
  MQTT_EVT_CONNACK_ERR,
  MQTT_EVT_SOCK_ERR,
  MQTT_EVT_IDLE_TIMEOUT,
  MQTT_EVT_SHUTDOWN,
  MQTT_EVT_COUNT
} mqtt_event_id_t;

typedef mqtt_event_id_t mqtt_event_t;

// typedef struct {
//
//     mqtt_event_id_t id;
//     union {
//         struct mqtt_pub_msg *pub_msg;  /* Used for EVT_CMD_PUBLISH */
//         int error_code;                /* Used for EVT_SOCK_ERR */
//     } data;
// }mqtt_manager_event_t;
//

K_MSGQ_DEFINE(evt_msgq, sizeof(mqtt_event_t),
              MQTT_MAX_PENDING_MSGS + MQTT_EVT_COUNT, 4);

/* Forward declaration of the context */
struct mqtt_mgr_ctx;

/* Function pointer definition for state handlers */
typedef void (*mqtt_state_handler_t)(struct mqtt_mgr_ctx *ctx, mqtt_event_t,
                                     void *data);

typedef struct mqtt_mgr_ctx {

  mqtt_state_handler_t current_state;
  struct mqtt_client client;
  struct sockaddr_in broker;
  bool network_online;
  uint32_t backoff_sec;
  struct k_work_delayable idle_work;
  struct k_work_delayable backoff_work;

  int event_fd;
  struct zsock_pollfd fds[FDS_COUNT];

  /* QoS 1 Tracking */
  sys_slist_t unacked_list;
  uint16_t next_msg_id;
  /* Static buffers for MQTT client */
  uint8_t rx_buffer[256];
  uint8_t tx_buffer[256];
} mqtt_context_t;

static mqtt_context_t mqtt_ctx;

/* State prototypes */
static void state_idle(mqtt_context_t *ctx, mqtt_event_t evt, void *data);
static void state_waiting_network(mqtt_context_t *ctx, mqtt_event_t evt,
                                  void *data);
static void state_connecting(mqtt_context_t *ctx, mqtt_event_t evt, void *data);
static void state_connected(mqtt_context_t *ctx, mqtt_event_t evt, void *data);
static void state_backoff(mqtt_context_t *ctx, mqtt_event_t evt, void *data);

static int mqtt_client_configuration_init(struct mqtt_mgr_ctx *ctx);
static void mqtt_force_reconnect(struct mqtt_mgr_ctx *ctx);

inline static int mqtt_event_push(mqtt_event_t event) {

  int res = k_msgq_put(&evt_msgq, &event, K_NO_WAIT);
  if(res == 0) {
    eventfd_write(mqtt_ctx.event_fd, 1);
  }
  return res;
}

inline static void mqtt_clear_event(mqtt_context_t *ctx) {

  eventfd_t fd;
  eventfd_read(ctx->event_fd, &fd);
}

static void network_event_listener(const struct zbus_channel *chan) {

  LOG_INF("MQTT: running network event listener");
  const network_event_msg_t *msg;
  msg = zbus_chan_const_msg(chan);
  // if(zbus_chan_read(chan, &msg, K_NO_WAIT) != 0) {
  //
  //     LOG_ERR("MQTT: Failed to read network manager event ");
  //     return;
  // }
  if (msg->event == NETWORK_EVENT_ONLINE) {

    LOG_INF("MQTT: Network ONLINE");
    mqtt_event_push(MQTT_EVT_NET_ONLINE);

  } else if (msg->event == NETWORK_EVENT_OFFLINE) {

    LOG_WRN("MQTT: Network OFFLINE");
    mqtt_event_push(MQTT_EVT_NET_OFFLINE);

  } else if (msg->event == NETWORK_EVENT_TRANSPORT_CHANGED) {

    /* network_manager stays "online" the whole time for a make-before-break
     * handover (failover completing, or recovering back to the primary) -
     * it never sends OFFLINE/ONLINE around the switch. Whatever socket we
     * currently hold is bound to the interface that's now being torn down
     * underneath us, so this needs to force a reconnect on the new one. */
    LOG_INF("MQTT: Network transport changed");
    mqtt_event_push(MQTT_EVT_TRANSPORT_CHANGED);
  }
}

static void mqtt_evt_handler(struct mqtt_client *const client,
                             const struct mqtt_evt *evt) {

  struct mqtt_mgr_ctx *ctx = CONTAINER_OF(client, struct mqtt_mgr_ctx, client);

  switch (evt->type) {

  case MQTT_EVT_CONNACK:

    mqtt_event_push(evt->result == 0 ? MQTT_EVT_CONNACK_OK
                                     : MQTT_EVT_CONNACK_ERR);
    break;
  case MQTT_EVT_DISCONNECT:

    mqtt_event_push(MQTT_EVT_SOCK_ERR);
    break;
  case MQTT_EVT_PUBACK: {

    uint16_t ack_id = evt->param.puback.message_id;
    LOG_INF("Received PUBACK for ID %d", ack_id);
    sys_snode_t *node, *next;
    sys_snode_t *prev = NULL;

    /* Safely iterate and remove the acknowledged message */
    SYS_SLIST_FOR_EACH_NODE_SAFE(&ctx->unacked_list, node, next) {
      struct mqtt_pub_msg *msg = CONTAINER_OF(node, struct mqtt_pub_msg, node);

      if(msg->message_id == ack_id) {
        sys_slist_remove(&ctx->unacked_list, prev, node);
        k_mem_slab_free(&pub_msg_slab, (void *)msg);
        LOG_INF("Freed memory for msg ID %d", ack_id);
        break;
      } else {
        prev = node; // Advance prev pointer
      }
    }
    break;
  }
  default:
    break;
  }
}

/* Timer handlers mapping to command queue */
static void idle_work_handler(struct k_work *work) {

  mqtt_event_push(MQTT_EVT_IDLE_TIMEOUT);
}

static void backoff_work_handler(struct k_work *work) {

  /* Treat backoff expiry as an attempt to process the queue (triggers connect)
   */
  mqtt_event_push(MQTT_EVT_CMD_PUBLISH);
}

static void transition_to(mqtt_context_t *ctx, mqtt_state_handler_t new_state,
                          const char *state_name) {

  LOG_INF("MQTT: State Transition -> %s", state_name);
  ctx->current_state = new_state;
}

static void calculate_next_backoff(mqtt_context_t *ctx) {

  if (ctx->backoff_sec == 0) {

    ctx->backoff_sec = CONFIG_MQTT_BACKOFF_MIN_SEC;
  } else {
    ctx->backoff_sec *= 2;
    if (ctx->backoff_sec > CONFIG_MQTT_BACKOFF_MAX_SEC) {
      ctx->backoff_sec = CONFIG_MQTT_BACKOFF_MAX_SEC;
    }
  }
  /* Add ~25% jitter */
  uint32_t jitter = sys_rand32_get() % (ctx->backoff_sec / 4 + 1);
  ctx->backoff_sec += jitter;
}

static uint16_t get_next_msg_id(mqtt_context_t *ctx) {

  ctx->next_msg_id++;
  if(ctx->next_msg_id == 0) {

    ctx->next_msg_id = 1;
  }
  return ctx->next_msg_id;
}

static void free_all_messages(mqtt_context_t *ctx) {

  struct mqtt_pub_msg *msg;
  /*Empty the pending queue */
  while (k_msgq_get(&pub_msgq, &msg, K_NO_WAIT) == 0) {

    k_mem_slab_free(&pub_msg_slab, (void *)msg);
  }
  /*Empty the unacked list */
  sys_snode_t *node;
  while ((node = sys_slist_get(&ctx->unacked_list)) != NULL) {

    msg = CONTAINER_OF(node, struct mqtt_pub_msg, node);
    k_mem_slab_free(&pub_msg_slab, (void *)msg);
  }
}

/**
 * @brief Republishes messages that were sent but never acknowledged before a
 * disconnect.
 */
static void retransmit_unacked_messages(mqtt_context_t *ctx) {

  sys_snode_t *node;
  SYS_SLIST_FOR_EACH_NODE(&ctx->unacked_list, node) {
    struct mqtt_pub_msg *msg = CONTAINER_OF(node, struct mqtt_pub_msg, node);

    msg->dup = true; /* Set DUP flag for retransmission */

    struct mqtt_publish_param param = {0};
    param.message.topic.qos = msg->qos;
    param.message.topic.topic.utf8 = msg->topic;
    param.message.topic.topic.size = strlen(msg->topic);
    param.message.payload.data = msg->payload;
    param.message.payload.len = msg->payload_len;
    param.message_id = msg->message_id;
    param.dup_flag = msg->dup ? 1 : 0;

    int err = mqtt_publish(&ctx->client, &param);
    if (err) {
      LOG_ERR("Failed to retransmit msg ID %d: %d", msg->message_id, err);
      /* Let the socket error handler catch the broken pipe */
      mqtt_event_push(MQTT_EVT_SOCK_ERR);
      return;
    }
    LOG_INF("Retransmitted msg ID %d", msg->message_id);
  }
}

static void process_publish_queue(mqtt_context_t *ctx) {

  struct mqtt_pub_msg *msg;
  while (k_msgq_get(&pub_msgq, &msg, K_NO_WAIT) == 0) {

    /* Assign a packet ID if it needs one (QoS > 0) */
    if(msg->qos > MQTT_QOS_0_AT_MOST_ONCE) {
        msg->message_id = get_next_msg_id(ctx);
    }

    struct mqtt_publish_param param = {0};
    param.message.topic.qos = msg->qos;
    param.message.topic.topic.utf8 = msg->topic;
    param.message.topic.topic.size = strlen(msg->topic);
    param.message.payload.data = msg->payload;
    param.message.payload.len = msg->payload_len;
    param.message_id = msg->message_id;
    param.dup_flag = msg->dup ? 1 : 0;

    int err = mqtt_publish(&ctx->client, &param);
    if (err) {
      LOG_ERR("Failed to publish: %d", err);

      /* Put it back at the front of the queue if it failed to write */
      /* Note: Freeing and dropping is also valid depending on strictness */
      k_mem_slab_free(&pub_msg_slab, (void *)msg);
      mqtt_event_push(MQTT_EVT_SOCK_ERR);
      break;
    }

    // k_mem_slab_free(&pub_msg_slab, (void *)msg);
    LOG_INF("Message published: %d", msg->message_id);
    /* QoS 0: Free immediately. QoS 1: Append to unacked list */
    if(msg->qos == MQTT_QOS_0_AT_MOST_ONCE) {

        k_mem_slab_free(&pub_msg_slab, (void *)msg);
    } else {

        sys_slist_append(&ctx->unacked_list, &msg->node);
    }
  }
  k_work_reschedule(&ctx->idle_work, K_SECONDS(CONFIG_MQTT_IDLE_TIMEOUT_SEC));
}

/* -------------------------------------------------------------------------- */
/* State Implementations                                                      */
/* -------------------------------------------------------------------------- */
static void state_idle(mqtt_context_t *ctx, mqtt_event_t evt, void *data) {

  switch (evt) {

  case MQTT_EVT_CMD_PUBLISH:

    network_manager_acquire(NETWORK_CLIENT_MQTT);
    if(!network_manager_is_online()) {

      transition_to(ctx, state_waiting_network, "WAITING_NETWORK");

    } else {
      /* Assume external network manager API integration here */
      // network_manager_acquire(NETWORK_CLIENT_MQTT);
      int err = mqtt_client_configuration_init(ctx);
      if (!err) {
        err = mqtt_connect(&ctx->client);
      }
      if(err) {

        calculate_next_backoff(ctx);
        transition_to(ctx, state_backoff, "BACKOFF");
        k_work_reschedule(&ctx->backoff_work, K_SECONDS(ctx->backoff_sec));
      } else {

        transition_to(ctx, state_connecting, "CONNECTING");
      }
    }
    break;
  case MQTT_EVT_SHUTDOWN:
    free_all_messages(ctx);
    break;
  default:
    break;
  }
}

static void state_waiting_network(mqtt_context_t *ctx, mqtt_event_t evt,
                                  void *data) {

  switch (evt) {
  case MQTT_EVT_NET_ONLINE:
  case MQTT_EVT_TRANSPORT_CHANGED:
    if (k_msgq_num_used_get(&pub_msgq) > 0) {

      int err = mqtt_client_configuration_init(ctx);
      if (!err) {
        err = mqtt_connect(&ctx->client);
      }
      if (err) {

        LOG_INF("MQTT: Mqtt connect request failed %d", err);
        calculate_next_backoff(ctx);
        transition_to(ctx, state_backoff, "BACKOFF");
        k_work_reschedule(&ctx->backoff_work, K_SECONDS(ctx->backoff_sec));
      } else {

        transition_to(ctx, state_connecting, "CONNECTING");
      }
    } else {

      transition_to(ctx, state_idle, "IDLE");
    }
    break;
  case MQTT_EVT_NET_OFFLINE:
    free_all_messages(ctx);
    transition_to(ctx, state_idle, "IDLE");
    break;
  case MQTT_EVT_SHUTDOWN:
    free_all_messages(ctx);
    break;
  default:
    break;
  }
}

static void state_connecting(mqtt_context_t *ctx, mqtt_event_t evt,
                             void *data) {

  switch (evt) {
  case MQTT_EVT_CONNACK_OK:
    ctx->backoff_sec = 0; // Reset backoff
    transition_to(ctx, state_connected, "CONNECTED");
    /* Retransmit old unacked messages BEFORE processing new ones */
    retransmit_unacked_messages(ctx);
    process_publish_queue(ctx);
    break;
  case MQTT_EVT_TRANSPORT_CHANGED:
    LOG_INF("MQTT: Transport changed while connecting, restarting on new interface");
    mqtt_force_reconnect(ctx);
    break;
  case MQTT_EVT_CONNACK_ERR:
    LOG_INF("MQTT: connection error");
  case MQTT_EVT_SOCK_ERR:
  case MQTT_EVT_NET_OFFLINE:
    /* mqtt_disconnect() requires MQTT_STATE_CONNECTED (a full CONNACK
     * already received) or it just returns -ENOTCONN without closing the
     * socket - here we may still be mid-handshake, so use mqtt_abort()
     * instead, which handles any non-idle state and always closes it. */
    mqtt_abort(&ctx->client);
    calculate_next_backoff(ctx);
    transition_to(ctx, state_backoff, "BACKOFF");
    k_work_reschedule(&ctx->backoff_work, K_SECONDS(ctx->backoff_sec));
    break;
  case MQTT_EVT_SHUTDOWN:
    mqtt_disconnect(&ctx->client, NULL);
    free_all_messages(ctx);
    break;
  default:
    break;
  }
}

static void state_connected(mqtt_context_t *ctx, mqtt_event_t evt, void *data) {

  switch (evt) {
  case MQTT_EVT_CMD_PUBLISH:

    process_publish_queue(ctx);
    break;
  case MQTT_EVT_IDLE_TIMEOUT:

    if(k_msgq_num_used_get(&pub_msgq) == 0) {

      LOG_INF("MQTT: Idle timeout, disconnecting");
      mqtt_disconnect(&ctx->client, NULL);
      // network_manager_release(NETWORK_CLIENT_MQTT);
      transition_to(ctx, state_idle, "IDLE");
    } else {

      k_work_reschedule(&ctx->idle_work,
                        K_SECONDS(CONFIG_MQTT_IDLE_TIMEOUT_SEC));
    }
    break;
  case MQTT_EVT_TRANSPORT_CHANGED:

    LOG_INF("MQTT: Transport changed, reconnecting on new interface");
    mqtt_force_reconnect(ctx);
    break;
  case MQTT_EVT_NET_OFFLINE:
  case MQTT_EVT_SOCK_ERR:

    LOG_INF("MQTT: Disconnected due to Netork issue");
    /* A socket error means the link is already bad - a graceful
     * mqtt_disconnect() would try to write a DISCONNECT packet over it,
     * which would just fail and, on that failure path, skip closing the
     * socket entirely. mqtt_abort() closes it unconditionally. */
    mqtt_abort(&ctx->client);
    calculate_next_backoff(ctx);
    transition_to(ctx, state_backoff, "BACKOFF");
    k_work_reschedule(&ctx->backoff_work, K_SECONDS(ctx->backoff_sec));
    break;
  case MQTT_EVT_SHUTDOWN:

    mqtt_disconnect(&ctx->client, NULL);
    free_all_messages(ctx);
    break;

  default:
    break;
  }
}

static void state_backoff(mqtt_context_t *ctx, mqtt_event_t evt, void *data) {

  switch (evt) {

  case MQTT_EVT_TRANSPORT_CHANGED:
    /* The interface changed while we were waiting out the backoff timer -
     * don't wait for it, retry now against the new one. */
    LOG_INF("MQTT: Transport changed while backing off, retrying now");
    ctx->backoff_sec = 0;
    mqtt_force_reconnect(ctx);
    break;
  case MQTT_EVT_NET_ONLINE:
  case MQTT_EVT_CMD_PUBLISH:
    /* MQTT_EVT_CMD_PUBLISH also arrives here from backoff_work_handler()
     * when the backoff period itself elapses (its own comment: "treat
     * backoff expiry as an attempt to process the queue"). Retry if there's
     * a new publish queued OR a QoS1 message still waiting on its ack from
     * before the disconnect - that one lives in unacked_list, not
     * pub_msgq, so checking pub_msgq alone would leave it stranded. */
    if (k_msgq_num_used_get(&pub_msgq) > 0 || !sys_slist_is_empty(&ctx->unacked_list)) {

      k_work_cancel_delayable(&ctx->backoff_work);
      ctx->backoff_sec = 0;
      mqtt_force_reconnect(ctx);
    }
    break;
  case MQTT_EVT_NET_OFFLINE:

    free_all_messages(ctx);
    k_work_cancel_delayable(&ctx->backoff_work);
    ctx->backoff_sec = 0;
    transition_to(ctx, state_idle, "IDLE");
    break;
  case MQTT_EVT_SHUTDOWN:

    k_work_cancel_delayable(&ctx->backoff_work);
    free_all_messages(ctx);
    break;
  default:
    break;
  }
}

/* -------------------------------------------------------------------------- */
/* Public API                                                                 */
/* -------------------------------------------------------------------------- */
int mqtt_manager_publish(const char *topic, const uint8_t *payload, size_t len,
                         enum mqtt_qos qos) {

  if (len > MQTT_MAX_PAYLOAD_LEN || strlen(topic) > MQTT_MAX_TOPIC_LEN) {
    return -EINVAL;
  }
  struct mqtt_pub_msg *msg;
  if (k_mem_slab_alloc(&pub_msg_slab, (void **)&msg, K_NO_WAIT) != 0) {
    return -ENOMEM;
  }

  strncpy(msg->topic, topic, MQTT_MAX_TOPIC_LEN - 1);
  msg->topic[MQTT_MAX_TOPIC_LEN - 1] = '\0';
  memcpy(msg->payload, payload, len);
  msg->payload_len = len;
  msg->qos = qos;
  msg->dup = false;

  if (k_msgq_put(&pub_msgq, &msg, K_NO_WAIT) != 0) {

    k_mem_slab_free(&pub_msg_slab, (void **)&msg);
    return -EBUSY;
  }
  return mqtt_event_push(MQTT_EVT_CMD_PUBLISH);
}

static int mqtt_client_configuration_init(struct mqtt_mgr_ctx *ctx) {

  mqtt_client_init(&ctx->client);

  /* Resolve the broker hostname (IPv4). Done on every (re)connect so a
   * changed DNS record or a transport switch picks up a fresh address. */
  struct zsock_addrinfo hints = {
      .ai_family = AF_INET,
      .ai_socktype = SOCK_STREAM,
  };
  struct zsock_addrinfo *res = NULL;
  int err = zsock_getaddrinfo(CONFIG_MQTT_BROKER_ADDRESS, NULL, &hints, &res);
  if (err != 0) {
    LOG_ERR("MQTT broker DNS lookup failed for %s: %d",
            CONFIG_MQTT_BROKER_ADDRESS, err);
    return -EHOSTUNREACH;
  }

  struct sockaddr_in *broker4 = (struct sockaddr_in *)&ctx->broker;
  memcpy(broker4, net_sin(res->ai_addr), sizeof(*broker4));
  broker4->sin_port = htons(CONFIG_MQTT_BROKER_PORT);
  zsock_freeaddrinfo(res);

  ctx->client.broker = &ctx->broker;

  /*Register the Event Callback*/
  ctx->client.evt_cb = mqtt_evt_handler;
  ctx->client.client_id.utf8 = (uint8_t *)CONFIG_MQTT_CLIENT_ID;
  ctx->client.client_id.size = strlen(CONFIG_MQTT_CLIENT_ID);
  ctx->client.password = NULL;
  ctx->client.user_name = NULL;
  ctx->client.protocol_version = MQTT_VERSION_3_1_1;
  ctx->client.keepalive =
      CONFIG_MQTT_KEEPALIVE_SEC; // Ensure this is tracked by mqtt_live()
  ctx->client.rx_buf = ctx->rx_buffer;
  ctx->client.rx_buf_size = sizeof(ctx->rx_buffer);
  ctx->client.tx_buf = ctx->tx_buffer;
  ctx->client.tx_buf_size = sizeof(ctx->tx_buffer);

  // Transport configuration
  ctx->client.transport.type = MQTT_TRANSPORT_NON_SECURE;
  ctx->client.transport.if_name = network_get_active_iface_name();
  return 0;
}

/**
 * @brief Abandon whatever connection/attempt is in flight and start a fresh
 * one bound to the currently-active network interface.
 *
 * Used when network_manager reports a transport switch: the client's
 * existing socket (if any) is bound to an interface that's being torn down
 * underneath us, so it can't just be reused.
 *
 * Per Zephyr's MQTT client library: mqtt_client_init() (called from
 * mqtt_client_configuration_init() below) does a full memset() of the
 * client struct, so it does NOT close a still-open socket - calling it
 * directly on a live client would leak that fd. mqtt_abort() is the
 * library's call for exactly this "abandon the connection, don't bother
 * with a graceful MQTT DISCONNECT handshake" case (unlike mqtt_disconnect(),
 * which requires the client to still be in the CONNECTED state and tries to
 * write a DISCONNECT packet - not something we can rely on against a link
 * that's already gone or going away).
 */
static void mqtt_force_reconnect(struct mqtt_mgr_ctx *ctx) {

  k_work_cancel_delayable(&ctx->backoff_work);
  k_work_cancel_delayable(&ctx->idle_work);

  /* mqtt_abort() synchronously fires an MQTT_EVT_DISCONNECT through
   * evt_cb, which our handler turns into a queued MQTT_EVT_SOCK_ERR - that
   * would race the reconnect we're about to start (it'd be processed right
   * after this handler returns, against whatever state mqtt_connect() just
   * put us in). Clearing evt_cb first suppresses that; mqtt_client_init()
   * inside mqtt_client_configuration_init() below re-populates it before
   * anything else can observe the client.
   */
  ctx->client.evt_cb = NULL;
  mqtt_abort(&ctx->client);

  int err = mqtt_client_configuration_init(ctx);
  if (!err) {
    err = mqtt_connect(&ctx->client);
  }
  if(err) {

    LOG_WRN("MQTT: reconnect on new transport failed: %d", err);
    calculate_next_backoff(ctx);
    transition_to(ctx, state_backoff, "BACKOFF");
    k_work_reschedule(&ctx->backoff_work, K_SECONDS(ctx->backoff_sec));
  } else {

    ctx->backoff_sec = 0;
    transition_to(ctx, state_connecting, "CONNECTING");
  }
}

static int mqtt_manager_init(void) {

  mqtt_context_t *ctx = &mqtt_ctx;
  memset(ctx, 0, sizeof(struct mqtt_mgr_ctx));
  ctx->event_fd = eventfd(0, EFD_NONBLOCK);
  if(ctx->event_fd < 0) {

    LOG_ERR("Failed to create eventfd: %d", errno);
    return -errno;
  }

  /* Initialize the Linked List for QoS 1 */
  sys_slist_init(&ctx->unacked_list);
  ctx->next_msg_id = 0;
  ctx->current_state = state_idle;

  /* Setup poll for event fd representing internal/external manager events */
  ctx->fds[FDS_EVENT].fd = ctx->event_fd;
  ctx->fds[FDS_EVENT].events = ZSOCK_POLLIN;

  /*Bind the delayable work objects to their handlers */
  k_work_init_delayable(&ctx->idle_work, idle_work_handler);
  k_work_init_delayable(&ctx->backoff_work, backoff_work_handler);

  // mqtt_client_configuration_init(ctx);
  LOG_INF("MQTT Manager initialized successfully");
  return 0;
}

static void mqtt_manager_thread(void *p1, void *p2, void *p3) {

  mqtt_context_t *ctx = &mqtt_ctx;
  if (mqtt_manager_init()) {

    while (1)
      ;
  }

  while (1) {

    /* Determine if we should poll the network socket */
    if (ctx->current_state == state_connecting || ctx->current_state == state_connected) {

      ctx->fds[FDS_MQTT].fd = ctx->client.transport.tcp.sock;
      ctx->fds[FDS_MQTT].events = ZSOCK_POLLIN;
    } else {
      /* Crucial(Gemini fixed this): Disable the socket slot so zsock_poll
       * ignores it entirely */
      ctx->fds[FDS_MQTT].fd = -1;
      ctx->fds[FDS_MQTT].events = 0;
    }
    /* Calculate dynamic timeout based on next keepalive window */
    int timeout_ms = -1;
    if (ctx->current_state == state_connected) {

      timeout_ms = mqtt_keepalive_time_left(&ctx->client);
      if (timeout_ms <= 0) {
        timeout_ms = 0;
      }
    }

    /* Reset returned events before blocking */
    ctx->fds[FDS_MQTT].revents = 0;
    ctx->fds[FDS_EVENT].revents = 0;

    /* Blocks until an internal event arrives, network IO happens, or keepalive
     * expires */
    int err = zsock_poll(ctx->fds, FDS_COUNT, timeout_ms);
    if (err < 0) {

      if (errno == EINTR) {
        continue; /* Interrupted by system call, loop again safely */
      }
      LOG_ERR("Fatal poll error: %d", errno);
      k_msleep(100); /* Prevent tight-loop CPU thrashing on systemic failure */
      continue;
    }

    /*Handle incoming network data from broker */
    if (ctx->fds[FDS_MQTT].fd >= 0 &&
        (ctx->fds[FDS_MQTT].revents & ZSOCK_POLLIN)) {
      err = mqtt_input(&ctx->client);
      if (err) {
        LOG_ERR("Mqtt_input parse error: %d", err);
        /* Route socket breakdown handling back through our synchronized queue
         */
        mqtt_event_push(MQTT_EVT_SOCK_ERR);
      }
    }

    /* Handle hardware or unexpected network socket teardown */
    if (ctx->fds[FDS_MQTT].fd >= 0 &&
        (ctx->fds[FDS_MQTT].revents &
         (ZSOCK_POLLERR | ZSOCK_POLLHUP | ZSOCK_POLLNVAL))) {
      LOG_WRN("Mqtt network socket dropped: revents=0x%x",
              ctx->fds[FDS_MQTT].revents);
      mqtt_event_push(MQTT_EVT_SOCK_ERR);
    }

    /* Handle signal changes & process internal state events */
    if (ctx->fds[FDS_EVENT].revents & ZSOCK_POLLIN) {

      mqtt_clear_event(ctx);
      /* Drain the Event Queue entirely */
      mqtt_event_t evt;
      while (k_msgq_get(&evt_msgq, &evt, K_NO_WAIT) == 0) {
        ctx->current_state(ctx, evt, &evt);
      }
    }

    /*Keepalive execution handler */
    if(ctx->current_state == state_connected) {

      err = mqtt_live(&ctx->client);
      if (err && err != -EAGAIN) {

        LOG_ERR("Keepalive maintenance failed: %d", err);
        mqtt_event_push(MQTT_EVT_SOCK_ERR);
      }
    }
  }
}

K_THREAD_DEFINE(mqtt_mgr_tid, 8192, mqtt_manager_thread, NULL, NULL, NULL, 5, 0,
                0);
