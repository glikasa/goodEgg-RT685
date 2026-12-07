/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * esp_log on Zephyr: upstream ESP_LOGx() output goes to the Zephyr logging
 * subsystem under the "esp_hosted_mcu" module, prefixed with the upstream
 * tag. CONFIG_WIFI_ESP_HOSTED_UPSTREAM_LOG_LEVEL sets the threshold;
 * esp_log_level_set() can lower it at runtime.
 */

#include <stdarg.h>
#include <stdio.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "esp_log.h"

/* Filtering happens below against the upstream level. */
LOG_MODULE_REGISTER(esp_hosted_mcu, LOG_LEVEL_DBG);

#define LINE_MAX_LEN 160

static esp_log_level_t max_level = (esp_log_level_t)CONFIG_WIFI_ESP_HOSTED_UPSTREAM_LOG_LEVEL;

void esp_log_level_set(const char *tag, esp_log_level_t level)
{
	ARG_UNUSED(tag); /* one threshold for all upstream tags */
	max_level = level;
}

uint32_t esp_log_early_timestamp(void)
{
	return k_uptime_get_32();
}

void esp_log_writev(esp_log_level_t level, const char *tag, const char *format, va_list args)
{
	char line[LINE_MAX_LEN];

	if (level == ESP_LOG_NONE || level > max_level) {
		return;
	}

	vsnprintf(line, sizeof(line), format, args);

	switch (level) {
	case ESP_LOG_ERROR:
		LOG_ERR("%s: %s", tag, line);
		break;
	case ESP_LOG_WARN:
		LOG_WRN("%s: %s", tag, line);
		break;
	case ESP_LOG_INFO:
		LOG_INF("%s: %s", tag, line);
		break;
	default:
		LOG_DBG("%s: %s", tag, line);
		break;
	}
}

void esp_log_write(esp_log_level_t level, const char *tag, const char *format, ...)
{
	va_list args;

	va_start(args, format);
	esp_log_writev(level, tag, format, args);
	va_end(args);
}

void esp_log_buffer_hexdump_internal(const char *tag, const void *buffer, uint16_t buff_len,
				     esp_log_level_t level)
{
	if (!buffer || buff_len == 0 || level == ESP_LOG_NONE || level > max_level) {
		return;
	}

	switch (level) {
	case ESP_LOG_ERROR:
		LOG_HEXDUMP_ERR(buffer, buff_len, tag);
		break;
	case ESP_LOG_WARN:
		LOG_HEXDUMP_WRN(buffer, buff_len, tag);
		break;
	case ESP_LOG_INFO:
		LOG_HEXDUMP_INF(buffer, buff_len, tag);
		break;
	default:
		LOG_HEXDUMP_DBG(buffer, buff_len, tag);
		break;
	}
}

void print_hex_dump(uint8_t *buff, uint16_t rx_len, char *human_str)
{
	esp_log_buffer_hexdump_internal(human_str ? human_str : "hex", buff, rx_len,
					ESP_LOG_INFO);
}
