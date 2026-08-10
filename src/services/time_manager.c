#include <errno.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <zephyr/kernel.h>
#include <zephyr/zbus/zbus.h>
#include <time.h>
#include <zephyr/net/sntp.h>
#include <zephyr/drivers/rtc.h>
#include <zephyr/logging/log.h>

#include <services/time_manager.h>
#include <services/network_manager.h>
#include <services/network_manager_types.h>

LOG_MODULE_REGISTER(time_manager, CONFIG_TIME_MANAGER_LOG_LEVEL);

#define TIME_MANAGER_THREAD_PRIORITY  5
#define TIME_MANAGER_STACK_SIZE       4096
#define STATE_TRANSITION_DELAY_MS     100

/* network_manager publishes NETWORK_EVENT_ONLINE/OFFLINE on this channel;
 * mqtt_manager.c already depends on this same wire format. */
ZBUS_CHAN_DECLARE(network_event_chan);
ZBUS_SUBSCRIBER_DEFINE(time_mgr_net_event_sub, 4);
ZBUS_CHAN_ADD_OBS(network_event_chan, time_mgr_net_event_sub, 3);

/* Forward declarations for state machine */
struct time_mgr_context;

typedef struct state_handler state_handler_t; //forward declaration

/**
 * @brief State handler function pointer type
 *
 * @param ctx Pointer to manager context
 * @return Pointer to next state handler, or NULL to stay in current state
 */
typedef const state_handler_t *(*handler_fn_t)(struct time_mgr_context *ctx);

/**
 * @brief State handler structure
 */
struct state_handler {

    const char *name;           /* State name for logging */
    handler_fn_t handler;           /* State handler function */
};

/**
 * @brief Time manager context
 */
struct time_mgr_context {

    struct time_manager_config config;

    struct time_manager_status status;

    const struct state_handler *current_state;

    bool state_just_entered;

    const struct device *rtc_dev;

    // manual synchronization
    struct k_sem sync_trigger_sem;

    time_sync_callback_t sync_callback;

    uint8_t retry_count;

    int64_t next_sync_time;

    bool first_sync_done;

    bool thread_running;

    bool network_acquired;

    // Statistics
    struct {
        uint32_t sntp_sync_attempts;
        uint32_t sntp_sync_success;
        int64_t total_drift_ms;
    } stats;

};

typedef struct time_mgr_context time_mgr_context_t;

static time_mgr_context_t mgr_ctx;

/* State handler function declarations */
static const state_handler_t *state_init_handler(time_mgr_context_t *ctx);
static const state_handler_t *state_wait_network_handler(time_mgr_context_t *ctx);
static const state_handler_t *state_sync_sntp_handler(time_mgr_context_t *ctx);
static const state_handler_t *state_maintain_handler(time_mgr_context_t *ctx);
static const state_handler_t *state_error_handler(time_mgr_context_t *ctx);

/**
* State handler definitions
*/
static const struct state_handler state_init = {

    .name = "INIT",
    .handler = state_init_handler,
};

static const struct state_handler state_wait_network = {

    .name = "WAIT_NETWORK",
    .handler = state_wait_network_handler,
};

static const struct state_handler state_sync_sntp = {

    .name = "SYNC_SNTP",
    .handler = state_sync_sntp_handler,
};

static const struct state_handler state_maintain = {

    .name = "MAINTAIN",
    .handler = state_maintain_handler,
};

static const struct state_handler state_error = {

    .name = "ERROR",
    .handler = state_error_handler,
};

static int sync_from_rtc_backup(time_mgr_context_t *ctx);

static int sync_from_sntp(time_mgr_context_t *ctx);

static int set_system_time(time_mgr_context_t *ctx, int64_t timestamp_ms);

static void notify_sync_callback(time_mgr_context_t *ctx, int64_t timestamp_ms);

static void transition_to_state(time_mgr_context_t *ctx,
                               const struct state_handler *new_state);

static void acquire_network(time_mgr_context_t *ctx);

static void release_network(time_mgr_context_t *ctx);

// Default configuration
static const struct time_manager_config default_config = {

    .sntp_interval_sec = 4 * 3600,
    .retry_interval_sec = 300,
    .sntp_server = "pool.ntp.org",
    .max_retries = 5,
    .drift_threshold_ms = 5000,
    .enable_drift_detection = true,
};


/**
 * @brief Transition to a new state
 */
