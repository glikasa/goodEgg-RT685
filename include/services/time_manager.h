// time_manager.h
#ifndef TIME_MANAGER_H
#define TIME_MANAGER_H

#include <zephyr/kernel.h>
#include <time.h>
#include "time_events.h"

/** Time manager configuration */
struct time_manager_config {

    uint32_t sntp_interval_sec;

    uint32_t retry_interval_sec;

    uint32_t lte_timeout_sec;

    const char *sntp_server;

    uint8_t max_retries;

    int32_t drift_threshold_ms;

    bool enable_drift_detection;
};

/** Time manager status */
struct time_manager_status {

    enum time_sync_source current_source;

    bool is_synced;

    int64_t last_sync_uptime;

    int64_t current_timestamp_ms;

    uint32_t sync_count;

    uint32_t failure_count;

    const char *current_state_name;
};

int time_manager_init(const struct time_manager_config *config);
int time_manager_get_status(struct time_manager_status *status);
int time_manager_trigger_sync(enum time_sync_source source);
int time_manager_get_time(int64_t *timestamp_ms);

#endif
