/*
 * zsched — built-in scheduling policies.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Every policy here is a pure function of the snapshot plus a small amount of
 * its own state. None of them touch hardware, allocate on the hot path, or
 * block. That is what makes tests/unit/test_policy.c able to assert exact
 * schedules without a board — see ARCHITECTURE_DECISION §5.
 *
 * Most policies reduce to "pick a winner", so they share
 * zs_policy_emit_exclusive(). The exceptions are FIFO (which grants everyone,
 * i.e. no scheduling at all — the baseline) and the class-based policy.
 */

#define _POSIX_C_SOURCE 200809L

#include <stdlib.h>
#include <string.h>

#include "zsched/policy.h"

typedef struct {
    zs_policy_t base;
    /* Generic state used by the timesliced policies. */
    uint64_t last_switch_ns;
    uint64_t current_id;
    uint64_t quantum_ns;
    int64_t credit[64];
    uint64_t credit_id[64];
    size_t credit_count;
} zs_generic_policy_t;

static zs_status_t generic_create(zs_policy_t **out, const char *arg)
{
    zs_generic_policy_t *p = calloc(1, sizeof(*p));
    if (p == NULL) return ZS_ERR_NOMEM;
    p->quantum_ns = 2ULL * 1000ULL * 1000ULL; /* 2 ms default timeslice */
    if (arg != NULL) {
        long v = strtol(arg, NULL, 10);
        if (v > 0) p->quantum_ns = (uint64_t)v * 1000ULL;
    }
    *out = &p->base;
    return ZS_OK;
}

static void generic_destroy(zs_policy_t *p) { free(p); }

/** Is this queue a candidate for the device? */
static int runnable(const zs_sched_entity_t *e)
{
    return e->state != ZS_QUEUE_IDLE && (e->pending > 0 || e->inflight > 0);
}

/* ------------------------------------------------------------------ */
/* fifo — no preemption at all. The honest baseline.                    */
/* ------------------------------------------------------------------ */

/*
 * Grants every queue simultaneously: the runtime never suspends anyone, so
 * commands are served in submission order by the hardware. This is the
 * "direct unscheduled execution" baseline required by charter §8.1, and it is
 * deliberately NOT called virtualization or fairness.
 */
static zs_status_t fifo_schedule(zs_policy_t *p,
                                 const zs_sched_snapshot_t *snap,
                                 zs_sched_decision_t *out, size_t cap,
                                 size_t *count)
{
    size_t i;
    size_t n = 0;

    (void)p;
    for (i = 0; i < snap->count; i++) {
        if (snap->entities[i].state == ZS_QUEUE_IDLE) continue;
        if (n >= cap) { *count = n; return ZS_ERR_OVERFLOW; }
        out[n].queue_id = snap->entities[i].queue_id;
        out[n].action = ZS_ACTION_RESUME;
        n++;
    }
    *count = n;
    return ZS_OK;
}

static const zs_policy_ops_t fifo_ops = {
    .name = "fifo",
    .description = "no preemption; all queues run concurrently (baseline)",
    .create = generic_create,
    .destroy = generic_destroy,
    .schedule = fifo_schedule,
};

/* ------------------------------------------------------------------ */
/* rr — round robin over a fixed quantum                                */
/* ------------------------------------------------------------------ */

static uint64_t tick_quantum(zs_policy_t *pp)
{
    zs_generic_policy_t *p = (zs_generic_policy_t *)pp;
    return p->quantum_ns;
}

static zs_status_t rr_schedule(zs_policy_t *pp,
                               const zs_sched_snapshot_t *snap,
                               zs_sched_decision_t *out, size_t cap,
                               size_t *count)
{
    zs_generic_policy_t *p = (zs_generic_policy_t *)pp;
    size_t i;
    size_t cur = SIZE_MAX;
    uint64_t winner = 0;

    for (i = 0; i < snap->count; i++) {
        if (snap->entities[i].queue_id == p->current_id &&
            runnable(&snap->entities[i])) {
            cur = i;
            break;
        }
    }

    /* Keep the incumbent until its quantum expires. */
    if (cur != SIZE_MAX &&
        snap->now_ns - p->last_switch_ns < p->quantum_ns) {
        winner = p->current_id;
    } else {
        size_t start = (cur == SIZE_MAX) ? 0 : cur + 1;
        for (i = 0; i < snap->count; i++) {
            size_t idx = (start + i) % snap->count;
            if (runnable(&snap->entities[idx])) {
                winner = snap->entities[idx].queue_id;
                break;
            }
        }
        if (winner != p->current_id) {
            p->current_id = winner;
            p->last_switch_ns = snap->now_ns;
        }
    }
    return zs_policy_emit_exclusive(snap, winner, out, cap, count);
}

