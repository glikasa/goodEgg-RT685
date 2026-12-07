/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * esp_event on Zephyr: the subset of the ESP-IDF event loop API the
 * esp-hosted host stack uses (port/idf_components/esp_event/include/
 * esp_event.h), with one default loop dispatched from a dedicated thread.
 *
 * Posting copies the payload, so posters never wait on handlers. Handlers
 * run one event at a time, in posting order, outside the registry lock so
 * they may register, unregister or post themselves. Loop handles passed to
 * the _with() and _to() variants are accepted and map to the default loop.
 */

#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/slist.h>

#include "esp_event.h"

LOG_MODULE_DECLARE(esp_hosted, CONFIG_WIFI_LOG_LEVEL);

struct evt_handler {
	sys_snode_t node;
	esp_event_base_t base;
	int32_t id;
	esp_event_handler_t fn;
	void *arg;
};

struct evt_msg {
	esp_event_base_t base;
	int32_t id;
	void *data;
};

/* Upper bound on handlers invoked for a single event. */
#define MAX_MATCHES 16

static sys_slist_t handlers = SYS_SLIST_STATIC_INIT(&handlers);
static K_MUTEX_DEFINE(handlers_lock);

K_MSGQ_DEFINE(esp_event_q, sizeof(struct evt_msg), CONFIG_WIFI_ESP_HOSTED_EVENT_QUEUE_DEPTH, 4);
static K_THREAD_STACK_DEFINE(evt_stack, CONFIG_WIFI_ESP_HOSTED_EVENT_STACK_SIZE);
static struct k_thread evt_thread;
static atomic_t loop_started;

static bool matches(const struct evt_handler *h, esp_event_base_t base, int32_t id)
{
	return (h->base == ESP_EVENT_ANY_BASE || h->base == base) &&
	       (h->id == ESP_EVENT_ANY_ID || h->id == id);
}

static void dispatch(const struct evt_msg *msg)
{
	struct evt_handler snapshot[MAX_MATCHES];
	struct evt_handler *h;
	size_t n = 0;

	k_mutex_lock(&handlers_lock, K_FOREVER);
	SYS_SLIST_FOR_EACH_CONTAINER(&handlers, h, node) {
		if (matches(h, msg->base, msg->id)) {
			if (n == ARRAY_SIZE(snapshot)) {
				LOG_WRN("event %s:%d: more than %d handlers", msg->base, msg->id,
					MAX_MATCHES);
				break;
			}
			snapshot[n++] = *h;
		}
	}
	k_mutex_unlock(&handlers_lock);

	for (size_t i = 0; i < n; i++) {
		snapshot[i].fn(snapshot[i].arg, msg->base, msg->id, msg->data);
	}
}

static void evt_loop(void *p1, void *p2, void *p3)
{
	struct evt_msg msg;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		k_msgq_get(&esp_event_q, &msg, K_FOREVER);
		dispatch(&msg);
		free(msg.data);
	}
}

esp_err_t esp_event_loop_create_default(void)
{
	if (atomic_cas(&loop_started, 0, 1)) {
		k_thread_create(&evt_thread, evt_stack, K_THREAD_STACK_SIZEOF(evt_stack),
				evt_loop, NULL, NULL, NULL,
				CONFIG_WIFI_ESP_HOSTED_THREAD_PRIORITY, 0, K_NO_WAIT);
		k_thread_name_set(&evt_thread, "esp_event");
	}
	/* Idempotent, like the --wrap upstream applies on ESP-IDF. */
	return ESP_OK;
}

esp_err_t esp_event_loop_delete_default(void)
{
	/* The loop lives for the life of the system. */
	return ESP_OK;
}

esp_err_t esp_event_loop_create(const esp_event_loop_args_t *args,
				esp_event_loop_handle_t *event_loop)
{
	ARG_UNUSED(args);

	if (!event_loop) {
		return ESP_ERR_INVALID_ARG;
	}
	*event_loop = (esp_event_loop_handle_t)&esp_event_q;
	return esp_event_loop_create_default();
}

esp_err_t esp_event_loop_delete(esp_event_loop_handle_t event_loop)
{
	ARG_UNUSED(event_loop);
	return ESP_OK;
}

esp_err_t esp_event_loop_run(esp_event_loop_handle_t event_loop, TickType_t ticks_to_run)
{
	ARG_UNUSED(event_loop);
	ARG_UNUSED(ticks_to_run);
	return ESP_ERR_NOT_SUPPORTED; /* the loop has its own thread */
}

/* ── Registration ──────────────────────────────────────────────────────── */

