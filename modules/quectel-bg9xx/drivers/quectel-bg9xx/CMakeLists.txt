# drivers/sensor/adpd188/CMakeLists.txt

zephyr_library()
zephyr_library_sources(
  quectel-bg9xx-core.c
  quectel-bg9xx-socket.c
  lte_modem_manager.c
)

# 2. Add include paths for internal headers (like adpd188.h)
zephyr_library_include_directories(include ${ZEPHYR_BASE}/drivers/modem ${ZEPHYR_BASE}/subsys/net/lib/sockets/)
