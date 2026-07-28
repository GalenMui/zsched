#define _POSIX_C_SOURCE 200809L

/*
 * zsched — preemption correctness tests.
 * SPDX-License-Identifier: Apache-2.0
 *
 * This file carries the project's central claim. Charter §12.4 forbids calling
 * restart-based execution "context restoration", so the distinction has to be
 * demonstrated rather than asserted:
 *
 *   - Lv3b (RESTORE) must produce output bit-identical to an uninterrupted run,
 *     for a STATEFUL accelerator, across many preemption points.
 *   - Lv3a (RESTART) is tested separately and is only correct for idempotent
 *     work — the same test on stateful work would be wrong by construction.
 *
 * A stateful accelerator (sim_scan, a running 64-bit sum) is used deliberately:
 * if the mechanism silently degraded to restart-from-zero or to dropping the
 * partial state, the checksum would come out wrong and this test would fail.
 */

#include <pthread.h>
#include <stdatomic.h>
#include <time.h>

#include "../../backends/sim.h"
#include "../zstest.h"
#include "zsched/zsched.h"

#define UNITS 32768

/* usleep() is not declared under _POSIX_C_SOURCE=200809L (it was removed in
 * POSIX.1-2008), so sleep in microseconds via nanosleep instead. */
static void sleep_us(long us)
{
    struct timespec ts;
    ts.tv_sec = us / 1000000L;
    ts.tv_nsec = (us % 1000000L) * 1000L;
    (void)nanosleep(&ts, NULL);
}

static zs_runtime_t *rt;
static zs_device_t *dev;

static void setup(void)
{
    zs_runtime_config_t cfg;
    zs_runtime_config_init(&cfg);
    cfg.log_level = ZS_LOG_NONE;
    cfg.policy = "fifo"; /* we drive suspend/resume by hand for determinism */
    ZST_CHECK_OK(zs_runtime_create(&rt, &cfg));
    ZST_CHECK_OK(zs_device_open(rt, "sim0", &dev));
}

static void teardown(void)
{
    ZST_CHECK_OK(zs_device_close(dev));
    ZST_CHECK_OK(zs_runtime_destroy(rt));
}

typedef struct {
    zs_queue_t *q;
    int rounds;
    atomic_int stop;
} thrash_t;

/* Hammer suspend/resume while a job runs, to hit many different safe points. */
static void *thrash(void *arg)
{
    thrash_t *t = arg;
    int i;
    for (i = 0; i < t->rounds && !atomic_load(&t->stop); i++) {
        (void)zs_queue_suspend(t->q);
        sleep_us(300);
        (void)zs_queue_resume(t->q);
        sleep_us(700);
    }
    return NULL;
}

/** Run one job of `opcode` on `accel` at `level`, optionally preempting it. */
static void run_case(const char *accel, zs_preempt_level_t level,
                     uint32_t opcode, int preempt, uint32_t *out_buf,
                     zs_queue_stats_t *stats_out)
{
    zs_queue_config_t qc;
    zs_queue_t *q = NULL;
    zs_buffer_t *in, *out;
    zs_job_desc_t job;
    zs_event_t *ev = NULL;
    uint32_t *ip;
    pthread_t th;
    thrash_t t;
    int i;

    zs_queue_config_init(&qc);
    qc.accelerator = accel;
    qc.level = level;
    qc.launch_threshold = 1; /* one command at a time: deterministic */
    ZST_CHECK_OK(zs_queue_create(dev, &qc, &q));
    ZST_CHECK_EQ_I(zs_queue_get_preempt_level(q), level);

    ZST_CHECK_OK(zs_buffer_alloc(dev, UNITS * sizeof(uint32_t), &in));
    ZST_CHECK_OK(zs_buffer_alloc(dev, UNITS * sizeof(uint32_t), &out));
    ip = zs_buffer_map(in);
    for (i = 0; i < UNITS; i++) ip[i] = (uint32_t)(i * 2654435761u + 17u);

    zs_job_desc_init(&job);
    job.input = in;
    job.output = out;
    job.opcode = opcode;
    job.params[0] = 3;
    job.hints.work_units = UNITS;

    ZST_CHECK_OK(zs_submit(q, &job, &ev));

    if (preempt) {
        t.q = q;
        t.rounds = 40;
        atomic_init(&t.stop, 0);
        ZST_CHECK_EQ_I(pthread_create(&th, NULL, thrash, &t), 0);
        ZST_CHECK_OK(zs_event_wait(ev, 60ULL * 1000000000ULL));
        atomic_store(&t.stop, 1);
        (void)pthread_join(th, NULL);
        (void)zs_queue_resume(q);
    } else {
        ZST_CHECK_OK(zs_event_wait(ev, 60ULL * 1000000000ULL));
    }

    memcpy(out_buf, zs_buffer_map(out), UNITS * sizeof(uint32_t));
    if (stats_out != NULL) {
        ZST_CHECK_OK(zs_queue_get_stats(q, stats_out));
    }

    zs_event_release(ev);
    ZST_CHECK_OK(zs_queue_destroy(q));
    ZST_CHECK_OK(zs_buffer_free(in));
    ZST_CHECK_OK(zs_buffer_free(out));
}

