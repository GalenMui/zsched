/*
 * zsched — scheduling policy interface.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Modelled on XSched's policy contract (schedule(status) + recv_hint()), which
 * is small enough to keep policies testable without hardware — a property this
 * project depends on, since the board is currently unreachable.
 *
 * A policy is a pure decision function over an immutable snapshot of queue
 * state. It never touches hardware, never blocks, never allocates on the hot
 * path, and must be deterministic given the same snapshot and the same `now`.
 * That determinism is what lets tests/unit/test_policy.c replay traces and
 * assert exact schedules.
 */

#ifndef ZSCHED_POLICY_H
#define ZSCHED_POLICY_H

#include <stddef.h>
#include <stdint.h>

#include "zsched/zsched.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Immutable per-queue snapshot handed to a policy. */
typedef struct zs_sched_entity {
    uint64_t queue_id;
    uint32_t client_id;
    zs_queue_state_t state;

    zs_priority_t priority;
    zs_sched_class_t sched_class;
    uint32_t weight;            /**< >= 1 */
    uint64_t deadline_ns;       /**< absolute; 0 = none */
    uint64_t period_ns;
    uint64_t estimated_ns;      /**< hinted or learned per-command estimate */
    int preemptible;

    uint32_t pending;           /**< commands awaiting launch */
    uint32_t inflight;          /**< launched, not complete */
    uint64_t enqueue_ns;        /**< when the queue last became READY */
    uint64_t last_run_ns;       /**< when it last held the device */
    uint64_t service_ns;        /**< cumulative device time granted */
    uint64_t vruntime_ns;       /**< weighted virtual time, for fair policies */
    uint64_t completed;

    zs_preempt_level_t level;   /**< effective level, for cost-aware policies */
    uint64_t preempt_cost_ns;   /**< measured save+restore, 0 if unknown */
} zs_sched_entity_t;

/** The snapshot the policy sees. Valid only for the duration of the call. */
typedef struct zs_sched_snapshot {
    const zs_sched_entity_t *entities;
    size_t count;
    uint64_t now_ns;
    uint64_t tick_ns;
    uint64_t running_id;      /**< queue currently granted, 0 if none */
    int running_valid;
} zs_sched_snapshot_t;

/** A policy's verdict for one queue. */
typedef enum zs_sched_action {
    ZS_ACTION_NONE = 0,    /**< leave as is */
    ZS_ACTION_RESUME = 1,  /**< grant the device */
    ZS_ACTION_SUSPEND = 2, /**< withhold the device */
} zs_sched_action_t;

typedef struct zs_sched_decision {
    uint64_t queue_id;
    zs_sched_action_t action;
} zs_sched_decision_t;

typedef struct zs_policy zs_policy_t;

typedef struct zs_policy_ops {
    const char *name;
    const char *description;

    /** Create policy state. `arg` is an optional config string. */
    zs_status_t (*create)(zs_policy_t **out, const char *arg);
    void (*destroy)(zs_policy_t *p);

    /**
     * The decision function. Writes at most `cap` decisions and sets `*count`.
     * MUST NOT block, allocate, or call back into the runtime.
     * Returns ZS_OK, or ZS_ERR_OVERFLOW if it needed more than `cap` slots.
     */
    zs_status_t (*schedule)(zs_policy_t *p, const zs_sched_snapshot_t *snap,
                            zs_sched_decision_t *out, size_t cap, size_t *count);

    /** Notified when an application changes hints. Optional. */
    void (*recv_hint)(zs_policy_t *p, uint64_t queue_id, const zs_hints_t *h);

    /**
     * Requested wakeup interval in ns, or 0 for event-driven only.
     * Timeslicing policies use this to get periodic re-evaluation.
     */
    uint64_t (*tick_interval)(zs_policy_t *p);

    /** Optional: admission control. Return ZS_ERR_INFEASIBLE to reject. */
    zs_status_t (*admit)(zs_policy_t *p, const zs_sched_snapshot_t *snap,
                         const zs_sched_entity_t *candidate);
} zs_policy_ops_t;

/** Base struct; concrete policies embed this as their first member. */
struct zs_policy {
    const zs_policy_ops_t *ops;
};

/* ---- registry ---- */

zs_status_t zs_policy_register(const zs_policy_ops_t *ops);
const zs_policy_ops_t *zs_policy_find(const char *name);
size_t zs_policy_count(void);
const zs_policy_ops_t *zs_policy_at(size_t idx);

/** Register every built-in policy. Idempotent. */
void zs_policy_register_builtin(void);

/* ---- helpers shared by policies ---- */

/** Effective weight: hints.weight, or a default derived from priority. */
uint32_t zs_policy_effective_weight(const zs_sched_entity_t *e);
/** Laxity = deadline - now - remaining estimate. INT64_MAX if no deadline. */
int64_t zs_policy_laxity_ns(const zs_sched_entity_t *e, uint64_t now_ns);
/** Remaining work estimate: pending+inflight scaled by per-command estimate. */
uint64_t zs_policy_remaining_ns(const zs_sched_entity_t *e);

/**
 * Emit the standard "grant exactly one queue" decision set: RESUME `winner`,
 * SUSPEND every other READY/RUNNING queue. Most policies reduce to choosing a
 * winner, so this removes the repetitive part and makes them comparable.
 */
zs_status_t zs_policy_emit_exclusive(const zs_sched_snapshot_t *snap,
                                     uint64_t winner_id,
                                     zs_sched_decision_t *out, size_t cap,
                                     size_t *count);

#ifdef __cplusplus
}
#endif

#endif /* ZSCHED_POLICY_H */
