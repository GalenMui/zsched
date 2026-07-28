/*
 * zsched — simulated accelerator backend.
 * SPDX-License-Identifier: Apache-2.0
 *
 * This is a first-class deliverable, not a stopgap (see ARCHITECTURE_DECISION
 * §5): with the board unreachable it is the only way to exercise the scheduler
 * end to end, and it stays valuable afterwards as deterministic CI.
 *
 * The model is deliberately *honest about preemption*. Each simulated
 * accelerator advertises a real capability level, and the three classes mirror
 * the three RTL accelerators:
 *
 *   sim_vector     stateless, chunkable   -> Lv3b, tiny context
 *   sim_scan       stateful accumulator   -> Lv3b, context carries the running
 *                                            state, so a restart would produce
 *                                            a WRONG answer. This is what makes
 *                                            the save/restore test meaningful.
 *   sim_pipeline   deep pipeline          -> Lv2 only: it cannot be interrupted
 *                                            mid-flight, so preemption must
 *                                            wait for the current command.
 *
 * Work is advanced in chunks by a per-hwq thread. A "safe point" is a chunk
 * boundary, exactly as in the RTL.
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../runtime/internal.h"
#include "sim.h"
#include "zsched/backend.h"

#define SIM_MAX_INFLIGHT 64
#define SIM_CHUNK_UNITS 256u
#define SIM_CONTEXT_MAGIC 0x5A534331u /* "ZSC1" */

typedef struct {
    uint32_t magic;
    uint32_t version;
    char accel[ZS_NAME_MAX]; /* refuse foreign contexts: invariant V-6 */
    uint64_t cmd_id;
    uint64_t units_done;
    uint64_t accum;   /* stateful partial result */
    uint32_t crc;     /* stateful CRC state */
} sim_context_t;

typedef struct {
    zs_hw_command_t *cmd;
    uint64_t units_total;
    uint64_t units_done;
    uint64_t accum;
    uint32_t crc;
    uint64_t start_ns;
    uint64_t exec_ns;
    bool active;
    bool done;
    zs_status_t status;
} sim_slot_t;

typedef struct {
    char name[ZS_NAME_MAX];
    zs_preempt_level_t max_level;
    uint32_t ns_per_unit;
    uint32_t safe_point_ns;
    uint32_t context_bytes;
    bool stateful;
} sim_accel_def_t;

static const sim_accel_def_t g_accels[] = {
    { "sim_vector",   ZS_PREEMPT_RESTORE, 4,  500,  (uint32_t)sizeof(sim_context_t), false },
    { "sim_scan",     ZS_PREEMPT_RESTORE, 6,  800,  (uint32_t)sizeof(sim_context_t), true  },
    { "sim_pipeline", ZS_PREEMPT_DEACTIVATE, 3, 0,  0,                               false },
};
#define SIM_ACCEL_COUNT (sizeof(g_accels) / sizeof(g_accels[0]))

typedef struct {
    char name[ZS_NAME_MAX];
    atomic_int refs;
} sim_device_t;

struct zs_hw_queue {
    sim_device_t *dev;
    const sim_accel_def_t *def;
    zs_preempt_level_t level;
    uint32_t depth;

    pthread_mutex_t mtx;
    pthread_cond_t cv;
    pthread_t thread;
    bool thread_started;
    bool stopping;

    bool deactivated; /* Lv2: stop selecting new commands */
    bool quiesced;    /* Lv3b: stopped at a safe point, state stable */
    bool quiesce_req;

    sim_slot_t slots[SIM_MAX_INFLIGHT];
    uint32_t slot_count;

    zs_completion_t done_ring[SIM_MAX_INFLIGHT];
    uint32_t done_count;

    /* Counters that let tests assert *mechanism*, not just outcome. */
    uint64_t stat_checkpoints;
    uint64_t stat_restores;
    uint64_t stat_interrupts;
    uint64_t stat_safe_point_ns;
};

/* ------------------------------------------------------------------ */
/* Reference computation — shared with tests so "correct" is defined    */
/* ------------------------------------------------------------------ */

