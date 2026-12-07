# ESP-Hosted Wi-Fi driver (esp-hosted-mcu, SDIO)

Zephyr Wi-Fi offload driver for an ESP32 co-processor running
[esp-hosted-mcu](https://github.com/espressif/esp-hosted-mcu) firmware
(RPC V2). The co-processor runs Wi-Fi; Zephyr runs IP over two Ethernet-L2
interfaces, `sta_if` and `sap_if`.

## Layout

```
modules/esp_hosted/
├── esp-hosted-mcu/          upstream, git submodule, compiled unmodified
└── drivers/esp_hosted/
    ├── esp_hosted_wifi.c    Zephyr side: net_if, wifi_mgmt ops, events
    ├── esp_hosted_cp.[ch]   ESP side: eh_host_* RPCs and ESP-IDF types,
    │                        behind a neutral C API (the two Wi-Fi header
    │                        sets clash, so no file includes both)
    ├── port/                Zephyr implementation of upstream's port layer
    │   ├── eh_host_port_os.c     tasks (static pool), mutex/cond/sem/queue
    │   ├── eh_host_port_hw.c     DMA buffers, reset GPIO (devicetree)
    │   ├── eh_host_port_sdio.c   Zephyr SD stack, card IRQ + poll fallback
    │   ├── esp_event_zephyr.c    esp_event loop on a Zephyr thread
    │   ├── esp_timer_zephyr.c    esp_timer on k_timer + dispatcher thread
    │   └── esp_log_zephyr.c      ESP_LOGx -> Zephyr logging (esp_hosted_mcu)
    └── config/
        ├── sdkconfig.defaults    upstream host configuration
        └── gen_sdkconfig.py      evaluates upstream's Kconfig at CMake time
```

Upstream's `sdkconfig.h` is generated into the build directory from
`config/sdkconfig.defaults` plus the co-processor chip selected in Zephyr
Kconfig, using the Kconfig parser vendored in esp-hosted-mcu.

## Setup

```sh
git submodule update --init modules/esp_hosted/esp-hosted-mcu
git -C modules/esp_hosted/esp-hosted-mcu submodule update --init \
    common/serializers/third_party/msg_codec/protobuf-c \
    port/idf_components/esp_wifi_remote/esp_wifi_remote
```

## Co-processor firmware

Build upstream's station example for the chip on the board (ESP-IDF >= 5.5):

```sh
cd modules/esp_hosted/esp-hosted-mcu/examples/wifi/sta/cp
idf.py set-target esp32c6   # must match CONFIG_WIFI_ESP_HOSTED_CP_TARGET
idf.py build flash
```

Its defaults already give what this driver expects: SDIO transport, host type
MCU, RPC V2, network split off. Host and co-processor must come from the same
esp-hosted-mcu revision: the RPC version is checked during the handshake and a
mismatch makes the co-processor abort.

## Configuration

| Kconfig | Default | |
|---|---|---|
| `WIFI_ESP_HOSTED_CP_TARGET` | ESP32 | ESP32, C5, C6 or C61 |
| `WIFI_ESP_HOSTED_SDIO_USE_IRQ` | y | SDIO card interrupt on DAT1 |
| `WIFI_ESP_HOSTED_SDIO_POLL_MS` | 100 (5 without IRQ) | interrupt-register poll safety net |
| `WIFI_ESP_HOSTED_THREAD_POOL_SIZE` / `_STACK_SIZE` | 8 / 4096 | slots for upstream's runtime threads |
| `WIFI_ESP_HOSTED_RESET_HOLD_MS` / `_BOOT_WAIT_MS` | 200 / 1500 | reset pulse and boot time |
| `WIFI_ESP_HOSTED_UPSTREAM_LOG_LEVEL` | 3 (info) | upstream ESP_LOGx threshold |

The SDIO clock and bus width come from the SDHC devicetree node
(`max-bus-freq`, `bus-width`); the reset line from `reset-gpios` on the
`espressif,esp-hosted-sdio` node.

## Bring-up checks

1. Log shows `SDIO card up: ...`: enumeration works (pull-ups, clock, reset).
2. Upstream logs the capability handshake, then `co-processor ready, STA MAC
   ...`: the RPC path works.
3. `wifi scan` / `wifi connect` from the shell, then DHCP on `sta_if`.

If step 2 stalls with `SDIO_USE_IRQ=y`, try `n`: it rules out a card interrupt
that never reaches the host.
