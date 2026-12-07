/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Zephyr implementation of the esp-hosted SDIO port
 * (port/os/include/eh_host_port_sdio.h) on the Zephyr SD/SDIO stack.
 *
 * The upstream SDIO bus driver (host/mcu/eh_host_mcu_transport/src/
 * eh_host_bus_sdio.c) owns the ESP slave protocol; this file only moves
 * bytes: CMD52/CMD53 register and FIFO access, card bring-up, and waiting
 * for the card interrupt.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sdhc.h>
#include <zephyr/logging/log.h>
#include <zephyr/sd/sd.h>
#include <zephyr/sd/sdio.h>
#include <zephyr/sd/sd_spec.h>

#include "esp_err.h"
#include "eh_host_port_sdio.h"
#include "eh_host_port_sdio_reg.h"
#include "eh_zephyr_port.h"

LOG_MODULE_DECLARE(esp_hosted, CONFIG_WIFI_LOG_LEVEL);

#define CCCR_INT_EN_MASTER BIT(0)
#define CCCR_INT_EN_FUNC1  BIT(SDIO_FUNC_1)

struct eh_zephyr_sdio {
	const struct device *sdhc;
	struct sd_card card;
	struct sdio_func func1;
	struct k_mutex lock;
	struct k_sem irq_sem;
	bool ready;
};

static struct eh_zephyr_sdio sdio_ctx = {
	.sdhc = DEVICE_DT_GET(EH_ZEPHYR_SDHC_NODE),
};

#define SDIO_LOCK(c, required)                                                                    \
	do {                                                                                       \
		if (required) {                                                                    \
			k_mutex_lock(&(c)->lock, K_FOREVER);                                       \
		}                                                                                  \
	} while (0)

#define SDIO_UNLOCK(c, required)                                                                  \
	do {                                                                                       \
		if (required) {                                                                    \
			k_mutex_unlock(&(c)->lock);                                                \
		}                                                                                  \
	} while (0)

static int to_esp_err(int ret, const char *op, uint32_t reg, uint16_t size)
{
	if (ret) {
		LOG_ERR("SDIO %s reg 0x%03x len %u failed: %d", op, reg, size, ret);
		return ESP_FAIL;
	}
	return ESP_OK;
}

static void card_irq(const struct device *dev, int reason, const void *user_data)
{
	struct eh_zephyr_sdio *c = (struct eh_zephyr_sdio *)user_data;

	ARG_UNUSED(dev);

	if (reason & SDHC_INT_SDIO) {
		k_sem_give(&c->irq_sem);
	}
}

void *eh_host_port_sdio_init(void)
{
	struct eh_zephyr_sdio *c = &sdio_ctx;

	if (!device_is_ready(c->sdhc)) {
		LOG_ERR("SDHC %s not ready", c->sdhc->name);
		return NULL;
	}
	k_mutex_init(&c->lock);
	k_sem_init(&c->irq_sem, 0, 1);
	return c;
}

int eh_host_port_sdio_deinit(void *ctx)
{
	struct eh_zephyr_sdio *c = ctx;

	if (!c) {
		return ESP_FAIL;
	}
	if (IS_ENABLED(CONFIG_WIFI_ESP_HOSTED_SDIO_USE_IRQ)) {
		sdhc_disable_interrupt(c->sdhc, SDHC_INT_SDIO);
	}
	c->ready = false;
	return ESP_OK;
}

int eh_host_port_sdio_card_init(void *ctx, bool show_config)
{
	struct eh_zephyr_sdio *c = ctx;
	int ret;

	if (!c) {
		return ESP_FAIL;
	}
	c->ready = false;

	/* CMD5/CMD3/CMD7, bus width and speed per devicetree */
	ret = sd_init(c->sdhc, &c->card);
	if (ret) {
		LOG_DBG("sd_init: %d", ret);
		return ESP_FAIL;
	}
	if (c->card.type != CARD_SDIO) {
		LOG_ERR("card on %s is not SDIO", c->sdhc->name);
		return ESP_FAIL;
	}

	ret = sdio_init_func(&c->card, &c->func1, SDIO_FUNC_NUM_1);
	if (!ret) {
		ret = sdio_enable_func(&c->func1);
	}
	if (!ret) {
		ret = sdio_set_block_size(&c->card.func0, ESP_BLOCK_SIZE);
	}
	if (!ret) {
		ret = sdio_set_block_size(&c->func1, ESP_BLOCK_SIZE);
	}
	if (!ret) {
		/* Route function 1 interrupts to the host. */
		ret = sdio_write_byte(&c->card.func0, SDIO_CCCR_INT_EN,
				      CCCR_INT_EN_MASTER | CCCR_INT_EN_FUNC1);
	}
	if (ret) {
		LOG_ERR("SDIO function 1 setup failed: %d", ret);
		return ESP_FAIL;
	}

	if (IS_ENABLED(CONFIG_WIFI_ESP_HOSTED_SDIO_USE_IRQ)) {
		ret = sdhc_enable_interrupt(c->sdhc, card_irq, SDHC_INT_SDIO, c);
		if (ret) {
			LOG_WRN("SDIO card interrupt unavailable (%d), polling", ret);
		}
	}

	if (show_config) {
		LOG_INF("SDIO card up: %u-bit, %u Hz, block %u",
			c->card.bus_width == SDHC_BUS_WIDTH4BIT ? 4 : 1,
			c->card.bus_io.clock, c->func1.block_size);
	}
	c->ready = true;
	return ESP_OK;
}