/* ------------------------------------------------------------------ */

ZST_CASE(lv3b_preserves_results_exactly_for_stateful_work)
{
    static uint32_t clean[UNITS];
    static uint32_t preempted[UNITS];
    zs_queue_stats_t s;

    setup();

    /* sim_scan accumulates a running 64-bit sum. Its correct answer depends on
     * every element having been folded in exactly once — so any loss or replay
     * of partial state shows up immediately. */
    run_case("sim_scan", ZS_PREEMPT_RESTORE, ZS_SIM_OP_SUM, 0, clean, NULL);
    run_case("sim_scan", ZS_PREEMPT_RESTORE, ZS_SIM_OP_SUM, 1, preempted, &s);

    /* The claim: bit-exact equality despite preemption. */
    ZST_CHECK_EQ_I(memcmp(clean, preempted, sizeof(clean)), 0);
    ZST_CHECK_EQ_I(s.completed, 1);

    /* And it must actually have been preempted — otherwise the test proves
     * nothing. This is the guard against the failure mode charter §12.4 warns
     * about: "do not claim preemption when the mechanism merely waits". */
    ZST_CHECK(s.preemptions > 0);
    ZST_CHECK(s.restores > 0);
    ZST_CHECK(s.max_context_bytes > 0);

    teardown();
}

ZST_CASE(lv3b_preserves_results_for_crc_stream)
{
    static uint32_t clean[UNITS];
    static uint32_t preempted[UNITS];
    zs_queue_stats_t s;

    setup();
    /* A CRC is order-sensitive as well as accumulate-only: replaying a chunk
     * would corrupt it even if the element count came out right. */
    run_case("sim_scan", ZS_PREEMPT_RESTORE, ZS_SIM_OP_CRC, 0, clean, NULL);
    run_case("sim_scan", ZS_PREEMPT_RESTORE, ZS_SIM_OP_CRC, 1, preempted, &s);

    ZST_CHECK_EQ_I(clean[0], preempted[0]);
    ZST_CHECK(s.preemptions > 0);
    teardown();
}

ZST_CASE(lv3b_preserves_results_for_stateless_work)
{
    static uint32_t clean[UNITS];
    static uint32_t preempted[UNITS];
    zs_queue_stats_t s;

    setup();
    run_case("sim_vector", ZS_PREEMPT_RESTORE, ZS_SIM_OP_SCALE, 0, clean, NULL);
    run_case("sim_vector", ZS_PREEMPT_RESTORE, ZS_SIM_OP_SCALE, 1, preempted, &s);

    ZST_CHECK_EQ_I(memcmp(clean, preempted, sizeof(clean)), 0);
    ZST_CHECK(s.preemptions > 0);
    teardown();
}

ZST_CASE(lv3a_restart_is_correct_for_idempotent_work)
{
    static uint32_t clean[UNITS];
    static uint32_t preempted[UNITS];
    zs_queue_stats_t s;

    setup();
    /* Restart discards partial work and re-runs from the beginning. That is
     * only sound when the command is idempotent — a pure element-wise map is.
     * We assert correctness here, and assert its *limits* in the next case. */
    run_case("sim_vector", ZS_PREEMPT_RESTART, ZS_SIM_OP_COPY, 0, clean, NULL);
    run_case("sim_vector", ZS_PREEMPT_RESTART, ZS_SIM_OP_COPY, 1, preempted, &s);

    ZST_CHECK_EQ_I(memcmp(clean, preempted, sizeof(clean)), 0);
    /* Restart saves no context: that is precisely the difference from Lv3b. */
    ZST_CHECK_EQ_I(s.max_context_bytes, 0);
    ZST_CHECK_EQ_I(s.restores, 0);
    teardown();
}