static uint32_t crc32_step(uint32_t crc, uint32_t v)
{
    int i;
    crc ^= v;
    for (i = 0; i < 32; i++) {
        crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : (crc >> 1);
    }
    return crc;
}

/** Apply `units` elements starting at `from`. Mirrors the RTL datapath. */
static void sim_apply(sim_slot_t *s, uint32_t opcode, uint64_t from,
                      uint64_t units)
{
    const uint32_t *in = (const uint32_t *)s->cmd->input;
    uint32_t *out = (uint32_t *)s->cmd->output;
    uint64_t i;

    for (i = from; i < from + units; i++) {
        uint32_t v = in != NULL ? in[i] : (uint32_t)i;
        switch (opcode) {
        case ZS_SIM_OP_COPY:
            if (out != NULL) out[i] = v + s->cmd->params[0];
            break;
        case ZS_SIM_OP_SCALE:
            if (out != NULL) out[i] = v * s->cmd->params[0];
            break;
        case ZS_SIM_OP_SUM:
            s->accum += v;
            break;
        case ZS_SIM_OP_CRC:
            s->crc = crc32_step(s->crc, v);
            break;
        default:
            break;
        }
    }
}

static void sim_finish(sim_slot_t *s, uint32_t opcode)
{
    uint32_t *out = (uint32_t *)s->cmd->output;
    if (out == NULL) return;
    if (opcode == ZS_SIM_OP_SUM) {
        out[0] = (uint32_t)(s->accum & 0xFFFFFFFFu);
        out[1] = (uint32_t)(s->accum >> 32);
    } else if (opcode == ZS_SIM_OP_CRC) {
        out[0] = ~s->crc;
    }
}

/* ------------------------------------------------------------------ */
/* Execution thread                                                    */
/* ------------------------------------------------------------------ */

static void sleep_ns(uint64_t ns)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ns / 1000000000ULL);
    ts.tv_nsec = (long)(ns % 1000000000ULL);
    (void)nanosleep(&ts, NULL);
}

static void *sim_thread(void *arg)
{
    zs_hw_queue_t *hwq = arg;

    pthread_mutex_lock(&hwq->mtx);
    for (;;) {
        sim_slot_t *s = NULL;
        uint32_t i;
        uint64_t chunk;

        if (hwq->stopping) break;

        /* Honour a pending quiesce request. We are between chunks, i.e. at a
         * safe point, so state is stable by construction. */
        if (hwq->quiesce_req && !hwq->quiesced) {
            if (hwq->def->safe_point_ns > 0) {
                pthread_mutex_unlock(&hwq->mtx);
                sleep_ns(hwq->def->safe_point_ns);
                pthread_mutex_lock(&hwq->mtx);
            }
            hwq->quiesced = true;
            hwq->stat_safe_point_ns += hwq->def->safe_point_ns;
            pthread_cond_broadcast(&hwq->cv);
        }

        if (hwq->deactivated || hwq->quiesced) {
            struct timespec ts;
            if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
                ts.tv_nsec += 200000L; /* 200 us */
                if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
                (void)pthread_cond_timedwait(&hwq->cv, &hwq->mtx, &ts);
            }
            continue;
        }

        for (i = 0; i < hwq->slot_count; i++) {
            if (hwq->slots[i].active && !hwq->slots[i].done) {
                s = &hwq->slots[i];
                break;
            }
        }
        if (s == NULL) {
            struct timespec ts;
            if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
                ts.tv_nsec += 200000L;
                if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
                (void)pthread_cond_timedwait(&hwq->cv, &hwq->mtx, &ts);
            }
            continue;
        }

        chunk = s->units_total - s->units_done;
        if (chunk > SIM_CHUNK_UNITS) chunk = SIM_CHUNK_UNITS;

        if (chunk > 0) {
            uint64_t busy = chunk * hwq->def->ns_per_unit;
            uint32_t opcode = s->cmd->opcode;
            uint64_t from = s->units_done;

            pthread_mutex_unlock(&hwq->mtx);
            sleep_ns(busy);
            pthread_mutex_lock(&hwq->mtx);

            /* The slot may have been cancelled or reset while unlocked. */
            if (!s->active || s->done) continue;

            sim_apply(s, opcode, from, chunk);
            s->units_done += chunk;
            s->exec_ns += busy;
        }

        if (s->units_done >= s->units_total) {
            sim_finish(s, s->cmd->opcode);
            s->done = true;
            s->status = ZS_OK;
            if (hwq->done_count < SIM_MAX_INFLIGHT) {
                zs_completion_t *cp = &hwq->done_ring[hwq->done_count++];
                cp->id = s->cmd->id;
                cp->status = ZS_OK;
                cp->exec_ns = s->exec_ns;
                cp->work_done = s->units_done;
            }
            pthread_cond_broadcast(&hwq->cv);
        }
    }
    pthread_mutex_unlock(&hwq->mtx);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Backend ops                                                         */