static void transition_to_state(time_mgr_context_t *ctx,  const state_handler_t *new_state){

    LOG_INF("State transition: %s -> %s",
            ctx->current_state ? ctx->current_state->name : "NULL",
            new_state->name);
    ctx->current_state = new_state;
    ctx->state_just_entered = true;
    ctx->status.current_state_name = new_state->name;
}

/**
 * @brief Execute current state and handle transitions
 */
static void execute_state_machine(time_mgr_context_t *ctx) {

    const state_handler_t *next_state;
    next_state = ctx->current_state->handler(ctx);

    // Handle state transition
    if(next_state && next_state != ctx->current_state) {

        transition_to_state(ctx, next_state);
    } else {

        ctx->state_just_entered = false;
    }
}

/**
 * @brief One-time setup run from the manager thread on first execution
 */
static void time_manager_setup(time_mgr_context_t *ctx) {

    memcpy(&ctx->config, &default_config, sizeof(ctx->config));

    k_sem_init(&ctx->sync_trigger_sem, 0, 1);

    // No Zephyr driver in this tree implements the RT685's "nxp,lpc-rtc"
    // devicetree node yet - CONFIG_RTC alone doesn't create one, so
    // DEVICE_DT_GET_OR_NULL(DT_NODELABEL(rtc)) would fail to link (no
    // device object is ever instantiated for that node). Hardcode NULL
    // until a real driver backs this peripheral.
    ctx->rtc_dev = NULL;

    ctx->status.is_synced = false;
    ctx->status.current_state_name = "NONE";
}

/**
 * @brief Main time manager thread
 */
static void time_manager_thread(void *arg1, void *arg2, void *arg3){

    time_mgr_context_t *ctx = &mgr_ctx;
    time_manager_setup(ctx);
    LOG_INF("Time manager thread started (SNTP: %s, interval: %d sec)",
            ctx->config.sntp_server, ctx->config.sntp_interval_sec);
    ctx->thread_running = true;

    // start with INIT state
    transition_to_state(ctx, &state_init);
    while (ctx->thread_running) {

        execute_state_machine(ctx);
        //Small delay to prevent CPU hogging
        k_sleep(K_MSEC(STATE_TRANSITION_DELAY_MS));
    }

}

K_THREAD_DEFINE(time_mgr_tid, TIME_MANAGER_STACK_SIZE, time_manager_thread,
                 NULL, NULL, NULL, TIME_MANAGER_THREAD_PRIORITY, 0, 0);


/*
 * State Handlers - Main Logic
 */
static const state_handler_t *state_init_handler(time_mgr_context_t *ctx) {

    int ret;
    if(ctx->state_just_entered) {

        LOG_INF("Initializing time manager - attempting RTC backup restore");
    }

    //Try to restore from RTC backup
    ret = sync_from_rtc_backup(ctx);
    if(ret == 0) {

        LOG_INF("Time restored from RTC backup");
    } else {
        LOG_DBG("RTC backup restore failed or unavailable: %d", ret);
    }
    // RTC restore is only a stopgap - always go get a real SNTP sync once
    // the network is up, whether or not the RTC gave us a plausible time.
    return &state_wait_network;
}

static const state_handler_t *state_wait_network_handler(time_mgr_context_t *ctx) {

    if(ctx->state_just_entered) {

        LOG_INF("Requesting network access for time sync");
        acquire_network(ctx);
    }

    if(network_manager_is_online()) {

        return &state_sync_sntp;
    }

    LOG_INF("Waiting for network online event");
    const struct zbus_channel *chan;
    int ret = zbus_sub_wait(&time_mgr_net_event_sub, &chan, K_FOREVER);
    if(ret == 0 && chan == &network_event_chan) {

        network_event_msg_t evt;
        zbus_chan_read(&network_event_chan, &evt, K_NO_WAIT);
        if(evt.event == NETWORK_EVENT_ONLINE) {

            return &state_sync_sntp;
        }
    }
    return NULL; // re-check network state on next iteration
}

static const state_handler_t *state_sync_sntp_handler(time_mgr_context_t *ctx){

    int ret;
    if(ctx->state_just_entered) {

        LOG_INF("Attempting SNTP time sync from %s (attempt %d/%d)",
                ctx->config.sntp_server,
                ctx->retry_count + 1,
                ctx->config.max_retries);
    }
    ctx->stats.sntp_sync_attempts++;
    ret = sync_from_sntp(ctx);
    if (ret == 0) {
        LOG_INF("SNTP sync successful");
        ctx->stats.sntp_sync_success++;
        ctx->retry_count = 0;
        ctx->next_sync_time = k_uptime_get() + (int64_t)ctx->config.sntp_interval_sec * 1000;
        release_network(ctx);
        return &state_maintain;
    }

    LOG_WRN("SNTP sync failed: %d", ret);
    ctx->status.failure_count++;

    ctx->retry_count++;
    if(ctx->retry_count >= ctx->config.max_retries) {

        LOG_ERR("Max SNTP retries reached");
        release_network(ctx);
        return &state_error;
    }

    k_sleep(K_SECONDS(ctx->config.retry_interval_sec));
    return NULL; /* Stay in this state for retry */
}

