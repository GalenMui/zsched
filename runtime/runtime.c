/*
 * zsched — runtime, device and buffer objects, and the scheduler loop.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The scheduler runs on its own thread and, like XSched's daemon, sees only
 * *events* and *queue status* — never commands. That keeps per-command cost off
 * the scheduling path, which matters far more on a 650 MHz Cortex-A9 than it
 * does on the x86 hosts XSched was measured on.
 *
 * Lock order: rt->mtx -> q->mtx -> ev->mtx. A backend call is never issued
 * while rt->mtx is held; the scheduler copies decisions out, drops the lock,
 * then applies them.
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "internal.h"

/* ------------------------------------------------------------------ */
/* Backend registry                                                    */
/* ------------------------------------------------------------------ */

#define ZS_MAX_BACKENDS 8

static const zs_backend_ops_t *g_backends[ZS_MAX_BACKENDS];
static size_t g_backend_count;
static pthread_mutex_t g_backend_mtx = PTHREAD_MUTEX_INITIALIZER;

zs_status_t zs_backend_register(const zs_backend_ops_t *ops)
{
    size_t i;

    if (ops == NULL || ops->name == NULL) return ZS_ERR_INVALID_ARG;
    /* Mandatory Lv1 surface. Refusing here beats a NULL call later. */
    if (ops->probe == NULL || ops->hwq_create == NULL ||
        ops->hwq_destroy == NULL || ops->launch == NULL || ops->poll == NULL) {
        return ZS_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&g_backend_mtx);
    for (i = 0; i < g_backend_count; i++) {
        if (strcmp(g_backends[i]->name, ops->name) == 0) {
            pthread_mutex_unlock(&g_backend_mtx);
            return ZS_ERR_BUSY;
        }
    }
    if (g_backend_count >= ZS_MAX_BACKENDS) {
        pthread_mutex_unlock(&g_backend_mtx);
        return ZS_ERR_NOMEM;
    }
    g_backends[g_backend_count++] = ops;
    pthread_mutex_unlock(&g_backend_mtx);
    return ZS_OK;
}

const zs_backend_ops_t *zs_backend_find(const char *name)
{
    size_t i;
    const zs_backend_ops_t *found = NULL;

    if (name == NULL) return NULL;
    pthread_mutex_lock(&g_backend_mtx);
    for (i = 0; i < g_backend_count; i++) {
        if (strcmp(g_backends[i]->name, name) == 0) {
            found = g_backends[i];
            break;
        }
    }
    pthread_mutex_unlock(&g_backend_mtx);
    return found;
}

size_t zs_backend_count(void)
{
    size_t n;
    pthread_mutex_lock(&g_backend_mtx);
    n = g_backend_count;
    pthread_mutex_unlock(&g_backend_mtx);
    return n;
}

const zs_backend_ops_t *zs_backend_at(size_t idx)
{
    const zs_backend_ops_t *p = NULL;
    pthread_mutex_lock(&g_backend_mtx);
    if (idx < g_backend_count) p = g_backends[idx];
    pthread_mutex_unlock(&g_backend_mtx);
    return p;
}

/* ------------------------------------------------------------------ */
/* Scheduler                                                           */
/* ------------------------------------------------------------------ */

