/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * esp_timer on Zephyr (port/idf_components/esp_timer/include/esp_timer.h):
 * k_timer expiries are forwarded to one dispatcher thread that runs the
 * callbacks in thread context, like ESP-IDF's esp_timer task.
 *
 * Upstream deletes RPC timeout timers from inside their own callback, so a
 * timer is never freed directly: esp_timer_delete() stops it and queues a
 * release behind any expiries already in flight, and the dispatcher frees
 * it once those have been skipped.
 */

#include <stdlib.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "esp_timer.h"

LOG_MODULE_DECLARE(esp_hosted, CONFIG_WIFI_LOG_LEVEL);

struct esp_timer {
	struct k_timer timer;
	esp_timer_cb_t cb;
	void *arg;
	bool periodic;
	bool active;
	bool deleted;
};

struct timer_msg {
	struct esp_timer *t;
	bool release;
};

K_MSGQ_DEFINE(esp_timer_q, sizeof(struct timer_msg), 32, 4);

static void timer_dispatch(void *p1, void *p2, void *p3)
{
	struct timer_msg msg;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		k_msgq_get(&esp_timer_q, &msg, K_FOREVER);
		if (msg.release) {
			free(msg.t);
		} else if (!msg.t->deleted) {
			if (!msg.t->periodic) {
				msg.t->active = false;
			}
			msg.t->cb(msg.t->arg);
		}
	}
}

K_THREAD_DEFINE(esp_timer_thread, CONFIG_WIFI_ESP_HOSTED_TIMER_STACK_SIZE, timer_dispatch, NULL,
		NULL, NULL, CONFIG_WIFI_ESP_HOSTED_THREAD_PRIORITY, 0, 0);

static void on_expiry(struct k_timer *timer)
{
	struct timer_msg msg = {.t = CONTAINER_OF(timer, struct esp_timer, timer)};

	if (k_msgq_put(&esp_timer_q, &msg, K_NO_WAIT) != 0) {
		LOG_WRN("esp_timer expiry dropped, dispatcher busy");
	}
}

esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out)
{
	if (!args || !args->callback || !out) {
		return ESP_ERR_INVALID_ARG;
	}

	struct esp_timer *t = calloc(1, sizeof(*t));

	if (!t) {
		return ESP_ERR_NO_MEM;
	}
	t->cb = args->callback;
	t->arg = args->arg;
	k_timer_init(&t->timer, on_expiry, NULL);
	*out = t;
	return ESP_OK;
}

static esp_err_t start(esp_timer_handle_t t, uint64_t us, bool periodic)
{
	if (!t || t->deleted) {
		return ESP_ERR_INVALID_ARG;
	}
	if (t->active) {
		return ESP_ERR_INVALID_STATE; /* ESP-IDF refuses to start a running timer */
	}
	t->periodic = periodic;
	t->active = true;
	k_timer_start(&t->timer, K_USEC(us), periodic ? K_USEC(us) : K_NO_WAIT);
	return ESP_OK;
}

esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t timeout_us)
{
	return start(t, timeout_us, false);
}

esp_err_t esp_timer_start_periodic(esp_timer_handle_t t, uint64_t period_us)
{
	return start(t, period_us, true);
}

esp_err_t esp_timer_stop(esp_timer_handle_t t)
{
	if (!t) {
		return ESP_ERR_INVALID_ARG;
	}
	if (!t->active) {
		return ESP_ERR_INVALID_STATE;
	}
	k_timer_stop(&t->timer);
	t->active = false;
	return ESP_OK;
}

esp_err_t esp_timer_restart(esp_timer_handle_t t, uint64_t timeout_us)
{
	if (!t || !t->active) {
		return ESP_ERR_INVALID_STATE;
	}
	k_timer_stop(&t->timer);
	t->active = false;
	return start(t, timeout_us, t->periodic);
}

esp_err_t esp_timer_delete(esp_timer_handle_t t)
{
	if (!t) {
		return ESP_ERR_INVALID_ARG;
	}
	k_timer_stop(&t->timer);
	t->active = false;
	t->deleted = true;

	struct timer_msg msg = {.t = t, .release = true};

	if (k_msgq_put(&esp_timer_q, &msg, K_NO_WAIT) != 0) {
		LOG_WRN("esp_timer release queue full, leaking timer");
	}
	return ESP_OK;
}

bool esp_timer_is_active(esp_timer_handle_t t)
{
	return t && t->active;
}

int64_t esp_timer_get_time(void)
{
	return (int64_t)k_ticks_to_us_floor64(k_uptime_ticks());
}