static const state_handler_t *state_maintain_handler(time_mgr_context_t *ctx) {

    int ret;
    int64_t now = k_uptime_get();
    if (ctx->state_just_entered) {

        LOG_INF("Entering maintenance mode - next sync in %lld sec",
                (long long)((ctx->next_sync_time - now) / 1000));
    }

    // Check for manual sync trigger
    ret = k_sem_take(&ctx->sync_trigger_sem, K_NO_WAIT);
    if(ret == 0) {

        LOG_INF("Manual sync triggered");
        ctx->retry_count = 0;
        return &state_wait_network;
    }

    // Check if it's time for periodic sync
    if(now >= ctx->next_sync_time) {

        LOG_INF("Periodic SNTP sync due");
        ctx->retry_count = 0;
        return &state_wait_network;
    }

    // Calculate sleep time until next event
    int64_t sleep_ms = ctx->next_sync_time - now;
    if (sleep_ms <= 0) {
        sleep_ms = 1000;
    }
    k_sleep(K_MSEC(sleep_ms));
    return NULL; //Stay in maintain state
}

static const state_handler_t *state_error_handler(time_mgr_context_t *ctx) {

    if(ctx->state_just_entered) {

        LOG_ERR("Error state - waiting before restart");
    }
    k_sleep(K_SECONDS(ctx->config.retry_interval_sec));
    // Reset and try again from init
    ctx->retry_count = 0;
    return &state_init;
}

/*===========================================================================
 * Network Access Helpers
 *===========================================================================*/

static void acquire_network(time_mgr_context_t *ctx) {

    if(!ctx->network_acquired) {

        network_manager_acquire(NETWORK_CLIENT_NTP);
        ctx->network_acquired = true;
    }
}

static void release_network(time_mgr_context_t *ctx) {

    if(ctx->network_acquired) {

        network_manager_release(NETWORK_CLIENT_NTP);
        ctx->network_acquired = false;
    }
}

/*===========================================================================
 * Time Sync Functions
 *===========================================================================*/

static int sync_from_rtc_backup(time_mgr_context_t *ctx) {

    struct rtc_time rtc_tm;
    struct tm tm_info;
    time_t timestamp;
    int ret;

    if (!ctx->rtc_dev) {
        return -ENODEV;
    }

    ret = rtc_get_time(ctx->rtc_dev, &rtc_tm);
    if(ret < 0) {
        return ret;
    }

    // Convert RTC time to Unix timestamp
    tm_info.tm_year = rtc_tm.tm_year - 1900;
    tm_info.tm_mon = rtc_tm.tm_mon - 1;
    tm_info.tm_mday = rtc_tm.tm_mday;
    tm_info.tm_hour = rtc_tm.tm_hour;
    tm_info.tm_min = rtc_tm.tm_min;
    tm_info.tm_sec = rtc_tm.tm_sec;
    tm_info.tm_isdst = -1;

    timestamp = mktime(&tm_info);
    if (timestamp < 0) {
        return -EINVAL;
    }

    //Validate timestamp (not before 2020-01-01)
    if (timestamp < 1577836800) {

        LOG_WRN("RTC timestamp invalid or too old: %lld", (long long)timestamp);
        return -EINVAL;
    }
    return set_system_time(ctx, (int64_t)timestamp * 1000);
}

