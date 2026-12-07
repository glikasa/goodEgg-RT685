/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * ESP-IDF log macros that upstream sources use but upstream's non-IDF log
 * shim (port/idf_components/log/include/esp_log.h) does not provide.
 * Force-included into the affected upstream files only; see CMakeLists.txt.
 */

#ifndef ESP_LOG_COMPAT_H_
#define ESP_LOG_COMPAT_H_

#include "esp_log.h"

#ifndef ESP_LOG_BUFFER_HEX_LEVEL
#define ESP_LOG_BUFFER_HEX_LEVEL(tag, buffer, len, level)                                         \
	ESP_LOG_BUFFER_HEXDUMP(tag, buffer, len, level)
#endif

#endif /* ESP_LOG_COMPAT_H_ */
