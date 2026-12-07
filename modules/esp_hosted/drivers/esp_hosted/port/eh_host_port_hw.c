/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Zephyr implementation of the esp-hosted hardware port: DMA-safe buffers,
 * GPIO, co-processor reset and power
 * (port/os/include/eh_host_port_dma.h, eh_host_port_gpio.h,
 * eh_host_port_power.h).
 *
 * The co-processor reset line comes from devicetree (reset-gpios), so the
 * pin numbers upstream carries in its own config are not used. No other GPIO
 * is needed on SDIO: the card interrupt arrives on DAT1.
 */

#include <stdlib.h>

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/util.h>

#include "eh_host_port_err.h"
#include "eh_host_port_dma.h"
#include "eh_host_port_gpio.h"
#include "eh_host_port_power.h"
#include "eh_zephyr_port.h"

LOG_MODULE_DECLARE(esp_hosted, CONFIG_WIFI_LOG_LEVEL);

static const struct gpio_dt_spec reset_gpio = GPIO_DT_SPEC_GET(EH_ZEPHYR_NODE, reset_gpios);

int eh_zephyr_port_hw_init(void)
{
	if (!gpio_is_ready_dt(&reset_gpio)) {
		LOG_ERR("reset GPIO not ready");
		return -ENODEV;
	}
	/* Logical 0 = co-processor running. */
	return gpio_pin_configure_dt(&reset_gpio, GPIO_OUTPUT_INACTIVE);
}

/* ── DMA buffers ───────────────────────────────────────────────────────── */

void *eh_host_port_dma_alloc_aligned(size_t n, size_t alignment)
{
	/* aligned_alloc() wants the size to be a multiple of the alignment. */
	return aligned_alloc(alignment, ROUND_UP(n, alignment));
}

void *eh_host_port_dma_alloc(size_t n)
{
	return eh_host_port_dma_alloc_aligned(n, HOSTED_MEM_ALIGNMENT);
}

void eh_host_port_dma_free(void *p)
{
	free(p);
}

/* ── GPIO ──────────────────────────────────────────────────────────────── */
/* Upstream only drives GPIOs for the SPI transports and host power save. */

eh_host_port_err_t eh_host_port_gpio_config(const eh_host_port_gpio_config_cfg_t *cfg)
{
	ARG_UNUSED(cfg);
	return EH_HOST_PORT_ERR_NOSYS;
}

eh_host_port_err_t eh_host_port_gpio_set(const eh_host_port_gpio_desc_t *gpio,
					 eh_host_port_gpio_level_t level)
{
	ARG_UNUSED(gpio);
	ARG_UNUSED(level);
	return EH_HOST_PORT_ERR_NOSYS;
}

int eh_host_port_gpio_get(const eh_host_port_gpio_desc_t *gpio)
{
	ARG_UNUSED(gpio);
	return EH_HOST_PORT_ERR_NOSYS;
}

eh_host_port_err_t eh_host_port_gpio_set_drive(const eh_host_port_gpio_desc_t *gpio,
					       eh_host_port_gpio_drive_t drive)
{
	ARG_UNUSED(gpio);
	ARG_UNUSED(drive);
	return EH_HOST_PORT_ERR_NOSYS;
}

eh_host_port_err_t eh_host_port_gpio_intr_enable(const eh_host_port_gpio_intr_enable_cfg_t *cfg)
{
	ARG_UNUSED(cfg);
	return EH_HOST_PORT_ERR_NOSYS;
}

eh_host_port_err_t eh_host_port_gpio_intr_disable(const eh_host_port_gpio_desc_t *gpio)
{
	ARG_UNUSED(gpio);
	return EH_HOST_PORT_ERR_NOSYS;
}

eh_host_port_err_t eh_host_port_gpio_hold(const eh_host_port_gpio_desc_t *gpio, bool hold)
{
	ARG_UNUSED(gpio);
	ARG_UNUSED(hold);
	return EH_HOST_PORT_OK;
}

/* ── Power / reset ─────────────────────────────────────────────────────── */

eh_host_port_err_t eh_host_port_power_init(void)
{
	return EH_HOST_PORT_OK;
}

eh_host_port_err_t eh_host_port_reset_slave(void)
{
	LOG_INF("resetting co-processor");
	gpio_pin_set_dt(&reset_gpio, 1);
	k_msleep(CONFIG_WIFI_ESP_HOSTED_RESET_HOLD_MS);
	gpio_pin_set_dt(&reset_gpio, 0);
	k_msleep(CONFIG_WIFI_ESP_HOSTED_BOOT_WAIT_MS);
	return EH_HOST_PORT_OK;
}

eh_host_port_err_t eh_host_port_restart_host(void)
{
	/* Only reached when upstream's restart-on-failure options are enabled
	 * (they are off in config/sdkconfig.defaults).
	 */
	if (IS_ENABLED(CONFIG_REBOOT)) {
		LOG_ERR("esp-hosted requested a host restart");
		sys_reboot(SYS_REBOOT_COLD);
	}
	LOG_ERR("esp-hosted requested a host restart; CONFIG_REBOOT is off, ignoring");
	return EH_HOST_PORT_ERR_NOSYS;
}

eh_host_port_err_t eh_host_port_power_save_config(const eh_host_port_power_save_config_cfg_t *cfg)
{
	ARG_UNUSED(cfg);
	return EH_HOST_PORT_ERR_NOSYS;
}

eh_host_port_err_t eh_host_port_power_save_enter(eh_host_port_ps_type_t ps_type)
{
	ARG_UNUSED(ps_type);
	return EH_HOST_PORT_ERR_NOSYS;
}

eh_host_port_err_t eh_host_port_power_save_wakeup_gpio_config(eh_host_port_ps_type_t ps_type,
							      int gpio, int wake_level)
{
	ARG_UNUSED(ps_type);
	ARG_UNUSED(gpio);
	ARG_UNUSED(wake_level);
	return EH_HOST_PORT_ERR_NOSYS;
}

eh_host_port_wakeup_reason_t eh_host_port_wakeup_reason_get(void)
{
	return EH_HOST_PORT_WAKEUP_UNKNOWN;
}