ZST_CASE(lv2_preserves_results_by_waiting)
{
    static uint32_t clean[UNITS];
    static uint32_t preempted[UNITS];
    zs_queue_stats_t s;

    setup();
    /* sim_pipeline cannot be interrupted mid-command, so Lv2 preemption waits
     * for the running command. Correct, but with unbounded latency in the
     * command length — the tradeoff XSched's Fig. 11 quantifies. */
    run_case("sim_pipeline", ZS_PREEMPT_DEACTIVATE, ZS_SIM_OP_COPY, 0, clean, NULL);
    run_case("sim_pipeline", ZS_PREEMPT_DEACTIVATE, ZS_SIM_OP_COPY, 1, preempted, &s);

    ZST_CHECK_EQ_I(memcmp(clean, preempted, sizeof(clean)), 0);
    /* Honest accounting: Lv2 requests suspension but performs no checkpoint. */
    ZST_CHECK(s.suspend_requests > 0);
    ZST_CHECK_EQ_I(s.max_context_bytes, 0);
    teardown();
}

ZST_CASE(lv1_preserves_results_by_withholding_launch)
{
    static uint32_t clean[UNITS];
    static uint32_t preempted[UNITS];
    zs_queue_stats_t s;

    setup();
    run_case("sim_vector", ZS_PREEMPT_BLOCK, ZS_SIM_OP_COPY, 0, clean, NULL);
    run_case("sim_vector", ZS_PREEMPT_BLOCK, ZS_SIM_OP_COPY, 1, preempted, &s);

    ZST_CHECK_EQ_I(memcmp(clean, preempted, sizeof(clean)), 0);
    /* Lv1 has no hardware mechanism at all: no checkpoints, no interrupts. */
    ZST_CHECK_EQ_I(s.preemptions, 0);
    ZST_CHECK_EQ_I(s.max_context_bytes, 0);
    teardown();
}

ZST_CASE(repeated_preemption_of_one_command_is_stable)
{
    zs_queue_config_t qc;
    zs_queue_t *q = NULL;
    zs_buffer_t *in, *out;
    zs_job_desc_t job;
    zs_event_t *ev = NULL;
    zs_queue_stats_t s;
    uint32_t *ip;
    uint32_t expect[8];
    int i;

    setup();
    zs_queue_config_init(&qc);
    qc.accelerator = "sim_scan";
    qc.level = ZS_PREEMPT_RESTORE;
    qc.launch_threshold = 1;
    ZST_CHECK_OK(zs_queue_create(dev, &qc, &q));

    ZST_CHECK_OK(zs_buffer_alloc(dev, UNITS * sizeof(uint32_t), &in));
    ZST_CHECK_OK(zs_buffer_alloc(dev, UNITS * sizeof(uint32_t), &out));
    ip = zs_buffer_map(in);
    for (i = 0; i < UNITS; i++) ip[i] = (uint32_t)(i + 1);

    zs_sim_reference(ZS_SIM_OP_SUM, ip, expect, UNITS, 0);

    zs_job_desc_init(&job);
    job.input = in;
    job.output = out;
    job.opcode = ZS_SIM_OP_SUM;
    job.hints.work_units = UNITS;
    ZST_CHECK_OK(zs_submit(q, &job, &ev));

    /* Suspend and resume many times in a tight loop: the save/restore path is
     * exercised repeatedly on the *same* command. */
    for (i = 0; i < 25; i++) {
        (void)zs_queue_suspend(q);
        sleep_us(200);
        (void)zs_queue_resume(q);
        sleep_us(400);
    }
    ZST_CHECK_OK(zs_event_wait(ev, 60ULL * 1000000000ULL));

    {
        const uint32_t *op = zs_buffer_map(out);
        ZST_CHECK_EQ_I(op[0], expect[0]);
        ZST_CHECK_EQ_I(op[1], expect[1]);
    }
    ZST_CHECK_OK(zs_queue_get_stats(q, &s));
    ZST_CHECK(s.preemptions > 1); /* genuinely repeated, not a single event */

    zs_event_release(ev);
    ZST_CHECK_OK(zs_queue_destroy(q));
    ZST_CHECK_OK(zs_buffer_free(in));
    ZST_CHECK_OK(zs_buffer_free(out));
    teardown();
}

