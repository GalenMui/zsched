/*
 * zsched — end-to-end runtime tests against the simulated backend.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "../../backends/sim.h"
#include "../zstest.h"
#include "zsched/zsched.h"

#define UNITS 4096

static zs_runtime_t *rt;
static zs_device_t *dev;

static zs_status_t setup(const char *policy)
{
    zs_runtime_config_t cfg;
    zs_status_t rc;

    zs_runtime_config_init(&cfg);
    cfg.log_level = ZS_LOG_NONE;
    cfg.policy = policy;
    rc = zs_runtime_create(&rt, &cfg);
    if (rc != ZS_OK) return rc;
    return zs_device_open(rt, "sim0", &dev);
}

static void teardown(void)
{
    ZST_CHECK_OK(zs_device_close(dev));
    ZST_CHECK_OK(zs_runtime_destroy(rt));
    rt = NULL;
    dev = NULL;
}

static zs_queue_t *make_queue(const char *accel, zs_priority_t prio)
{
    zs_queue_config_t qc;
    zs_queue_t *q = NULL;

    zs_queue_config_init(&qc);
    qc.accelerator = accel;
    qc.hints.priority = prio;
    ZST_CHECK_OK(zs_queue_create(dev, &qc, &q));
    return q;
}

ZST_CASE(device_and_accelerator_discovery)
{
    zs_device_info_t di;
    zs_accel_info_t ai[8];
    size_t n = 0;

    ZST_CHECK_OK(setup("fifo"));
    ZST_CHECK_OK(zs_device_get_info(dev, &di));
    ZST_CHECK_EQ_STR(di.backend, "sim");
    ZST_CHECK(di.clock_hz > 0);

    ZST_CHECK_OK(zs_device_list_accels(dev, ai, 8, &n));
    ZST_CHECK_EQ_I(n, 3);

    /* Capability reporting is per-accelerator, as in XSched's
     * GetMaxSupportedLevel(): the three classes genuinely differ. */
    ZST_CHECK_OK(zs_device_get_accel(dev, "sim_vector", &ai[0]));
    ZST_CHECK_EQ_I(ai[0].max_level, ZS_PREEMPT_RESTORE);
    ZST_CHECK(ai[0].context_bytes > 0);

    ZST_CHECK_OK(zs_device_get_accel(dev, "sim_pipeline", &ai[0]));
    ZST_CHECK_EQ_I(ai[0].max_level, ZS_PREEMPT_DEACTIVATE);
    ZST_CHECK_EQ_I(ai[0].context_bytes, 0); /* honestly reports no checkpoint */

    ZST_CHECK_EQ_I(zs_device_get_accel(dev, "nope", &ai[0]), ZS_ERR_NOT_FOUND);
    teardown();
}

ZST_CASE(unknown_device_is_rejected)
{
    zs_runtime_config_t cfg;
    zs_runtime_t *r = NULL;
    zs_device_t *d = NULL;

    zs_runtime_config_init(&cfg);
    cfg.log_level = ZS_LOG_NONE;
    ZST_CHECK_OK(zs_runtime_create(&r, &cfg));
    ZST_CHECK_EQ_I(zs_device_open(r, "does_not_exist", &d), ZS_ERR_NOT_FOUND);
    ZST_CHECK_OK(zs_runtime_destroy(r));
}

ZST_CASE(single_job_produces_correct_output)
{
    zs_queue_t *q;
    zs_buffer_t *in, *out;
    zs_event_t *ev = NULL;
    zs_job_desc_t job;
    uint32_t *ip, *op;
    uint32_t expect[UNITS];
    int i;
    int mismatches = 0;

    ZST_CHECK_OK(setup("fifo"));
    q = make_queue("sim_vector", ZS_PRIORITY_NORMAL);

    ZST_CHECK_OK(zs_buffer_alloc(dev, UNITS * sizeof(uint32_t), &in));
    ZST_CHECK_OK(zs_buffer_alloc(dev, UNITS * sizeof(uint32_t), &out));
    ip = zs_buffer_map(in);
    op = zs_buffer_map(out);
    for (i = 0; i < UNITS; i++) ip[i] = (uint32_t)(i * 7 + 1);

    zs_sim_reference(ZS_SIM_OP_COPY, ip, expect, UNITS, 42);

    zs_job_desc_init(&job);
    job.input = in;
    job.output = out;
    job.opcode = ZS_SIM_OP_COPY;
    job.params[0] = 42;
    job.hints.work_units = UNITS;

    ZST_CHECK_OK(zs_submit(q, &job, &ev));
    ZST_CHECK_OK(zs_event_wait(ev, 10ULL * 1000000000ULL));

    for (i = 0; i < UNITS; i++) {
        if (op[i] != expect[i]) mismatches++;
    }
    ZST_CHECK_EQ_I(mismatches, 0);

    zs_event_release(ev);
    ZST_CHECK_OK(zs_queue_destroy(q));
    ZST_CHECK_OK(zs_buffer_free(in));
    ZST_CHECK_OK(zs_buffer_free(out));
    teardown();
}

