/*
 * zsched — internal structures. Not installed; not part of the public ABI.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZSCHED_INTERNAL_H
#define ZSCHED_INTERNAL_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "zsched/backend.h"
#include "zsched/policy.h"
#include "zsched/zsched.h"

#define ZS_MAX_QUEUES 64
#define ZS_MAX_DEVICES 8
#define ZS_MAX_ACCELS 16
#define ZS_NAME_MAX 32
#define ZS_COMPLETION_BATCH 32

/* ------------------------------------------------------------------ */
/* Logging                                                             */
/* ------------------------------------------------------------------ */

void zs_log_set(zs_log_level_t lvl, zs_log_fn fn, void *user);
void zs_log(zs_log_level_t lvl, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

#define ZS_ERROR(...) zs_log(ZS_LOG_ERROR, __VA_ARGS__)
#define ZS_WARN(...) zs_log(ZS_LOG_WARN, __VA_ARGS__)
#define ZS_INFO(...) zs_log(ZS_LOG_INFO, __VA_ARGS__)
#define ZS_DEBUG(...) zs_log(ZS_LOG_DEBUG, __VA_ARGS__)
#define ZS_TRACE(...) zs_log(ZS_LOG_TRACE, __VA_ARGS__)

/* ------------------------------------------------------------------ */
/* Time                                                                */
/* ------------------------------------------------------------------ */

/** Monotonic nanoseconds. Never goes backwards. */
uint64_t zs_now_ns(void);
/** Absolute deadline `timeout_ns` from now, saturating. */
uint64_t zs_deadline_ns(uint64_t timeout_ns);

/* ------------------------------------------------------------------ */
/* Overflow-checked helpers                                            */
/* ------------------------------------------------------------------ */

static inline bool zs_add_ovf_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a > UINT64_MAX - b) {
        return true;
    }
    *out = a + b;
    return false;
}

static inline bool zs_mul_ovf_size(size_t a, size_t b, size_t *out)
{
    if (a != 0 && b > (size_t)-1 / a) {
        return true;
    }
    *out = a * b;
    return false;
}

/* ------------------------------------------------------------------ */
/* Command                                                             */
/* ------------------------------------------------------------------ */

struct zs_event;

typedef struct zs_command {
    zs_hw_command_t hw; /* first: allows &cmd->hw round trip */

    /* Buffers pinned for the lifetime of this command. */
    zs_buffer_t *in_buf;
    zs_buffer_t *out_buf;

    zs_cmd_state_t state;
    zs_queue_t *queue;
    struct zs_event *event; /* may be NULL */

    zs_hints_t hints;
    uint64_t timeout_at_ns; /* absolute; 0 = none */

    zs_cmd_stats_t stats;
    uint64_t running_since_ns;
    uint64_t suspended_since_ns;

    struct zs_command *next; /* intrusive list link */
} zs_command_t;

zs_status_t zs_command_set_state(zs_command_t *c, zs_cmd_state_t to);

/* ------------------------------------------------------------------ */
/* Event                                                               */
/* ------------------------------------------------------------------ */

struct zs_event {
    pthread_mutex_t mtx;
    pthread_cond_t cv;
    /* refcount: one for the caller (if returned), one for the runtime. */
    atomic_uint refs;
    zs_cmd_state_t state;
    zs_status_t status;
    zs_cmd_stats_t stats;
    bool cancel_requested;
};

zs_event_t *zs_event_create(void);
bool zs_event_cancel_requested(zs_event_t *ev);
void zs_event_signal(zs_event_t *ev, zs_cmd_state_t st, zs_status_t status,
                     const zs_cmd_stats_t *stats);
void zs_event_runtime_release(zs_event_t *ev);

/* ------------------------------------------------------------------ */
/* Buffer                                                              */
/* ------------------------------------------------------------------ */

struct zs_buffer {
    zs_device_t *dev;
    void *host;
    uint64_t phys;
    size_t bytes;
    void *backend_priv;
    /* Number of live commands referencing this buffer. zs_buffer_free()
     * refuses while non-zero, which is what stops a cancelled or still-running
     * command from having its memory pulled out from under the accelerator. */
    atomic_int refs;
};

/* ------------------------------------------------------------------ */
/* Free list of commands (bounded, avoids malloc on the hot path)      */
/* ------------------------------------------------------------------ */

typedef struct zs_cmd_pool {
    zs_command_t *storage;
    zs_command_t *free_list;
    uint32_t capacity;
    uint32_t in_use;
} zs_cmd_pool_t;

zs_status_t zs_cmd_pool_init(zs_cmd_pool_t *p, uint32_t capacity);
void zs_cmd_pool_fini(zs_cmd_pool_t *p);
zs_command_t *zs_cmd_pool_get(zs_cmd_pool_t *p);
void zs_cmd_pool_put(zs_cmd_pool_t *p, zs_command_t *c);

/* ------------------------------------------------------------------ */
/* Intrusive FIFO of commands                                          */
/* ------------------------------------------------------------------ */

