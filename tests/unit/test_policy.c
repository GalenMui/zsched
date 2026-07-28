/*
 * zsched — policy tests.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Policies are pure functions of a snapshot, so they can be tested exactly and
 * deterministically with no runtime, no threads and no hardware. This is the
 * property that keeps the scheduling half of the project moving while the
 * board is unreachable (ENVIRONMENT_EVIDENCE E-4).
 */

#include "../zstest.h"
#include "zsched/policy.h"

#define MAXQ 8

static zs_sched_entity_t g_ents[MAXQ];
static zs_sched_decision_t g_dec[MAXQ];

static void ent(size_t i, uint64_t id, zs_priority_t prio, uint32_t pending,
                uint64_t deadline, uint64_t est)
{
    memset(&g_ents[i], 0, sizeof(g_ents[i]));
    g_ents[i].queue_id = id;
    g_ents[i].state = pending > 0 ? ZS_QUEUE_READY : ZS_QUEUE_IDLE;
    g_ents[i].priority = prio;
    g_ents[i].weight = 0; /* unspecified: derived from priority */
    g_ents[i].pending = pending;
    g_ents[i].deadline_ns = deadline;
    g_ents[i].estimated_ns = est;
    g_ents[i].preemptible = 1;
}

static zs_sched_snapshot_t snap_of(size_t n, uint64_t now)
{
    zs_sched_snapshot_t s;
    memset(&s, 0, sizeof(s));
    s.entities = g_ents;
    s.count = n;
    s.now_ns = now;
    s.tick_ns = 1000000;
    return s;
}

/** Which queue did the policy grant? 0 if none. */
static uint64_t winner_of(const zs_sched_decision_t *d, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (d[i].action == ZS_ACTION_RESUME) return d[i].queue_id;
    }
    return 0;
}

static uint64_t run_policy(const char *name, size_t n, uint64_t now,
                           size_t *ndec)
{
    const zs_policy_ops_t *ops = zs_policy_find(name);
    zs_policy_t *p = NULL;
    zs_sched_snapshot_t s = snap_of(n, now);
    uint64_t w;

    if (ops == NULL) return UINT64_MAX;
    if (ops->create(&p, NULL) != ZS_OK) return UINT64_MAX;
    if (ops->schedule(p, &s, g_dec, MAXQ, ndec) != ZS_OK) {
        ops->destroy(p);
        return UINT64_MAX;
    }
    w = winner_of(g_dec, *ndec);
    ops->destroy(p);
    return w;
}

ZST_CASE(all_builtin_policies_are_registered)
{
    static const char *expect[] = { "fifo", "rr", "fp", "aging", "wrr", "wfq",
                                    "srpt", "edf", "llf", "class", "adaptive" };
    size_t i;

    zs_policy_register_builtin();
    for (i = 0; i < sizeof(expect) / sizeof(expect[0]); i++) {
        const zs_policy_ops_t *ops = zs_policy_find(expect[i]);
        ZST_CHECK(ops != NULL);
        if (ops != NULL) {
            ZST_CHECK(ops->description != NULL);
            ZST_CHECK(ops->schedule != NULL);
        }
    }
    ZST_CHECK(zs_policy_find("no_such_policy") == NULL);
    ZST_CHECK(zs_policy_count() >= 11);
}

ZST_CASE(fifo_grants_everyone)
{
    size_t n = 0;
    size_t resumed = 0;
    size_t i;

    ent(0, 1, ZS_PRIORITY_LOW, 3, 0, 0);
    ent(1, 2, ZS_PRIORITY_HIGH, 3, 0, 0);
    (void)run_policy("fifo", 2, 1000, &n);
    for (i = 0; i < n; i++) {
        if (g_dec[i].action == ZS_ACTION_RESUME) resumed++;
    }
    /* fifo is the unscheduled baseline: it never suspends anyone. */
    ZST_CHECK_EQ_I(resumed, 2);
}

