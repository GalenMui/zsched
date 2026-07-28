/*
 * zsched — accelerator backend interface.
 * SPDX-License-Identifier: Apache-2.0
 *
 * A backend adapts one class of accelerator transport (simulated, MMIO/UIO,
 * kernel driver) to the scheduler. This is the zsched analogue of XSched's
 * XAL / HwQueue (see docs/research/XSCHED_DEEP_DIVE.md §5), restated in C11 as
 * a vtable of function pointers.
 *
 * Contract, inherited from XSched's HwQueue and extended for Lv3b:
 *
 *  - launch() MUST NOT BLOCK. It is called with the queue's launch lock held.
 *    Write a descriptor or an MMIO register and return; never wait for
 *    completion inside it.
 *  - Levels are additive. A backend advertising max_level = N must implement
 *    every hook for levels <= N. Unimplemented hooks may be NULL only above N.
 *  - reactivate()/restore() receive the in-flight command log. The *framework*
 *    owns the memory of what is outstanding, so a flushing backend can simply
 *    relaunch from the log. Backends stay stateless with respect to that.
 *  - CONCURRENCY: the runtime runs a launch thread and a completion thread per
 *    queue, so poll() executes CONCURRENTLY with launch() on the same hwq, and
 *    the Lv2/Lv3 hooks may be invoked from the scheduler thread at any time.
 *    A backend MUST therefore be internally synchronised. (This was originally
 *    specified the other way round; ThreadSanitizer proved otherwise, and the
 *    separate completion thread is the design we want — it is what keeps
 *    interrupt-driven completion off the launch path.)
 */

#ifndef ZSCHED_BACKEND_H
#define ZSCHED_BACKEND_H

#include <stddef.h>
#include <stdint.h>

#include "zsched/zsched.h"

