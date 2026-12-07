# SPDX-License-Identifier: Apache-2.0
#
# ESP-Hosted Wi-Fi over SDIO, built from three layers:
#   esp-hosted-mcu/  upstream host stack (git submodule), compiled unmodified
#   port/            Zephyr implementation of the eh_host_port_* contract and
#                    of the IDF services upstream expects (esp_event, esp_log,
#                    esp_timer)
#   esp_hosted_wifi.c  Zephyr net_if + wifi_mgmt driver on top of the stack

set(EH ${ZEPHYR_ESP_HOSTED_MODULE_DIR}/esp-hosted-mcu)
if(NOT EXISTS ${EH}/host/eh_host_core)
  message(FATAL_ERROR
    "esp-hosted-mcu not found at ${EH}.\n"
    "Run: git submodule update --init modules/esp_hosted/esp-hosted-mcu && "
    "git -C modules/esp_hosted/esp-hosted-mcu submodule update --init "
    "common/serializers/third_party/msg_codec/protobuf-c "
    "port/idf_components/esp_wifi_remote/esp_wifi_remote")
endif()

# ── Upstream configuration (sdkconfig.h) ────────────────────────────────
set(EH_CFG_DIR ${CMAKE_CURRENT_BINARY_DIR}/config)

if(CONFIG_WIFI_ESP_HOSTED_CP_ESP32C5)
  set(eh_cp_target ESP32C5)
elseif(CONFIG_WIFI_ESP_HOSTED_CP_ESP32C6)
  set(eh_cp_target ESP32C6)
elseif(CONFIG_WIFI_ESP_HOSTED_CP_ESP32C61)
  set(eh_cp_target ESP32C61)
else()
  set(eh_cp_target ESP32)
endif()

set(eh_cfg_gen ${CMAKE_CURRENT_SOURCE_DIR}/config/gen_sdkconfig.py)
set(eh_cfg_defaults ${CMAKE_CURRENT_SOURCE_DIR}/config/sdkconfig.defaults)
execute_process(
  COMMAND ${PYTHON_EXECUTABLE} ${eh_cfg_gen} ${EH} ${eh_cfg_defaults} ${EH_CFG_DIR}
          CONFIG_SLAVE_IDF_TARGET_${eh_cp_target}=y
  RESULT_VARIABLE eh_cfg_rc
)
if(NOT eh_cfg_rc EQUAL 0)
  message(FATAL_ERROR "esp-hosted: sdkconfig.h generation failed")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  ${eh_cfg_gen} ${eh_cfg_defaults})

# The same configuration as CMake variables (CONFIG_ESP_HOSTED_*), used below
# to compile the optional features it enables.
include(${EH_CFG_DIR}/sdkconfig.cmake)

# ── Library ─────────────────────────────────────────────────────────────
zephyr_library_named(esp_hosted)

set(EH_FEAT ${EH}/host/features)
set(EH_WR ${EH}/port/idf_components/esp_wifi_remote/esp_wifi_remote/components/esp_wifi_remote)