ZST_CASE(fp_picks_highest_priority)
{
    size_t n = 0;
    ent(0, 1, ZS_PRIORITY_LOW, 5, 0, 0);
    ent(1, 2, ZS_PRIORITY_REALTIME, 1, 0, 0);
    ent(2, 3, ZS_PRIORITY_NORMAL, 5, 0, 0);
    ZST_CHECK_EQ_I(run_policy("fp", 3, 1000, &n), 2);
    /* And it suspends the others — that is what makes it preemptive. */
    ZST_CHECK_EQ_I(n, 3);
}

ZST_CASE(fp_ignores_idle_queues)
{
    size_t n = 0;
    ent(0, 1, ZS_PRIORITY_NORMAL, 2, 0, 0);
    ent(1, 2, ZS_PRIORITY_REALTIME, 0, 0, 0); /* idle: no pending work */
    ZST_CHECK_EQ_I(run_policy("fp", 2, 1000, &n), 1);
}

ZST_CASE(aging_defeats_starvation)
{
    size_t n = 0;
    uint64_t now = 10ULL * 1000ULL * 1000ULL * 1000ULL; /* 10 s */

    /* A low-priority queue that has waited a long time must eventually beat a
     * fresh high-priority one. Invariant V-7. */
    ent(0, 1, ZS_PRIORITY_IDLE, 5, 0, 0);
    g_ents[0].enqueue_ns = 0; /* waiting the full 10 s */
    ent(1, 2, ZS_PRIORITY_HIGH, 5, 0, 0);
    g_ents[1].enqueue_ns = now; /* just arrived */
    ZST_CHECK_EQ_I(run_policy("aging", 2, now, &n), 1);

    /* But with equal (zero) waiting time, priority still decides. */
    g_ents[0].enqueue_ns = now;
    ZST_CHECK_EQ_I(run_policy("aging", 2, now, &n), 2);
}

ZST_CASE(edf_picks_earliest_deadline)
{
    size_t n = 0;
    ent(0, 1, ZS_PRIORITY_HIGH, 2, 5000, 100);
    ent(1, 2, ZS_PRIORITY_LOW, 2, 2000, 100);  /* earlier deadline */
    ent(2, 3, ZS_PRIORITY_HIGH, 2, 0, 100);    /* no deadline */
    /* Deadline beats priority under EDF — the point of the policy. */
    ZST_CHECK_EQ_I(run_policy("edf", 3, 1000, &n), 2);
}

ZST_CASE(llf_picks_least_laxity)
{
    size_t n = 0;
    /* q1: slack 9000, needs 2*100=200  -> laxity 8800
     * q2: slack 3000, needs 2*1000=2000 -> laxity 1000  (tighter) */
    ent(0, 1, ZS_PRIORITY_NORMAL, 2, 10000, 100);
    ent(1, 2, ZS_PRIORITY_NORMAL, 2, 4000, 1000);
    ZST_CHECK_EQ_I(run_policy("llf", 2, 1000, &n), 2);
}

ZST_CASE(laxity_helper_handles_edges)
{
    zs_sched_entity_t e;
    memset(&e, 0, sizeof(e));

    /* No deadline => infinite laxity. */
    ZST_CHECK(zs_policy_laxity_ns(&e, 1000) == INT64_MAX);

    /* Already past the deadline => deeply negative, never overflowing. */
    e.deadline_ns = 500;
    ZST_CHECK(zs_policy_laxity_ns(&e, 1000) < 0);

    /* Absurd estimate must not wrap the multiply. */
    e.deadline_ns = UINT64_MAX;
    e.pending = 1000;
    e.estimated_ns = UINT64_MAX / 2;
    ZST_CHECK(zs_policy_remaining_ns(&e) == UINT64_MAX);
}

