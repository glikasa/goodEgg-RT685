# ESP-Hosted on Zephyr: implementation notes

This document explains how the Zephyr ESP-Hosted driver in
`modules/esp_hosted/drivers/esp_hosted/` works, why it is built the way it is,
and where to look when something goes wrong. For setup steps and the list of
Kconfig options, see `README.md` in the same directory.

Status when this was written: the full `goodEgg/mimxrt685s/cm33` firmware
builds and links cleanly. It has **not yet been run on hardware**.

---

## 1. The problem being solved

The previous driver was a Zephyr port of Arduino's ESP-Hosted driver. It
spoke the *legacy* ESP-Hosted-FG protocol (fg-v0.0.5 / fg-v1.0.0):

- `CtrlMsg` protobuf messages, encoded with nanopb;
- RPC endpoints named `ctrlResp` / `ctrlEvnt`;
- legacy interface numbering (STA=0, AP=1, SERIAL=2, PRIV=4);
- a hand-written SDIO HAL that polled the ESP's interrupt register.

Espressif has moved ESP-Hosted-FG to legacy status. The current project is
**esp-hosted-mcu** (v3.x), which uses a different control protocol (RPC V2,
an ESP-IDF-style Wi-Fi API), a capability handshake at boot, new interface
numbering and new SDIO data-path modes. The old driver cannot talk to it.

There were two ways to support esp-hosted-mcu:

| Option | What it means | Verdict |
|---|---|---|
| Reimplement the protocol in the Zephyr driver | Write our own handshake, RPC V2 encoder (2,675-line `.proto`), SDIO framing | Large, fragile, and every upstream change has to be re-ported by hand |
| **Run upstream's host stack on Zephyr** | Compile esp-hosted-mcu's host code unmodified; implement only its OS port layer and a thin Zephyr adapter | **Chosen**: upstream owns the protocol, we own the Zephyr integration |

esp-hosted-mcu is designed for the second approach. Its host code talks to the
OS only through a "port" layer (`port/os/include/eh_host_port_*.h`). It ships
ports for ESP-IDF and Linux userspace; we added the Zephyr one.

---

## 2. Architecture

```
┌──────────────────────────────────────────────────────────────────────┐
│ Application (wifi_service.c, net_manager.c, ...)                     │
│   net_mgmt(NET_REQUEST_WIFI_CONNECT / SCAN / ...), sockets           │
├──────────────────────────────────────────────────────────────────────┤
│ Zephyr networking: wifi_mgmt, net_if "sta_if"/"sap_if", IP stack     │
├──────────────────────────────────────────────────────────────────────┤
│ esp_hosted_wifi.c        Zephyr side of the driver   [Zephyr headers]│
│        │  esp_hosted_cp.h  (plain C API, no ESP or Zephyr Wi-Fi types)│
│ esp_hosted_cp.c          ESP side of the driver      [ESP headers]   │
├──────────────────────────────────────────────────────────────────────┤
│ esp-hosted-mcu host stack (git submodule, unmodified)                │
│   eh_host_core · eh_host_feat_wifi · eh_host_feat_system             │
│   eh_host_feat_rpc(+_ext_v2) · protobuf-c · eh_frame · eh_tlv        │
│   eh_host_mcu_transport (SDIO bus driver, handshake, channels)       │
├──────────────────────────────────────────────────────────────────────┤
│ port/  Zephyr implementation of upstream's port layer                │
│   eh_host_port_os.c    eh_host_port_hw.c    eh_host_port_sdio.c      │
│   esp_event_zephyr.c   esp_timer_zephyr.c   esp_log_zephyr.c         │
├──────────────────────────────────────────────────────────────────────┤
│ Zephyr kernel · SD/SDIO stack · imx_usdhc SDHC driver · GPIO         │
└──────────────────────────────────────────────────────────────────────┘
                 │ SDIO (CMD52/CMD53, DAT1 card interrupt)
            ESP32 co-processor running esp-hosted-mcu firmware
```

### Files

```
modules/esp_hosted/
├── esp-hosted-mcu/              upstream (submodule @ 833953f4)
└── drivers/esp_hosted/
    ├── CMakeLists.txt           builds upstream + port + driver as one library
    ├── Kconfig                  WIFI_ESP_HOSTED_* options
    ├── README.md                setup and options
    ├── IMPLEMENTATION.md        this file
    ├── esp_hosted_wifi.c        Zephyr side (net_if, wifi_mgmt, events, data)
    ├── esp_hosted_cp.h          neutral co-processor API
    ├── esp_hosted_cp.c          ESP side (eh_host_* calls, ESP types/events)
    ├── config/
    │   ├── sdkconfig.defaults   upstream host configuration
    │   └── gen_sdkconfig.py     generates sdkconfig.h at CMake time
    └── port/
        ├── eh_zephyr_port.h     devicetree node macros shared by port + driver
        ├── eh_host_port_os.c    tasks, mutex, cond, sem, event group, queue
        ├── eh_host_port_hw.c    DMA buffers, GPIO stubs, reset, power
        ├── eh_host_port_sdio.c  SDIO register/FIFO access, card IRQ
        ├── esp_event_zephyr.c   esp_event loop
        ├── esp_timer_zephyr.c   esp_timer
        ├── esp_log_zephyr.c     ESP_LOGx → Zephyr logging
        ├── esp_log_compat.h     one IDF log macro upstream's shim lacks
        └── eh_host_feat_descs.ld  linker section for feature registration
```