#ifdef __cplusplus
extern "C" {
#endif

/** One unit of accelerator work, as seen by a backend. */
typedef struct zs_hw_command {
    uint64_t id;             /**< monotonic within a queue */
    uint32_t opcode;
    uint32_t params[8];
    void *input;             /**< host pointer */
    void *output;
    uint64_t input_phys;     /**< device address; 0 on simulated backends */
    uint64_t output_phys;
    size_t input_bytes;
    size_t output_bytes;
    uint64_t work_units;

    /* Resumption state (Lv3b). Owned by the runtime, filled by the backend's
     * checkpoint() and consumed by its restore(). NULL if never preempted. */
    void *context;
    size_t context_bytes;
    uint32_t context_version;
    uint64_t progress;       /**< backend-defined resume point, e.g. tile index */
} zs_hw_command_t;

/** Opaque per-queue hardware handle owned by the backend. */
typedef struct zs_hw_queue zs_hw_queue_t;

/** In-flight command log handed to reactivate()/restore(). */
typedef struct zs_cmd_log {
    zs_hw_command_t **cmds;
    size_t count;
} zs_cmd_log_t;

/** Completion report, drained by the runtime via poll() or an IRQ thread. */
typedef struct zs_completion {
    uint64_t id;
    zs_status_t status;
    uint64_t exec_ns;
    uint64_t work_done;
} zs_completion_t;

typedef struct zs_backend_ops {
    const char *name;

    /* ---- discovery / lifecycle ---- */

    /** Probe for a device by name. Return ZS_ERR_NOT_FOUND if absent. */
    zs_status_t (*probe)(const char *name, void **dev_priv);
    void (*release)(void *dev_priv);

    zs_status_t (*get_info)(void *dev_priv, zs_device_info_t *out);
    zs_status_t (*list_accels)(void *dev_priv, zs_accel_info_t *out, size_t cap,
                               size_t *count);

    /* ---- buffers ---- */

    zs_status_t (*buf_alloc)(void *dev_priv, size_t bytes, void **host,
                             uint64_t *phys, void **buf_priv);
    void (*buf_free)(void *dev_priv, void *buf_priv);
    zs_status_t (*buf_sync_to_device)(void *dev_priv, void *buf_priv);
    zs_status_t (*buf_sync_from_device)(void *dev_priv, void *buf_priv);

    /* ---- hwQueue lifecycle ---- */

    zs_status_t (*hwq_create)(void *dev_priv, const char *accel,
                              uint32_t depth, zs_hw_queue_t **out);
    void (*hwq_destroy)(zs_hw_queue_t *hwq);

    zs_preempt_level_t (*hwq_max_level)(zs_hw_queue_t *hwq);
    zs_status_t (*hwq_set_level)(zs_hw_queue_t *hwq, zs_preempt_level_t lvl);

    /* ---- Level 1: block (mandatory) ---- */

    /** Enqueue to hardware. MUST NOT BLOCK. */
    zs_status_t (*launch)(zs_hw_queue_t *hwq, zs_hw_command_t *cmd);

    /** Wait until all launched commands finish, or are flushed/killed. */
    zs_status_t (*sync)(zs_hw_queue_t *hwq, uint64_t timeout_ns);

    /**
     * Drain completions. Non-blocking. Returns the number written to `out`.
     * The runtime calls this from a completion thread; a hardware backend may
     * block on an interrupt fd inside poll() if timeout_ns > 0.
     */
    zs_status_t (*poll)(zs_hw_queue_t *hwq, zs_completion_t *out, size_t cap,
                        size_t *count, uint64_t timeout_ns);

    /* ---- Level 2: deactivate ---- */

    /** Stop the hwQueue selecting further commands. */
    zs_status_t (*deactivate)(zs_hw_queue_t *hwq);
    /** Resume selection; `log` lists in-flight, incomplete commands. */
    zs_status_t (*reactivate)(zs_hw_queue_t *hwq, const zs_cmd_log_t *log);

    /* ---- Level 3a: interrupt + restart ---- */

    /** Abort the running command. Work is lost; command must be idempotent. */
    zs_status_t (*interrupt)(zs_hw_queue_t *hwq);
    /** Relaunch aborted commands from `log`. */
    zs_status_t (*restart)(zs_hw_queue_t *hwq, const zs_cmd_log_t *log);

    /* ---- Level 3b: interrupt + exact resumption ---- */

    /**
     * Request the accelerator reach a safe point and quiesce.
     * Blocks until quiesced or timeout. After success the accelerator's
     * architectural state is stable and may be exported.
     */
    zs_status_t (*quiesce)(zs_hw_queue_t *hwq, uint64_t timeout_ns);

    /**
     * Export the running command's context. The backend allocates via malloc()
     * and transfers ownership to the runtime, which frees it.
     * Returns ZS_ERR_STATE if not quiesced.
     */
    zs_status_t (*checkpoint)(zs_hw_queue_t *hwq, zs_hw_command_t *cmd);

    /**
     * Import a previously exported context and continue execution from it.
     * Must reject a context whose version or accelerator does not match, with
     * ZS_ERR_UNSUPPORTED — silently accepting a foreign context would violate
     * the invariant in docs/verification/VERIFICATION_PLAN.md.
     */
    zs_status_t (*restore)(zs_hw_queue_t *hwq, zs_hw_command_t *cmd);

    /* ---- diagnostics / recovery ---- */

    zs_status_t (*cancel)(zs_hw_queue_t *hwq, uint64_t cmd_id);
    zs_status_t (*reset)(zs_hw_queue_t *hwq);
    /** Fraction complete in [0,1] * 1e6, for progress-aware policies. */
    zs_status_t (*progress)(zs_hw_queue_t *hwq, uint32_t *ppm);
} zs_backend_ops_t;

/** Register a backend. Returns ZS_ERR_BUSY if the name is taken. MT-safe. */
zs_status_t zs_backend_register(const zs_backend_ops_t *ops);
/** Look up a registered backend by name. NULL if absent. MT-safe. */
const zs_backend_ops_t *zs_backend_find(const char *name);
/** Number of registered backends. */
size_t zs_backend_count(void);
/** Backend by index, for enumeration. NULL if out of range. */
const zs_backend_ops_t *zs_backend_at(size_t idx);

/* Built-in backends. Called automatically by zs_runtime_create(). */
void zs_backend_register_builtin(void);

#ifdef __cplusplus
}
#endif

#endif /* ZSCHED_BACKEND_H */
