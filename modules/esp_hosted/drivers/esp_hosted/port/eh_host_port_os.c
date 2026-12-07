/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Zephyr implementation of the esp-hosted OS port: tasks, mutexes,
 * condition variables, semaphores, event groups and queues
 * (port/os/include/eh_host_port_task.h, eh_host_port_sync.h).
 *
 * Threads come from a static pool of CONFIG_WIFI_ESP_HOSTED_THREAD_POOL_SIZE
 * slots so the stack memory is fixed at build time; the other objects are
 * heap-allocated, as upstream creates and destroys them at runtime.
 */

#include <stdlib.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "eh_host_port_err.h"
#include "eh_host_port_task.h"
#include "eh_host_port_sync.h"

LOG_MODULE_DECLARE(esp_hosted, CONFIG_WIFI_LOG_LEVEL);

static k_timeout_t to_timeout(uint32_t ms)
{
	return ms == EH_HOST_PORT_WAIT_FOREVER ? K_FOREVER : K_MSEC(ms);
}

/* ── Tasks ─────────────────────────────────────────────────────────────── */

struct eh_host_port_task {
	struct k_thread thread;
	eh_host_port_task_fn_t fn;
	void *arg;
	bool in_use;
	bool detached;
	/* Detached task returned; slot is reusable once the thread is gone. */
	bool exited;
};

#define POOL_SIZE  CONFIG_WIFI_ESP_HOSTED_THREAD_POOL_SIZE
#define STACK_SIZE CONFIG_WIFI_ESP_HOSTED_THREAD_STACK_SIZE

static struct eh_host_port_task task_pool[POOL_SIZE];
static K_THREAD_STACK_ARRAY_DEFINE(task_stacks, POOL_SIZE, STACK_SIZE);
static K_MUTEX_DEFINE(task_pool_lock);

static void task_entry(void *p1, void *p2, void *p3)
{
	struct eh_host_port_task *t = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	t->fn(t->arg);

	if (t->detached) {
		k_mutex_lock(&task_pool_lock, K_FOREVER);
		t->exited = true;
		k_mutex_unlock(&task_pool_lock);
	}
}

static struct eh_host_port_task *task_slot_take(void)
{
	struct eh_host_port_task *slot = NULL;

	k_mutex_lock(&task_pool_lock, K_FOREVER);
	for (int i = 0; i < POOL_SIZE; i++) {
		struct eh_host_port_task *t = &task_pool[i];

		if (t->in_use && t->detached && t->exited) {
			/* Returned from its entry; join so the stack is free. */
			k_thread_join(&t->thread, K_FOREVER);
			t->in_use = false;
		}
		if (!t->in_use) {
			t->in_use = true;
			slot = t;
			break;
		}
	}
	k_mutex_unlock(&task_pool_lock);
	return slot;
}

static void task_slot_release(struct eh_host_port_task *t)
{
	k_mutex_lock(&task_pool_lock, K_FOREVER);
	t->in_use = false;
	k_mutex_unlock(&task_pool_lock);
}

