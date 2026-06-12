
#include <stdint.h>
#include <zephyr/net/sntp.h>
#include <zephyr/drivers/rtc.h>
#include <zephyr/posix/time.h>
#include <zephyr/logging/log.h>
#include "time_manager.h"
#include "app_events.h"
#include "zephyr/kernel.h"
#include "zephyr/zbus/zbus.h"

LOG_MODULE_REGISTER(time_manager, CONFIG_TIME_MANAGER_LOG_LEVEL);


ZBUS_SUBSCRIBER_DEFINE(time_mgr_app_event_sub, 4);
ZBUS_CHAN_ADD_OBSERVER(app_event_chan, timer_mgr_app_event_sub, 3);

#define TIME_MANAGER_THREAD_PRIORITY  5
#define TIME_MANAGER_STACK_SIZE       4096
#define STATE_TRANSITION_DELAY_MS     100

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
typedef struct {

    /* Threading */
    struct k_thread thread;

    K_THREAD_STACK_MEMBER(stack, TIME_MANAGER_STACK_SIZE);
    
    struct time_manager_config config;

    struct time_manager_status status;

    const struct state_handler *current_state;

    bool state_just_entered;
    
    const struct device *rtc_dev;
    
    // manual synchronization 
    struct k_sem sync_trigger_sem;

    enum time_sync_source requested_source;

    uint8_t retry_count;

    int64_t next_sync_time;

    bool first_sync_done;

    bool thread_running;
    
    // Statistics 
    struct {
        uint32_t lte_sync_attempts;
        uint32_t lte_sync_success;
        uint32_t sntp_sync_attempts;
        uint32_t sntp_sync_success;
        int64_t total_drift_ms;
    } stats;

} time_mgr_context_t;

static time_mgr_context_t mgr_ctx;

/* State handler function declarations */
static const state_handler_t *state_init_handler(time_mgr_context_t *ctx);
static const state_handler_t *state_wait_lte_handler(time_mgr_context_t *ctx);
static const state_handler_t *state_sync_lte_handler(time_mgr_context_t *ctx);
static const state_handler_t *state_wait_network_handler(time_mgr_context_t *ctx);
static const state_handler_t *state_sync_sntp_handler(time_mgr_context_t *ctx);
static const state_handler_t *state_maintain_handler(time_mgr_context_t *ctx);
static const state_handler_t *state_error_handler(time_mgr_context_t *ctx);


static bool lte_wait_ready_event(uint32_t msec) {

    const struct zbus_channel *chan;
    app_event_t event;

    int status = zbus_sub_wait(&time_mgr_app_event_sub, &chan, K_MSEC(msec));
    if(status) {

        return false;
    }
    zbus_chan_read(&app_event_chan, &event, K_NO_WAIT);
    if(event.id == APP_EVENT_LTE_MODEM_READY) {

        return true;
    }
    return false;
}


/**
* State handler definitions
*/
static const struct state_handler state_init = {

    .name = "INIT",
    .handler = state_init_handler,
};

static const struct state_handler state_wait_lte = {

    .name = "WAIT_LTE",
    .handler = state_wait_lte_handler,
};

static const struct state_handler state_sync_lte = {

    .name = "SYNC_LTE",
    .handler = state_sync_lte_handler,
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

static int sync_from_lte(time_mgr_context_t *ctx);

static int sync_from_sntp(time_mgr_context_t *ctx);

static int set_system_time(time_mgr_context_t *ctx, int64_t timestamp_ms, 
                          enum time_sync_source source);

static void publish_sync_event(enum time_sync_source source, int64_t timestamp_ms, 
                               bool first_sync);

static void publish_failure_event(enum time_sync_source source, int error, 
                                  uint8_t retry_count);

static void transition_to_state(time_mgr_context_t *ctx, 
                               const struct state_handler *new_state);

// Default configuration 
static const struct time_manager_config default_config = {

    .sntp_interval_sec = 86400,
    .retry_interval_sec = 300,
    .lte_timeout_sec = 30,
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

    state_handler_t *next_state;
    next_state = ctx->current_state->handler(ctx);
    
    // Handle state transition 
    if(next_state && next_state != ctx->current_state) {

        transition_to_state(ctx, next_state);
    } else {

        ctx->state_just_entered = false;
    }
}

/**
 * @brief Main time manager thread
 */
static void time_manager_thread(void *arg1, void *arg2, void *arg3){

    time_mgr_context_t *ctx = &mgr_ctx;
    LOG_INF("Time manager thread started");
    ctx->thread_running = true;

    // start with INIT state 
    transition_to_state(ctx, &state_init);
    while (ctx->thread_running) {

        execute_state_machine(ctx);
        //Small delay to prevent CPU hogging 
        k_sleep(K_MSEC(STATE_TRANSITION_DELAY_MS));
    }
    
}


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
    // Always proceed to LTE sync
    return &state_wait_lte;
}