ZST_CASE(srpt_prefers_shortest_and_distrusts_silence)
{
    size_t n = 0;
    ent(0, 1, ZS_PRIORITY_NORMAL, 10, 0, 1000); /* 10 000 ns remaining */
    ent(1, 2, ZS_PRIORITY_NORMAL, 2, 0, 100);   /*    200 ns remaining */
    ZST_CHECK_EQ_I(run_policy("srpt", 2, 1000, &n), 2);

    /* A queue that declares no estimate must not win by default: otherwise
     * withholding the hint would be a way to jump the line (Q7). */
    ent(0, 1, ZS_PRIORITY_NORMAL, 10, 0, 0);
    ent(1, 2, ZS_PRIORITY_NORMAL, 10, 0, 1000);
    ZST_CHECK_EQ_I(run_policy("srpt", 2, 1000, &n), 2);
}

ZST_CASE(wfq_equalises_weighted_service)
{
    size_t n = 0;
    ent(0, 1, ZS_PRIORITY_NORMAL, 5, 0, 0);
    ent(1, 2, ZS_PRIORITY_NORMAL, 5, 0, 0);
    g_ents[0].service_ns = 1000;
    g_ents[1].service_ns = 200;
    /* Least accumulated service wins. */
    ZST_CHECK_EQ_I(run_policy("wfq", 2, 1000, &n), 2);

    /* Doubling a queue's weight halves its virtual time, so it wins despite
     * having had more wall-clock service. */
    g_ents[0].weight = 8;
    g_ents[0].service_ns = 1000; /* vt = 125 */
    g_ents[1].weight = 1;
    g_ents[1].service_ns = 200;  /* vt = 200 */
    ZST_CHECK_EQ_I(run_policy("wfq", 2, 1000, &n), 1);
}

ZST_CASE(wrr_converges_to_weight_ratio)
{
    const zs_policy_ops_t *ops = zs_policy_find("wrr");
    zs_policy_t *p = NULL;
    int counts[3] = { 0, 0, 0 };
    int i;

    ZST_CHECK(ops != NULL);
    if (ops == NULL) return;
    ZST_CHECK_OK(ops->create(&p, NULL));

    ent(0, 1, ZS_PRIORITY_NORMAL, 100, 0, 0);
    ent(1, 2, ZS_PRIORITY_NORMAL, 100, 0, 0);
    g_ents[0].weight = 3;
    g_ents[1].weight = 1;

    for (i = 0; i < 400; i++) {
        zs_sched_snapshot_t s = snap_of(2, (uint64_t)i * 1000);
        size_t n = 0;
        uint64_t w;
        ZST_CHECK_OK(ops->schedule(p, &s, g_dec, MAXQ, &n));
        w = winner_of(g_dec, n);
        if (w >= 1 && w <= 2) counts[w]++;
    }
    ops->destroy(p);

    /* 3:1 weighting over 400 rounds => ~300 / ~100. Allow 5% slack. */
    ZST_CHECK(counts[1] > 280 && counts[1] < 320);
    ZST_CHECK(counts[2] > 80 && counts[2] < 120);
}

ZST_CASE(rr_holds_the_quantum_then_rotates)
{
    const zs_policy_ops_t *ops = zs_policy_find("rr");
    zs_policy_t *p = NULL;
    size_t n = 0;
    uint64_t first;
    zs_sched_snapshot_t s;

    ZST_CHECK(ops != NULL);
    if (ops == NULL) return;
    ZST_CHECK_OK(ops->create(&p, NULL));

    ent(0, 1, ZS_PRIORITY_NORMAL, 5, 0, 0);
    ent(1, 2, ZS_PRIORITY_NORMAL, 5, 0, 0);

    s = snap_of(2, 0);
    ZST_CHECK_OK(ops->schedule(p, &s, g_dec, MAXQ, &n));
    first = winner_of(g_dec, n);

    /* Well inside the 2 ms quantum: the incumbent must be kept. */
    s = snap_of(2, 100000);
    ZST_CHECK_OK(ops->schedule(p, &s, g_dec, MAXQ, &n));
    ZST_CHECK_EQ_I(winner_of(g_dec, n), first);

    /* Past the quantum: it must rotate. */
    s = snap_of(2, 5000000);
    ZST_CHECK_OK(ops->schedule(p, &s, g_dec, MAXQ, &n));
    ZST_CHECK(winner_of(g_dec, n) != first);

    ops->destroy(p);
}