static const zs_policy_ops_t rr_ops = {
    .name = "rr",
    .description = "round robin with a fixed timeslice",
    .create = generic_create,
    .destroy = generic_destroy,
    .schedule = rr_schedule,
    .tick_interval = tick_quantum,
};

/* ------------------------------------------------------------------ */
/* fp — fixed priority, strict                                          */
/* ------------------------------------------------------------------ */

static zs_status_t fp_schedule(zs_policy_t *pp,
                               const zs_sched_snapshot_t *snap,
                               zs_sched_decision_t *out, size_t cap,
                               size_t *count)
{
    size_t i;
    uint64_t winner = 0;
    int best = -1;

    (void)pp;
    for (i = 0; i < snap->count; i++) {
        const zs_sched_entity_t *e = &snap->entities[i];
        if (!runnable(e)) continue;
        if ((int)e->priority > best) {
            best = (int)e->priority;
            winner = e->queue_id;
        }
    }
    return zs_policy_emit_exclusive(snap, winner, out, cap, count);
}

static const zs_policy_ops_t fp_ops = {
    .name = "fp",
    .description = "strict fixed priority (starves low priority under load)",
    .create = generic_create,
    .destroy = generic_destroy,
    .schedule = fp_schedule,
};

/* ------------------------------------------------------------------ */
/* aging — priority with starvation avoidance                           */
/* ------------------------------------------------------------------ */

/*
 * Fixes fp's starvation by boosting effective priority with waiting time.
 * A queue gains one priority level per `quantum_ns * 8` of waiting, so a
 * starved IDLE-priority queue reaches REALTIME in bounded time. This is the
 * starvation-free guarantee tested by invariant V-7.
 */
static zs_status_t aging_schedule(zs_policy_t *pp,
                                  const zs_sched_snapshot_t *snap,
                                  zs_sched_decision_t *out, size_t cap,
                                  size_t *count)
{
    zs_generic_policy_t *p = (zs_generic_policy_t *)pp;
    size_t i;
    uint64_t winner = 0;
    uint64_t best = 0;
    int have = 0;
    uint64_t step = p->quantum_ns * 8;

    if (step == 0) step = 1;

    for (i = 0; i < snap->count; i++) {
        const zs_sched_entity_t *e = &snap->entities[i];
        uint64_t waited;
        uint64_t score;

        if (!runnable(e)) continue;
        waited = (snap->now_ns > e->enqueue_ns) ? snap->now_ns - e->enqueue_ns : 0;
        score = (uint64_t)e->priority + waited / step;
        /* Tie-break on longest wait so the ordering is total and testable. */
        score = score * 1000000ULL + (waited / 1000ULL > 999999ULL
                                          ? 999999ULL
                                          : waited / 1000ULL);
        if (!have || score > best) {
            best = score;
            winner = e->queue_id;
            have = 1;
        }
    }
    return zs_policy_emit_exclusive(snap, winner, out, cap, count);
}

static const zs_policy_ops_t aging_ops = {
    .name = "aging",
    .description = "fixed priority with aging; starvation-free",
    .create = generic_create,
    .destroy = generic_destroy,
    .schedule = aging_schedule,
    .tick_interval = tick_quantum,
};

/* ------------------------------------------------------------------ */
/* wrr — weighted round robin                                           */
/* ------------------------------------------------------------------ */

static int64_t *credit_for(zs_generic_policy_t *p, uint64_t qid)
{
    size_t i;
    for (i = 0; i < p->credit_count; i++) {
        if (p->credit_id[i] == qid) return &p->credit[i];
    }
    if (p->credit_count >= 64) return NULL;
    p->credit_id[p->credit_count] = qid;
    p->credit[p->credit_count] = 0;
    return &p->credit[p->credit_count++];
}