void zs_runtime_schedule_once(zs_runtime_t *rt)
{
    zs_sched_entity_t entities[ZS_MAX_QUEUES];
    zs_sched_decision_t decisions[ZS_MAX_QUEUES];
    zs_queue_t *queues[ZS_MAX_QUEUES];
    zs_sched_snapshot_t snap;
    size_t count = 0;
    size_t ndec = 0;
    size_t i;
    uint64_t now;
    const zs_policy_ops_t *ops;
    zs_policy_t *policy;
    zs_status_t rc;

    /* rt->mtx is held across snapshot building AND the policy call. Holding it
     * is what makes zs_runtime_set_policy safe: without it the policy object
     * could be freed underneath a schedule() already in progress. This is sound
     * only because the policy contract forbids blocking, allocating, or calling
     * back into the runtime (see zsched/policy.h), so the critical section is
     * bounded and cannot invert the rt->mtx -> q->mtx lock order. */
    pthread_mutex_lock(&rt->mtx);
    ops = rt->policy_ops;
    policy = rt->policy;
    for (i = 0; i < rt->queue_count && count < ZS_MAX_QUEUES; i++) {
        queues[count] = rt->queues[i];
        /* Pin under rt->mtx. Unregistration also happens under rt->mtx, so a
         * queue that has been unregistered can never be pinned here. */
        (void)atomic_fetch_add(&queues[count]->refs, 1);
        count++;
    }
    if (ops == NULL || policy == NULL || count == 0) {
        for (i = 0; i < count; i++) {
            (void)atomic_fetch_sub(&queues[i]->refs, 1);
        }
        pthread_mutex_unlock(&rt->mtx);
        return;
    }

    now = zs_now_ns();
    for (i = 0; i < count; i++) {
        zs_queue_snapshot(queues[i], &entities[i], now);
    }

    memset(&snap, 0, sizeof(snap));
    snap.entities = entities;
    snap.count = count;
    snap.now_ns = now;
    snap.tick_ns = rt->tick_ns;
    for (i = 0; i < count; i++) {
        if (entities[i].state == ZS_QUEUE_RUNNING) {
            snap.running_id = entities[i].queue_id;
            snap.running_valid = 1;
            break;
        }
    }

    rc = ops->schedule(policy, &snap, decisions, ZS_MAX_QUEUES, &ndec);
    pthread_mutex_unlock(&rt->mtx);

    if (rc != ZS_OK) {
        ZS_WARN("policy '%s' failed to produce a schedule", ops->name);
        for (i = 0; i < count; i++) {
            (void)atomic_fetch_sub(&queues[i]->refs, 1);
        }
        return;
    }

    /* Decisions are applied without rt->mtx held, so a backend call inside
     * suspend/resume cannot deadlock against queue creation. */
    for (i = 0; i < ndec; i++) {
        size_t j;
        for (j = 0; j < count; j++) {
            if (entities[j].queue_id != decisions[i].queue_id) continue;
            if (decisions[i].action == ZS_ACTION_SUSPEND) {
                (void)zs_queue_apply_suspend(queues[j]);
            } else if (decisions[i].action == ZS_ACTION_RESUME) {
                (void)zs_queue_apply_resume(queues[j]);
            }
            break;
        }
    }

    for (i = 0; i < count; i++) {
        (void)atomic_fetch_sub(&queues[i]->refs, 1);
    }
}

static void *sched_thread(void *arg)
{
    zs_runtime_t *rt = arg;

    pthread_mutex_lock(&rt->mtx);
    while (!rt->sched_stop) {
        uint64_t tick = rt->tick_ns;
        struct timespec ts;

        if (!rt->sched_wake) {
            if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
                ts.tv_sec += (time_t)(tick / 1000000000ULL);
                ts.tv_nsec += (long)(tick % 1000000000ULL);
                if (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec += 1;
                    ts.tv_nsec -= 1000000000L;
                }
                (void)pthread_cond_timedwait(&rt->sched_cv, &rt->mtx, &ts);
            }
        }
        rt->sched_wake = false;
        if (rt->sched_stop) break;
        pthread_mutex_unlock(&rt->mtx);

        zs_runtime_schedule_once(rt);

        pthread_mutex_lock(&rt->mtx);
    }
    pthread_mutex_unlock(&rt->mtx);
    return NULL;
}

void zs_runtime_notify(zs_runtime_t *rt)
{
    if (rt == NULL) return;
    pthread_mutex_lock(&rt->mtx);
    rt->sched_wake = true;
    pthread_cond_signal(&rt->sched_cv);
    pthread_mutex_unlock(&rt->mtx);
}

void zs_runtime_hint(zs_runtime_t *rt, uint64_t queue_id, const zs_hints_t *h)
{
    if (rt == NULL || h == NULL) return;
    pthread_mutex_lock(&rt->mtx);
    if (rt->policy != NULL && rt->policy_ops != NULL &&
        rt->policy_ops->recv_hint != NULL) {
        rt->policy_ops->recv_hint(rt->policy, queue_id, h);
    }
    pthread_mutex_unlock(&rt->mtx);
}

zs_status_t zs_runtime_register_queue(zs_runtime_t *rt, zs_queue_t *q)
{
    pthread_mutex_lock(&rt->mtx);
    if (rt->queue_count >= ZS_MAX_QUEUES) {
        pthread_mutex_unlock(&rt->mtx);
        return ZS_ERR_NOMEM;
    }
    q->id = ++rt->next_queue_id;
    rt->queues[rt->queue_count++] = q;
    pthread_mutex_unlock(&rt->mtx);
    return ZS_OK;
}