typedef struct zs_cmd_list {
    zs_command_t *head;
    zs_command_t *tail;
    uint32_t count;
} zs_cmd_list_t;

void zs_cmd_list_init(zs_cmd_list_t *l);
void zs_cmd_list_push(zs_cmd_list_t *l, zs_command_t *c);
zs_command_t *zs_cmd_list_pop(zs_cmd_list_t *l);
void zs_cmd_list_push_front(zs_cmd_list_t *l, zs_command_t *c);
bool zs_cmd_list_remove(zs_cmd_list_t *l, zs_command_t *c);

/* ------------------------------------------------------------------ */
/* Queue                                                               */
/* ------------------------------------------------------------------ */

struct zs_queue {
    uint64_t id;
    uint32_t client_id;

    /* Keeps the queue alive while the scheduler holds a bare pointer to it.
     * The scheduler must release rt->mtx before calling suspend/resume (a slow
     * backend quiesce would otherwise block queue creation), which leaves a
     * window where a concurrent zs_queue_destroy() could free it underneath.
     * Starts at 1 for the creator; the scheduler takes a reference under
     * rt->mtx, so no reference can be taken after unregistration. */
    atomic_int refs;
    zs_device_t *dev;
    zs_runtime_t *rt;

    char accel[ZS_NAME_MAX];
    zs_hw_queue_t *hwq;
    const zs_backend_ops_t *ops;
    void *dev_priv;

    /* Guards every mutable field below unless stated otherwise. */
    pthread_mutex_t mtx;
    pthread_cond_t cv_worker;  /* worker wakes on new work / resume / stop */
    pthread_cond_t cv_idle;    /* signalled when nothing outstanding */

    zs_cmd_pool_t pool;
    zs_cmd_list_t pending;
    zs_cmd_list_t inflight;

    uint32_t capacity;
    uint32_t launch_threshold;
    uint32_t batch_size;

    zs_preempt_level_t level;
    zs_preempt_level_t max_level;

    zs_hints_t hints;
    zs_queue_state_t state;
    bool suspend_requested;
    bool stopping;
    bool worker_started;

    uint64_t next_cmd_id;
    zs_queue_stats_t stats;

    /* Learned per-command execution time (EMA), used when hints lie. */
    uint64_t ema_exec_ns;

    /* Scheduler bookkeeping, read under the runtime's scheduler lock. */
    uint64_t enqueue_ns;
    uint64_t last_run_ns;
    uint64_t service_ns;
    uint64_t vruntime_ns;
    uint64_t preempt_cost_ns;

    pthread_t worker;
    pthread_t poller;
    bool poller_started;
};

/* ------------------------------------------------------------------ */
/* Device                                                              */
/* ------------------------------------------------------------------ */

struct zs_device {
    zs_runtime_t *rt;
    char name[ZS_NAME_MAX];
    const zs_backend_ops_t *ops;
    void *priv;
    atomic_int queue_refs;
};

/* ------------------------------------------------------------------ */
/* Runtime                                                             */
/* ------------------------------------------------------------------ */

struct zs_runtime {
    zs_runtime_config_t cfg;

    pthread_mutex_t mtx; /* guards devices[], queues[], policy */
    zs_device_t *devices[ZS_MAX_DEVICES];
    size_t device_count;

    zs_queue_t *queues[ZS_MAX_QUEUES];
    size_t queue_count;
    uint64_t next_queue_id;

    const zs_policy_ops_t *policy_ops;
    zs_policy_t *policy;
    char policy_name[ZS_NAME_MAX];

    pthread_t sched_thread;
    pthread_cond_t sched_cv;
    bool sched_running;
    bool sched_stop;
    bool sched_wake; /* an event needs a scheduling pass */

    uint64_t tick_ns;
};

/** Ask the scheduler to run a pass. MT-safe; never blocks on the queue lock. */
void zs_runtime_notify(zs_runtime_t *rt);

/** Register/unregister a queue with the scheduler. Assigns q->id. */
zs_status_t zs_runtime_register_queue(zs_runtime_t *rt, zs_queue_t *q);
void zs_runtime_unregister_queue(zs_runtime_t *rt, zs_queue_t *q);
/** Block until every scheduler reference to `q` has been released. */
void zs_queue_wait_unreferenced(zs_queue_t *q);

/** Forward an application hint to the active policy. */
void zs_runtime_hint(zs_runtime_t *rt, uint64_t queue_id, const zs_hints_t *h);

/** Apply one scheduling pass. Exposed for deterministic tests. */
void zs_runtime_schedule_once(zs_runtime_t *rt);

/* Queue-internal entry points used by the runtime/scheduler. */
zs_status_t zs_queue_apply_suspend(zs_queue_t *q);
zs_status_t zs_queue_apply_resume(zs_queue_t *q);
void zs_queue_snapshot(zs_queue_t *q, zs_sched_entity_t *out, uint64_t now_ns);

#endif /* ZSCHED_INTERNAL_H */