static zs_status_t wrr_schedule(zs_policy_t *pp,
                                const zs_sched_snapshot_t *snap,
                                zs_sched_decision_t *out, size_t cap,
                                size_t *count)
{
    zs_generic_policy_t *p = (zs_generic_policy_t *)pp;
    size_t i;
    uint64_t winner = 0;
    int64_t best = 0;
    int have = 0;

    /* Smooth weighted round robin (the nginx/IPVS formulation): add each
     * weight to its credit, grant the maximum, then subtract the total weight
     * from the winner. Credits are SIGNED — the winner legitimately goes
     * negative, and clamping at zero destroys the weighted service ratio. */
    int64_t total = 0;

    for (i = 0; i < snap->count; i++) {
        const zs_sched_entity_t *e = &snap->entities[i];
        int64_t *c;
        uint32_t w;

        if (!runnable(e)) continue;
        w = zs_policy_effective_weight(e);
        c = credit_for(p, e->queue_id);
        if (c == NULL) continue;
        *c += (int64_t)w;
        total += (int64_t)w;
        if (!have || *c > best) {
            best = *c;
            winner = e->queue_id;
            have = 1;
        }
    }
    if (have) {
        int64_t *c = credit_for(p, winner);
        if (c != NULL) {
            *c -= total;
        }
    }
    return zs_policy_emit_exclusive(snap, winner, out, cap, count);
}

static const zs_policy_ops_t wrr_ops = {
    .name = "wrr",
    .description = "smooth weighted round robin",
    .create = generic_create,
    .destroy = generic_destroy,
    .schedule = wrr_schedule,
    .tick_interval = tick_quantum,
};

/* ------------------------------------------------------------------ */
/* wfq — weighted fair queueing on virtual time                         */
/* ------------------------------------------------------------------ */

static zs_status_t wfq_schedule(zs_policy_t *pp,
                                const zs_sched_snapshot_t *snap,
                                zs_sched_decision_t *out, size_t cap,
                                size_t *count)
{
    size_t i;
    uint64_t winner = 0;
    uint64_t best = UINT64_MAX;
    int have = 0;

    (void)pp;
    /* Least accumulated weighted service wins — the CFS idea, adapted. */
    for (i = 0; i < snap->count; i++) {
        const zs_sched_entity_t *e = &snap->entities[i];
        uint64_t vt;
        uint32_t w;

        if (!runnable(e)) continue;
        w = zs_policy_effective_weight(e);
        vt = e->service_ns / (w != 0 ? w : 1);
        if (!have || vt < best) {
            best = vt;
            winner = e->queue_id;
            have = 1;
        }
    }
    return zs_policy_emit_exclusive(snap, winner, out, cap, count);
}

static const zs_policy_ops_t wfq_ops = {
    .name = "wfq",
    .description = "weighted fair queueing on accumulated service",
    .create = generic_create,
    .destroy = generic_destroy,
    .schedule = wfq_schedule,
    .tick_interval = tick_quantum,
};

/* ------------------------------------------------------------------ */
/* srpt — shortest remaining processing time                            */
/* ------------------------------------------------------------------ */

static zs_status_t srpt_schedule(zs_policy_t *pp,
                                 const zs_sched_snapshot_t *snap,
                                 zs_sched_decision_t *out, size_t cap,
                                 size_t *count)
{
    size_t i;
    uint64_t winner = 0;
    uint64_t best = UINT64_MAX;
    int have = 0;

    (void)pp;
    for (i = 0; i < snap->count; i++) {
        const zs_sched_entity_t *e = &snap->entities[i];
        uint64_t rem;

        if (!runnable(e)) continue;
        rem = zs_policy_remaining_ns(e);
        /* An unknown estimate is treated as "long", so a client cannot win the
         * device merely by declining to declare one. */
        if (rem == 0) rem = UINT64_MAX - 1;
        if (!have || rem < best) {
            best = rem;
            winner = e->queue_id;
            have = 1;
        }
    }
    return zs_policy_emit_exclusive(snap, winner, out, cap, count);
}

static const zs_policy_ops_t srpt_ops = {
    .name = "srpt",
    .description = "shortest remaining processing time (uses learned estimates)",
    .create = generic_create,
    .destroy = generic_destroy,
    .schedule = srpt_schedule,
};

/* ------------------------------------------------------------------ */
/* edf — earliest deadline first                                        */
/* ------------------------------------------------------------------ */