void zs_runtime_unregister_queue(zs_runtime_t *rt, zs_queue_t *q)
{
    size_t i;

    pthread_mutex_lock(&rt->mtx);
    for (i = 0; i < rt->queue_count; i++) {
        if (rt->queues[i] == q) {
            rt->queues[i] = rt->queues[rt->queue_count - 1];
            rt->queue_count--;
            break;
        }
    }
    pthread_mutex_unlock(&rt->mtx);
}

/* ------------------------------------------------------------------ */
/* Runtime lifecycle                                                   */
/* ------------------------------------------------------------------ */

zs_status_t zs_runtime_create(zs_runtime_t **out, const zs_runtime_config_t *cfg)
{
    zs_runtime_config_t defaults;
    zs_runtime_t *rt;
    zs_status_t rc;

    if (out == NULL) return ZS_ERR_INVALID_ARG;
    if (cfg == NULL) {
        zs_runtime_config_init(&defaults);
        cfg = &defaults;
    }

    zs_backend_register_builtin();
    zs_policy_register_builtin();

    rt = calloc(1, sizeof(*rt));
    if (rt == NULL) return ZS_ERR_NOMEM;

    rt->cfg = *cfg;
    rt->tick_ns = cfg->tick_ns != 0 ? cfg->tick_ns : 1000000ULL;

    zs_log_set(cfg->log_level, cfg->log_fn, cfg->log_user);

    if (pthread_mutex_init(&rt->mtx, NULL) != 0) { rc = ZS_ERR_NOMEM; goto fail; }
    if (pthread_cond_init(&rt->sched_cv, NULL) != 0) {
        (void)pthread_mutex_destroy(&rt->mtx);
        rc = ZS_ERR_NOMEM;
        goto fail;
    }

    rc = zs_runtime_set_policy(rt, cfg->policy != NULL ? cfg->policy : "fifo");
    if (rc != ZS_OK) goto fail_sync;

    if (cfg->scheduler_enabled) {
        if (pthread_create(&rt->sched_thread, NULL, sched_thread, rt) != 0) {
            rc = ZS_ERR_NOMEM;
            goto fail_policy;
        }
        rt->sched_running = true;
    }

    *out = rt;
    ZS_INFO("runtime created: policy=%s tick=%lluns scheduler=%s",
            rt->policy_name, (unsigned long long)rt->tick_ns,
            cfg->scheduler_enabled ? "on" : "off");
    return ZS_OK;

fail_policy:
    if (rt->policy != NULL && rt->policy_ops != NULL) {
        rt->policy_ops->destroy(rt->policy);
    }
fail_sync:
    (void)pthread_cond_destroy(&rt->sched_cv);
    (void)pthread_mutex_destroy(&rt->mtx);
fail:
    free(rt);
    return rc;
}

zs_status_t zs_runtime_destroy(zs_runtime_t *rt)
{
    if (rt == NULL) return ZS_ERR_INVALID_ARG;

    pthread_mutex_lock(&rt->mtx);
    if (rt->queue_count > 0) {
        pthread_mutex_unlock(&rt->mtx);
        ZS_ERROR("zs_runtime_destroy: %zu queue(s) still open",
                 rt->queue_count);
        return ZS_ERR_BUSY;
    }
    if (rt->device_count > 0) {
        pthread_mutex_unlock(&rt->mtx);
        ZS_ERROR("zs_runtime_destroy: %zu device(s) still open",
                 rt->device_count);
        return ZS_ERR_BUSY;
    }
    rt->sched_stop = true;
    pthread_cond_broadcast(&rt->sched_cv);
    pthread_mutex_unlock(&rt->mtx);

    if (rt->sched_running) {
        (void)pthread_join(rt->sched_thread, NULL);
    }
    if (rt->policy != NULL && rt->policy_ops != NULL) {
        rt->policy_ops->destroy(rt->policy);
    }
    (void)pthread_cond_destroy(&rt->sched_cv);
    (void)pthread_mutex_destroy(&rt->mtx);
    free(rt);
    return ZS_OK;
}