/* ------------------------------------------------------------------ */

static zs_status_t sim_probe(const char *name, void **dev_priv)
{
    sim_device_t *d;

    if (name == NULL || strncmp(name, "sim", 3) != 0) return ZS_ERR_NOT_FOUND;
    d = calloc(1, sizeof(*d));
    if (d == NULL) return ZS_ERR_NOMEM;
    (void)snprintf(d->name, sizeof(d->name), "%s", name);
    atomic_init(&d->refs, 1);
    *dev_priv = d;
    return ZS_OK;
}

static void sim_release(void *dev_priv)
{
    free(dev_priv);
}

static zs_status_t sim_get_info(void *dev_priv, zs_device_info_t *out)
{
    sim_device_t *d = dev_priv;
    memset(out, 0, sizeof(*out));
    (void)snprintf(out->name, sizeof(out->name), "%.*s",
                   (int)sizeof(out->name) - 1, d->name);
    (void)snprintf(out->backend, sizeof(out->backend), "sim");
    out->accel_count = SIM_ACCEL_COUNT;
    out->clock_hz = 100000000ULL; /* mirrors the 100 MHz PL target */
    return ZS_OK;
}

static zs_status_t sim_list_accels(void *dev_priv, zs_accel_info_t *out,
                                   size_t cap, size_t *count)
{
    size_t i;
    size_t n = 0;

    (void)dev_priv;
    for (i = 0; i < SIM_ACCEL_COUNT && n < cap; i++) {
        memset(&out[n], 0, sizeof(out[n]));
        /* Bound the source explicitly: both buffers are ZS_NAME_MAX, but the
         * compiler cannot prove the source is terminated without a precision. */
        (void)snprintf(out[n].name, sizeof(out[n].name), "%.*s",
                       (int)sizeof(out[n].name) - 1, g_accels[i].name);
        out[n].max_level = g_accels[i].max_level;
        out[n].queue_depth = SIM_MAX_INFLIGHT;
        out[n].context_bytes = g_accels[i].context_bytes;
        out[n].safe_point_ns = g_accels[i].safe_point_ns;
        out[n].supports_migration = g_accels[i].max_level >= ZS_PREEMPT_RESTORE;
        out[n].supports_dynamic_level = 1;
        out[n].instance_count = 1;
        n++;
    }
    *count = n;
    return ZS_OK;
}

static zs_status_t sim_buf_alloc(void *dev_priv, size_t bytes, void **host,
                                 uint64_t *phys, void **buf_priv)
{
    void *p;

    (void)dev_priv;
    p = calloc(1, bytes);
    if (p == NULL) return ZS_ERR_NOMEM;
    *host = p;
    *phys = 0; /* no device addresses in simulation */
    *buf_priv = p;
    return ZS_OK;
}

static void sim_buf_free(void *dev_priv, void *buf_priv)
{
    (void)dev_priv;
    free(buf_priv);
}