eh_host_port_err_t eh_host_port_task_create(const eh_host_port_task_create_cfg_t *cfg,
					    eh_host_port_task_t **out)
{
	if (!cfg || !cfg->fn) {
		return EH_HOST_PORT_ERR_INVAL;
	}
	if (cfg->flags & ~(uint32_t)EH_HOST_PORT_TASK_DETACHED) {
		return EH_HOST_PORT_ERR_INVAL;
	}

	bool detached = (cfg->flags & EH_HOST_PORT_TASK_DETACHED) != 0;

	if (!detached && !out) {
		return EH_HOST_PORT_ERR_INVAL;
	}
	if (cfg->stack_bytes > STACK_SIZE) {
		LOG_ERR("task %s wants %zu B stack, slots are %d B "
			"(CONFIG_WIFI_ESP_HOSTED_THREAD_STACK_SIZE)",
			cfg->name ? cfg->name : "?", cfg->stack_bytes, STACK_SIZE);
		return EH_HOST_PORT_ERR_NOMEM;
	}

	struct eh_host_port_task *t = task_slot_take();

	if (!t) {
		LOG_ERR("no free thread slot for %s "
			"(CONFIG_WIFI_ESP_HOSTED_THREAD_POOL_SIZE)",
			cfg->name ? cfg->name : "?");
		return EH_HOST_PORT_ERR_NOMEM;
	}

	t->fn = cfg->fn;
	t->arg = cfg->arg;
	t->detached = detached;
	t->exited = false;

	/* Upstream priorities are FreeRTOS-scaled; use one Zephyr priority. */
	k_thread_create(&t->thread, task_stacks[t - task_pool], STACK_SIZE, task_entry, t,
			NULL, NULL, CONFIG_WIFI_ESP_HOSTED_THREAD_PRIORITY, 0, K_NO_WAIT);
	if (cfg->name) {
		k_thread_name_set(&t->thread, cfg->name);
	}

	if (out) {
		*out = detached ? NULL : t;
	}
	return EH_HOST_PORT_OK;
}

eh_host_port_err_t eh_host_port_task_join(eh_host_port_task_t *task)
{
	if (!task) {
		return EH_HOST_PORT_ERR_INVAL;
	}
	return k_thread_join(&task->thread, K_FOREVER) == 0 ? EH_HOST_PORT_OK
							     : EH_HOST_PORT_ERR;
}

eh_host_port_err_t eh_host_port_task_destroy(eh_host_port_task_t *task)
{
	if (!task) {
		return EH_HOST_PORT_ERR_INVAL;
	}
	/* Upstream contract: destroy only after join. */
	if (k_thread_join(&task->thread, K_NO_WAIT) != 0) {
		return EH_HOST_PORT_ERR_BUSY;
	}
	task_slot_release(task);
	return EH_HOST_PORT_OK;
}

eh_host_port_err_t eh_host_port_task_cancel(eh_host_port_task_t *task)
{
	if (!task) {
		return EH_HOST_PORT_ERR_INVAL;
	}
	/* Forced stop for tasks parked in an unwakeable wait; frees the handle. */
	k_thread_abort(&task->thread);
	task_slot_release(task);
	return EH_HOST_PORT_OK;
}

eh_host_port_err_t eh_host_port_task_wake(eh_host_port_task_t *task)
{
	if (!task) {
		return EH_HOST_PORT_ERR_INVAL;
	}
	k_wakeup(&task->thread);
	return EH_HOST_PORT_OK;
}

void eh_host_port_task_delay_ms(uint32_t ms)
{
	if (ms == 0) {
		k_yield();
	} else {
		k_msleep(ms);
	}
}

void eh_host_port_task_delay_us(uint32_t us)
{
	k_usleep(us);
}

/* ── Mutex ─────────────────────────────────────────────────────────────── */

struct eh_host_port_mutex {
	struct k_mutex m;
};

eh_host_port_mutex_t *eh_host_port_mutex_create(void)
{
	eh_host_port_mutex_t *m = malloc(sizeof(*m));

	if (m) {
		k_mutex_init(&m->m);
	}
	return m;
}

void eh_host_port_mutex_destroy(eh_host_port_mutex_t *m)
{
	free(m);
}

void eh_host_port_mutex_lock(eh_host_port_mutex_t *m)
{
	if (m) {
		k_mutex_lock(&m->m, K_FOREVER);
	}
}

void eh_host_port_mutex_unlock(eh_host_port_mutex_t *m)
{
	if (m) {
		k_mutex_unlock(&m->m);
	}
}

eh_host_port_err_t eh_host_port_mutex_lock_wait_ms(eh_host_port_mutex_t *m, uint32_t timeout_ms)
{
	if (!m) {
		return EH_HOST_PORT_ERR_INVAL;
	}
	return k_mutex_lock(&m->m, to_timeout(timeout_ms)) == 0 ? EH_HOST_PORT_OK
								 : EH_HOST_PORT_ERR_TIMEOUT;
}

