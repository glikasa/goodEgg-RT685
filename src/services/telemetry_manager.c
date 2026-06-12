
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/zbus/zbus.h>
#include <zephyr/logging/log.h>
#include <stdint.h>
#include "telemetry.h"


LOG_MODULE_REGISTER(clock_sem_demo, LOG_LEVEL_INF);

#define PARAM_SIZE_MASK         0xC0

#define PARAM_ID_MASK           0x3F

#define MAX_SLEEP_MSEC          0xFFFFFFFF // Max 32-bit value
//
#define MAX_LOG_BUFFER_SIZE     1024

//Log buffer
static uint8_t log_buffer[MAX_LOG_BUFFER_SIZE];

//Parameter buffer
static uint8_t param_buffer[512];

//Global system sensor data structure
static sensor_node_t system_sensors[NUM_SENSORS];


//Semaphore used by the telemtry manager thread 
K_SEM_DEFINE(telemtry_mgr_wakeup_sem, 0, 1);


/* Track if the wakeup source was actually the clock */
static volatile bool clock_sync_event = false;

struct clock_sync_msg {
    uint64_t epoch_time_ms;
};

void clock_sync_event_callback(const struct zbus_channel *chan);

ZBUS_LISTENER_DEFINE(clock_sync_lis, clock_sync_event_callback);

/*Define the Channel, pointing to our listener */
ZBUS_CHAN_DEFINE(clock_sync_chan,
                 struct clock_sync_msg,
                 NULL, 
                 NULL,                  
                 ZBUS_OBSERVERS(clock_sync_lis), /* Notifies the listener callback */
                 ZBUS_MSG_INIT(0)       
);

void clock_sync_event_callback(const struct zbus_channel *chan){

    if (chan == &clock_sync_chan) {

        clock_sync_event = true;
        k_sem_give(&telemtry_mgr_wakeup_sem);
    }
}


static uint16_t encode_param(const uint8_t *in_buf, uint8_t *out_buf, uint8_t param_id, param_desc_t *param_desc) {

    uint8_t *ptr = out_buf;
    uint8_t param_elem_size_bytes;
    uint32_t total_elements = 1; // Default to 1 for standard primitives

    //Encode Base Header
    *ptr++ = (param_desc->size_code << 6) | (param_id & 0x3F);

    //Encode Metadata and Calculate Total Elements
    if(param_desc->size_code == SIZE_VARIABLE) {

        // Maps 0->1, 1->2, 2->4
        param_elem_size_bytes = (1 << param_desc->array_elem_size_code);

        if (!param_desc->array_is_nested) {

            total_elements = param_desc->elem_count;

            // Flat Array Metadata
            if (param_desc->elem_count <= 31) {
                *ptr++ = (param_desc->array_elem_size_code << 5) | (param_desc->elem_count & 0x1F);
            } else {
                *ptr++ = 0x80 | (param_desc->array_elem_size_code << 5) | ((param_desc->elem_count >> 8) & 0x0F);
                *ptr++ = param_desc->elem_count & 0xFF;
            }
        } else {
            // Nested arrays: Total elements is outer * inner
            total_elements = param_desc->elem_count * param_desc->array_inner_count;

            // Outer Array Metadata (Size field = SIZE_VARIABLE to indicate nesting)
            if (param_desc->elem_count <= 31) {
                *ptr++ = (SIZE_VARIABLE << 5) | (param_desc->elem_count & 0x1F);
            } else {
                *ptr++ = 0x80 | (SIZE_VARIABLE << 5) | ((param_desc->elem_count >> 8) & 0x0F);
                *ptr++ = param_desc->elem_count & 0xFF;
            }

            // Inner Array Metadata
            if (param_desc->array_inner_count <= 31) {

                *ptr++ = (param_desc->array_elem_size_code << 5) | (param_desc->array_inner_count & 0x1F);
            } else {

                *ptr++ = 0x80 | (param_desc->array_elem_size_code << 5) | ((param_desc->array_inner_count >> 8) & 0x0F);
                *ptr++ = param_desc->array_inner_count & 0xFF;
            }
        }
    } else {
        // Standard Primitives
        param_elem_size_bytes = (1 << param_desc->size_code);
        total_elements = 1;
    }

    int tot_bytes = param_elem_size_bytes * total_elements;
    memcpy(ptr, in_buf, tot_bytes);
    return ptr - out_buf;
}