ZST_CASE(stats_are_populated_and_balanced)
{
    zs_queue_t *q;
    zs_buffer_t *in, *out;
    zs_queue_stats_t qs;
    zs_cmd_stats_t cs;
    zs_event_t *ev = NULL;
    zs_job_desc_t job;
    int i;

    ZST_CHECK_OK(setup("fifo"));
    q = make_queue("sim_vector", ZS_PRIORITY_NORMAL);
    ZST_CHECK_OK(zs_buffer_alloc(dev, 1024 * sizeof(uint32_t), &in));
    ZST_CHECK_OK(zs_buffer_alloc(dev, 1024 * sizeof(uint32_t), &out));

    zs_job_desc_init(&job);
    job.input = in;
    job.output = out;
    job.opcode = ZS_SIM_OP_COPY;
    job.hints.work_units = 1024;

    for (i = 0; i < 8; i++) {
        ZST_CHECK_OK(zs_submit(q, &job, i == 7 ? &ev : NULL));
    }
    ZST_CHECK_OK(zs_queue_wait_idle(q, 20ULL * 1000000000ULL));
    ZST_CHECK_OK(zs_event_wait(ev, 5ULL * 1000000000ULL));

    ZST_CHECK_OK(zs_queue_get_stats(q, &qs));
    ZST_CHECK_EQ_I(qs.submitted, 8);
    /* Invariant V-3: everything accepted reaches a terminal state. */
    ZST_CHECK_EQ_I(qs.completed + qs.cancelled + qs.failed + qs.timedout, 8);
    ZST_CHECK_EQ_I(qs.pending, 0);
    ZST_CHECK_EQ_I(qs.inflight, 0);
    ZST_CHECK(qs.total_exec_ns > 0);

    ZST_CHECK_OK(zs_event_get_stats(ev, &cs));
    ZST_CHECK_EQ_I(cs.final_state, ZS_CMD_COMPLETED);
    ZST_CHECK(cs.submit_ns > 0);
    ZST_CHECK(cs.complete_ns >= cs.submit_ns);
    ZST_CHECK(cs.launch_ns >= cs.submit_ns);

    zs_event_release(ev);
    ZST_CHECK_OK(zs_queue_destroy(q));
    ZST_CHECK_OK(zs_buffer_free(in));
    ZST_CHECK_OK(zs_buffer_free(out));
    teardown();
}

ZST_CASE(bounded_queue_applies_backpressure)
{
    zs_queue_config_t qc;
    zs_queue_t *q = NULL;
    zs_buffer_t *in, *out;
    zs_job_desc_t job;
    int i;
    int busy = 0;

    ZST_CHECK_OK(setup("fifo"));
    zs_queue_config_init(&qc);
    qc.accelerator = "sim_vector";
    qc.capacity = 4; /* tiny, so we can exhaust it deterministically */
    ZST_CHECK_OK(zs_queue_create(dev, &qc, &q));

    /* Suspend so nothing drains, then over-submit. */
    ZST_CHECK_OK(zs_queue_suspend(q));

    ZST_CHECK_OK(zs_buffer_alloc(dev, 4096 * sizeof(uint32_t), &in));
    ZST_CHECK_OK(zs_buffer_alloc(dev, 4096 * sizeof(uint32_t), &out));
    zs_job_desc_init(&job);
    job.input = in;
    job.output = out;
    job.opcode = ZS_SIM_OP_COPY;
    job.hints.work_units = 4096;

    for (i = 0; i < 20; i++) {
        if (zs_submit(q, &job, NULL) == ZS_ERR_BUSY) busy++;
    }
    /* Bounded means bounded: excess submissions are refused, not buffered. */
    ZST_CHECK(busy >= 16);

    /* While those commands are still alive, the buffers they reference are
     * pinned: freeing must be refused rather than pulling memory out from
     * under the accelerator. */
    ZST_CHECK_EQ_I(zs_buffer_free(in), ZS_ERR_BUSY);
    ZST_CHECK_EQ_I(zs_buffer_free(out), ZS_ERR_BUSY);

    /* Cancelling retires them, which unpins the buffers. */
    ZST_CHECK_OK(zs_queue_cancel_pending(q));
    ZST_CHECK_OK(zs_queue_destroy(q));
    ZST_CHECK_OK(zs_buffer_free(in));
    ZST_CHECK_OK(zs_buffer_free(out));
    teardown();
}