---

## 3. Bringing upstream in

### 3.1 The submodule

esp-hosted-mcu is a git submodule at `modules/esp_hosted/esp-hosted-mcu`,
pinned to commit `833953f4`, the same revision as `../examples/esp-hosted-mcu`.
It has three nested submodules; two are required:

- `common/serializers/third_party/msg_codec/protobuf-c`: the protobuf-c
  runtime used by the generated RPC V2 code;
- `port/idf_components/esp_wifi_remote/esp_wifi_remote`: ESP-IDF Wi-Fi type
  headers (`wifi_config_t`, `WIFI_EVENT_*`, ...) for non-IDF hosts.

The third, `tools/vendor/esp-idf-kconfig`, is not needed: the Kconfig parser
we use is already vendored as plain files in `tools/vendor/kconfiglib`.

`CMakeLists.txt` stops with a clear message, including the commands to run,
if the submodule is missing.

### 3.2 Configuration: generating `sdkconfig.h`

Upstream is configured through its own ESP-IDF-style Kconfig tree, and every
upstream source includes `sdkconfig.h` (through the force-included
`eh_host_port_master_config.h`, which turns `CONFIG_*` into `EH_HOST_*`
macros). We don't hand-write that header. Instead `config/gen_sdkconfig.py`
evaluates upstream's real Kconfig at CMake configure time, the same way
upstream's own Linux host build does:

1. CMake works out the co-processor chip from Zephyr Kconfig
   (`CONFIG_WIFI_ESP_HOSTED_CP_*`) and passes
   `CONFIG_SLAVE_IDF_TARGET_<chip>=y` as an extra setting.
2. The script loads esp-hosted-mcu's vendored kconfiglib (the ESP-IDF fork;
   Zephyr's kconfiglib rejects `help` on `menu`/`choice`, which upstream uses).
3. It writes a small wrapper Kconfig that:
   - defines a stand-in symbol `IDF_TARGET_ESP32S3=y`. Upstream only offers
     the SDIO bus when the *host* is an ESP32/S3/P4. The stand-in unlocks it.
     It only affects ESP pin-number defaults, which the Zephyr port ignores,
     and the line is removed from the generated header.
   - sources upstream's root `Kconfig`;
   - sources the `esp_wifi_remote` Kconfig at top level (where upstream puts
     it; sourcing it inside `ESP_HOSTED` causes a dependency loop).
4. It sets environment variables upstream's Kconfig expects:
   `ESP_IDF_VERSION=6.1` (selects the `idf_v6.1` Wi-Fi headers, as upstream's
   non-IDF build does) and `EH_PORT_SHIM_KCONFIGS_DIR` (points at an empty
   `port_shims.in`).
5. It merges `config/sdkconfig.defaults` with the CMake-supplied settings,
   evaluates, and writes `<build>/modules/esp_hosted/drivers/esp_hosted/config/
   sdkconfig.h`, plus the same values as CMake variables in
   `sdkconfig.cmake`. Files are only rewritten when their content changes, so
   incremental builds stay incremental.

`sdkconfig.defaults` selects: host role, MCU host type, SDIO bus, and the RPC,
RPC V2, system and Wi-Fi features. It turns off two upstream behaviours that
don't fit Zephyr:

- `ESP_HOSTED_AUTO_CALL_INIT_BEFORE_APP_MAIN`: upstream starts itself from a
  C `__attribute__((constructor))`. On Zephyr constructors run before the
  kernel, so the driver starts the stack explicitly instead (§6.1).
- `ESP_HOSTED_HOST_TRANSPORT_RESTART_ON_FAILURE`: upstream reboots the host
  MCU when the link fails. On this board the application decides (it can fall
  back to LTE).

The `log` shim's Kconfig is deliberately *not* loaded: it defines
`CONFIG_LOG_DEFAULT_LEVEL` and `CONFIG_LOG_MAXIMUM_LEVEL`, which collide with
Zephyr's own symbols. Upstream's compile-time log ceiling is instead passed as
`-DCONFIG_LOG_MAXIMUM_LEVEL=<CONFIG_WIFI_ESP_HOSTED_UPSTREAM_LOG_LEVEL>` to
the library only.

I checked the generated header against Zephyr's `autoconf.h`: once the log
shim is excluded, no `CONFIG_*` name appears in both.

### 3.3 What gets compiled

`CMakeLists.txt` builds one Zephyr library, `esp_hosted`, from an explicit
source list rather than calling upstream's CMake. Upstream's non-IDF CMake
assumes a Linux userspace build (pthreads, its own Kconfig driver, a GNU
linker script), so an explicit list is simpler and makes every compiled file
visible.

Compiled from upstream, unchanged:

| Area | Files |
|---|---|
| Framing / common | `eh_check.c`, `eh_frame.c`, `eh_mempool*.c` |
| Protobuf | `gen_v2.c`, `gen_v2_names.c`, `eh_rpc_id_map_v2_asserts.c`, `protobuf-c.c` |
| RPC engine | `eh_host_feat_rpc*.c`, `eh_host_feat_rpc_ext_v2*.c`, `feature_control_*.c` |
| Features | `eh_host_feat_system/*` (MAC, firmware version, OTA), `eh_host_feat_wifi/*` |
| Core | `eh_host_core*.c`, `mcu/eh_host_core_bringup_mcu.c`, `eh_host_auto_init.c`, `esp_hosted_compat.c` |
| Transport | `eh_host_mcu_vserial.c`, `eh_host_mcu_transport_*.c`, `eh_host_bus_sdio.c` |
| OS-independent port pieces | `port/os/idf/src/eh_host_port_transport_config.c`, `..._transport_defaults.c` |
| Shims | `log/src/esp_err.c` (`esp_err_to_name`), `esp_wifi_remote.c` (see below) |