/* ── Condition variable ────────────────────────────────────────────────── */

struct eh_host_port_cond {
	struct k_condvar c;
};

eh_host_port_cond_t *eh_host_port_cond_create(void)
{
	eh_host_port_cond_t *c = malloc(sizeof(*c));

	if (c) {
		k_condvar_init(&c->c);
	}
	return c;
}

void eh_host_port_cond_destroy(eh_host_port_cond_t *c)
{
	free(c);
}

void eh_host_port_cond_wait(eh_host_port_cond_t *c, eh_host_port_mutex_t *m)
{
	if (c && m) {
		k_condvar_wait(&c->c, &m->m, K_FOREVER);
	}
}

eh_host_port_err_t eh_host_port_cond_wait_ms(eh_host_port_cond_t *c, eh_host_port_mutex_t *m,
					     uint32_t timeout_ms)
{
	if (!c || !m) {
		return EH_HOST_PORT_ERR_INVAL;
	}
	return k_condvar_wait(&c->c, &m->m, to_timeout(timeout_ms)) == 0
		       ? EH_HOST_PORT_OK
		       : EH_HOST_PORT_ERR_TIMEOUT;
}

void eh_host_port_cond_signal(eh_host_port_cond_t *c)
{
	if (c) {
		k_condvar_signal(&c->c);
	}
}

void eh_host_port_cond_broadcast(eh_host_port_cond_t *c)
{
	if (c) {
		k_condvar_broadcast(&c->c);
	}
}

/* ── Semaphore ─────────────────────────────────────────────────────────── */

struct eh_host_port_sem {
	struct k_sem s;
};

eh_host_port_sem_t *eh_host_port_sem_create_counting(uint32_t max_count)
{
	if (max_count == 0) {
		return NULL;
	}

	eh_host_port_sem_t *s = malloc(sizeof(*s));

	if (s) {
		k_sem_init(&s->s, 0, max_count);
	}
	return s;
}

eh_host_port_sem_t *eh_host_port_sem_create(void)
{
	return eh_host_port_sem_create_counting(1);
}

void eh_host_port_sem_destroy(eh_host_port_sem_t *s)
{
	free(s);
}

eh_host_port_err_t eh_host_port_sem_post(eh_host_port_sem_t *s)
{
	if (!s) {
		return EH_HOST_PORT_ERR_INVAL;
	}
	k_sem_give(&s->s); /* saturates at max_count, like upstream ports */
	return EH_HOST_PORT_OK;
}

eh_host_port_err_t eh_host_port_sem_post_from_isr(eh_host_port_sem_t *s)
{
	return eh_host_port_sem_post(s);
}

eh_host_port_err_t eh_host_port_sem_wait_ms(eh_host_port_sem_t *s, uint32_t timeout_ms)
{
	if (!s) {
		return EH_HOST_PORT_ERR_INVAL;
	}
	return k_sem_take(&s->s, to_timeout(timeout_ms)) == 0 ? EH_HOST_PORT_OK
							       : EH_HOST_PORT_ERR_TIMEOUT;
}

eh_host_port_err_t eh_host_port_sem_try_wait(eh_host_port_sem_t *s)
{
	return eh_host_port_sem_wait_ms(s, 0);
}

/* ── Event group ───────────────────────────────────────────────────────── */

struct eh_host_port_event_group {
	struct k_event e;
};

eh_host_port_event_group_t *eh_host_port_event_group_create(void)
{
	eh_host_port_event_group_t *g = malloc(sizeof(*g));

	if (g) {
		k_event_init(&g->e);
	}
	return g;
}

void eh_host_port_event_group_delete(eh_host_port_event_group_t *g)
{
	free(g);
}