static int64_t run_acquisition_loop() {

    int64_t cur_time_msec = k_uptime_get();

    int64_t next_wakeup_delay_msec = MAX_SLEEP_MSEC;

    uint8_t sensor_count, param_count;
    uint8_t *ptr = log_buffer + 1; //because log_buffer[0] is for number of sensors
    uint8_t *sensor_id_ptr, *param_count_ptr;
    sensor_count = 0;
    for(int s = 0; s < NUM_SENSORS; s++) {

        sensor_node_t* sensor = &system_sensors[s];
        if (!sensor->is_active) continue;

        param_count = 0;

        //reserve 2 bytes for sensor_id and paremeter_count fields
        sensor_id_ptr = ptr ++;
        param_count_ptr = ptr ++;

        for(int p = 0; p < sensor->total_params; p++) {

            param_task_t* param = &sensor->params[p];
            if(!param->is_active) continue;

            int64_t elapsed = cur_time_msec - param->last_log_msec;

            //check if parameter is due now
            if(elapsed >= param->log_interval_msec) {

                param_desc_t meta;
                if(param->data_handler(param_buffer, &meta)) {

                    ptr += encode_param(param_buffer, ptr, param->param_id, &meta);
                    param_count++;
                }

                // add the interval to last_sample to prevent timer drift!
                param->last_log_msec += param->log_interval_msec;

                // Recalculate elapsed because we just advanced the last_sample_ms
                elapsed = cur_time_msec - param->last_log_msec;
            }

            //calculate when this parameter needs to be sampled next
            int64_t time_until_next = param->log_interval_msec - elapsed;

            //keep track of the smallest delay across all parameters
            if(time_until_next < next_wakeup_delay_msec) {

                next_wakeup_delay_msec = time_until_next;
            }

        }
        if(param_count){

            *sensor_id_ptr = sensor->sensor_id;
            *param_count_ptr = param_count;
            sensor_count ++;

        } else {

            //reclaim 2 bytes of memory reserved earlier for sensor_id,and paremeter_count
            ptr -= 2;
        }
    }
    if(ptr != log_buffer + 1) {

        log_buffer[0] = sensor_count;
        telemtry_log(log_buffer, ptr - log_buffer);
    }
    return next_wakeup_delay_msec;
}


static int sensor_bus_init(sensor_node_t *snode, int len) {

    for(int i = 0; i < len; i ++ ) {

        snode[i].init_handler(NULL);
    }
    return 0;
}

static int sensor_bus_destroy(sensor_node_t *snode, int len) {

    for(int i = 0; i < len; i ++ ) {

        snode[i].destroy_handler(NULL);
    }
    return 0;
}


static void* telemtry_manager_thread(void *p1, void *p2, void *p3) {

    //init_sensor_monitor_struct();
    if(sensor_bus_init()!= 0) {

        goto fatal_error;
    }

    int64_t delay_ms = MAX_SLEEP_SECS;

    for(;;) {

        int status = k_sem_take(&telemtry_mgr_wakeup_sem, K_MSEC(delay_ms));
        if(!status) {

            if (clock_sync_event) {

                clock_sync_event = false;
                zbus_chan_read(&clock_sync_chan, &clock_data);
                LOG_INF("Telemtry manager woke up by Clock Sync event!");
              // One of the the events has waken up the task - probably clock sync event
                sensor_node_init(k_uptime_get());
            }
        }
        delay_ms = run_acquisition_loop();
    }
    fatal_error:
       while(1);
}

K_THREAD_DEFINE(telemtry_thread_id, 1024, telemtry_manager_thread, NULL, NULL, NULL, 5, 0, 0);