zs_status_t zs_runtime_set_policy(zs_runtime_t *rt, const char *name)
{
    const zs_policy_ops_t *ops;
    zs_policy_t *p = NULL;
    zs_policy_t *old = NULL;
    const zs_policy_ops_t *old_ops = NULL;
    zs_status_t rc;

    if (rt == NULL || name == NULL) return ZS_ERR_INVALID_ARG;

    ops = zs_policy_find(name);
    if (ops == NULL) return ZS_ERR_NOT_FOUND;

    rc = ops->create(&p, NULL);
    if (rc != ZS_OK) return rc;

    pthread_mutex_lock(&rt->mtx);
    old = rt->policy;
    old_ops = rt->policy_ops;
    rt->policy = p;
    rt->policy_ops = ops;
    (void)snprintf(rt->policy_name, sizeof(rt->policy_name), "%.*s",
                   (int)sizeof(rt->policy_name) - 1, ops->name);
    if (ops->tick_interval != NULL) {
        uint64_t t = ops->tick_interval(p);
        if (t != 0) rt->tick_ns = t;
    }
    pthread_mutex_unlock(&rt->mtx);

    if (old != NULL && old_ops != NULL) {
        old_ops->destroy(old);
    }
    zs_runtime_notify(rt);
    return ZS_OK;
}

const char *zs_runtime_get_policy(zs_runtime_t *rt)
{
    if (rt == NULL) return NULL;
    return rt->policy_name;
}

zs_status_t zs_runtime_list_devices(zs_runtime_t *rt, zs_device_info_t *out,
                                    size_t cap, size_t *count)
{
    size_t i;
    size_t n = 0;

    if (rt == NULL || count == NULL) return ZS_ERR_INVALID_ARG;
    pthread_mutex_lock(&rt->mtx);
    for (i = 0; i < rt->device_count && n < cap; i++) {
        if (rt->devices[i]->ops->get_info != NULL) {
            (void)rt->devices[i]->ops->get_info(rt->devices[i]->priv, &out[n]);
        }
        n++;
    }
    *count = n;
    pthread_mutex_unlock(&rt->mtx);
    return ZS_OK;
}

/* ------------------------------------------------------------------ */
/* Device                                                              */
/* ------------------------------------------------------------------ */

zs_status_t zs_device_open(zs_runtime_t *rt, const char *name,
                           zs_device_t **out)
{
    zs_device_t *dev;
    void *priv = NULL;
    size_t i;
    zs_status_t rc = ZS_ERR_NOT_FOUND;
    zs_status_t probe_error = ZS_ERR_NOT_FOUND;
    const zs_backend_ops_t *chosen = NULL;

    if (rt == NULL || name == NULL || out == NULL) return ZS_ERR_INVALID_ARG;

    /* Ask each backend in turn; the first that claims the name wins. */
    for (i = 0; i < zs_backend_count(); i++) {
        const zs_backend_ops_t *ops = zs_backend_at(i);
        if (ops == NULL) continue;
        rc = ops->probe(name, &priv);
        if (rc == ZS_OK) {
            chosen = ops;
            break;
        }
        if (rc != ZS_ERR_NOT_FOUND && probe_error == ZS_ERR_NOT_FOUND) {
            probe_error = rc;
        }
    }
    if (chosen == NULL) return probe_error;

    dev = calloc(1, sizeof(*dev));
    if (dev == NULL) {
        chosen->release(priv);
        return ZS_ERR_NOMEM;
    }
    dev->rt = rt;
    dev->ops = chosen;
    dev->priv = priv;
    atomic_init(&dev->queue_refs, 0);
    (void)snprintf(dev->name, sizeof(dev->name), "%s", name);

    pthread_mutex_lock(&rt->mtx);
    if (rt->device_count >= ZS_MAX_DEVICES) {
        pthread_mutex_unlock(&rt->mtx);
        chosen->release(priv);
        free(dev);
        return ZS_ERR_NOMEM;
    }
    rt->devices[rt->device_count++] = dev;
    pthread_mutex_unlock(&rt->mtx);

    *out = dev;
    ZS_INFO("device '%s' opened via backend '%s'", name, chosen->name);
    return ZS_OK;
}

zs_status_t zs_device_close(zs_device_t *dev)
{
    zs_runtime_t *rt;
    size_t i;

    if (dev == NULL) return ZS_ERR_INVALID_ARG;
    if (atomic_load(&dev->queue_refs) != 0) {
        ZS_ERROR("zs_device_close: device '%s' still has open queues",
                 dev->name);
        return ZS_ERR_BUSY;
    }
    rt = dev->rt;

    pthread_mutex_lock(&rt->mtx);
    for (i = 0; i < rt->device_count; i++) {
        if (rt->devices[i] == dev) {
            rt->devices[i] = rt->devices[rt->device_count - 1];
            rt->device_count--;
            break;
        }
    }
    pthread_mutex_unlock(&rt->mtx);

    dev->ops->release(dev->priv);
    free(dev);
    return ZS_OK;
}