eh_host_port_event_bits_t eh_host_port_event_group_set_bits(eh_host_port_event_group_t *g,
							    eh_host_port_event_bits_t bits)
{
	k_event_post(&g->e, bits);
	return k_event_test(&g->e, UINT32_MAX);
}

eh_host_port_event_bits_t eh_host_port_event_group_clear_bits(eh_host_port_event_group_t *g,
							      eh_host_port_event_bits_t bits)
{
	/* FreeRTOS semantics: return the bits as they were before clearing. */
	eh_host_port_event_bits_t before = k_event_test(&g->e, UINT32_MAX);

	k_event_clear(&g->e, bits);
	return before;
}

eh_host_port_event_bits_t eh_host_port_event_group_wait_bits(eh_host_port_event_group_t *g,
							     eh_host_port_event_bits_t bits,
							     int clear_on_exit, int wait_for_all,
							     uint32_t timeout_ms)
{
	k_timeout_t to = to_timeout(timeout_ms);
	uint32_t got = wait_for_all ? k_event_wait_all(&g->e, bits, false, to)
				    : k_event_wait(&g->e, bits, false, to);

	if (got && clear_on_exit) {
		k_event_clear(&g->e, bits);
	}
	/* Like FreeRTOS, report the current bits on timeout. */
	return got ? got : k_event_test(&g->e, UINT32_MAX);
}

/* ── Queue ─────────────────────────────────────────────────────────────── */

struct eh_host_port_queue {
	struct k_msgq q;
	char buf[];
};

eh_host_port_queue_t *eh_host_port_queue_create(uint32_t depth, size_t item_size)
{
	if (depth == 0 || item_size == 0) {
		return NULL;
	}

	eh_host_port_queue_t *q = malloc(sizeof(*q) + (size_t)depth * item_size);

	if (q) {
		k_msgq_init(&q->q, q->buf, item_size, depth);
	}
	return q;
}

void eh_host_port_queue_destroy(eh_host_port_queue_t *q)
{
	if (q) {
		k_msgq_purge(&q->q);
		free(q);
	}
}

eh_host_port_err_t eh_host_port_queue_send(eh_host_port_queue_t *q, const void *item,
					   uint32_t timeout_ms)
{
	if (!q || !item) {
		return EH_HOST_PORT_ERR_INVAL;
	}
	return k_msgq_put(&q->q, item, to_timeout(timeout_ms)) == 0 ? EH_HOST_PORT_OK
								     : EH_HOST_PORT_ERR_TIMEOUT;
}

eh_host_port_err_t eh_host_port_queue_receive(eh_host_port_queue_t *q, void *out_item,
					      uint32_t timeout_ms)
{
	if (!q || !out_item) {
		return EH_HOST_PORT_ERR_INVAL;
	}
	return k_msgq_get(&q->q, out_item, to_timeout(timeout_ms)) == 0
		       ? EH_HOST_PORT_OK
		       : EH_HOST_PORT_ERR_TIMEOUT;
}

eh_host_port_err_t eh_host_port_queue_peek(eh_host_port_queue_t *q, void *out_item,
					   uint32_t timeout_ms)
{
	if (!q || !out_item) {
		return EH_HOST_PORT_ERR_INVAL;
	}

	/* k_msgq_peek() does not block; poll until the deadline. */
	int64_t deadline = timeout_ms == EH_HOST_PORT_WAIT_FOREVER
				   ? INT64_MAX
				   : k_uptime_get() + timeout_ms;

	while (k_msgq_peek(&q->q, out_item) != 0) {
		if (k_uptime_get() >= deadline) {
			return EH_HOST_PORT_ERR_TIMEOUT;
		}
		k_msleep(1);
	}
	return EH_HOST_PORT_OK;
}

uint32_t eh_host_port_queue_count(const eh_host_port_queue_t *q)
{
	return q ? k_msgq_num_used_get((struct k_msgq *)&q->q) : 0;
}
