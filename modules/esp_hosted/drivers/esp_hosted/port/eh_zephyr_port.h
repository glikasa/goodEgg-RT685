/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Devicetree binding shared by the Zephyr port files and the driver.
 */

#ifndef EH_ZEPHYR_PORT_H_
#define EH_ZEPHYR_PORT_H_

#include <zephyr/devicetree.h>

#define EH_ZEPHYR_NODE      DT_INST(0, espressif_esp_hosted_sdio)
#define EH_ZEPHYR_SDHC_NODE DT_BUS(EH_ZEPHYR_NODE)

/* Configures the reset GPIO; called once before the stack starts. */
int eh_zephyr_port_hw_init(void);

#endif /* EH_ZEPHYR_PORT_H_ */
