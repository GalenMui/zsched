/*
 * zsched — preemptive accelerator scheduling for Zynq
 * Public runtime API.
 *
 * Copyright 2026 Galen Mui
 * SPDX-License-Identifier: Apache-2.0
 *
 * Design notes
 * ------------
 * All handles are opaque. Callers never see internal layout, so the ABI can
 * evolve without recompiling clients.
 *
 * Ownership: every zs_*_create()/alloc() has exactly one matching destroy/free.
 * Objects are not reference counted across the public API; a child object
 * (queue, buffer, event) must be destroyed before its parent (device, runtime).
 * The one exception is zs_event_t, which is owned by the caller from the moment
 * zs_submit() returns and may outlive the command it tracks.
 *
 * Thread safety is documented per function using these terms:
 *   MT-safe        callable concurrently on the same object
 *   MT-safe-distinct  callable concurrently on *distinct* objects only
 *   MT-unsafe      caller must serialise
 */

#ifndef ZSCHED_ZSCHED_H
#define ZSCHED_ZSCHED_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Versioning                                                          */
/* ------------------------------------------------------------------ */

#define ZS_VERSION_MAJOR 0
#define ZS_VERSION_MINOR 1
#define ZS_VERSION_PATCH 0

#define ZS_VERSION_ENCODE(ma, mi, pa) (((ma) << 16) | ((mi) << 8) | (pa))
#define ZS_VERSION \
    ZS_VERSION_ENCODE(ZS_VERSION_MAJOR, ZS_VERSION_MINOR, ZS_VERSION_PATCH)

/** Runtime version this library was built as. */
uint32_t zs_version(void);
/** Human-readable version string, e.g. "0.1.0". Never NULL. */
const char *zs_version_string(void);

/* ------------------------------------------------------------------ */
/* Status codes                                                        */
/* ------------------------------------------------------------------ */

typedef enum zs_status {
    ZS_OK = 0,
    ZS_ERR_INVALID_ARG = -1,   /**< NULL or out-of-range argument */
    ZS_ERR_NOMEM = -2,         /**< allocation failed */
    ZS_ERR_NOT_FOUND = -3,     /**< named device/accelerator does not exist */
    ZS_ERR_BUSY = -4,          /**< bounded queue full, or resource in use */
    ZS_ERR_TIMEOUT = -5,       /**< wait expired before completion */
    ZS_ERR_CANCELLED = -6,     /**< command was cancelled */
    ZS_ERR_IO = -7,            /**< device/transport failure */
    ZS_ERR_UNSUPPORTED = -8,   /**< capability not offered by this backend */
    ZS_ERR_STATE = -9,         /**< illegal operation for current state */
    ZS_ERR_OVERFLOW = -10,     /**< integer/size overflow detected */
    ZS_ERR_FAULT = -11,        /**< accelerator reported an error */
    ZS_ERR_SHUTDOWN = -12,     /**< object is shutting down */
    ZS_ERR_QUOTA = -13,        /**< client quota exceeded */
    ZS_ERR_INFEASIBLE = -14,   /**< admission control rejected the job */
} zs_status_t;

/** Static description of a status code. Never NULL. */
const char *zs_status_string(zs_status_t st);

/* ------------------------------------------------------------------ */
/* Preemption capability model                                         */
/* ------------------------------------------------------------------ */

/*
 * Adapted from XSched's three-level hardware model (Shen et al., OSDI'25,
 * Table 2), with Lv3 split. XSched's Lv3 restarts idempotent commands from the
 * beginning because GPUs cannot resume from an interruption point (paper §6.3).
 * An FPGA whose RTL we author can do better, so we distinguish:
 *
 *   ZS_PREEMPT_RESTART (3a)  interrupt + relaunch from the start. Requires the
 *                            command to be idempotent. Work is lost.
 *   ZS_PREEMPT_RESTORE (3b)  interrupt + exact resumption from a saved context.
 *                            No work lost, no idempotence requirement.
 *
 * Levels are additive and hierarchical: a backend reporting level N must
 * implement every level <= N. Higher levels reduce preemption latency:
 *   BLOCK      ~ threshold * command_time
 *   DEACTIVATE ~ 1 * command_time
 *   RESTART/RESTORE ~ safe-point latency + context transfer, independent of
 *                     command_time
 */