ZST_CASE(class_policy_prioritises_latency_class)
{
    size_t n = 0;
    ent(0, 1, ZS_PRIORITY_REALTIME, 5, 0, 0);
    g_ents[0].sched_class = ZS_CLASS_THROUGHPUT;
    ent(1, 2, ZS_PRIORITY_IDLE, 5, 0, 0);
    g_ents[1].sched_class = ZS_CLASS_LATENCY;
    /* Class beats priority: a latency-class queue wins even at IDLE priority. */
    ZST_CHECK_EQ_I(run_policy("class", 2, 1000, &n), 2);
}

ZST_CASE(adaptive_suppresses_unprofitable_preemption)
{
    const zs_policy_ops_t *ops = zs_policy_find("adaptive");
    zs_policy_t *p = NULL;
    zs_sched_snapshot_t s;
    size_t n = 0;

    ZST_CHECK(ops != NULL);
    if (ops == NULL) return;
    ZST_CHECK_OK(ops->create(&p, NULL));

    /* q1 is running with 1 us left; q2 is higher priority. Preempting costs
     * 50 us, far more than letting q1 finish, so the policy should decline.
     * XSched has no equivalent mechanism (OPEN_RESEARCH_QUESTIONS Q2). */
    ent(0, 1, ZS_PRIORITY_LOW, 1, 0, 1000);
    g_ents[0].state = ZS_QUEUE_RUNNING;
    g_ents[0].preempt_cost_ns = 50000;
    ent(1, 2, ZS_PRIORITY_REALTIME, 5, 0, 1000);

    s = snap_of(2, 1000);
    s.running_id = 1;
    s.running_valid = 1;
    ZST_CHECK_OK(ops->schedule(p, &s, g_dec, MAXQ, &n));
    ZST_CHECK_EQ_I(winner_of(g_dec, n), 1);

    /* When preemption is cheap relative to the remaining work, it proceeds. */
    g_ents[0].preempt_cost_ns = 10;
    g_ents[0].estimated_ns = 1000000;
    ZST_CHECK_OK(ops->schedule(p, &s, g_dec, MAXQ, &n));
    ZST_CHECK_EQ_I(winner_of(g_dec, n), 2);

    /* A queue marked non-preemptible is never preempted. */
    g_ents[0].preemptible = 0;
    ZST_CHECK_OK(ops->schedule(p, &s, g_dec, MAXQ, &n));
    ZST_CHECK_EQ_I(winner_of(g_dec, n), 1);

    ops->destroy(p);
}

ZST_CASE(edf_admission_rejects_overload)
{
    const zs_policy_ops_t *ops = zs_policy_find("edf");
    zs_policy_t *p = NULL;
    zs_sched_snapshot_t s;
    zs_sched_entity_t cand;

    ZST_CHECK(ops != NULL);
    if (ops == NULL || ops->admit == NULL) return;
    ZST_CHECK_OK(ops->create(&p, NULL));

    /* Existing load: 60% utilisation. */
    ent(0, 1, ZS_PRIORITY_NORMAL, 1, 1000, 600);
    g_ents[0].period_ns = 1000;
    g_ents[0].estimated_ns = 600;
    s = snap_of(1, 0);

    memset(&cand, 0, sizeof(cand));
    cand.deadline_ns = 1000;
    cand.period_ns = 1000;
    cand.estimated_ns = 300; /* +30% => 90%, feasible */
    ZST_CHECK_EQ_I(ops->admit(p, &s, &cand), ZS_OK);

    cand.estimated_ns = 700; /* +70% => 130%, infeasible */
    ZST_CHECK_EQ_I(ops->admit(p, &s, &cand), ZS_ERR_INFEASIBLE);

    ops->destroy(p);
}