static zs_status_t sim_hwq_create(void *dev_priv, const char *accel,
                                  uint32_t depth, zs_hw_queue_t **out)
{
    zs_hw_queue_t *hwq;
    size_t i;
    const sim_accel_def_t *def = NULL;

    for (i = 0; i < SIM_ACCEL_COUNT; i++) {
        if (strcmp(g_accels[i].name, accel) == 0) {
            def = &g_accels[i];
            break;
        }
    }
    if (def == NULL) return ZS_ERR_NOT_FOUND;

    hwq = calloc(1, sizeof(*hwq));
    if (hwq == NULL) return ZS_ERR_NOMEM;
    hwq->dev = dev_priv;
    hwq->def = def;
    hwq->level = def->max_level;
    hwq->depth = depth != 0 ? depth : 4;

    if (pthread_mutex_init(&hwq->mtx, NULL) != 0) { free(hwq); return ZS_ERR_NOMEM; }
    if (pthread_cond_init(&hwq->cv, NULL) != 0) {
        (void)pthread_mutex_destroy(&hwq->mtx);
        free(hwq);
        return ZS_ERR_NOMEM;
    }
    if (pthread_create(&hwq->thread, NULL, sim_thread, hwq) != 0) {
        (void)pthread_cond_destroy(&hwq->cv);
        (void)pthread_mutex_destroy(&hwq->mtx);
        free(hwq);
        return ZS_ERR_NOMEM;
    }
    hwq->thread_started = true;
    *out = hwq;
    return ZS_OK;
}

static void sim_hwq_destroy(zs_hw_queue_t *hwq)
{
    if (hwq == NULL) return;
    pthread_mutex_lock(&hwq->mtx);
    hwq->stopping = true;
    pthread_cond_broadcast(&hwq->cv);
    pthread_mutex_unlock(&hwq->mtx);
    if (hwq->thread_started) (void)pthread_join(hwq->thread, NULL);
    (void)pthread_cond_destroy(&hwq->cv);
    (void)pthread_mutex_destroy(&hwq->mtx);
    free(hwq);
}

static zs_preempt_level_t sim_hwq_max_level(zs_hw_queue_t *hwq)
{
    return hwq->def->max_level;
}

static zs_status_t sim_hwq_set_level(zs_hw_queue_t *hwq, zs_preempt_level_t lvl)
{
    if (lvl > hwq->def->max_level) return ZS_ERR_UNSUPPORTED;
    pthread_mutex_lock(&hwq->mtx);
    hwq->level = lvl;
    pthread_mutex_unlock(&hwq->mtx);
    return ZS_OK;
}

static zs_status_t sim_launch(zs_hw_queue_t *hwq, zs_hw_command_t *cmd)
{
    sim_slot_t *s = NULL;
    uint32_t i;
    uint64_t units;

    pthread_mutex_lock(&hwq->mtx);
    for (i = 0; i < hwq->slot_count; i++) {
        if (!hwq->slots[i].active) { s = &hwq->slots[i]; break; }
    }
    if (s == NULL) {
        if (hwq->slot_count >= SIM_MAX_INFLIGHT) {
            pthread_mutex_unlock(&hwq->mtx);
            return ZS_ERR_BUSY;
        }
        s = &hwq->slots[hwq->slot_count++];
    }

    units = cmd->work_units;
    if (units == 0) {
        units = cmd->input_bytes / sizeof(uint32_t);
    }
    if (units == 0) units = 1;

    memset(s, 0, sizeof(*s));
    s->cmd = cmd;
    s->units_total = units;
    s->units_done = cmd->progress; /* resume point, if restored */
    s->active = true;
    s->start_ns = zs_now_ns();
    s->crc = 0xFFFFFFFFu;

    /* A restored context reinstates the partial state. Without this the
     * stateful accelerators would produce a wrong answer after preemption —
     * which is exactly what the restore test checks. */
    if (cmd->context != NULL && cmd->context_bytes >= sizeof(sim_context_t)) {
        const sim_context_t *ctx = cmd->context;
        s->accum = ctx->accum;
        s->crc = ctx->crc;
        s->units_done = ctx->units_done;
    }

    pthread_cond_broadcast(&hwq->cv);
    pthread_mutex_unlock(&hwq->mtx);
    return ZS_OK;
}