static zs_status_t edf_schedule(zs_policy_t *pp,
                                const zs_sched_snapshot_t *snap,
                                zs_sched_decision_t *out, size_t cap,
                                size_t *count)
{
    size_t i;
    uint64_t winner = 0;
    uint64_t best = UINT64_MAX;
    int have = 0;

    (void)pp;
    for (i = 0; i < snap->count; i++) {
        const zs_sched_entity_t *e = &snap->entities[i];
        uint64_t d;

        if (!runnable(e)) continue;
        d = e->deadline_ns != 0 ? e->deadline_ns : UINT64_MAX - 1;
        if (!have || d < best) {
            best = d;
            winner = e->queue_id;
            have = 1;
        }
    }
    return zs_policy_emit_exclusive(snap, winner, out, cap, count);
}

/*
 * Admission control: refuse a new deadline queue if the aggregate utilisation
 * would exceed 1. This is the classic EDF schedulability bound, and it is what
 * lets the runtime say "infeasible" instead of silently missing deadlines.
 */
static zs_status_t edf_admit(zs_policy_t *pp, const zs_sched_snapshot_t *snap,
                             const zs_sched_entity_t *cand)
{
    size_t i;
    uint64_t util_ppm = 0;

    (void)pp;
    if (cand->deadline_ns == 0 || cand->period_ns == 0) return ZS_OK;

    for (i = 0; i < snap->count; i++) {
        const zs_sched_entity_t *e = &snap->entities[i];
        if (e->period_ns == 0 || e->estimated_ns == 0) continue;
        util_ppm += (e->estimated_ns * 1000000ULL) / e->period_ns;
    }
    if (cand->estimated_ns != 0) {
        util_ppm += (cand->estimated_ns * 1000000ULL) / cand->period_ns;
    }
    return util_ppm > 1000000ULL ? ZS_ERR_INFEASIBLE : ZS_OK;
}

static const zs_policy_ops_t edf_ops = {
    .name = "edf",
    .description = "earliest deadline first with utilisation-bound admission",
    .create = generic_create,
    .destroy = generic_destroy,
    .schedule = edf_schedule,
    .admit = edf_admit,
    .tick_interval = tick_quantum,
};

/* ------------------------------------------------------------------ */
/* llf — least laxity first                                             */
/* ------------------------------------------------------------------ */

static zs_status_t llf_schedule(zs_policy_t *pp,
                                const zs_sched_snapshot_t *snap,
                                zs_sched_decision_t *out, size_t cap,
                                size_t *count)
{
    size_t i;
    uint64_t winner = 0;
    int64_t best = INT64_MAX;
    int have = 0;

    (void)pp;
    for (i = 0; i < snap->count; i++) {
        const zs_sched_entity_t *e = &snap->entities[i];
        int64_t lax;

        if (!runnable(e)) continue;
        lax = zs_policy_laxity_ns(e, snap->now_ns);
        if (!have || lax < best) {
            best = lax;
            winner = e->queue_id;
            have = 1;
        }
    }
    return zs_policy_emit_exclusive(snap, winner, out, cap, count);
}

static const zs_policy_ops_t llf_ops = {
    .name = "llf",
    .description = "least laxity first",
    .create = generic_create,
    .destroy = generic_destroy,
    .schedule = llf_schedule,
    .tick_interval = tick_quantum,
};

/* ------------------------------------------------------------------ */
/* class — latency-sensitive vs throughput classes                      */
/* ------------------------------------------------------------------ */

/*
 * Two-tier: REALTIME and LATENCY queues preempt everything; among them, EDF.
 * THROUGHPUT and BEST_EFFORT share what is left by weighted fair queueing.
 * This is the policy that demonstrates the charter §8.5 tension directly:
 * latency classes win, and the study measures what that costs the others.
 */