typedef enum zs_preempt_level {
    ZS_PREEMPT_NONE = 0,       /**< no host control once submitted */
    ZS_PREEMPT_BLOCK = 1,      /**< Lv1: withhold launch of pending commands */
    ZS_PREEMPT_DEACTIVATE = 2, /**< Lv2: stop the hwQueue selecting commands */
    ZS_PREEMPT_RESTART = 3,    /**< Lv3a: interrupt running cmd, relaunch */
    ZS_PREEMPT_RESTORE = 4,    /**< Lv3b: interrupt + exact resumption */
} zs_preempt_level_t;

const char *zs_preempt_level_string(zs_preempt_level_t lvl);

/* ------------------------------------------------------------------ */
/* Command lifecycle                                                   */
/* ------------------------------------------------------------------ */

/*
 * State machine. Transitions are documented in docs/architecture/
 * COMMAND_LIFECYCLE.md and enforced by zs_cmd_transition_valid().
 *
 *   NEW -> PENDING -> INFLIGHT -> RUNNING -> COMPLETED
 *                          |          |
 *                          |          +-> SUSPENDING -> SUSPENDED -> PENDING
 *                          |          |                     (resume)
 *                          +----------+-> CANCELLED
 *                                     +-> FAILED
 *                                     +-> TIMEDOUT
 *
 * PENDING   accepted by the runtime, held in the host-side buffer. This is the
 *           state that makes scheduling possible: the host still owns it.
 * INFLIGHT  launched to the hwQueue, not yet executing.
 * RUNNING   executing on the accelerator.
 * SUSPENDED context saved (RESTORE) or discarded (RESTART); re-enters PENDING.
 */
typedef enum zs_cmd_state {
    ZS_CMD_NEW = 0,
    ZS_CMD_PENDING = 1,
    ZS_CMD_INFLIGHT = 2,
    ZS_CMD_RUNNING = 3,
    ZS_CMD_SUSPENDING = 4,
    ZS_CMD_SUSPENDED = 5,
    ZS_CMD_COMPLETED = 6,
    ZS_CMD_CANCELLED = 7,
    ZS_CMD_FAILED = 8,
    ZS_CMD_TIMEDOUT = 9,
    ZS_CMD_STATE_MAX
} zs_cmd_state_t;

const char *zs_cmd_state_string(zs_cmd_state_t st);
/** True if `to` is a legal successor of `from`. Used by internal assertions. */
int zs_cmd_transition_valid(zs_cmd_state_t from, zs_cmd_state_t to);
/** True if the state is terminal (no further transitions). */
int zs_cmd_state_is_terminal(zs_cmd_state_t st);

/* ------------------------------------------------------------------ */
/* Queue state (as seen by the scheduler)                              */
/* ------------------------------------------------------------------ */

typedef enum zs_queue_state {
    ZS_QUEUE_IDLE = 0,      /**< no outstanding work */
    ZS_QUEUE_READY = 1,     /**< has work, not currently granted the device */
    ZS_QUEUE_RUNNING = 2,   /**< has work and is granted the device */
    ZS_QUEUE_SUSPENDED = 3, /**< scheduler has withheld the device */
} zs_queue_state_t;

const char *zs_queue_state_string(zs_queue_state_t st);

/* ------------------------------------------------------------------ */
/* Scheduling attributes                                               */
/* ------------------------------------------------------------------ */

typedef enum zs_priority {
    ZS_PRIORITY_IDLE = 0,
    ZS_PRIORITY_LOW = 1,
    ZS_PRIORITY_NORMAL = 2,
    ZS_PRIORITY_HIGH = 3,
    ZS_PRIORITY_REALTIME = 4,
    ZS_PRIORITY_MAX
} zs_priority_t;

/** Workload class; lets a policy trade latency against throughput. */
typedef enum zs_sched_class {
    ZS_CLASS_BEST_EFFORT = 0,
    ZS_CLASS_THROUGHPUT = 1,
    ZS_CLASS_LATENCY = 2,
    ZS_CLASS_REALTIME = 3,
} zs_sched_class_t;

/*
 * Application-supplied hints. These are advisory and explicitly NOT trusted:
 * see docs/research/OPEN_RESEARCH_QUESTIONS.md Q7. The runtime cross-checks
 * `estimated_ns` against observed execution and can override it.
 */