Deliberately *not* compiled:

- `eh_host_idf_idempotent_wraps.c`: defines `__wrap_esp_event_loop_create_default`
  and `__wrap_esp_netif_init` for the linker's `--wrap` option on ESP-IDF.
  Zephyr links libraries whole-archive, so this file would pull in undefined
  `__real_*` symbols. Our `esp_event_loop_create_default()` is idempotent
  by itself, which is all the wrap provided.
- Upstream's `esp_event`, `esp_timer` and `esp_log` *implementations*: they
  are pthread/Linux based. We reuse their *headers* and provide Zephyr
  implementations (§4).
- `esp_netif`, `lwip` shims, `wifi_remote_glue`: these plug the Wi-Fi data
  path into lwIP. Zephyr has its own IP stack; the driver connects the data
  channels to `net_if` directly. Only the `esp_netif` *headers* are on the
  include path, because the Wi-Fi type headers reference them.
- SPI, SPI-HD and UART bus drivers: not used.

Optional upstream features are compiled when upstream's configuration
enables them: `CMakeLists.txt` includes the generated `sdkconfig.cmake` and
tests the feature's `*_READY` symbol, as upstream's own CMake does. Today
that covers the Wi-Fi 6 target-wake-time extension (`wifi_ext_itwt`), which
upstream turns on by default for HE co-processors such as the ESP32-C6.
`config/sdkconfig.defaults` turns it off because the Zephyr driver doesn't
expose TWT; removing that line is enough to build it in.

Three small integration details:

- **Feature registration.** Upstream features register through
  `EH_HOST_FEAT_REGISTER()`, which places a descriptor in a linker section
  named `eh_host_feat_descs`. The core walks it between
  `_eh_host_feat_descs_start` and `_end`. `port/eh_host_feat_descs.ld` adds
  that section to the Zephyr image (`zephyr_linker_sources(ROM_SECTIONS ...)`)
  with `KEEP()`. In the built ELF it holds one descriptor, the Wi-Fi feature;
  the system feature is initialised directly by the core.
- **`esp_wifi_remote.c`.** `WIFI_INIT_CONFIG_DEFAULT()` takes the address of
  `g_wifi_osi_funcs` and `g_wifi_default_wpa_crypto_funcs`. This small file
  defines them (weak), together with the `WIFI_EVENT` event base.
- **`esp_log_compat.h`.** `eh_host_bus_sdio.c` uses the ESP-IDF macro
  `ESP_LOG_BUFFER_HEX_LEVEL`, which upstream's non-IDF log shim doesn't
  define. The compat header defines it in terms of `ESP_LOG_BUFFER_HEXDUMP`
  and is force-included into that one file only
  (`set_source_files_properties`), rather than leaving an implicit function
  declaration.

All upstream files are compiled with `-include eh_host_port_master_config.h`,
exactly as upstream does.

---

## 4. The Zephyr port layer (`port/`)

Upstream's port contract is the set of headers in `port/os/include/`. Each
file below implements part of it, mirroring upstream's ESP-IDF and POSIX
ports in behaviour and return codes.

### 4.1 Tasks: `eh_host_port_os.c`

Upstream creates its threads at runtime and may destroy and recreate them
(on deinit, or when bring-up is retried). Zephyr's dynamic thread support
(`CONFIG_DYNAMIC_THREAD`) is marked experimental and would draw stacks from
the system heap. Instead the port keeps a **static pool**:

- `CONFIG_WIFI_ESP_HOSTED_THREAD_POOL_SIZE` slots (default 8), each with a
  `struct k_thread` and a stack of `CONFIG_WIFI_ESP_HOSTED_THREAD_STACK_SIZE`
  (default 4096), declared with `K_THREAD_STACK_ARRAY_DEFINE`. RAM is fixed at
  build time (32 KB of stacks by default).
- `eh_host_port_task_create()` takes a free slot. A request for more stack
  than a slot has, or no free slot, fails with a log message naming the
  Kconfig option to change, rather than corrupting memory.
- All upstream threads get `CONFIG_WIFI_ESP_HOSTED_THREAD_PRIORITY` (default
  5, preemptive). Upstream's priorities are FreeRTOS-scaled numbers that mean
  nothing to Zephyr's scheduler.