int eh_host_port_sdio_card_deinit(void *ctx)
{
	struct eh_zephyr_sdio *c = ctx;

	if (c) {
		c->ready = false;
	}
	return ESP_OK;
}

/* Slave registers are addressed by their low 10 bits (ESP_ADDRESS_MASK). */

int eh_host_port_sdio_read_reg(void *ctx, uint32_t reg, uint8_t *data, uint16_t size,
			       bool lock_required)
{
	struct eh_zephyr_sdio *c = ctx;
	int ret;

	if (!c || !c->ready) {
		return ESP_FAIL;
	}
	reg &= ESP_ADDRESS_MASK;

	SDIO_LOCK(c, lock_required);
	ret = size <= 1 ? sdio_read_byte(&c->func1, reg, data)
			: sdio_read_addr(&c->func1, reg, data, size);
	SDIO_UNLOCK(c, lock_required);
	return to_esp_err(ret, "read", reg, size);
}

int eh_host_port_sdio_write_reg(void *ctx, uint32_t reg, uint8_t *data, uint16_t size,
				bool lock_required)
{
	struct eh_zephyr_sdio *c = ctx;
	int ret;

	if (!c || !c->ready) {
		return ESP_FAIL;
	}
	reg &= ESP_ADDRESS_MASK;

	SDIO_LOCK(c, lock_required);
	ret = size <= 1 ? sdio_write_byte(&c->func1, reg, *data)
			: sdio_write_addr(&c->func1, reg, data, size);
	SDIO_UNLOCK(c, lock_required);
	return to_esp_err(ret, "write", reg, size);
}

/*
 * FIFO access: upstream addresses the data window as
 * ESP_SLAVE_CMD53_END_ADDR - len so the transfer ends at the window end.
 * Lengths are padded to 4 bytes as the IDF port does; sdio_*_addr() splits
 * into block-mode and byte-mode CMD53s.
 */

int eh_host_port_sdio_read_block(void *ctx, uint32_t reg, uint8_t *data, uint16_t size,
				 bool lock_required)
{
	struct eh_zephyr_sdio *c = ctx;
	int ret;

	if (!c || !c->ready) {
		return ESP_FAIL;
	}

	SDIO_LOCK(c, lock_required);
	ret = size <= 1 ? sdio_read_byte(&c->func1, reg, data)
			: sdio_read_addr(&c->func1, reg, data,
					 EH_HOST_PORT_SDIO_RX_LEN_TO_TRANSFER(size));
	SDIO_UNLOCK(c, lock_required);
	return to_esp_err(ret, "read_block", reg, size);
}

int eh_host_port_sdio_write_block(void *ctx, uint32_t reg, uint8_t *data, uint16_t size,
				  bool lock_required)
{
	struct eh_zephyr_sdio *c = ctx;
	int ret;

	if (!c || !c->ready) {
		return ESP_FAIL;
	}

	SDIO_LOCK(c, lock_required);
	ret = size <= 1 ? sdio_write_byte(&c->func1, reg, *data)
			: sdio_write_addr(&c->func1, reg, data,
					  EH_HOST_PORT_SDIO_TX_LEN_TO_TRANSFER(size));
	SDIO_UNLOCK(c, lock_required);
	return to_esp_err(ret, "write_block", reg, size);
}

/*
 * Blocks until the card interrupt fires or the poll interval elapses. Both
 * return ESP_OK: the caller reads the slave's interrupt register and
 * ignores a wakeup with nothing pending, so the poll is a safety net for
 * a missed or unavailable card interrupt.
 */
int eh_host_port_sdio_wait_slave_intr(void *ctx, uint32_t ticks_to_wait)
{
	struct eh_zephyr_sdio *c = ctx;

	ARG_UNUSED(ticks_to_wait);

	if (!c) {
		return ESP_FAIL;
	}

	if (IS_ENABLED(CONFIG_WIFI_ESP_HOSTED_SDIO_USE_IRQ) && c->ready) {
		/* The SDHC driver masks the card interrupt when it fires; re-arm. */
		sdhc_enable_interrupt(c->sdhc, card_irq, SDHC_INT_SDIO, c);
	}
	(void)k_sem_take(&c->irq_sem, K_MSEC(CONFIG_WIFI_ESP_HOSTED_SDIO_POLL_MS));
	return ESP_OK;
}