ZST_CASE(invalid_submissions_are_rejected)
{
    zs_queue_t *q;
    zs_buffer_t *in;
    zs_job_desc_t job;

    ZST_CHECK_OK(setup("fifo"));
    q = make_queue("sim_vector", ZS_PRIORITY_NORMAL);
    ZST_CHECK_OK(zs_buffer_alloc(dev, 256, &in));

    zs_job_desc_init(&job);
    ZST_CHECK_EQ_I(zs_submit(NULL, &job, NULL), ZS_ERR_INVALID_ARG);
    ZST_CHECK_EQ_I(zs_submit(q, NULL, NULL), ZS_ERR_INVALID_ARG);

    /* Bounds validation happens before anything is committed: an out-of-range
     * length must be refused here, not discovered by a DMA engine. */
    job.input = in;
    job.input_bytes = 4096; /* buffer is only 256 */
    ZST_CHECK_EQ_I(zs_submit(q, &job, NULL), ZS_ERR_INVALID_ARG);

    job.input_bytes = 0;
    job.output_bytes = 4096;
    ZST_CHECK_EQ_I(zs_submit(q, &job, NULL), ZS_ERR_INVALID_ARG);

    ZST_CHECK_OK(zs_queue_destroy(q));
    ZST_CHECK_OK(zs_buffer_free(in));
    teardown();
}

ZST_CASE(lifecycle_ordering_is_enforced)
{
    zs_queue_t *q;

    ZST_CHECK_OK(setup("fifo"));
    q = make_queue("sim_vector", ZS_PRIORITY_NORMAL);

    /* A device with live queues cannot be closed, and a runtime with live
     * devices cannot be destroyed. Refusing beats use-after-free. */
    ZST_CHECK_EQ_I(zs_device_close(dev), ZS_ERR_BUSY);
    ZST_CHECK_EQ_I(zs_runtime_destroy(rt), ZS_ERR_BUSY);

    ZST_CHECK_OK(zs_queue_destroy(q));
    teardown();
}

ZST_CASE(policy_can_be_swapped_at_runtime)
{
    ZST_CHECK_OK(setup("fifo"));
    ZST_CHECK_EQ_STR(zs_runtime_get_policy(rt), "fifo");
    ZST_CHECK_OK(zs_runtime_set_policy(rt, "edf"));
    ZST_CHECK_EQ_STR(zs_runtime_get_policy(rt), "edf");
    ZST_CHECK_EQ_I(zs_runtime_set_policy(rt, "nonexistent"), ZS_ERR_NOT_FOUND);
    /* A failed swap must leave the previous policy intact. */
    ZST_CHECK_EQ_STR(zs_runtime_get_policy(rt), "edf");
    teardown();
}

ZST_CASE(preempt_level_is_clamped_to_backend_capability)
{
    zs_queue_config_t qc;
    zs_queue_t *q = NULL;

    ZST_CHECK_OK(setup("fifo"));

    /* sim_pipeline advertises only Lv2. Asking for Lv3b must clamp, not lie. */
    zs_queue_config_init(&qc);
    qc.accelerator = "sim_pipeline";
    qc.level = ZS_PREEMPT_RESTORE;
    ZST_CHECK_OK(zs_queue_create(dev, &qc, &q));
    ZST_CHECK_EQ_I(zs_queue_get_preempt_level(q), ZS_PREEMPT_DEACTIVATE);
    /* And an explicit request above the maximum is refused outright. */
    ZST_CHECK_EQ_I(zs_queue_set_preempt_level(q, ZS_PREEMPT_RESTORE),
                   ZS_ERR_UNSUPPORTED);
    ZST_CHECK_OK(zs_queue_set_preempt_level(q, ZS_PREEMPT_BLOCK));
    ZST_CHECK_EQ_I(zs_queue_get_preempt_level(q), ZS_PREEMPT_BLOCK);
    ZST_CHECK_OK(zs_queue_destroy(q));

    /* sim_vector genuinely supports Lv3b. */
    zs_queue_config_init(&qc);
    qc.accelerator = "sim_vector";
    qc.level = ZS_PREEMPT_RESTORE;
    ZST_CHECK_OK(zs_queue_create(dev, &qc, &q));
    ZST_CHECK_EQ_I(zs_queue_get_preempt_level(q), ZS_PREEMPT_RESTORE);
    ZST_CHECK_OK(zs_queue_destroy(q));
    teardown();
}