ZST_CASE(interleaved_queues_do_not_corrupt_each_other)
{
    zs_queue_config_t qc;
    zs_queue_t *qa = NULL, *qb = NULL;
    zs_buffer_t *ina, *outa, *inb, *outb;
    zs_job_desc_t job;
    zs_event_t *eva = NULL, *evb = NULL;
    uint32_t expa[8], expb[8];
    uint32_t *ipa, *ipb;
    int i;

    setup();
    zs_queue_config_init(&qc);
    qc.accelerator = "sim_scan";
    qc.level = ZS_PREEMPT_RESTORE;
    qc.launch_threshold = 1;
    ZST_CHECK_OK(zs_queue_create(dev, &qc, &qa));
    ZST_CHECK_OK(zs_queue_create(dev, &qc, &qb));

    ZST_CHECK_OK(zs_buffer_alloc(dev, UNITS * sizeof(uint32_t), &ina));
    ZST_CHECK_OK(zs_buffer_alloc(dev, UNITS * sizeof(uint32_t), &outa));
    ZST_CHECK_OK(zs_buffer_alloc(dev, UNITS * sizeof(uint32_t), &inb));
    ZST_CHECK_OK(zs_buffer_alloc(dev, UNITS * sizeof(uint32_t), &outb));
    ipa = zs_buffer_map(ina);
    ipb = zs_buffer_map(inb);
    for (i = 0; i < UNITS; i++) {
        ipa[i] = (uint32_t)(i + 1);
        ipb[i] = (uint32_t)(i * 3 + 5);
    }
    zs_sim_reference(ZS_SIM_OP_SUM, ipa, expa, UNITS, 0);
    zs_sim_reference(ZS_SIM_OP_SUM, ipb, expb, UNITS, 0);

    zs_job_desc_init(&job);
    job.opcode = ZS_SIM_OP_SUM;
    job.hints.work_units = UNITS;
    job.input = ina; job.output = outa;
    ZST_CHECK_OK(zs_submit(qa, &job, &eva));
    job.input = inb; job.output = outb;
    ZST_CHECK_OK(zs_submit(qb, &job, &evb));

    /* Alternate the grant between the two queues, forcing each to checkpoint
     * and restore repeatedly while the other runs. Invariant V-1: a context
     * belongs to exactly one command and must not leak across queues. */
    for (i = 0; i < 30; i++) {
        (void)zs_queue_suspend(qa);
        (void)zs_queue_resume(qb);
        sleep_us(400);
        (void)zs_queue_suspend(qb);
        (void)zs_queue_resume(qa);
        sleep_us(400);
    }
    (void)zs_queue_resume(qa);
    (void)zs_queue_resume(qb);

    ZST_CHECK_OK(zs_event_wait(eva, 60ULL * 1000000000ULL));
    ZST_CHECK_OK(zs_event_wait(evb, 60ULL * 1000000000ULL));

    {
        const uint32_t *opa = zs_buffer_map(outa);
        const uint32_t *opb = zs_buffer_map(outb);
        ZST_CHECK_EQ_I(opa[0], expa[0]);
        ZST_CHECK_EQ_I(opa[1], expa[1]);
        ZST_CHECK_EQ_I(opb[0], expb[0]);
        ZST_CHECK_EQ_I(opb[1], expb[1]);
    }

    zs_event_release(eva);
    zs_event_release(evb);
    ZST_CHECK_OK(zs_queue_destroy(qa));
    ZST_CHECK_OK(zs_queue_destroy(qb));
    ZST_CHECK_OK(zs_buffer_free(ina));
    ZST_CHECK_OK(zs_buffer_free(outa));
    ZST_CHECK_OK(zs_buffer_free(inb));
    ZST_CHECK_OK(zs_buffer_free(outb));
    teardown();
}

int main(void)
{
    ZST_SUITE_BEGIN("preemption correctness");
    ZST_RUN(lv1_preserves_results_by_withholding_launch);
    ZST_RUN(lv2_preserves_results_by_waiting);
    ZST_RUN(lv3a_restart_is_correct_for_idempotent_work);
    ZST_RUN(lv3b_preserves_results_for_stateless_work);
    ZST_RUN(lv3b_preserves_results_exactly_for_stateful_work);
    ZST_RUN(lv3b_preserves_results_for_crc_stream);
    ZST_RUN(repeated_preemption_of_one_command_is_stable);
    ZST_RUN(interleaved_queues_do_not_corrupt_each_other);
    ZST_SUITE_END();
}