typedef struct zs_hints {
    zs_priority_t priority;
    zs_sched_class_t sched_class;
    uint64_t deadline_ns;    /**< absolute, CLOCK_MONOTONIC; 0 = none */
    uint64_t period_ns;      /**< 0 = aperiodic */
    uint64_t estimated_ns;   /**< predicted execution time; 0 = unknown */
    uint64_t work_units;     /**< accelerator-defined size metric; 0 = unknown */
    uint32_t weight;         /**< fair-share weight; 0 => 1 */
    int preemptible;         /**< 0 = ask the scheduler not to preempt */
    int batchable;           /**< 1 = may be coalesced with peers */
} zs_hints_t;

/** Fill `h` with documented defaults. */
void zs_hints_init(zs_hints_t *h);

/* ------------------------------------------------------------------ */
/* Opaque handles                                                      */
/* ------------------------------------------------------------------ */

typedef struct zs_runtime zs_runtime_t;
typedef struct zs_device zs_device_t;
typedef struct zs_queue zs_queue_t;
typedef struct zs_buffer zs_buffer_t;
typedef struct zs_event zs_event_t;

/* ------------------------------------------------------------------ */
/* Configuration                                                       */
/* ------------------------------------------------------------------ */

typedef enum zs_log_level {
    ZS_LOG_NONE = 0,
    ZS_LOG_ERROR = 1,
    ZS_LOG_WARN = 2,
    ZS_LOG_INFO = 3,
    ZS_LOG_DEBUG = 4,
    ZS_LOG_TRACE = 5,
} zs_log_level_t;

typedef void (*zs_log_fn)(zs_log_level_t lvl, const char *msg, void *user);

typedef struct zs_runtime_config {
    zs_log_level_t log_level;
    zs_log_fn log_fn;        /**< NULL => stderr */
    void *log_user;
    const char *policy;      /**< scheduler policy name; NULL => "fifo" */
    int scheduler_enabled;   /**< 0 => queues run unscheduled (baseline mode) */
    uint64_t tick_ns;        /**< policy timer granularity; 0 => 1 ms */
} zs_runtime_config_t;

void zs_runtime_config_init(zs_runtime_config_t *cfg);

typedef struct zs_queue_config {
    const char *accelerator;   /**< required accelerator name */
    uint32_t capacity;         /**< max pending commands; 0 => 256 */
    uint32_t launch_threshold; /**< max in-flight; 0 => 4. XSched's THRESHOLD. */
    uint32_t batch_size;       /**< commands launched per wakeup; 0 => 1 */
    zs_preempt_level_t level;  /**< requested level; clamped to backend max */
    zs_hints_t hints;
    uint32_t client_id;        /**< for accounting and quotas */
} zs_queue_config_t;

void zs_queue_config_init(zs_queue_config_t *cfg);

/* ------------------------------------------------------------------ */
/* Job description                                                     */
/* ------------------------------------------------------------------ */

typedef struct zs_job_desc {
    const char *accelerator; /**< NULL => the queue's accelerator */
    zs_buffer_t *input;
    zs_buffer_t *output;
    size_t input_bytes;      /**< 0 => whole buffer */
    size_t output_bytes;     /**< 0 => whole buffer */
    uint32_t opcode;         /**< accelerator-defined operation selector */
    uint32_t params[8];      /**< accelerator-defined scalar parameters */
    zs_hints_t hints;
    uint64_t timeout_ns;     /**< 0 => no timeout */
} zs_job_desc_t;

void zs_job_desc_init(zs_job_desc_t *job);

/* ------------------------------------------------------------------ */
/* Per-command statistics                                              */
/* ------------------------------------------------------------------ */

typedef struct zs_cmd_stats {
    uint64_t submit_ns;        /**< host timestamp at zs_submit() */
    uint64_t launch_ns;        /**< first launch to hwQueue */
    uint64_t start_ns;         /**< first transition to RUNNING */
    uint64_t complete_ns;      /**< terminal transition */
    uint64_t queue_delay_ns;   /**< submit -> first launch */
    uint64_t exec_ns;          /**< accumulated RUNNING time */
    uint64_t suspended_ns;     /**< accumulated time suspended */
    uint32_t preempt_count;    /**< times this command was preempted */
    uint32_t restore_count;    /**< times a context was restored */
    uint64_t context_bytes;    /**< largest context saved for this command */
    uint64_t preempt_ns;       /**< accumulated request-to-quiesced time */
    uint64_t save_ns;          /**< accumulated stable context transfer time */
    uint64_t restore_ns;       /**< accumulated context-restore time */
    zs_cmd_state_t final_state;
} zs_cmd_stats_t;

