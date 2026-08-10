# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
set(ZEPHYR_EXTRA_MODULES
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/tas2563
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/adpd188
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/esp_hosted
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/cd4066b
    ${CMAKE_CURRENT_SOURCE_DIR}/modules/quectel-bg9xx
)
# set(ZEPHYR_EXTRA_MODULES "${CMAKE_CURRENT_SOURCE_DIR}/modules/tas2563")
# list(APPEND ZEPHYR_EXTRA_MODULES "${CMAKE_CURRENT_SOURCE_DIR}/modules/tas2563")
# list(APPEND ZEPHYR_EXTRA_MODULES "${CMAKE_CURRENT_SOURCE_DIR}/modules/adpd188")
# list(APPEND ZEPHYR_EXTRA_MODULES "${CMAKE_CURRENT_SOURCE_DIR}/modules/esp_hosted")
# list(APPEND ZEPHYR_EXTRA_MODULES "${CMAKE_CURRENT_SOURCE_DIR}/modules/cd4066b")
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(goodEgg-RT685)

target_include_directories(app PRIVATE include)

target_sources(app PRIVATE src/services/net_manager.c src/services/lte_service.c src/services/wifi_credentials.c src/services/wifi_service.c src/services/mqtt_manager.c src/services/time_manager.c src/app/mqtt_over_lte_test.c)