zephyr_library_sources(
  # common: framing, mempool, protobuf
  ${EH}/common/eh_common/src/eh_check.c
  ${EH}/common/eh_frame/src/eh_frame.c
  ${EH}/common/eh_mempool/src/eh_mempool_ll.c
  ${EH}/common/eh_mempool/src/eh_mempool.c
  ${EH}/common/serializers/eh_proto_v2/src/gen_v2.c
  ${EH}/common/serializers/eh_proto_v2/src/gen_v2_names.c
  ${EH}/common/serializers/eh_proto_v2/src/eh_rpc_id_map_v2_asserts.c
  ${EH}/common/serializers/third_party/msg_codec/protobuf-c/protobuf-c/protobuf-c.c

  # RPC engine + RPC V2 encoding
  ${EH_FEAT}/eh_host_feat_rpc/src/eh_host_feat_rpc.c
  ${EH_FEAT}/eh_host_feat_rpc/src/eh_host_feat_rpc_tx.c
  ${EH_FEAT}/eh_host_feat_rpc/src/eh_host_feat_rpc_rx.c
  ${EH_FEAT}/eh_host_feat_rpc/src/eh_host_feat_rpc_uid.c
  ${EH_FEAT}/eh_host_feat_rpc/src/eh_host_feat_rpc_evt.c
  ${EH_FEAT}/eh_host_feat_rpc_ext_v2/src/eh_host_feat_rpc_ext_v2.c
  ${EH_FEAT}/eh_host_feat_rpc_ext_v2/src/eh_host_feat_rpc_ext_v2_pack.c
  ${EH_FEAT}/eh_host_feat_rpc_ext_v2/src/eh_host_feat_rpc_ext_v2_decode.c
  ${EH_FEAT}/eh_host_feat_rpc_ext_v2/src/eh_host_feat_rpc_ext_v2_api_common.c
  ${EH_FEAT}/eh_host_feat_rpc_ext_v2/src/feature_control_req.c
  ${EH_FEAT}/eh_host_feat_rpc_ext_v2/src/feature_control_resp_evt.c

  # features: system (fw version, MAC, OTA) and Wi-Fi
  ${EH_FEAT}/eh_host_feat_system/src/eh_host_feat_system.c
  ${EH_FEAT}/eh_host_feat_system/src/eh_host_sys.c
  ${EH_FEAT}/eh_host_feat_system/src/eh_host_cp_ota.c
  ${EH_FEAT}/eh_host_feat_system/src/eh_host_feat_ota_v2_req.c
  ${EH_FEAT}/eh_host_feat_system/src/eh_host_feat_ota_v2_resp_evt.c
  ${EH_FEAT}/eh_host_feat_system/src/eh_host_feat_system_v2_req.c
  ${EH_FEAT}/eh_host_feat_system/src/eh_host_feat_system_v2_resp_evt.c
  ${EH_FEAT}/eh_host_feat_wifi/src/eh_host_feat_wifi.c
  ${EH_FEAT}/eh_host_feat_wifi/src/eh_host_wifi.c
  ${EH_FEAT}/eh_host_feat_wifi/src/eh_host_feat_wifi_v2_req.c
  ${EH_FEAT}/eh_host_feat_wifi/src/eh_host_feat_wifi_v2_resp_evt.c

  # core, auto-init registry, compat surface
  ${EH}/host/eh_host_autoinit/src/eh_host_auto_init.c
  ${EH}/host/eh_host_core/src/eh_host_core.c
  ${EH}/host/eh_host_core/src/eh_host_core_auto_init.c
  ${EH}/host/eh_host_core/src/eh_host_core_event_bases.c
  ${EH}/host/eh_host_core/src/eh_host_core_bringup_glue.c
  ${EH}/host/eh_host_core/src/mcu/eh_host_core_bringup_mcu.c
  # (eh_host_idf_idempotent_wraps.c is ESP-IDF only: it relies on --wrap;
  #  port/esp_event_zephyr.c is idempotent by itself)
  ${EH}/host/compat/src/esp_hosted_compat.c

  # MCU transport over SDIO
  ${EH}/host/mcu/eh_host_mcu_vserial/src/eh_host_mcu_vserial.c
  ${EH}/host/mcu/eh_host_mcu_transport/src/eh_host_mcu_transport_init.c
  ${EH}/host/mcu/eh_host_mcu_transport/src/eh_host_mcu_transport_channels.c
  ${EH}/host/mcu/eh_host_mcu_transport/src/eh_host_mcu_wifi_remote_glue.c
  ${EH}/host/mcu/eh_host_mcu_transport/src/eh_host_raw_tp_stats.c
  ${EH}/host/mcu/eh_host_mcu_transport/src/eh_host_pkt_stats.c
  ${EH}/host/mcu/eh_host_mcu_transport/src/eh_host_mcu_transport_state.c
  ${EH}/host/mcu/eh_host_mcu_transport/src/eh_host_mcu_transport_init_event.c
  ${EH}/host/mcu/eh_host_mcu_transport/src/eh_host_mcu_transport_send_caps.c
  ${EH}/host/mcu/eh_host_mcu_transport/src/eh_host_mcu_hci.c
  ${EH}/host/mcu/eh_host_mcu_transport/src/eh_host_bus_sdio.c

  # OS-independent pieces of upstream's ports
  ${EH}/port/os/idf/src/eh_host_port_transport_config.c
  ${EH}/port/os/idf/src/eh_host_port_transport_defaults.c
  ${EH}/port/idf_components/log/src/esp_err.c
  # weak WIFI_EVENT base and the globals WIFI_INIT_CONFIG_DEFAULT() references
  ${EH_WR}/esp_wifi_remote.c

  # Zephyr port + driver
  port/eh_host_port_os.c
  port/eh_host_port_hw.c
  port/eh_host_port_sdio.c
  port/esp_event_zephyr.c
  port/esp_log_zephyr.c
  port/esp_timer_zephyr.c
  esp_hosted_cp.c
  esp_hosted_wifi.c
)