/* ------------------------------------------------------------------ */
/* Device / accelerator capability report                              */
/* ------------------------------------------------------------------ */

typedef struct zs_accel_info {
    char name[32];
    zs_preempt_level_t max_level;
    uint32_t queue_depth;      /**< hwQueue depth; 1 => Lv2 is degenerate */
    uint64_t context_bytes;    /**< max context size, 0 if not checkpointable */
    uint64_t safe_point_ns;    /**< worst-case observed/declared safe-point latency */
    int supports_migration;
    int supports_dynamic_level;
    uint32_t instance_count;
} zs_accel_info_t;

typedef struct zs_device_info {
    char name[32];
    char backend[32];
    uint32_t accel_count;
    uint64_t clock_hz;
} zs_device_info_t;

/* ------------------------------------------------------------------ */
/* Runtime lifecycle                                                   */
/* ------------------------------------------------------------------ */

/** MT-safe. Creates an independent runtime instance; no global state. */
zs_status_t zs_runtime_create(zs_runtime_t **out, const zs_runtime_config_t *cfg);

/**
 * MT-unsafe with respect to other operations on the same runtime.
 * All queues and devices must already be destroyed. Blocks until the
 * scheduler thread has exited.
 */
zs_status_t zs_runtime_destroy(zs_runtime_t *rt);

/** MT-safe. Names of registered backends, for diagnostics. */
zs_status_t zs_runtime_list_devices(zs_runtime_t *rt, zs_device_info_t *out,
                                    size_t cap, size_t *count);

/** MT-safe. Swap the scheduling policy at runtime. */
zs_status_t zs_runtime_set_policy(zs_runtime_t *rt, const char *policy);

/** MT-safe. Currently active policy name. */
const char *zs_runtime_get_policy(zs_runtime_t *rt);

/* ------------------------------------------------------------------ */
/* Device                                                              */
/* ------------------------------------------------------------------ */

/**
 * Open a device by name, e.g. "sim0" or "zynq0".
 * MT-safe. The returned device is owned by the runtime and freed by
 * zs_device_close().
 */
zs_status_t zs_device_open(zs_runtime_t *rt, const char *name, zs_device_t **out);
zs_status_t zs_device_close(zs_device_t *dev);

zs_status_t zs_device_get_info(zs_device_t *dev, zs_device_info_t *out);
zs_status_t zs_device_list_accels(zs_device_t *dev, zs_accel_info_t *out,
                                  size_t cap, size_t *count);
zs_status_t zs_device_get_accel(zs_device_t *dev, const char *name,
                                zs_accel_info_t *out);

/* ------------------------------------------------------------------ */
/* Buffers                                                             */
/* ------------------------------------------------------------------ */

/**
 * Allocate a device-accessible buffer.
 * On hardware backends this is physically contiguous and DMA-capable; on the
 * simulated backend it is ordinary heap memory. Either way the host pointer is
 * obtained with zs_buffer_map().
 * MT-safe.
 */
zs_status_t zs_buffer_alloc(zs_device_t *dev, size_t bytes, zs_buffer_t **out);

/**
 * Release a buffer.
 * Returns ZS_ERR_BUSY if any submitted command still references it — the
 * runtime pins input and output buffers for a command's whole lifetime,
 * including while it is suspended or being cancelled. Destroy or drain the
 * queue first. MT-safe.
 */
zs_status_t zs_buffer_free(zs_buffer_t *buf);

/** Host-visible pointer. Valid until zs_buffer_free(). MT-safe. */
void *zs_buffer_map(zs_buffer_t *buf);
size_t zs_buffer_size(const zs_buffer_t *buf);

/**
 * Cache maintenance. On coherent/simulated backends these are no-ops.
 * sync_to_device: make host writes visible to the accelerator.
 * sync_from_device: make accelerator writes visible to the host.
 * The runtime performs these automatically around each job; explicit calls are
 * only needed when the caller touches a buffer between jobs.
 */