static esp_err_t add_handler(esp_event_base_t base, int32_t id, esp_event_handler_t fn,
			     void *arg, esp_event_handler_instance_t *instance)
{
	if (!fn) {
		return ESP_ERR_INVALID_ARG;
	}

	struct evt_handler *h = malloc(sizeof(*h));

	if (!h) {
		return ESP_ERR_NO_MEM;
	}
	*h = (struct evt_handler){.base = base, .id = id, .fn = fn, .arg = arg};

	k_mutex_lock(&handlers_lock, K_FOREVER);
	sys_slist_append(&handlers, &h->node);
	k_mutex_unlock(&handlers_lock);

	if (instance) {
		*instance = h;
	}
	return ESP_OK;
}

/* Removes the entry that is `instance`, or else the first one matching fn. */
static esp_err_t remove_handler(esp_event_base_t base, int32_t id, esp_event_handler_t fn,
				esp_event_handler_instance_t instance)
{
	struct evt_handler *h, *found = NULL;

	k_mutex_lock(&handlers_lock, K_FOREVER);
	SYS_SLIST_FOR_EACH_CONTAINER(&handlers, h, node) {
		if (h->base != base || h->id != id) {
			continue;
		}
		if (instance ? (void *)h == instance : h->fn == fn) {
			found = h;
			break;
		}
	}
	if (found) {
		sys_slist_find_and_remove(&handlers, &found->node);
	}
	k_mutex_unlock(&handlers_lock);

	free(found);
	return found ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t esp_event_handler_register(esp_event_base_t base, int32_t id,
				     esp_event_handler_t fn, void *arg)
{
	return add_handler(base, id, fn, arg, NULL);
}

esp_err_t esp_event_handler_register_with(esp_event_loop_handle_t loop, esp_event_base_t base,
					  int32_t id, esp_event_handler_t fn, void *arg)
{
	ARG_UNUSED(loop);
	return add_handler(base, id, fn, arg, NULL);
}

esp_err_t esp_event_handler_instance_register(esp_event_base_t base, int32_t id,
					      esp_event_handler_t fn, void *arg,
					      esp_event_handler_instance_t *instance)
{
	return add_handler(base, id, fn, arg, instance);
}

esp_err_t esp_event_handler_instance_register_with(esp_event_loop_handle_t loop,
						   esp_event_base_t base, int32_t id,
						   esp_event_handler_t fn, void *arg,
						   esp_event_handler_instance_t *instance)
{
	ARG_UNUSED(loop);
	return add_handler(base, id, fn, arg, instance);
}

esp_err_t esp_event_handler_unregister(esp_event_base_t base, int32_t id,
				       esp_event_handler_t fn)
{
	return remove_handler(base, id, fn, NULL);
}

esp_err_t esp_event_handler_unregister_with(esp_event_loop_handle_t loop, esp_event_base_t base,
					    int32_t id, esp_event_handler_t fn)
{
	ARG_UNUSED(loop);
	return remove_handler(base, id, fn, NULL);
}

esp_err_t esp_event_handler_instance_unregister(esp_event_base_t base, int32_t id,
						esp_event_handler_instance_t instance)
{
	return instance ? remove_handler(base, id, NULL, instance) : ESP_ERR_INVALID_ARG;
}

esp_err_t esp_event_handler_instance_unregister_with(esp_event_loop_handle_t loop,
						     esp_event_base_t base, int32_t id,
						     esp_event_handler_instance_t instance)
{
	ARG_UNUSED(loop);
	return esp_event_handler_instance_unregister(base, id, instance);
}

/* ── Posting ───────────────────────────────────────────────────────────── */

static esp_err_t post(esp_event_base_t base, int32_t id, const void *data, size_t size,
		      k_timeout_t timeout)
{
	if (!atomic_get(&loop_started)) {
		return ESP_ERR_INVALID_STATE;
	}

	struct evt_msg msg = {.base = base, .id = id};

	if (data && size) {
		msg.data = malloc(size);
		if (!msg.data) {
			return ESP_ERR_NO_MEM;
		}
		memcpy(msg.data, data, size);
	}

	if (k_msgq_put(&esp_event_q, &msg, timeout) != 0) {
		free(msg.data);
		LOG_WRN("event %s:%d dropped, queue full", base, id);
		return ESP_ERR_TIMEOUT;
	}
	return ESP_OK;
}

esp_err_t esp_event_post(esp_event_base_t base, int32_t id, void *data, size_t size,
			 TickType_t ticks_to_wait)
{
	return post(base, id, data, size,
		    ticks_to_wait == portMAX_DELAY ? K_FOREVER : K_MSEC(ticks_to_wait));
}

esp_err_t esp_event_post_to(esp_event_loop_handle_t loop, esp_event_base_t base, int32_t id,
			    void *data, size_t size, TickType_t ticks_to_wait)
{
	ARG_UNUSED(loop);
	return esp_event_post(base, id, data, size, ticks_to_wait);
}
