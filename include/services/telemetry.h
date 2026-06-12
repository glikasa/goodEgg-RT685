#ifndef __TELEMETRY__
#define __TELEMETRY__

#include <stdint.h>
#include <stdbool.h>

typedef enum {

    //Humiditity and Temperature sensor
    TI_HDC2080_SENSOR = 0x00,

    //OPT3001 Light sensor
    TI_OPT3001_SENSOR,

    //ADXL363 Accelerometer sensor
    TI_ADXL363_SENSOR,

    //DRV5032 Hall Effect sensor
    TI_DRV5032_SENSOR,

    SPARKFUN_BME680_SENSOR,

    BATTERY_MONITOR,

    SENSIRION_SCD14_SENSOR,

    //Should be the last entry in the enum
    NUM_SENSORS

}sensor_id_t;

typedef enum {

    TEMPERATURE = 0x00,

    HUMIDITY,

    CO2,

    GYROSCOPE,

    SOUND,

    PRESSURE,

    GAS_RESISTATNCE,

    BATTERY_VOLTAGE,

    //Should be the last entry in the enum
    NUM_PARAMETERS

}param_id_t;

typedef enum {

    SIZE_1_BYTE,

    SIZE_2_BYTE,

    SIZE_4_BYTE,

    SIZE_VARIABLE

}size_code_t;

typedef struct {

    //Primitive size
    size_code_t size_code;

    //Array elements primitive size
    size_code_t array_elem_size_code;

    //Parameter has nested array
    bool array_is_nested;

    /*
     *Element count
     *Represent the number of elements in the parameter- i.e
     *1 if parameter element is primitive
     *Number of elements in an array for 1 dimensional array
     *Number of elements of the outer array for 2nd dimensional array
     * */
    uint16_t elem_count;

    //Sub array elements count, valid only if array_is_nested is true
    uint16_t array_inner_count;

    uint16_t total_bytes;

} param_desc_t;

typedef bool (*sensor_data_handler_t)(uint8_t* out_buffer, param_desc_t* param_desc);

typedef bool (*sensor_init_handler_t)(void *handle);

typedef bool (*sensor_destroy_handler_t)(void *handle);

typedef struct {

    bool is_active;

    uint8_t param_id;

    uint16_t log_interval_msec;

    uint32_t last_log_msec;

    sensor_data_handler_t data_handler;

} param_task_t;

typedef struct {

    bool is_active;

    uint8_t sensor_id;

    uint8_t total_params;

    param_task_t params[NUM_PARAMETERS];

	sensor_init_handler_t init_handler;

	sensor_destroy_handler_t destroy_handler;

} sensor_node_t;



#endif