static zs_status_t class_schedule(zs_policy_t *pp,
                                  const zs_sched_snapshot_t *snap,
                                  zs_sched_decision_t *out, size_t cap,
                                  size_t *count)
{
    size_t i;
    uint64_t winner = 0;
    int have_urgent = 0;
    uint64_t best_deadline = UINT64_MAX;
    uint64_t best_vt = UINT64_MAX;
    int have = 0;

    (void)pp;
    for (i = 0; i < snap->count; i++) {
        const zs_sched_entity_t *e = &snap->entities[i];
        if (!runnable(e)) continue;
        if (e->sched_class != ZS_CLASS_LATENCY &&
            e->sched_class != ZS_CLASS_REALTIME) {
            continue;
        }
        {
            uint64_t d = e->deadline_ns != 0 ? e->deadline_ns : UINT64_MAX - 1;
            if (!have_urgent || d < best_deadline) {
                best_deadline = d;
                winner = e->queue_id;
                have_urgent = 1;
            }
        }
    }
    if (have_urgent) {
        return zs_policy_emit_exclusive(snap, winner, out, cap, count);
    }

    for (i = 0; i < snap->count; i++) {
        const zs_sched_entity_t *e = &snap->entities[i];
        uint64_t vt;
        uint32_t w;

        if (!runnable(e)) continue;
        w = zs_policy_effective_weight(e);
        vt = e->service_ns / (w != 0 ? w : 1);
        if (!have || vt < best_vt) {
            best_vt = vt;
            winner = e->queue_id;
            have = 1;
        }
    }
    return zs_policy_emit_exclusive(snap, winner, out, cap, count);
}

static const zs_policy_ops_t class_ops = {
    .name = "class",
    .description = "latency/realtime classes preempt; others share fairly",
    .create = generic_create,
    .destroy = generic_destroy,
    .schedule = class_schedule,
    .tick_interval = tick_quantum,
};

/* ------------------------------------------------------------------ */
/* adaptive — preemption-cost-aware fixed priority                      */
/* ------------------------------------------------------------------ */

/*
 * Answers OPEN_RESEARCH_QUESTIONS Q2 directly: XSched always honours a
 * suspend, even when the context switch costs more than simply letting the
 * command finish. This policy suppresses preemption when the measured
 * save+restore cost exceeds the incumbent's estimated remaining time — the
 * scheduler declines to preempt rather than losing throughput for nothing.
 */
static zs_status_t adaptive_schedule(zs_policy_t *pp,
                                     const zs_sched_snapshot_t *snap,
                                     zs_sched_decision_t *out, size_t cap,
                                     size_t *count)
{
    size_t i;
    uint64_t winner = 0;
    int best = -1;
    const zs_sched_entity_t *incumbent = NULL;

    (void)pp;
    for (i = 0; i < snap->count; i++) {
        const zs_sched_entity_t *e = &snap->entities[i];
        if (!runnable(e)) continue;
        if (snap->running_valid && e->queue_id == snap->running_id) {
            incumbent = e;
        }
        if ((int)e->priority > best) {
            best = (int)e->priority;
            winner = e->queue_id;
        }
    }

    /* Suppress a preemption that cannot pay for itself. */
    if (incumbent != NULL && winner != incumbent->queue_id) {
        uint64_t cost = incumbent->preempt_cost_ns;
        uint64_t remaining = incumbent->estimated_ns;
        if (cost != 0 && remaining != 0 && cost >= remaining) {
            winner = incumbent->queue_id;
        }
        if (!incumbent->preemptible) {
            winner = incumbent->queue_id;
        }
    }
    return zs_policy_emit_exclusive(snap, winner, out, cap, count);
}

static const zs_policy_ops_t adaptive_ops = {
    .name = "adaptive",
    .description = "fixed priority with cost-aware preemption suppression",
    .create = generic_create,
    .destroy = generic_destroy,
    .schedule = adaptive_schedule,
    .tick_interval = tick_quantum,
};

/* ------------------------------------------------------------------ */
/* Registration                                                        */
/* ------------------------------------------------------------------ */

void zs_policy_register_builtin(void)
{
    /* Idempotent: re-registration returns ZS_ERR_BUSY, which we ignore. */
    (void)zs_policy_register(&fifo_ops);
    (void)zs_policy_register(&rr_ops);
    (void)zs_policy_register(&fp_ops);
    (void)zs_policy_register(&aging_ops);
    (void)zs_policy_register(&wrr_ops);
    (void)zs_policy_register(&wfq_ops);
    (void)zs_policy_register(&srpt_ops);
    (void)zs_policy_register(&edf_ops);
    (void)zs_policy_register(&llf_ops);
    (void)zs_policy_register(&class_ops);
    (void)zs_policy_register(&adaptive_ops);
}