zephyr_library_include_directories(
  ${EH_CFG_DIR}
  port
  ${EH}/host/eh_host_config/include
  ${EH}/port/os/include
  ${EH}/common/eh_common/include
  ${EH}/common/eh_frame/include
  ${EH}/common/eh_mempool/include
  ${EH}/common/eh_tlv/include
  ${EH}/common/serializers/eh_proto_v2/include
  ${EH}/common/serializers/third_party/msg_codec/include
  ${EH}/common/serializers/third_party/msg_codec/protobuf-c
  ${EH_FEAT}/eh_host_feat_rpc/include
  ${EH_FEAT}/eh_host_feat_rpc/src
  ${EH_FEAT}/eh_host_feat_rpc_ext_v2/include
  ${EH_FEAT}/eh_host_feat_rpc_ext_v2/src
  ${EH_FEAT}/eh_host_feat_system/include
  ${EH_FEAT}/eh_host_feat_system/src
  ${EH_FEAT}/eh_host_feat_wifi/include
  ${EH_FEAT}/eh_host_feat_wifi/src
  ${EH}/host/eh_host_autoinit/include
  ${EH}/host/eh_host_core/include
  ${EH}/host/eh_host_core/src
  ${EH}/host/compat/include
  ${EH}/host/mcu/eh_host_mcu_transport/include
  ${EH}/host/mcu/eh_host_mcu_transport/src
  ${EH}/host/mcu/eh_host_mcu_vserial/include
  # IDF-shape headers for non-IDF hosts
  ${EH}/port/idf_components/utils/include
  ${EH}/port/idf_components/log/include
  ${EH}/port/idf_components/esp_event/include
  ${EH}/port/idf_components/esp_timer/include
  ${EH}/port/idf_components/esp_system/include
  ${EH}/port/idf_components/esp_netif/include  # types only, referenced by Wi-Fi headers
  ${EH}/port/idf_components/esp_wifi_remote/include
  ${EH_WR}/idf_v6.1/include/injected
  ${EH_WR}/idf_v6.1/include
  ${EH_WR}/include
)

zephyr_library_compile_options(
  "SHELL:-include eh_host_port_master_config.h"
)
zephyr_library_compile_definitions(
  # esp_log.h compile-time ceiling for upstream ESP_LOGx() calls
  CONFIG_LOG_MAXIMUM_LEVEL=${CONFIG_WIFI_ESP_HOSTED_UPSTREAM_LOG_LEVEL}
)

# Optional Wi-Fi extensions: compiled when upstream's configuration enables
# them (upstream's RPC code then includes their message-id tables).
if(CONFIG_ESP_HOSTED_HOST_FEAT_WIFI_EXT_ITWT_READY)
  set(eh_itwt ${EH_FEAT}/eh_host_feat_wifi_ext_itwt)
  zephyr_library_sources(
    ${eh_itwt}/src/eh_host_feat_wifi_ext_itwt.c
    ${eh_itwt}/src/eh_host_wifi_itwt.c
    ${eh_itwt}/src/eh_host_feat_wifi_ext_itwt_v2_req.c
    ${eh_itwt}/src/eh_host_feat_wifi_ext_itwt_v2_resp_evt.c
  )
  zephyr_library_include_directories(${eh_itwt}/include ${eh_itwt}/src)
endif()

# Upstream's non-IDF log shim lacks some IDF macros these files use.
set_source_files_properties(
  ${EH}/host/mcu/eh_host_mcu_transport/src/eh_host_bus_sdio.c
  PROPERTIES COMPILE_OPTIONS "-include;${CMAKE_CURRENT_SOURCE_DIR}/port/esp_log_compat.h"
)

# EH_HOST_FEAT_REGISTER() descriptors, walked by eh_host_auto_init_features()
zephyr_linker_sources(ROM_SECTIONS port/eh_host_feat_descs.ld)