zs_status_t zs_device_get_info(zs_device_t *dev, zs_device_info_t *out)
{
    if (dev == NULL || out == NULL) return ZS_ERR_INVALID_ARG;
    if (dev->ops->get_info == NULL) return ZS_ERR_UNSUPPORTED;
    return dev->ops->get_info(dev->priv, out);
}

zs_status_t zs_device_list_accels(zs_device_t *dev, zs_accel_info_t *out,
                                  size_t cap, size_t *count)
{
    if (dev == NULL || count == NULL) return ZS_ERR_INVALID_ARG;
    if (dev->ops->list_accels == NULL) return ZS_ERR_UNSUPPORTED;
    return dev->ops->list_accels(dev->priv, out, cap, count);
}

zs_status_t zs_device_get_accel(zs_device_t *dev, const char *name,
                                zs_accel_info_t *out)
{
    zs_accel_info_t tmp[ZS_MAX_ACCELS];
    size_t n = 0;
    size_t i;
    zs_status_t rc;

    if (dev == NULL || name == NULL || out == NULL) return ZS_ERR_INVALID_ARG;
    rc = zs_device_list_accels(dev, tmp, ZS_MAX_ACCELS, &n);
    if (rc != ZS_OK) return rc;
    for (i = 0; i < n; i++) {
        if (strcmp(tmp[i].name, name) == 0) {
            *out = tmp[i];
            return ZS_OK;
        }
    }
    return ZS_ERR_NOT_FOUND;
}

/* ------------------------------------------------------------------ */
/* Buffers                                                             */
/* ------------------------------------------------------------------ */

zs_status_t zs_buffer_alloc(zs_device_t *dev, size_t bytes, zs_buffer_t **out)
{
    zs_buffer_t *buf;
    zs_status_t rc;

    if (dev == NULL || out == NULL || bytes == 0) return ZS_ERR_INVALID_ARG;
    if (dev->ops->buf_alloc == NULL) return ZS_ERR_UNSUPPORTED;

    buf = calloc(1, sizeof(*buf));
    if (buf == NULL) return ZS_ERR_NOMEM;

    rc = dev->ops->buf_alloc(dev->priv, bytes, &buf->host, &buf->phys,
                             &buf->backend_priv);
    if (rc != ZS_OK) {
        free(buf);
        return rc;
    }
    buf->dev = dev;
    buf->bytes = bytes;
    atomic_init(&buf->refs, 0);
    *out = buf;
    return ZS_OK;
}

zs_status_t zs_buffer_free(zs_buffer_t *buf)
{
    if (buf == NULL) return ZS_ERR_INVALID_ARG;
    if (atomic_load(&buf->refs) != 0) {
        /* Hardware may still be reading or writing this memory. Refusing is
         * the only safe answer: freeing here would be a use-after-free inside
         * the accelerator, which no amount of host-side care could detect. */
        ZS_ERROR("zs_buffer_free: buffer still referenced by %d live command(s)",
                 atomic_load(&buf->refs));
        return ZS_ERR_BUSY;
    }
    if (buf->dev->ops->buf_free != NULL) {
        buf->dev->ops->buf_free(buf->dev->priv, buf->backend_priv);
    }
    free(buf);
    return ZS_OK;
}

void *zs_buffer_map(zs_buffer_t *buf)
{
    return buf != NULL ? buf->host : NULL;
}

size_t zs_buffer_size(const zs_buffer_t *buf)
{
    return buf != NULL ? buf->bytes : 0;
}

zs_status_t zs_buffer_sync_to_device(zs_buffer_t *buf)
{
    if (buf == NULL) return ZS_ERR_INVALID_ARG;
    if (buf->dev->ops->buf_sync_to_device == NULL) return ZS_OK;
    return buf->dev->ops->buf_sync_to_device(buf->dev->priv, buf->backend_priv);
}

zs_status_t zs_buffer_sync_from_device(zs_buffer_t *buf)
{
    if (buf == NULL) return ZS_ERR_INVALID_ARG;
    if (buf->dev->ops->buf_sync_from_device == NULL) return ZS_OK;
    return buf->dev->ops->buf_sync_from_device(buf->dev->priv,
                                               buf->backend_priv);
}