static zs_status_t sim_sync(zs_hw_queue_t *hwq, uint64_t timeout_ns)
{
    uint64_t deadline = zs_deadline_ns(timeout_ns);

    pthread_mutex_lock(&hwq->mtx);
    for (;;) {
        uint32_t i;
        bool busy = false;
        struct timespec ts;

        for (i = 0; i < hwq->slot_count; i++) {
            if (hwq->slots[i].active && !hwq->slots[i].done) { busy = true; break; }
        }
        if (!busy || hwq->stopping) break;
        if (zs_now_ns() >= deadline) {
            pthread_mutex_unlock(&hwq->mtx);
            return ZS_ERR_TIMEOUT;
        }
        if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
            ts.tv_nsec += 500000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            (void)pthread_cond_timedwait(&hwq->cv, &hwq->mtx, &ts);
        }
    }
    pthread_mutex_unlock(&hwq->mtx);
    return ZS_OK;
}

static zs_status_t sim_poll(zs_hw_queue_t *hwq, zs_completion_t *out, size_t cap,
                            size_t *count, uint64_t timeout_ns)
{
    size_t n = 0;
    uint64_t deadline = zs_deadline_ns(timeout_ns);

    pthread_mutex_lock(&hwq->mtx);
    while (hwq->done_count == 0 && !hwq->stopping && zs_now_ns() < deadline) {
        struct timespec ts;
        if (clock_gettime(CLOCK_REALTIME, &ts) != 0) break;
        ts.tv_nsec += 200000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        (void)pthread_cond_timedwait(&hwq->cv, &hwq->mtx, &ts);
    }
    while (n < cap && hwq->done_count > 0) {
        uint32_t i;
        out[n] = hwq->done_ring[0];
        for (i = 1; i < hwq->done_count; i++) {
            hwq->done_ring[i - 1] = hwq->done_ring[i];
        }
        hwq->done_count--;
        /* Release the slot now that the completion has been handed over. */
        for (i = 0; i < hwq->slot_count; i++) {
            if (hwq->slots[i].active && hwq->slots[i].done &&
                hwq->slots[i].cmd != NULL && hwq->slots[i].cmd->id == out[n].id) {
                hwq->slots[i].active = false;
                hwq->slots[i].cmd = NULL;
                break;
            }
        }
        n++;
    }
    pthread_mutex_unlock(&hwq->mtx);
    *count = n;
    return n > 0 ? ZS_OK : ZS_ERR_TIMEOUT;
}

/* ---- Lv2 ---- */

static zs_status_t sim_deactivate(zs_hw_queue_t *hwq)
{
    pthread_mutex_lock(&hwq->mtx);
    hwq->deactivated = true;
    pthread_cond_broadcast(&hwq->cv);
    pthread_mutex_unlock(&hwq->mtx);
    return ZS_OK;
}

static zs_status_t sim_reactivate(zs_hw_queue_t *hwq, const zs_cmd_log_t *log)
{
    (void)log;
    pthread_mutex_lock(&hwq->mtx);
    hwq->deactivated = false;
    hwq->quiesced = false;
    hwq->quiesce_req = false;
    pthread_cond_broadcast(&hwq->cv);
    pthread_mutex_unlock(&hwq->mtx);
    return ZS_OK;
}

/* ---- Lv3a ---- */

static zs_status_t sim_interrupt(zs_hw_queue_t *hwq)
{
    uint32_t i;

    if (hwq->def->max_level < ZS_PREEMPT_RESTART) return ZS_ERR_UNSUPPORTED;
    pthread_mutex_lock(&hwq->mtx);
    for (i = 0; i < hwq->slot_count; i++) {
        if (hwq->slots[i].active && !hwq->slots[i].done) {
            /* Work is discarded — this is restart semantics, and the partial
             * state is deliberately thrown away. */
            hwq->slots[i].active = false;
            hwq->slots[i].cmd = NULL;
        }
    }
    hwq->stat_interrupts++;
    pthread_cond_broadcast(&hwq->cv);
    pthread_mutex_unlock(&hwq->mtx);
    return ZS_OK;
}

static zs_status_t sim_restart(zs_hw_queue_t *hwq, const zs_cmd_log_t *log)
{
    size_t i;

    if (log == NULL) return ZS_ERR_INVALID_ARG;
    for (i = 0; i < log->count; i++) {
        log->cmds[i]->progress = 0; /* from the beginning */
        (void)sim_launch(hwq, log->cmds[i]);
    }
    return ZS_OK;
}

/* ---- Lv3b ---- */