static const state_handler_t *state_wait_lte_handler(time_mgr_context_t *ctx) {

    static int64_t timeout_end = 0;
    
    if (ctx->state_just_entered) {

        LOG_INF("Waiting for LTE connection (timeout: %d sec)",  ctx->config.lte_timeout_sec);
        timeout_end = k_uptime_get() + K_SECONDS(ctx->config.lte_timeout_sec);
        return NULL; // Stay in this state
    }
    
    /* TODO: Check for LTE ready event/signal */
    /* For now, just wait for timeout */
    
    if(k_uptime_get() >= timeout_end) {

        LOG_DBG("LTE wait timeout, proceeding to sync");
        return &state_sync_lte;
    }
    
    /* Check if we should skip LTE and go directly to network */
    /* This could be based on a semaphore or event */
    
    k_sleep(K_MSEC(100));
    return NULL; // Stay in this state 
}

static const state_handler_t *state_sync_lte_handler(time_mgr_context_t *ctx) {

    int ret;
    if (ctx->state_just_entered) {

        LOG_INF("Attempting LTE modem time sync (attempt %d/%d)", ctx->retry_count + 1, ctx->config.max_retries);
    }
    ctx->stats.lte_sync_attempts++;
    ret = sync_from_lte(ctx);
    if(ret == 0) {

        LOG_INF("LTE time sync successful");
        ctx->stats.lte_sync_success++;
        ctx->retry_count = 0;
        return &state_wait_network;
    }
    
    // Sync failed 
    LOG_WRN("LTE time sync failed: %d", ret);
    publish_failure_event(TIME_SYNC_SOURCE_LTE_MODEM, ret, ctx->retry_count);
    ctx->retry_count++;
    if(ctx->retry_count >= ctx->config.max_retries) {

        LOG_WRN("Max LTE retries reached, moving to network sync");
        ctx->retry_count = 0;
        return &state_wait_network;
    }
    k_sleep(K_SECONDS(ctx->config.retry_interval_sec));
    return NULL;
}

static const state_handler_t *state_wait_network_handler(time_mgr_context_t *ctx) {

    static int64_t timeout_end = 0;
    const int network_timeout_sec = 30;
    
    if(ctx->state_just_entered) {

        LOG_INF("Waiting for network connectivity");
        timeout_end = k_uptime_get() + K_SECONDS(network_timeout_sec);
        return NULL;
    }
    /* TODO: Check for network ready event/signal */
    /* This should listen to network stack events */
    
    if(k_uptime_get() >= timeout_end) {

        LOG_DBG("Network wait timeout, proceeding to SNTP sync");
        return &state_sync_sntp;
    }
    k_sleep(K_MSEC(100));
    return NULL; //stay in this state 
}

static const state_handler_t *state_sync_sntp_handler(struct time_mgr_context *ctx){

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
        return &state_maintain;
    }

    LOG_WRN("SNTP sync failed: %d", ret);
    publish_failure_event(TIME_SYNC_SOURCE_SNTP, ret, ctx->retry_count);
    
    ctx->retry_count++;
    if(ctx->retry_count >= ctx->config.max_retries) {

        LOG_ERR("Max SNTP retries reached");
        return &state_error;
    }
    
    k_sleep(K_SECONDS(ctx->config.retry_interval_sec));
    return NULL; /* Stay in this state for retry */
}

static const state_handler_t *state_maintain_handler(time_mgr_context_t *ctx) {

    int ret;
    int64_t now = k_uptime_get();
    if (ctx->state_just_entered) {

        LOG_INF("Entering maintenance mode - next sync in %d sec",
                ctx->config.sntp_interval_sec);
    }
    
    // Check for manual sync trigger 
    ret = k_sem_take(&ctx->sync_trigger_sem, K_NO_WAIT);
    if(ret == 0) {

        LOG_INF("Manual sync triggered for source: %d", ctx->requested_source);
        
        switch (ctx->requested_source) {
        case TIME_SYNC_SOURCE_LTE_MODEM:
            ctx->retry_count = 0;
            return &state_sync_lte;
        case TIME_SYNC_SOURCE_SNTP:
            ctx->retry_count = 0;
            return &state_sync_sntp;
        default:
            LOG_WRN("Unknown sync source requested: %d", ctx->requested_source);
            break;
        }
    }
    // Check if it's time for periodic sync 
    if(now >= ctx->next_sync_time) {

        LOG_INF("Periodic SNTP sync due");
        ctx->retry_count = 0;
        return &state_sync_sntp;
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

        LOG_WRN("RTC timestamp invalid or too old: %ld", timestamp);
        return -EINVAL;
    }
    return set_system_time(ctx, (int64_t)timestamp * 1000, 
                          TIME_SYNC_SOURCE_RTC_BACKUP);
}

static int sync_from_lte(time_mgr_context_t *ctx) {

    /* TODO: Implement LTE modem time query */
    /* This is highly modem-specific */
    
    /* Example for nRF9160:
     * 1. Send AT+CCLK?
     * 2. Parse response: +CCLK: "yy/MM/dd,hh:mm:ss±zz"
     * 3. Convert to Unix timestamp
     * 4. Call set_system_time()
     */
    LOG_DBG("LTE sync not implemented");
    return -ENOTSUP;
}