- **Joinable tasks**: `join` is `k_thread_join(K_FOREVER)`; `destroy` frees
  the slot, but only once the thread has exited (otherwise `ERR_BUSY`, as
  upstream's contract requires).
- **Detached tasks** (upstream's one-shot init task): when the entry
  function returns it marks the slot `exited`. The slot is reclaimed the next
  time one is needed, after a `k_thread_join` that guarantees the thread is
  really off its stack.
- **Cancel** is `k_thread_abort()` plus slot release. Upstream uses it only
  for the SDIO read thread, which can be parked in an unwakeable wait.
- **Wake** is `k_wakeup()`; delays are `k_msleep()` / `k_usleep()`; a delay of
  0 is `k_yield()`.

Upstream's runtime threads in this configuration:

| Thread | Created by | Stack requested |
|---|---|---|
| `sdio_read` | SDIO bus driver | 4096 |
| `sdio_write` | SDIO bus driver | 4096 |
| `sdio_process_rx` | SDIO bus driver | 4096 |
| `sdio_rx_buf` | SDIO bus driver | 4096 |
| `eh_rpc_rx` | RPC engine | default (4096) |
| `eh_rpc_tx` | RPC engine | default (4096) |
| `eh_auto_init` | transport init (one-shot, detached) | 4096 |

That is 7 of the 8 slots, each fitting exactly into a 4 KB slot.

### 4.2 Synchronisation: `eh_host_port_os.c`

| Upstream API | Zephyr object | Notes |
|---|---|---|
| mutex | `k_mutex` | `lock_wait_ms` maps timeouts; Zephyr mutexes are recursive, a superset of what upstream needs |
| condition variable | `k_condvar` | waits on the `k_mutex` inside `eh_host_port_mutex_t` |
| binary / counting semaphore | `k_sem(0, max)` | `k_sem_give` saturates at `max`, matching upstream's ports; `post_from_isr` is the same call (ISR-safe) |
| event group | `k_event` | FreeRTOS semantics: `clear_bits` returns the bits before clearing; `wait_bits` clears on exit only if satisfied and returns current bits on timeout |
| queue | `k_msgq` | storage allocated together with the object; `peek` with a timeout is a 1 ms poll loop, since `k_msgq_peek()` doesn't block |

Every wait converts `EH_HOST_PORT_WAIT_FOREVER` (`0xFFFFFFFF`) to `K_FOREVER`
and anything else to `K_MSEC()`. Timeouts return `EH_HOST_PORT_ERR_TIMEOUT`,
as in the POSIX port. These objects are `malloc`'d: upstream creates and
destroys them at runtime, and the board uses picolibc with an unbounded malloc
arena.

### 4.3 Hardware: `eh_host_port_hw.c`

- **DMA buffers**: `aligned_alloc()` with upstream's 64-byte alignment, the
  size rounded up to a multiple of the alignment as `aligned_alloc` requires.
  The USDHC uses ADMA, which needs aligned buffers.
- **Reset**: `eh_host_port_reset_slave()` drives `reset-gpios` from the
  devicetree node: logical 1 for `CONFIG_WIFI_ESP_HOSTED_RESET_HOLD_MS`, then 0,
  then waits `CONFIG_WIFI_ESP_HOSTED_BOOT_WAIT_MS` for the ESP to boot.
  "Logical 1 = held in reset" keeps the polarity your old driver used with the
  existing devicetree. Upstream's own reset-pin number from its Kconfig is
  ignored.
- **GPIO API**: stubs returning `ERR_NOSYS`. On SDIO, upstream only uses GPIO
  for the SPI transports and host power save; the card interrupt comes in on
  DAT1 through the SDHC controller.
- **Restart host**: reached only if upstream's restart-on-failure options are
  turned back on. It calls `sys_reboot()` when `CONFIG_REBOOT` is enabled and
  otherwise logs and returns.
- **Power save / wake-up reason**: not supported; wake-up reason is always
  `UNKNOWN`, which makes upstream take its normal cold-boot path.

### 4.4 SDIO: `eh_host_port_sdio.c`

Upstream's SDIO bus driver (`eh_host_bus_sdio.c`, about 2,200 lines) contains
the whole ESP slave protocol: register map, credit counting, packet length
tracking, streaming and software-aggregation modes, throttling. It only needs
seven primitives from the port, which map onto Zephyr's SD stack:

| Port function | Implementation |
|---|---|
| `sdio_init` | checks the SDHC device (the devicetree parent of the `espressif,esp-hosted-sdio` node) is ready |
| `sdio_card_init` | `sd_init()` (CMD5/CMD3/CMD7, bus width and clock per devicetree), init + enable function 1, block size 512 on functions 0 and 1, enable function-1 interrupts in CCCR `INT_EN`, register the card-interrupt callback |
| `read_reg` / `write_reg` | address masked to the low 10 bits (`ESP_ADDRESS_MASK`, as the IDF port does); 1 byte → CMD52 (`sdio_read_byte`), more → CMD53 (`sdio_read_addr`) |
| `read_block` / `write_block` | length padded to 4 bytes (upstream's `*_LEN_TO_TRANSFER` macros), then `sdio_read_addr` / `sdio_write_addr` |
| `wait_slave_intr` | see below |

Zephyr's `sdio_read_addr()` / `sdio_write_addr()` already behave like the
IDF port's helpers: block-mode CMD53 for whole 512-byte blocks, then byte-mode
CMD53 for the remainder, advancing the address. Upstream addresses the FIFO as
`0x1F800 - len`, so each transfer ends at the end of the window, and that
works unchanged.

Each call can take an optional port-level mutex (upstream's `lock_required`
flag) so that multi-step register sequences are atomic. Zephyr's SD stack also
takes its own card lock per transfer.

**Waiting for the co-processor.** Upstream's RX thread blocks in
`wait_slave_intr(FOREVER)`, then reads the ESP's `INT_RAW` register to see
what happened. The Zephyr implementation:

1. re-arms the card interrupt with `sdhc_enable_interrupt()`, because the
   imx_usdhc driver masks it each time it fires;
2. waits on a semaphore given by the interrupt callback, for at most
   `CONFIG_WIFI_ESP_HOSTED_SDIO_POLL_MS`;
3. returns `ESP_OK` either way.

Returning OK on timeout is deliberate: upstream reads `INT_RAW` and simply
continues if nothing is pending, so a timeout costs one register read. The
poll is a safety net in case the card interrupt is missed, or never arrives
because of wiring or 1-bit mode. With `CONFIG_WIFI_ESP_HOSTED_SDIO_USE_IRQ=n`
the driver polls every 5 ms by default, which is what your old HAL did.

The RX thread only starts touching the bus after upstream marks the transport
"RX ready", which happens after card init succeeds. Repeated card inits during
reset retries therefore never race a live transfer.

### 4.5 `esp_event`: `esp_event_zephyr.c`

Upstream reports Wi-Fi and link events through ESP-IDF's event-loop API
(`esp_event_post(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, ...)`). The port
implements the subset upstream uses, on upstream's own header:

- One default loop: a `k_msgq` (`esp_event_q`, depth
  `CONFIG_WIFI_ESP_HOSTED_EVENT_QUEUE_DEPTH`) and a dedicated thread
  (`esp_event`, stack `CONFIG_WIFI_ESP_HOSTED_EVENT_STACK_SIZE`), started by
  `esp_event_loop_create_default()`. That call is idempotent. Loop handles
  passed to the `_with()` / `_to()` variants all map to the default loop.
- **Posting copies the payload** into a `malloc`'d buffer, so posters (often
  upstream's RPC RX thread) never wait for handlers. The dispatcher frees the
  copy after dispatch. Posting before the loop exists returns
  `ESP_ERR_INVALID_STATE`, as ESP-IDF does.
- **Handlers** live in a `sys_slist` under a mutex. For each event the
  dispatcher copies the matching handlers (wildcards
  `ESP_EVENT_ANY_BASE` / `ESP_EVENT_ANY_ID` supported) into a local array of
  up to 16, releases the lock, then calls them. Handlers may therefore
  register, unregister or post without deadlocking.
- Instance handles are the list nodes themselves, so
  `esp_event_handler_instance_unregister()` removes exactly that registration.

The queue is named `esp_event_q`, not `evt_q`: `K_MSGQ_DEFINE` objects are
global symbols, and the LTE driver already has an `evt_q`.

### 4.6 `esp_timer`: `esp_timer_zephyr.c`

Upstream uses `esp_timer` for RPC timeouts and statistics. ESP-IDF runs timer
callbacks in a task, not an interrupt, and the port does the same:

- each `esp_timer` wraps a `k_timer`; its expiry function (interrupt context)
  posts the timer pointer to `esp_timer_q`;
- the `esp_timer_thread` dispatcher (stack
  `CONFIG_WIFI_ESP_HOSTED_TIMER_STACK_SIZE`, defined with `K_THREAD_DEFINE`)
  runs callbacks in thread context.

The non-obvious part is deletion. Upstream deletes RPC timeout timers from
inside their own callback, and an expiry may already be queued when a timer
is deleted. Freeing the timer immediately would be a use-after-free, and a
per-timer `k_work` doesn't solve it (the workqueue touches the work item
after its handler returns). So `esp_timer_delete()` stops the `k_timer`,
marks the timer deleted, and queues a *release* message behind any expiries
already in flight. The dispatcher skips expiries of deleted timers and frees
the timer when it reaches the release message.

`esp_timer_get_time()` returns microseconds since boot from
`k_uptime_ticks()`. Starting a running timer returns
`ESP_ERR_INVALID_STATE`, as on ESP-IDF.

### 4.7 `esp_log`: `esp_log_zephyr.c`

Upstream's `ESP_LOGx()` macros (from upstream's shim header) call
`esp_log_write()`. The port formats the message into a 160-byte buffer and
emits it through Zephyr logging under the module **`esp_hosted_mcu`**,
prefixed with upstream's tag, e.g. `esp_hosted_mcu: eh_sdio: Card init
success`. Levels map one to one (ESP verbose → Zephyr debug). Filtering
happens in two places:

- compile time: `CONFIG_LOG_MAXIMUM_LEVEL` for the library, which upstream's
  header uses to drop calls above the ceiling;
- run time: `CONFIG_WIFI_ESP_HOSTED_UPSTREAM_LOG_LEVEL`, adjustable with
  `esp_log_level_set()`.

Hex dumps go to `LOG_HEXDUMP_*`. The driver's own messages use the separate
`esp_hosted` module at `CONFIG_WIFI_LOG_LEVEL`.

---

## 5. Why the driver is split in two

The first version of the driver was a single file. It failed to compile
because ESP-IDF's and Zephyr's Wi-Fi headers define the same identifiers
differently: `WIFI_MODE_AP`, `WIFI_MODE_MAX`, `WIFI_SCAN_TYPE_ACTIVE`,
`WIFI_SCAN_TYPE_PASSIVE` and others. No file can include both. Rather than
working around that with `#undef` tricks, the driver is split along that
line:

- **`esp_hosted_cp.c`** is the only file that includes ESP headers. It calls
  `eh_host_*` and speaks `wifi_config_t`, `wifi_ap_record_t`, `WIFI_EVENT_*`.
- **`esp_hosted_wifi.c`** is the only file that includes Zephyr networking
  headers. It speaks `net_if`, `wifi_mgmt`, `wifi_scan_result`.
- **`esp_hosted_cp.h`** sits between them with plain C types: an
  `esp_hosted_cp_auth` enum, `esp_hosted_cp_bss` (SSID, BSSID, channel, RSSI,
  auth, Wi-Fi generation), parameter structs for connect / scan / AP, and an
  `esp_hosted_cp_events` callback table.

This also keeps responsibilities clear: everything that depends on upstream's
API is in one 400-line file, so a future upstream API change touches only
`esp_hosted_cp.c`.

### 5.1 Type mapping

Security, Zephyr ↔ co-processor (in `esp_hosted_wifi.c`):

| Zephyr `wifi_security_type` | `esp_hosted_cp_auth` | ESP `wifi_auth_mode_t` |
|---|---|---|
| NONE | OPEN | `WIFI_AUTH_OPEN` |
| WEP | WEP | `WIFI_AUTH_WEP` |
| WPA_PSK | WPA_PSK | `WIFI_AUTH_WPA_PSK` |
| PSK, PSK_SHA256 | WPA2_PSK | `WIFI_AUTH_WPA2_PSK` |
| SAE (= SAE_HNP), SAE_H2E, SAE_AUTO | WPA3_PSK | `WIFI_AUTH_WPA3_PSK` |
| WPA_AUTO_PERSONAL | WPA2_WPA3_PSK | `WIFI_AUTH_WPA2_WPA3_PSK` |
| WAPI | WAPI_PSK | `WIFI_AUTH_WAPI_PSK` |
| EAP (scan/status only) | ENTERPRISE | any WPA/WPA2/WPA3 enterprise mode |
| DPP (scan/status only) | DPP | `WIFI_AUTH_DPP` |

For a **station connect**, the security type becomes the *minimum* accepted
auth mode (`sta.threshold.authmode`), which is how ESP-IDF selects networks.
For an **AP**, it is the auth mode advertised. Enterprise and DPP are
reported in scan results but rejected for connect (`-ENOTSUP`): enterprise
needs the separate upstream extension, which isn't compiled in.

`esp_hosted_cp.c` maps ESP ↔ neutral auth through one table. Lookups take
the first match, so PSK modes round-trip to themselves.

Other mappings:

- **Link mode** comes from the AP record's PHY flags: 11ax → Wi-Fi 6,
  11ac → 5, 11n → 4, 11g/11a → 3, 11b → 1.
- **Band** comes from the channel: above 14 is 5 GHz.
- **Disconnect reasons** collapse into three classes: `NO_AP_FOUND*` (four
  ESP codes) → AP not found; `AUTH_FAIL`, `HANDSHAKE_TIMEOUT`,
  `4WAY_HANDSHAKE_TIMEOUT` → authentication failed (reported to Zephyr as
  `WIFI_STATUS_CONN_WRONG_PASSWORD`); anything else → generic failure.
- **PMF**: Zephyr's `mfp` setting sets `pmf_cfg.capable` (unless disabled)
  and `pmf_cfg.required`. WPA3 uses `WPA3_SAE_PWE_BOTH` (hunt-and-peck and
  hash-to-element).

---

## 6. Driver behaviour (`esp_hosted_wifi.c`)

### 6.1 Startup

Two net devices are declared with `NET_DEVICE_INIT_INSTANCE`:

- `sta_if` (instance 0), which owns the device init function;
- `sap_if` (instance 1).

They share one `esp_hosted_data`; each has a small config struct saying which
interface it is. The names match what `wifi_service.c` looks up.

Sequence:

1. **Device init** (`CONFIG_WIFI_INIT_PRIORITY`, after the SDHC at priority
   80) runs quickly:
   - configures the reset GPIO;
   - `esp_hosted_cp_init()`: creates the `esp_event` loop, registers handlers
     for `WIFI_EVENT` and `EH_HOST_EVENT`, and registers the STA and AP data
     channels with upstream's transport;
   - starts the `esp_hosted_up` bring-up thread and returns.
2. **Interface init** (from Zephyr's net stack, once per interface): sets
   Wi-Fi L2 type, `ethernet_init()`, marks the interface
   `NET_IF_NO_AUTO_START`, dormant and carrier-off, registers it with the
   Wi-Fi network manager, then gives the `ifaces_ready` semaphore.
3. **Bring-up thread**, `esp_hosted_cp_start()`:
   - `eh_host_init()`: RPC engine, virtual serial, features;
   - `eh_host_connect_to_slave()`: reset pulse, SDIO card init, the
     capability handshake (header version, RPC version, endpoints), data
     path open;
   - `eh_host_wifi_init()` with ESP-IDF defaults, `set_mode(STA)`,
     `eh_host_wifi_start()`;
   - `eh_host_sys_get_mac()` for STA and AP.

   On failure it calls `eh_host_deinit()`, waits 2 s and retries, up to 3
   attempts. Upstream's registered data channels survive deinit, so retries
   don't need to re-register them.
4. On success the thread waits for both `ifaces_ready` tokens, so interface
   init is guaranteed to have run. For each interface it then sets the MAC
   with `net_if_set_link_addr()`, carrier on, and `net_if_up()`. It logs
   `co-processor ready, STA MAC ...`.

Why `NET_IF_NO_AUTO_START`: the MAC address is only known after the
co-processor answers, seconds after boot, and Zephyr refuses to change the
link address of an interface that is up. The old driver solved this by
blocking the whole boot inside device init (4 s of `k_msleep` plus SDIO
setup). Now boot continues and the interfaces come up when ready. Until then
Wi-Fi operations return `-EAGAIN`.

### 6.2 Station connect / disconnect

`esp_hosted_connect()`:

1. validates that the stack is up and the security type is supported;
2. builds `esp_hosted_cp_sta_params` from Zephyr's `wifi_connect_req_params`:
   SSID, PSK (or the SAE password if one is given), channel (`WIFI_CHANNEL_ANY`
   → 0 = any), BSSID (only if non-zero), PMF flags;
3. under the operation mutex, calls `esp_hosted_cp_sta_connect()`, which does
   `eh_host_wifi_set_config(WIFI_IF_STA)` then `eh_host_wifi_connect()`;
4. marks the STA `ASSOCIATING` and returns 0.

The *result* comes asynchronously, as on any Zephyr Wi-Fi driver:

- `WIFI_EVENT_STA_CONNECTED` → state `COMPLETED`, dormant off,
  `wifi_mgmt_raise_connect_result_event(SUCCESS)`. DHCP then runs on `sta_if`
  as normal.
- `WIFI_EVENT_STA_DISCONNECTED` → state `DISCONNECTED`, dormant on, then:
  - if the link had been up, or the disconnect was requested →
    `raise_disconnect_result_event(USER_REQUEST / UNSPECIFIED)`;
  - if it never associated → `raise_connect_result_event(<failure class>)`,
    which completes the connect attempt with a reason.

`esp_hosted_disconnect()` sets a `disconnecting` flag and calls
`eh_host_wifi_disconnect()`; the disconnect event then reports
`USER_REQUEST`. It returns `-EALREADY` if already disconnected. The ESP does
not reconnect by itself; reconnection policy stays with your `wifi_service`.

### 6.3 Scan

`esp_hosted_scan()` translates Zephyr scan parameters (passive/active, dwell
times, first SSID filter, 2.4 GHz channel list as a bitmap) and starts a
**non-blocking** scan (`eh_host_wifi_scan_start(cfg, false)`), keeping the
Zephyr callback. Only one scan runs at a time (`-EINPROGRESS`).

On `WIFI_EVENT_SCAN_DONE` (on the event thread), the driver fetches up to
`CONFIG_WIFI_ESP_HOSTED_SCAN_MAX_APS` records with
`eh_host_wifi_scan_get_ap_records()`, converts each to a `wifi_scan_result`,
calls the callback per result, then calls it with `NULL` to end the scan
(`-EIO` if the ESP reported a failed scan). The fetch is an RPC made from the
event thread; responses arrive on the RPC RX thread, so this can't deadlock.

5 GHz channels in a Zephyr channel list are ignored (a full scan is done);
SSID filtering uses only the first SSID.

### 6.4 Soft-AP

`esp_hosted_ap_enable()` switches the co-processor to `WIFI_MODE_APSTA` (the
station stays usable), then applies the AP config: SSID, password, channel
(default `CONFIG_WIFI_ESP_HOSTED_AP_CHANNEL_DEF`), auth mode,
`CONFIG_WIFI_ESP_HOSTED_AP_CLIENTS_MAX`, hidden SSID and PMF. It raises the
AP-enable result immediately and marks `sap_if` active. `ap_disable` returns
to `WIFI_MODE_STA`. Client join/leave events are raised as Zephyr AP station
connected/disconnected events with the client MAC.

### 6.5 Status and statistics

`iface_status` always reports the state and interface mode. When connected,
it queries the co-processor: for the STA, the associated AP's SSID, BSSID,
channel, band, RSSI, security and link mode; for the AP, its configured SSID,
channel and security, with the AP's own MAC as BSSID. With
`CONFIG_NET_STATISTICS_WIFI`, packet/byte/error counters are kept in the
driver.

### 6.6 Data path

**TX** (`esp_hosted_send`, from Zephyr's net TX path): the `net_pkt` is
flattened into a per-driver `NET_ETH_MAX_FRAME_SIZE` buffer (under a mutex), then handed to
the interface's upstream channel. Upstream copies it into a DMA buffer with
the frame header and queues it for the SDIO write thread. When the
co-processor applies back-pressure (SDIO throttle interrupt), upstream refuses
the frame and the driver returns `-ENOBUFS`.

**RX**: upstream's SDIO threads read and de-aggregate frames, then call the
channel's RX callback with a `malloc`'d copy, which the callee must free.
`esp_hosted_cp.c` passes the frame to the driver and frees it in every case.
The driver allocates an RX `net_pkt` (waiting up to 100 ms), copies the frame
in and calls `net_recv_data()`. Frames for an interface that isn't up are
dropped.

This path copies each frame twice in each direction (Zephyr buffer ↔
staging buffer ↔ upstream DMA buffer). It is simple and correct; upstream
offers a zero-copy TX call if throughput ever needs it.

### 6.7 Link loss

When upstream posts `EH_HOST_EVENT_TRANSPORT_FAILURE` or `_DOWN` after
bring-up (SDIO errors, unresponsive co-processor), the driver marks itself
down, completes any STA connection as a disconnect, sets both interfaces to
`INTERFACE_DISABLED` and turns carrier off. Your application sees the Wi-Fi
interface go down and can fall back to LTE. The driver does **not** currently
re-run bring-up automatically after a link loss; that's a natural next step
once real failure modes have been seen on hardware.

Failures *during* bring-up are ignored by this handler; the bring-up thread's
retry loop deals with them.

---

## 7. Threads and memory

| Thread | Defined in | Stack | Priority |
|---|---|---|---|
| `esp_hosted_up` (bring-up, exits when done) | `esp_hosted_wifi.c` | 4096 (static) | 5 |
| `esp_event` | `esp_event_zephyr.c` | `EVENT_STACK_SIZE` 4096 | 5 |
| `esp_timer_thread` | `esp_timer_zephyr.c` | `TIMER_STACK_SIZE` 2048 | 5 |
| 7 upstream threads (§4.1) | `eh_host_port_os.c` pool | 8 × 4096 slots | 5 |

From the built ELF: the thread pool's stacks are 32 KB, the event and
bring-up stacks 4 KB each, driver state about 1.6 KB. Against your previous
build, the image grows by about 96 KB of code and 10 KB of static RAM;
upstream's protobuf code is most of the code growth. Upstream also allocates
at runtime with `malloc` (RPC messages, frame buffers, event payloads), which
comes from picolibc's arena, not Zephyr's 16 KB system heap.

---

## 8. Co-processor firmware

The ESP must run firmware from the **same esp-hosted-mcu revision**: the
handshake checks the RPC version strictly, and on mismatch the ESP firmware
calls `abort()`. Upstream's `examples/wifi/sta/cp` built for `esp32c6`
defaults to everything this host expects:

- `ESP_HOSTED_CP_FOR_MCU` (MCU host type);
- RPC V2;
- SDIO transport (default on chips with an SDIO slave);
- SDIO software-aggregation mode, which this host's streaming-RX build
  negotiates at runtime;
- network split off, so all traffic comes to Zephyr.

For this board the co-processor is an **ESP32-C6**
(`CONFIG_WIFI_ESP_HOSTED_CP_ESP32C6=y` in `prj.conf`, `idf.py set-target
esp32c6`). Its SDIO slave pins are fixed: CLK 19, CMD 18, D0 20, D1 21, D2 22,
D3 23. Unlike the classic ESP32, it needs no eFuse change for SDIO.

Your existing ESP-Hosted-FG firmware will **not** work with this driver.

---

## 9. Debugging guide

Two log modules are involved: `esp_hosted` (this driver) and
`esp_hosted_mcu` (upstream, prefixed with upstream's tags such as `eh_sdio`,
`eh_rpc`, `eh_wifi`).

| Symptom | Likely cause | What to try |
|---|---|---|
| `SDHC ... not ready` | SDHC devicetree / pinctrl | check `usdhc1` node |
| card init failures, no `SDIO card up` | reset polarity, pull-ups, clock, ESP not booted | check `reset-gpios`, raise `BOOT_WAIT_MS`, check 10–51 kΩ pull-ups on CMD/DAT |
| `SDIO card up` but no handshake / `bring-up failed` | card interrupt not reaching the host, or firmware mismatch | set `WIFI_ESP_HOSTED_SDIO_USE_IRQ=n`; check the ESP console for an RPC version abort |
| `no free thread slot` / `wants N B stack` | upstream started more or bigger threads (e.g. after enabling a feature) | raise `THREAD_POOL_SIZE` / `THREAD_STACK_SIZE` |
| connect returns `-EAGAIN` | bring-up not finished or failed | wait for `co-processor ready`, check earlier errors |
| connect result `WRONG_PASSWORD` / `AP_NOT_FOUND` | as named (from the ESP's disconnect reason; the raw reason is logged) | |
| `RX drop: no net_pkt` | Zephyr RX buffers exhausted | raise `NET_PKT_RX_COUNT` / `NET_BUF_RX_COUNT` |
| stack overflows in upstream threads | logging-heavy paths at debug level | raise `THREAD_STACK_SIZE` |
| very low throughput | `usdhc1` still has `max-bus-freq = <400000>` | raise it once the link is stable |

Upstream debug output: set `CONFIG_WIFI_ESP_HOSTED_UPSTREAM_LOG_LEVEL=4`.
Packet-level hex dumps need 5.

---

## 10. Updating esp-hosted-mcu

1. Move the submodule to the new tag/commit and update its nested
   `protobuf-c` and `esp_wifi_remote` submodules.
2. Rebuild. `sdkconfig.h` regenerates automatically from upstream's new
   Kconfig.
3. If the build breaks, check, in order:
   - source lists in `CMakeLists.txt`: files added or renamed in the
     components listed in §3.3;
   - new port functions in `port/os/include/` → add them in `port/`;
   - `eh_host_wifi_*` / `eh_host_sys_*` signature changes → only
     `esp_hosted_cp.c` should need edits;
   - new upstream Kconfig symbols colliding with Zephyr ones (as the log shim
     did).
4. Rebuild the ESP firmware from the same revision.

---

## 11. Known limitations and loose ends

- **Not yet hardware-tested.** SDIO enumeration on this board's USDHC, the
  card interrupt, handshake timing and throughput are unverified.
- **No automatic recovery** after a link loss post-bring-up (§6.7).
- Enterprise (EAP) and DPP connections are not supported (upstream
  extensions not compiled in); scan results still report them.
- Scan: 5 GHz channel lists are ignored and only the first SSID filter is
  used.
- Host power save and network split are not used.
- **Upstream issue to report:** in `eh_host_bus_sdio.c`, the `stream-rx
  drop#%lu remaining=%lu` log in the `else` branch passes one argument for two
  `%lu`. It only runs after more than eight stream-RX drops and only affects
  the log line. Upstream also has several `%ld`-with-`uint32_t` format
  warnings in that file; they are harmless on this target.
- **Build files left behind:** `modules/esp_hosted/drivers/esp_hosted_backup/`
  (the old FG driver copy) still references nanopb. It isn't built.
