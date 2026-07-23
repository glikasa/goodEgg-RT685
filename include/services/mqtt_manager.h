#ifndef __MQTT_MANAGER__
#define __MQTT_MANAGER__

#include <stdint.h>
#include <stdlib.h>
#include <stdbool.h>
#include <zephyr/net/mqtt.h>

int mqtt_manager_publish(const char *topic, const uint8_t *payload, size_t len, enum mqtt_qos qos);

#endif