static zs_status_t sim_quiesce(zs_hw_queue_t *hwq, uint64_t timeout_ns)
{
    uint64_t deadline = zs_deadline_ns(timeout_ns);
    zs_status_t rc = ZS_OK;

    if (hwq->def->max_level < ZS_PREEMPT_RESTORE) return ZS_ERR_UNSUPPORTED;

    pthread_mutex_lock(&hwq->mtx);
    hwq->quiesce_req = true;
    pthread_cond_broadcast(&hwq->cv);
    while (!hwq->quiesced && !hwq->stopping) {
        struct timespec ts;
        if (zs_now_ns() >= deadline) { rc = ZS_ERR_TIMEOUT; break; }
        if (clock_gettime(CLOCK_REALTIME, &ts) != 0) { rc = ZS_ERR_IO; break; }
        ts.tv_nsec += 200000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        (void)pthread_cond_timedwait(&hwq->cv, &hwq->mtx, &ts);
    }
    pthread_mutex_unlock(&hwq->mtx);
    return rc;
}

static zs_status_t sim_checkpoint(zs_hw_queue_t *hwq, zs_hw_command_t *cmd)
{
    sim_context_t *ctx;
    sim_slot_t *s = NULL;
    uint32_t i;

    if (hwq->def->max_level < ZS_PREEMPT_RESTORE) return ZS_ERR_UNSUPPORTED;

    pthread_mutex_lock(&hwq->mtx);
    if (!hwq->quiesced) {
        pthread_mutex_unlock(&hwq->mtx);
        return ZS_ERR_STATE; /* invariant: no export unless stable */
    }
    for (i = 0; i < hwq->slot_count; i++) {
        if (hwq->slots[i].active && hwq->slots[i].cmd == cmd) {
            s = &hwq->slots[i];
            break;
        }
    }
    if (s == NULL) {
        pthread_mutex_unlock(&hwq->mtx);
        return ZS_ERR_NOT_FOUND;
    }

    ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        pthread_mutex_unlock(&hwq->mtx);
        return ZS_ERR_NOMEM;
    }
    ctx->magic = SIM_CONTEXT_MAGIC;
    ctx->version = 1;
    (void)snprintf(ctx->accel, sizeof(ctx->accel), "%.*s",
                   (int)sizeof(ctx->accel) - 1, hwq->def->name);
    ctx->cmd_id = cmd->id;
    ctx->units_done = s->units_done;
    ctx->accum = s->accum;
    ctx->crc = s->crc;

    free(cmd->context);
    cmd->context = ctx;
    cmd->context_bytes = sizeof(*ctx);
    cmd->context_version = 1;
    cmd->progress = s->units_done;

    /* The slot is released: the command now lives entirely in its context. */
    s->active = false;
    s->cmd = NULL;
    hwq->stat_checkpoints++;
    pthread_mutex_unlock(&hwq->mtx);
    return ZS_OK;
}

static zs_status_t sim_restore(zs_hw_queue_t *hwq, zs_hw_command_t *cmd)
{
    const sim_context_t *ctx;

    if (hwq->def->max_level < ZS_PREEMPT_RESTORE) return ZS_ERR_UNSUPPORTED;
    if (cmd->context == NULL) return ZS_OK; /* nothing to restore */
    if (cmd->context_bytes < sizeof(sim_context_t)) return ZS_ERR_UNSUPPORTED;

    ctx = cmd->context;
    /* Reject a foreign or stale context rather than silently accepting it.
     * Charter §7.1: restore must match accelerator and context version. */
    if (ctx->magic != SIM_CONTEXT_MAGIC) return ZS_ERR_UNSUPPORTED;
    if (ctx->version != 1) return ZS_ERR_UNSUPPORTED;
    if (strncmp(ctx->accel, hwq->def->name, ZS_NAME_MAX) != 0) {
        return ZS_ERR_UNSUPPORTED;
    }
    if (ctx->cmd_id != cmd->id) return ZS_ERR_UNSUPPORTED;

    pthread_mutex_lock(&hwq->mtx);
    hwq->quiesced = false;
    hwq->quiesce_req = false;
    hwq->stat_restores++;
    pthread_cond_broadcast(&hwq->cv);
    pthread_mutex_unlock(&hwq->mtx);
    return ZS_OK;
}