static int sync_from_sntp(time_mgr_context_t *ctx) {

    struct sntp_time sntp_time;
    int64_t timestamp_ms;
    struct sntp_ctx sntp_ctx;
    struct zsock_addrinfo hints = {
        .ai_family = AF_INET,
        .ai_socktype = SOCK_DGRAM,
    };
    struct zsock_addrinfo *res = NULL;
    int ret;

    // Resolve the server hostname - sntp_init() takes a resolved address,
    // not a hostname.
    ret = zsock_getaddrinfo(ctx->config.sntp_server, NULL, &hints, &res);
    if(ret != 0) {

        LOG_ERR("SNTP server DNS lookup failed: %d", ret);
        return -EHOSTUNREACH;
    }
    net_sin(res->ai_addr)->sin_port = htons(123);

    // Initialize SNTP context
    ret = sntp_init(&sntp_ctx, res->ai_addr, res->ai_addrlen);
    zsock_freeaddrinfo(res);
    if(ret < 0) {

        LOG_ERR("SNTP init failed: %d", ret);
        return ret;
    }

    // Query SNTP server
    ret = sntp_query(&sntp_ctx, 5000, &sntp_time);
    sntp_close(&sntp_ctx);
    if (ret < 0) {

        LOG_ERR("SNTP query failed: %d", ret);
        return ret;
    }

    // Convert to milliseconds
    timestamp_ms = (int64_t)sntp_time.seconds * 1000;
    timestamp_ms += ((uint64_t)sntp_time.fraction * 1000) >> 32;
    LOG_DBG("SNTP timestamp: %lld ms", timestamp_ms);
    return set_system_time(ctx, timestamp_ms);
}

static int set_system_time(time_mgr_context_t *ctx, int64_t timestamp_ms) {

    struct timespec ts;
    int ret;

    // Check for drift if already synced
    if (ctx->status.is_synced && ctx->config.enable_drift_detection) {

        int64_t current_time;
        int64_t drift_ms;
        time_manager_get_time(&current_time);
        drift_ms = timestamp_ms - current_time;

        if(llabs(drift_ms) > ctx->config.drift_threshold_ms) {

            LOG_WRN("Time drift detected: %lld ms", drift_ms);
            ctx->stats.total_drift_ms += drift_ms;
        }
    }

    // Set POSIX clock
    ts.tv_sec = timestamp_ms / 1000;
    ts.tv_nsec = (timestamp_ms % 1000) * 1000000;

    ret = clock_settime(CLOCK_REALTIME, &ts);
    if (ret < 0) {
        LOG_ERR("Failed to set system time: %d", errno);
        return -errno;
    }

    // Update hardware RTC
    if (ctx->rtc_dev) {

        struct rtc_time rtc_tm;
        struct tm *tm_info = gmtime(&ts.tv_sec);
        rtc_tm.tm_year = tm_info->tm_year + 1900;
        rtc_tm.tm_mon = tm_info->tm_mon + 1;
        rtc_tm.tm_mday = tm_info->tm_mday;
        rtc_tm.tm_hour = tm_info->tm_hour;
        rtc_tm.tm_min = tm_info->tm_min;
        rtc_tm.tm_sec = tm_info->tm_sec;

        ret = rtc_set_time(ctx->rtc_dev, &rtc_tm);
        if (ret < 0) {
            LOG_WRN("Failed to update RTC: %d", ret);
        } else {
            LOG_DBG("RTC updated successfully");
        }
    }

    ctx->status.is_synced = true;
    ctx->status.last_sync_uptime = k_uptime_get();
    ctx->status.current_timestamp_ms = timestamp_ms;
    ctx->status.sync_count++;

    notify_sync_callback(ctx, timestamp_ms);

    if(!ctx->first_sync_done) {

        LOG_INF("First time sync completed!");
        ctx->first_sync_done = true;
    }
    return 0;
}

/*===========================================================================
 * Sync Notification
 *===========================================================================*/

static void notify_sync_callback(time_mgr_context_t *ctx, int64_t timestamp_ms) {

    LOG_INF("Time synced: %lld ms", timestamp_ms);

    if(ctx->sync_callback) {

        ctx->sync_callback(timestamp_ms);
    }
}

/*===========================================================================
 * Public API Implementation
 *===========================================================================*/

int time_manager_register_callback(time_sync_callback_t callback) {

    mgr_ctx.sync_callback = callback;
    return 0;
}

bool time_manager_time_is_valid() {

    return mgr_ctx.first_sync_done;
}

// int time_manager_get_status(struct time_manager_status *status) {
//
//     if(!status) {
//         return -EINVAL;
//     }
//     *status = mgr_ctx.status;
//     return 0;
// }

int time_manager_trigger_sync(void) {

    k_sem_give(&mgr_ctx.sync_trigger_sem);
    LOG_INF("Manual sync triggered");
    return 0;
}

int time_manager_get_time(int64_t *timestamp_ms) {

    struct timespec ts;
    if(clock_gettime(CLOCK_REALTIME, &ts) != 0) {

        return -errno;
    }
    *timestamp_ms = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    return 0;
}