ZST_CASE(destroying_a_queue_completes_outstanding_events)
{
    zs_queue_t *q;
    zs_buffer_t *in, *out;
    zs_job_desc_t job;
    zs_event_t *ev = NULL;
    zs_cmd_state_t st;

    ZST_CHECK_OK(setup("fifo"));
    q = make_queue("sim_vector", ZS_PRIORITY_NORMAL);
    ZST_CHECK_OK(zs_buffer_alloc(dev, 65536 * sizeof(uint32_t), &in));
    ZST_CHECK_OK(zs_buffer_alloc(dev, 65536 * sizeof(uint32_t), &out));

    ZST_CHECK_OK(zs_queue_suspend(q)); /* keep it pending */
    zs_job_desc_init(&job);
    job.input = in;
    job.output = out;
    job.opcode = ZS_SIM_OP_COPY;
    job.hints.work_units = 65536;
    ZST_CHECK_OK(zs_submit(q, &job, &ev));

    /* Invariant V-3 at shutdown: no waiter may be stranded. */
    ZST_CHECK_OK(zs_queue_destroy(q));
    ZST_CHECK_EQ_I(zs_event_wait(ev, 1000000000ULL), ZS_ERR_CANCELLED);
    ZST_CHECK_OK(zs_event_query(ev, &st));
    ZST_CHECK_EQ_I(st, ZS_CMD_CANCELLED);

    zs_event_release(ev);
    ZST_CHECK_OK(zs_buffer_free(in));
    ZST_CHECK_OK(zs_buffer_free(out));
    teardown();
}

ZST_CASE(event_outlives_its_queue)
{
    zs_queue_t *q;
    zs_buffer_t *in, *out;
    zs_job_desc_t job;
    zs_event_t *ev = NULL;
    zs_cmd_stats_t cs;

    ZST_CHECK_OK(setup("fifo"));
    q = make_queue("sim_vector", ZS_PRIORITY_NORMAL);
    ZST_CHECK_OK(zs_buffer_alloc(dev, 512 * sizeof(uint32_t), &in));
    ZST_CHECK_OK(zs_buffer_alloc(dev, 512 * sizeof(uint32_t), &out));

    zs_job_desc_init(&job);
    job.input = in;
    job.output = out;
    job.opcode = ZS_SIM_OP_COPY;
    job.hints.work_units = 512;
    ZST_CHECK_OK(zs_submit(q, &job, &ev));
    ZST_CHECK_OK(zs_event_wait(ev, 5ULL * 1000000000ULL));

    ZST_CHECK_OK(zs_queue_destroy(q));
    ZST_CHECK_OK(zs_buffer_free(in));
    ZST_CHECK_OK(zs_buffer_free(out));

    /* The event is refcounted, so reading it after the queue is gone is safe.
     * ASan proves there is no use-after-free here. */
    ZST_CHECK_OK(zs_event_get_stats(ev, &cs));
    ZST_CHECK_EQ_I(cs.final_state, ZS_CMD_COMPLETED);
    zs_event_release(ev);
    teardown();
}

int main(void)
{
    ZST_SUITE_BEGIN("runtime integration");
    ZST_RUN(device_and_accelerator_discovery);
    ZST_RUN(unknown_device_is_rejected);
    ZST_RUN(single_job_produces_correct_output);
    ZST_RUN(stats_are_populated_and_balanced);
    ZST_RUN(bounded_queue_applies_backpressure);
    ZST_RUN(invalid_submissions_are_rejected);
    ZST_RUN(lifecycle_ordering_is_enforced);
    ZST_RUN(policy_can_be_swapped_at_runtime);
    ZST_RUN(preempt_level_is_clamped_to_backend_capability);
    ZST_RUN(destroying_a_queue_completes_outstanding_events);
    ZST_RUN(event_outlives_its_queue);
    ZST_SUITE_END();
}