zs_status_t zs_buffer_sync_to_device(zs_buffer_t *buf);
zs_status_t zs_buffer_sync_from_device(zs_buffer_t *buf);

/* ------------------------------------------------------------------ */
/* Queues — the preemptible command queue (XQueue analogue)            */
/* ------------------------------------------------------------------ */

zs_status_t zs_queue_create(zs_device_t *dev, const zs_queue_config_t *cfg,
                            zs_queue_t **out);

/**
 * Destroy a queue. Any commands still outstanding are cancelled and their
 * events completed with ZS_ERR_CANCELLED, so no waiter is left stranded.
 * MT-unsafe with respect to other calls on the same queue.
 */
zs_status_t zs_queue_destroy(zs_queue_t *q);

/**
 * Submit a job. Asynchronous: the command enters the host-side pending buffer
 * and is launched later by the queue's worker thread, subject to the scheduler.
 *
 * This is the submit/launch split that makes preemption possible — see
 * docs/research/XSCHED_DEEP_DIVE.md §2.
 *
 * `out_event` may be NULL (fire and forget). If non-NULL the caller owns the
 * returned event and must release it with zs_event_release().
 *
 * Returns ZS_ERR_BUSY if the bounded queue is full.
 * MT-safe.
 */
zs_status_t zs_submit(zs_queue_t *q, const zs_job_desc_t *job,
                      zs_event_t **out_event);

/** Block until every outstanding command completes. MT-safe. */
zs_status_t zs_queue_wait_idle(zs_queue_t *q, uint64_t timeout_ns);

/**
 * Suspend / resume. Normally driven by the scheduler; exposed for baseline
 * experiments and tests. Suspension applies the deepest mechanism the backend
 * supports (block / deactivate / interrupt+save). MT-safe.
 */
zs_status_t zs_queue_suspend(zs_queue_t *q);
zs_status_t zs_queue_resume(zs_queue_t *q);

zs_status_t zs_queue_query(zs_queue_t *q, zs_queue_state_t *out);
zs_status_t zs_queue_set_hints(zs_queue_t *q, const zs_hints_t *h);
zs_status_t zs_queue_set_preempt_level(zs_queue_t *q, zs_preempt_level_t lvl);
zs_preempt_level_t zs_queue_get_preempt_level(zs_queue_t *q);

/** Cancel every pending (not yet launched) command. MT-safe. */
zs_status_t zs_queue_cancel_pending(zs_queue_t *q);

typedef struct zs_queue_stats {
    uint64_t submitted;
    uint64_t completed;
    uint64_t cancelled;
    uint64_t failed;
    uint64_t timedout;
    uint64_t launched;
    uint64_t preemptions;
    uint64_t restores;
    uint64_t suspend_requests;
    uint64_t total_exec_ns;
    uint64_t total_queue_delay_ns;
    uint64_t total_suspended_ns;
    uint64_t total_preempt_ns;
    uint64_t total_save_ns;
    uint64_t total_restore_ns;
    uint64_t max_context_bytes;
    uint32_t pending;
    uint32_t inflight;
} zs_queue_stats_t;

zs_status_t zs_queue_get_stats(zs_queue_t *q, zs_queue_stats_t *out);

/* ------------------------------------------------------------------ */
/* Events                                                              */
/* ------------------------------------------------------------------ */

/**
 * Wait for a command to reach a terminal state.
 * timeout_ns == 0 polls; UINT64_MAX waits forever.
 * Returns ZS_OK if completed, ZS_ERR_TIMEOUT, ZS_ERR_CANCELLED, ZS_ERR_FAULT.
 * MT-safe: multiple threads may wait on the same event.
 */
zs_status_t zs_event_wait(zs_event_t *ev, uint64_t timeout_ns);

/** Non-blocking state query. MT-safe. */
zs_status_t zs_event_query(zs_event_t *ev, zs_cmd_state_t *out);

/** Per-command measurements. Valid once the event is terminal. MT-safe. */
zs_status_t zs_event_get_stats(zs_event_t *ev, zs_cmd_stats_t *out);

/** Request cancellation. Best-effort for already-running commands. MT-safe. */
zs_status_t zs_event_cancel(zs_event_t *ev);

/** Drop the caller's reference. The event is freed when the runtime also
 *  releases it. MT-safe. */
void zs_event_release(zs_event_t *ev);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* ZSCHED_ZSCHED_H */
