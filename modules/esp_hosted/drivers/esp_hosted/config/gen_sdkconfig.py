#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Generate sdkconfig.h for the esp-hosted-mcu host stack.

esp-hosted-mcu is configured through its own (ESP-IDF flavoured) Kconfig
tree. This script evaluates that tree with the vendored esp-idf-kconfig
parser, the way upstream's non-IDF hosts do, and writes the C header the
upstream sources include as "sdkconfig.h".

usage: gen_sdkconfig.py <esp-hosted-mcu dir> <defaults file> <output dir>
                        [CONFIG_X=y ...]
"""

import os
import sys

# The SDIO bus is only offered for ESP host SoCs. This stand-in symbol makes
# it selectable; it only steers pin-number defaults, which the Zephyr port
# takes from devicetree instead, and is dropped from the generated header.
HOST_STANDIN = "IDF_TARGET_ESP32S3"

# IDF-shape shim components whose Kconfig upstream injects through
# port/Kconfig.ext's port_shims.in. The log shim is left out on purpose: its
# CONFIG_LOG_* symbols would collide with Zephyr's, and log levels are handled
# by the Zephyr esp_log backend instead.
PORT_SHIMS = ()

# Shims upstream sources at the top level (HOSTED_KCONFIG_TOPLEVEL).
# esp_wifi_remote carries the SLAVE_SOC_WIFI_* capabilities the Wi-Fi type
# headers depend on.
TOPLEVEL_SHIMS = (
    "port/idf_components/esp_wifi_remote/Kconfig.ext",
)

WIFI_REMOTE_IDF_VERSION = "6.1"


def main():
    eh_root, defaults, out_dir = sys.argv[1:4]
    overrides = sys.argv[4:]

    sys.path.insert(0, os.path.join(eh_root, "tools", "vendor"))
    import kconfiglib  # noqa: E402  (esp-idf-kconfig fork)

    os.makedirs(out_dir, exist_ok=True)
    os.environ["srctree"] = eh_root
    os.environ["EH_PORT_SHIM_KCONFIGS_DIR"] = out_dir
    # esp_wifi_remote picks its Wi-Fi API flavour by IDF version; non-IDF
    # hosts use the idf_v6.1 headers (see its CMakeLists.txt).
    os.environ["ESP_IDF_VERSION"] = WIFI_REMOTE_IDF_VERSION

    with open(os.path.join(out_dir, "port_shims.in"), "w") as f:
        for shim in PORT_SHIMS:
            f.write(f'osource "{os.path.join(eh_root, shim)}"\n')

    wrapper = os.path.join(out_dir, "Kconfig.zephyr")
    with open(wrapper, "w") as f:
        f.write(f"config {HOST_STANDIN}\n\tbool\n\tdefault y\n\n")
        f.write(f'source "{os.path.join(eh_root, "Kconfig")}"\n')
        for shim in TOPLEVEL_SHIMS:
            f.write(f'osource "{os.path.join(eh_root, shim)}"\n')

    merged = os.path.join(out_dir, "sdkconfig.defaults")
    with open(merged, "w") as out, open(defaults) as base:
        out.write(base.read())
        out.write("\n# Zephyr Kconfig derived\n")
        out.write("\n".join(overrides) + "\n")

    kconf = kconfiglib.Kconfig(wrapper, warn=False)
    kconf.load_config(merged)
    kconf.write_config(os.path.join(out_dir, "sdkconfig"))

    header = os.path.join(out_dir, "sdkconfig.h")
    kconf.write_autoconf(header + ".tmp")
    with open(header + ".tmp") as src:
        lines = [l for l in src if f"CONFIG_{HOST_STANDIN}" not in l]
    os.remove(header + ".tmp")

    write_if_changed(header, "".join(lines))
    write_if_changed(os.path.join(out_dir, "sdkconfig.cmake"), cmake_config(kconf))


def cmake_config(kconf):
    """The same configuration as CMake variables, so the build can add
    upstream sources for whichever features the configuration enables."""
    out = []
    for sym in kconf.unique_defined_syms:
        if sym.name == HOST_STANDIN or not sym.str_value or sym.str_value == "n":
            continue
        value = sym.str_value.replace("\\", "\\\\").replace('"', '\\"')
        out.append(f'set(CONFIG_{sym.name} "{value}")\n')
    return "".join(out)


def write_if_changed(path, text):
    """Keep the timestamp when nothing changed, so rebuilds stay incremental."""
    old = open(path).read() if os.path.exists(path) else None
    if text != old:
        with open(path, "w") as f:
            f.write(text)


if __name__ == "__main__":
    main()