static int sync_from_sntp(time_mgr_context_t *ctx) {

    struct sntp_time sntp_time;
    int64_t timestamp_ms;
    struct sntp_ctx sntp_ctx;
    int ret;
    // Initialize SNTP context 
    ret = sntp_init(&sntp_ctx, ctx->config.sntp_server,
                    strlen(ctx->config.sntp_server));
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
    return set_system_time(ctx, timestamp_ms, TIME_SYNC_SOURCE_SNTP);
}

static int set_system_time(time_mgr_context_t *ctx, 
    int64_t timestamp_ms, enum time_sync_source source) {

    struct timespec ts;
    int ret;
    int64_t drift_ms = 0;
    bool drift_detected = false;
    
    // Check for drift if already synced
    if (ctx->status.is_synced && ctx->config.enable_drift_detection) {

        int64_t current_time;
        time_manager_get_time(&current_time);
        drift_ms = timestamp_ms - current_time;
        
        if(llabs(drift_ms) > ctx->config.drift_threshold_ms) {

            LOG_WRN("Time drift detected: %lld ms", drift_ms);
            drift_detected = true;
            ctx->stats.total_drift_ms += drift_ms;
            
            /* Publish drift event */
            struct time_drift_event *evt = new_time_drift_event();
            evt->drift_ms = drift_ms;
            evt->old_source = ctx->status.current_source;
            evt->new_source = source;
            APP_EVENT_SUBMIT(evt);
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
    
    ctx->status.current_source = source;
    ctx->status.is_synced = true;
    ctx->status.last_sync_uptime = k_uptime_get();
    ctx->status.current_timestamp_ms = timestamp_ms;
    ctx->status.sync_count++;
    
    // Publish sync event 
    publish_sync_event(source, timestamp_ms, !ctx->first_sync_done);
    
    if(!ctx->first_sync_done) {

        LOG_INF("First time sync completed!");
        ctx->first_sync_done = true;
    }
    return 0;
}

/*===========================================================================
 * Event Publishing
 *===========================================================================*/

static void publish_sync_event(enum time_sync_source source, int64_t timestamp_ms,
                               bool first_sync) {

    struct time_synced_event *event = new_time_synced_event();
    
    event->source = source;
    event->timestamp_ms = timestamp_ms;
    event->uptime_at_sync = k_uptime_get();
    event->accuracy_ms = (source == TIME_SYNC_SOURCE_SNTP) ? 100 : 1000;
    event->first_sync = first_sync;
    
    APP_EVENT_SUBMIT(event);
    
    LOG_INF("Time synced from %d: %lld ms (first=%d)", 
            source, timestamp_ms, first_sync);
}

static void publish_failure_event(enum time_sync_source source, int error,
                                  uint8_t retry_count) {

    struct time_sync_failed_event *event = new_time_sync_failed_event();
    
    event->source = source;
    event->error_code = error;
    event->retry_count = retry_count;
    
    APP_EVENT_SUBMIT(event);
    
    LOG_WRN("Time sync failed: source=%d, error=%d, retry=%d",
            source, error, retry_count);
}

/*===========================================================================
 * Public API Implementation
 *===========================================================================*/

int time_manager_init(const struct time_manager_config *config) {

    k_tid_t tid;
    if (config) {
        memcpy(&mgr_ctx.config, config, sizeof(struct time_manager_config));
    } else {
        memcpy(&mgr_ctx.config, &default_config, sizeof(struct time_manager_config));
    }
    
    // manual sync trigger semaphore
    k_sem_init(&mgr_ctx.sync_trigger_sem, 0, 1);
    
    // Initialize RTC device 
    mgr_ctx.rtc_dev = DEVICE_DT_GET_OR_NULL(DT_ALIAS(rtc));
    if(mgr_ctx.rtc_dev && !device_is_ready(mgr_ctx.rtc_dev)) {

        LOG_WRN("RTC device not ready");
        mgr_ctx.rtc_dev = NULL;
    } else if (mgr_ctx.rtc_dev) {

        LOG_INF("RTC device ready");
    }

    mgr_ctx.status.current_source = TIME_SYNC_SOURCE_NONE;
    mgr_ctx.status.is_synced = false;
    mgr_ctx.status.current_state_name = "NONE";
    
    tid = k_thread_create(&mgr_ctx.thread,
                          mgr_ctx.stack,
                          TIME_MANAGER_STACK_SIZE,
                          time_manager_thread,
                          NULL, NULL, NULL,
                          TIME_MANAGER_THREAD_PRIORITY,
                          0,
                          K_NO_WAIT);
    
    k_thread_name_set(tid, "time_manager");
    LOG_INF("Time manager initialized (SNTP: %s, interval: %d sec)",
            mgr_ctx.config.sntp_server,
            mgr_ctx.config.sntp_interval_sec);
    return 0;
}


int time_manager_trigger_sync(enum time_sync_source source) {

    mgr_ctx.requested_source = source;
    k_sem_give(&mgr_ctx.sync_trigger_sem);
    LOG_INF("Manual sync triggered for source %d", source);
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