/* ---- misc ---- */

static zs_status_t sim_cancel(zs_hw_queue_t *hwq, uint64_t cmd_id)
{
    uint32_t i;
    zs_status_t rc = ZS_ERR_NOT_FOUND;

    pthread_mutex_lock(&hwq->mtx);
    for (i = 0; i < hwq->slot_count; i++) {
        if (hwq->slots[i].active && hwq->slots[i].cmd != NULL &&
            hwq->slots[i].cmd->id == cmd_id) {
            hwq->slots[i].active = false;
            hwq->slots[i].cmd = NULL;
            rc = ZS_OK;
            break;
        }
    }
    pthread_mutex_unlock(&hwq->mtx);
    return rc;
}

static zs_status_t sim_reset(zs_hw_queue_t *hwq)
{
    pthread_mutex_lock(&hwq->mtx);
    memset(hwq->slots, 0, sizeof(hwq->slots));
    hwq->slot_count = 0;
    hwq->done_count = 0;
    hwq->deactivated = false;
    hwq->quiesced = false;
    hwq->quiesce_req = false;
    pthread_cond_broadcast(&hwq->cv);
    pthread_mutex_unlock(&hwq->mtx);
    return ZS_OK;
}

static zs_status_t sim_progress(zs_hw_queue_t *hwq, uint32_t *ppm)
{
    uint32_t i;
    uint32_t v = 0;

    pthread_mutex_lock(&hwq->mtx);
    for (i = 0; i < hwq->slot_count; i++) {
        if (hwq->slots[i].active && !hwq->slots[i].done &&
            hwq->slots[i].units_total > 0) {
            v = (uint32_t)((hwq->slots[i].units_done * 1000000ULL) /
                           hwq->slots[i].units_total);
            break;
        }
    }
    pthread_mutex_unlock(&hwq->mtx);
    *ppm = v;
    return ZS_OK;
}

static const zs_backend_ops_t sim_ops = {
    .name = "sim",
    .probe = sim_probe,
    .release = sim_release,
    .get_info = sim_get_info,
    .list_accels = sim_list_accels,
    .buf_alloc = sim_buf_alloc,
    .buf_free = sim_buf_free,
    .buf_sync_to_device = NULL,
    .buf_sync_from_device = NULL,
    .hwq_create = sim_hwq_create,
    .hwq_destroy = sim_hwq_destroy,
    .hwq_max_level = sim_hwq_max_level,
    .hwq_set_level = sim_hwq_set_level,
    .launch = sim_launch,
    .sync = sim_sync,
    .poll = sim_poll,
    .deactivate = sim_deactivate,
    .reactivate = sim_reactivate,
    .interrupt = sim_interrupt,
    .restart = sim_restart,
    .quiesce = sim_quiesce,
    .checkpoint = sim_checkpoint,
    .restore = sim_restore,
    .cancel = sim_cancel,
    .reset = sim_reset,
    .progress = sim_progress,
};

const zs_backend_ops_t *zs_backend_sim(void) { return &sim_ops; }

/** Reference implementation, exported so tests define "correct" in one place. */
void zs_sim_reference(uint32_t opcode, const uint32_t *in, uint32_t *out,
                      uint64_t units, uint32_t param)
{
    uint64_t i;
    uint64_t accum = 0;
    uint32_t crc = 0xFFFFFFFFu;

    for (i = 0; i < units; i++) {
        uint32_t v = in != NULL ? in[i] : (uint32_t)i;
        switch (opcode) {
        case ZS_SIM_OP_COPY:  out[i] = v + param; break;
        case ZS_SIM_OP_SCALE: out[i] = v * param; break;
        case ZS_SIM_OP_SUM:   accum += v; break;
        case ZS_SIM_OP_CRC:   crc = crc32_step(crc, v); break;
        default: break;
        }
    }
    if (opcode == ZS_SIM_OP_SUM) {
        out[0] = (uint32_t)(accum & 0xFFFFFFFFu);
        out[1] = (uint32_t)(accum >> 32);
    } else if (opcode == ZS_SIM_OP_CRC) {
        out[0] = ~crc;
    }
}