ZST_CASE(policies_handle_empty_and_all_idle_snapshots)
{
    size_t i;
    for (i = 0; i < zs_policy_count(); i++) {
        const zs_policy_ops_t *ops = zs_policy_at(i);
        zs_policy_t *p = NULL;
        zs_sched_snapshot_t s;
        size_t n = 12345;

        if (ops == NULL) continue;
        ZST_CHECK_OK(ops->create(&p, NULL));

        s = snap_of(0, 1000);
        ZST_CHECK_OK(ops->schedule(p, &s, g_dec, MAXQ, &n));
        ZST_CHECK_EQ_I(n, 0);

        ent(0, 1, ZS_PRIORITY_NORMAL, 0, 0, 0); /* idle */
        s = snap_of(1, 1000);
        n = 12345;
        ZST_CHECK_OK(ops->schedule(p, &s, g_dec, MAXQ, &n));
        ZST_CHECK_EQ_I(n, 0);

        ops->destroy(p);
    }
}

ZST_CASE(policies_report_overflow_rather_than_scribbling)
{
    const zs_policy_ops_t *ops = zs_policy_find("fp");
    zs_policy_t *p = NULL;
    zs_sched_snapshot_t s;
    size_t n = 0;
    size_t i;

    ZST_CHECK(ops != NULL);
    if (ops == NULL) return;
    ZST_CHECK_OK(ops->create(&p, NULL));

    for (i = 0; i < 4; i++) {
        ent(i, i + 1, ZS_PRIORITY_NORMAL, 2, 0, 0);
    }
    s = snap_of(4, 1000);
    /* Only two slots offered for four queues. */
    ZST_CHECK_EQ_I(ops->schedule(p, &s, g_dec, 2, &n), ZS_ERR_OVERFLOW);
    ZST_CHECK_EQ_I(n, 2);
    ops->destroy(p);
}

ZST_CASE(effective_weight_derives_from_priority)
{
    zs_sched_entity_t e;
    memset(&e, 0, sizeof(e));
    e.weight = 0;

    e.priority = ZS_PRIORITY_IDLE;
    ZST_CHECK_EQ_I(zs_policy_effective_weight(&e), 1);
    e.priority = ZS_PRIORITY_REALTIME;
    ZST_CHECK_EQ_I(zs_policy_effective_weight(&e), 16);

    /* An explicit weight overrides the priority-derived default. */
    e.weight = 5;
    ZST_CHECK_EQ_I(zs_policy_effective_weight(&e), 5);
    /* Including weight == 1, which must not be mistaken for "unspecified":
     * that ambiguity silently broke wfq and wrr until the tests caught it. */
    e.weight = 1;
    ZST_CHECK_EQ_I(zs_policy_effective_weight(&e), 1);
}

int main(void)
{
    zs_policy_register_builtin();

    ZST_SUITE_BEGIN("scheduling policies");
    ZST_RUN(all_builtin_policies_are_registered);
    ZST_RUN(fifo_grants_everyone);
    ZST_RUN(fp_picks_highest_priority);
    ZST_RUN(fp_ignores_idle_queues);
    ZST_RUN(aging_defeats_starvation);
    ZST_RUN(edf_picks_earliest_deadline);
    ZST_RUN(llf_picks_least_laxity);
    ZST_RUN(laxity_helper_handles_edges);
    ZST_RUN(srpt_prefers_shortest_and_distrusts_silence);
    ZST_RUN(wfq_equalises_weighted_service);
    ZST_RUN(wrr_converges_to_weight_ratio);
    ZST_RUN(rr_holds_the_quantum_then_rotates);
    ZST_RUN(class_policy_prioritises_latency_class);
    ZST_RUN(adaptive_suppresses_unprofitable_preemption);
    ZST_RUN(edf_admission_rejects_overload);
    ZST_RUN(policies_handle_empty_and_all_idle_snapshots);
    ZST_RUN(policies_report_overflow_rather_than_scribbling);
    ZST_RUN(effective_weight_derives_from_priority);
    ZST_SUITE_END();
}
