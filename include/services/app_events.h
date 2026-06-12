#ifndef APP_EVENTS_H_
#define APP_EVENTS_H_

#include <zephyr/kernel.h>
#include <zephyr/zbus/zbus.h>


/*
 * Event Type Definitions
 */


//clock synchronization event
typedef struct {

    uint64_t epoch_ms;

    uint32_t accuracy_ns;

} evt_clock_sync_t;

//LTE Modem ready event
typedef struct {

    char imei[16];

    int16_t rsrp_dbm;

} evt_lte_ready_t;

//Network ready event
typedef struct {

    char ip_address[46]; // Accommodates IPv6 
    
    uint8_t iface_index;

} evt_net_ready_t;

typedef struct {

    uint8_t target_state; // e.g., PM_STATE_SUSPEND_TO_RAM 
    
    bool low_battery_warning;

} evt_pwr_mgmt_t;


typedef enum {

    APP_EVENT_CLOCK_SYNCHRONIZED,

    APP_EVENT_LTE_MODEM_READY,

    APP_EVENT_NETWORK_READY,

    APP_EVENT_POWER_MANAGEMENT,

    APP_EVENT_COUNT //Keeps track of total events 
    
} app_event_id_t;

typedef union {

    evt_clock_sync_t clock_sync;

    evt_lte_ready_t lte_ready;

    evt_net_ready_t net_ready;

    evt_pwr_mgmt_t pwr_mgmt;

} app_event_data_t;

typedef struct {

    app_event_id_t id;

    app_event_data_t data;

} app_event_t;

/*
 *  ZBus Channel Declaration
 */
ZBUS_CHAN_DECLARE(app_event_chan);


/**
 * @brief Publish an application event.
 * @param _id    The app_event_id_t enum value.
 * @param _field The union field name to populate.
 * @param ...    The designated initializer list for the payload structure.
 */
#define app_event_publish(_id, _field, ...)                                  \
    do {                                                                     \
        app_event_t _evt = {                                                 \
            .id = _id,                                                       \
            .data._field = { __VA_ARGS__ }                                   \
        };                                                                   \
        int ret = zbus_chan_pub(&app_event_chan, &_evt, K_MSEC(100));        \
        if (ret) {                                                           \
            CODE_UNREACHABLE;                                                \
        }                                                                    \
    } while (0)

#endif /* APP_EVENTS_H_ */
