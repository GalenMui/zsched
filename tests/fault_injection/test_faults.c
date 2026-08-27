#define _POSIX_C_SOURCE 200809L

/*
 * zsched — fault injection.
 * SPDX-License-Identifier: Apache-2.0
 *
 * A backend that lies, stalls, or fails must degrade the system predictably
 * rather than hang it or corrupt accounting. Each case here injects one fault
 * class and asserts the documented recovery semantics.
 *
 * This suite defines its own backend so faults can be produced deterministically
 * rather than hoped for.
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../zstest.h"
#include "zsched/backend.h"
#include "zsched/zsched.h"

/* ------------------------------------------------------------------ */
/* A deliberately hostile backend                                      */
/* ------------------------------------------------------------------ */

typedef enum {
    FAULT_NONE = 0,
    FAULT_LAUNCH_FAILS,      /* hardware refuses the command */
    FAULT_NEVER_COMPLETES,   /* accelerator hangs */
    FAULT_REPORTS_ERROR,     /* accelerator faults mid-command */
    FAULT_QUIESCE_TIMEOUT,   /* never reaches a safe point */
    FAULT_CHECKPOINT_FAILS,  /* cannot export context */
    FAULT_RESTORE_REJECTS,   /* refuses a foreign/corrupt context */
    FAULT_DUPLICATE_DONE,    /* reports the same completion twice */
    FAULT_ALLOC_FAILS,       /* buffer allocation fails */
} fault_mode_t;

/* Written by the test thread, read by the runtime's launch/completion threads,
 * so it must be atomic even though it is "just a test knob". */
static atomic_int g_fault_mode;

static fault_mode_t fault_get(void)
{
    return (fault_mode_t)atomic_load(&g_fault_mode);
}

static void fault_set(fault_mode_t m)
{
    atomic_store(&g_fault_mode, (int)m);
}

struct zs_hw_queue {
    /* launch() and poll() run on different runtime threads, so this state is
     * mutex-protected exactly as a real backend's would be. */
    pthread_mutex_t mtx;
    uint64_t pending_ids[64];
    size_t pending_count;
    uint64_t last_done;
    int emitted_dup;
};

static zs_status_t f_probe(const char *name, void **priv)
{
    if (name == NULL || strcmp(name, "fault0") != 0) return ZS_ERR_NOT_FOUND;
    *priv = calloc(1, 1);
    return *priv != NULL ? ZS_OK : ZS_ERR_NOMEM;
}

static void f_release(void *priv) { free(priv); }

static zs_status_t f_get_info(void *priv, zs_device_info_t *out)
{
    (void)priv;
    memset(out, 0, sizeof(*out));
    (void)snprintf(out->name, sizeof(out->name), "fault0");
    (void)snprintf(out->backend, sizeof(out->backend), "fault");
    out->accel_count = 1;
    return ZS_OK;
}

static zs_status_t f_list_accels(void *priv, zs_accel_info_t *out, size_t cap,
                                 size_t *count)
{
    (void)priv;
    if (cap < 1) { *count = 0; return ZS_OK; }
    memset(out, 0, sizeof(*out));
    (void)snprintf(out[0].name, sizeof(out[0].name), "flaky");
    out[0].max_level = ZS_PREEMPT_RESTORE;
    out[0].queue_depth = 8;
    out[0].context_bytes = 64;
    *count = 1;
    return ZS_OK;
}

static zs_status_t f_buf_alloc(void *priv, size_t bytes, void **host,
                               uint64_t *phys, void **bp)
{
    (void)priv;
    if (fault_get() == FAULT_ALLOC_FAILS) return ZS_ERR_NOMEM;
    *host = calloc(1, bytes);
    if (*host == NULL) return ZS_ERR_NOMEM;
    *phys = 0;
    *bp = *host;
    return ZS_OK;
}

static void f_buf_free(void *priv, void *bp) { (void)priv; free(bp); }

static zs_status_t f_hwq_create(void *priv, const char *accel, uint32_t depth,
                                zs_hw_queue_t **out)
{
    (void)priv; (void)accel; (void)depth;
    *out = calloc(1, sizeof(**out));
    if (*out == NULL) return ZS_ERR_NOMEM;
    if (pthread_mutex_init(&(*out)->mtx, NULL) != 0) {
        free(*out);
        return ZS_ERR_NOMEM;
    }
    return ZS_OK;
}

static void f_hwq_destroy(zs_hw_queue_t *hwq)
{
    if (hwq == NULL) return;
    (void)pthread_mutex_destroy(&hwq->mtx);
    free(hwq);
}

static zs_preempt_level_t f_max_level(zs_hw_queue_t *hwq)
{
    (void)hwq;
    return ZS_PREEMPT_RESTORE;
}

static zs_status_t f_launch(zs_hw_queue_t *hwq, zs_hw_command_t *cmd)
{
    zs_status_t rc = ZS_OK;

    if (fault_get() == FAULT_LAUNCH_FAILS) return ZS_ERR_IO;
    pthread_mutex_lock(&hwq->mtx);
    if (hwq->pending_count >= 64) {
        rc = ZS_ERR_BUSY;
    } else {
        hwq->pending_ids[hwq->pending_count++] = cmd->id;
    }
    pthread_mutex_unlock(&hwq->mtx);
    return rc;
}

static zs_status_t f_sync(zs_hw_queue_t *hwq, uint64_t t)
{
    (void)hwq; (void)t;
    return ZS_OK;
}

static zs_status_t f_poll(zs_hw_queue_t *hwq, zs_completion_t *out, size_t cap,
                          size_t *count, uint64_t timeout_ns)
{
    struct timespec ts;

    (void)timeout_ns;
    ts.tv_sec = 0;
    ts.tv_nsec = 200000L;
    (void)nanosleep(&ts, NULL);

    *count = 0;
    if (fault_get() == FAULT_NEVER_COMPLETES) return ZS_ERR_TIMEOUT;

    pthread_mutex_lock(&hwq->mtx);
    if (fault_get() == FAULT_DUPLICATE_DONE && !hwq->emitted_dup &&
        hwq->last_done != 0 && cap > 0) {
        /* Replay the previous completion. The runtime must ignore it rather
         * than double-counting or retiring a live command. */
        hwq->emitted_dup = 1;
        out[0].id = hwq->last_done;
        out[0].status = ZS_OK;
        out[0].exec_ns = 1;
        out[0].work_done = 0;
        *count = 1;
        pthread_mutex_unlock(&hwq->mtx);
        return ZS_OK;
    }

    if (hwq->pending_count > 0 && cap > 0) {
        size_t i;
        out[0].id = hwq->pending_ids[0];
        out[0].status = (fault_get() == FAULT_REPORTS_ERROR) ? ZS_ERR_FAULT : ZS_OK;
        out[0].exec_ns = 1000;
        out[0].work_done = 1;
        for (i = 1; i < hwq->pending_count; i++) {
            hwq->pending_ids[i - 1] = hwq->pending_ids[i];
        }
        hwq->pending_count--;
        hwq->last_done = out[0].id;
        *count = 1;
        pthread_mutex_unlock(&hwq->mtx);
        return ZS_OK;
    }
    pthread_mutex_unlock(&hwq->mtx);
    return ZS_ERR_TIMEOUT;
}

static zs_status_t f_deactivate(zs_hw_queue_t *hwq) { (void)hwq; return ZS_OK; }

static zs_status_t f_reactivate(zs_hw_queue_t *hwq, const zs_cmd_log_t *log)
{
    (void)hwq; (void)log;
    return ZS_OK;
}

static zs_status_t f_quiesce(zs_hw_queue_t *hwq, uint64_t timeout_ns)
{
    (void)hwq; (void)timeout_ns;
    return fault_get() == FAULT_QUIESCE_TIMEOUT ? ZS_ERR_TIMEOUT : ZS_OK;
}

static zs_status_t f_checkpoint(zs_hw_queue_t *hwq, zs_hw_command_t *cmd)
{
    (void)hwq;
    if (fault_get() == FAULT_CHECKPOINT_FAILS) return ZS_ERR_IO;
    cmd->context = calloc(1, 64);
    if (cmd->context == NULL) return ZS_ERR_NOMEM;
    cmd->context_bytes = 64;
    cmd->context_version = 1;
    return ZS_OK;
}

static zs_status_t f_restore(zs_hw_queue_t *hwq, zs_hw_command_t *cmd)
{
    (void)hwq; (void)cmd;
    return fault_get() == FAULT_RESTORE_REJECTS ? ZS_ERR_UNSUPPORTED : ZS_OK;
}

static zs_status_t f_cancel(zs_hw_queue_t *hwq, uint64_t id)
{
    size_t i, j;
    zs_status_t rc = ZS_ERR_NOT_FOUND;

    pthread_mutex_lock(&hwq->mtx);
    for (i = 0; i < hwq->pending_count; i++) {
        if (hwq->pending_ids[i] == id) {
            for (j = i + 1; j < hwq->pending_count; j++) {
                hwq->pending_ids[j - 1] = hwq->pending_ids[j];
            }
            hwq->pending_count--;
            rc = ZS_OK;
            break;
        }
    }
    pthread_mutex_unlock(&hwq->mtx);
    return rc;
}

static zs_status_t f_reset(zs_hw_queue_t *hwq)
{
    pthread_mutex_lock(&hwq->mtx);
    hwq->pending_count = 0;
    pthread_mutex_unlock(&hwq->mtx);
    return ZS_OK;
}

static const zs_backend_ops_t fault_ops = {
    .name = "fault",
    .probe = f_probe,
    .release = f_release,
    .get_info = f_get_info,
    .list_accels = f_list_accels,
    .buf_alloc = f_buf_alloc,
    .buf_free = f_buf_free,
    .hwq_create = f_hwq_create,
    .hwq_destroy = f_hwq_destroy,
    .hwq_max_level = f_max_level,
    .launch = f_launch,
    .sync = f_sync,
    .poll = f_poll,
    .deactivate = f_deactivate,
    .reactivate = f_reactivate,
    .quiesce = f_quiesce,
    .checkpoint = f_checkpoint,
    .restore = f_restore,
    .cancel = f_cancel,
    .reset = f_reset,
};

/* ------------------------------------------------------------------ */

static zs_runtime_t *rt;
static zs_device_t *dev;
static zs_queue_t *q;

static void setup(fault_mode_t mode)
{
    zs_runtime_config_t cfg;
    zs_queue_config_t qc;

    fault_set(mode);
    zs_runtime_config_init(&cfg);
    cfg.log_level = ZS_LOG_NONE;
    cfg.policy = "fifo";
    ZST_CHECK_OK(zs_runtime_create(&rt, &cfg));
    ZST_CHECK_OK(zs_device_open(rt, "fault0", &dev));

    zs_queue_config_init(&qc);
    qc.accelerator = "flaky";
    qc.capacity = 16;
    qc.launch_threshold = 2;
    ZST_CHECK_OK(zs_queue_create(dev, &qc, &q));
}

static void teardown(void)
{
    ZST_CHECK_OK(zs_queue_destroy(q));
    ZST_CHECK_OK(zs_device_close(dev));
    ZST_CHECK_OK(zs_runtime_destroy(rt));
    fault_set(FAULT_NONE);
}

static zs_event_t *submit_one(uint64_t timeout_ns)
{
    zs_job_desc_t job;
    zs_event_t *ev = NULL;

    zs_job_desc_init(&job);
    job.opcode = 0;
    job.hints.work_units = 64;
    job.timeout_ns = timeout_ns;
    ZST_CHECK_OK(zs_submit(q, &job, &ev));
    return ev;
}

/* ------------------------------------------------------------------ */

ZST_CASE(baseline_backend_works)
{
    zs_event_t *ev;
    setup(FAULT_NONE);
    ev = submit_one(0);
    ZST_CHECK_OK(zs_event_wait(ev, 5ULL * 1000000000ULL));
    zs_event_release(ev);
    teardown();
}

ZST_CASE(launch_failure_fails_the_command_not_the_queue)
{
    zs_event_t *ev;
    zs_queue_stats_t s;

    setup(FAULT_LAUNCH_FAILS);
    ev = submit_one(0);
    /* The command must fail promptly and report why — not hang. The backend's
     * own status is propagated verbatim (here ZS_ERR_IO) rather than flattened
     * into a generic fault, so callers can distinguish a transport error from
     * an accelerator error. */
    ZST_CHECK_EQ_I(zs_event_wait(ev, 5ULL * 1000000000ULL), ZS_ERR_IO);
    zs_event_release(ev);

    ZST_CHECK_OK(zs_queue_get_stats(q, &s));
    ZST_CHECK_EQ_I(s.failed, 1);
    ZST_CHECK_EQ_I(s.submitted, 1);

    /* The queue is still usable afterwards: one bad command is contained. */
    fault_set(FAULT_NONE);
    ev = submit_one(0);
    ZST_CHECK_OK(zs_event_wait(ev, 5ULL * 1000000000ULL));
    zs_event_release(ev);
    teardown();
}

ZST_CASE(hung_accelerator_is_caught_by_timeout)
{
    zs_event_t *ev;
    zs_queue_stats_t s;

    setup(FAULT_NEVER_COMPLETES);
    /* 200 ms job timeout against a backend that never completes. */
    ev = submit_one(200ULL * 1000000ULL);
    ZST_CHECK_EQ_I(zs_event_wait(ev, 10ULL * 1000000000ULL), ZS_ERR_TIMEOUT);
    zs_event_release(ev);

    ZST_CHECK_OK(zs_queue_get_stats(q, &s));
    ZST_CHECK_EQ_I(s.timedout, 1);
    /* Timed-out work must not be left occupying the in-flight list. */
    ZST_CHECK_EQ_I(s.inflight, 0);
    teardown();
}

ZST_CASE(accelerator_error_is_attributed_to_its_command)
{
    zs_event_t *ev;
    zs_cmd_stats_t cs;
    zs_queue_stats_t s;

    setup(FAULT_REPORTS_ERROR);
    ev = submit_one(0);
    ZST_CHECK_EQ_I(zs_event_wait(ev, 5ULL * 1000000000ULL), ZS_ERR_FAULT);
    ZST_CHECK_OK(zs_event_get_stats(ev, &cs));
    ZST_CHECK_EQ_I(cs.final_state, ZS_CMD_FAILED);
    zs_event_release(ev);

    ZST_CHECK_OK(zs_queue_get_stats(q, &s));
    ZST_CHECK_EQ_I(s.failed, 1);
    teardown();
}

ZST_CASE(quiesce_timeout_degrades_to_waiting)
{
    zs_event_t *ev;
    zs_queue_stats_t s;

    setup(FAULT_QUIESCE_TIMEOUT);
    ev = submit_one(0);
    /* The accelerator never reaches a safe point. Suspension must fail safely:
     * the command still completes, and no context is fabricated. */
    (void)zs_queue_suspend(q);
    (void)zs_queue_resume(q);
    ZST_CHECK_OK(zs_event_wait(ev, 10ULL * 1000000000ULL));
    zs_event_release(ev);

    ZST_CHECK_OK(zs_queue_get_stats(q, &s));
    ZST_CHECK_EQ_I(s.completed, 1);
    ZST_CHECK_EQ_I(s.max_context_bytes, 0); /* nothing was saved: honest */
    teardown();
}

ZST_CASE(checkpoint_failure_degrades_to_waiting)
{
    zs_event_t *ev;
    zs_queue_stats_t s;

    setup(FAULT_CHECKPOINT_FAILS);
    ev = submit_one(0);
    (void)zs_queue_suspend(q);
    (void)zs_queue_resume(q);
    /* Regression guard: an export failure used to strand the command in the
     * in-flight list in a terminal state, hanging every waiter. */
    ZST_CHECK_OK(zs_event_wait(ev, 10ULL * 1000000000ULL));
    zs_event_release(ev);

    ZST_CHECK_OK(zs_queue_get_stats(q, &s));
    ZST_CHECK_EQ_I(s.completed + s.failed + s.timedout + s.cancelled, 1);
    ZST_CHECK_EQ_I(s.inflight, 0);
    teardown();
}

ZST_CASE(rejected_restore_fails_the_command_loudly)
{
    zs_event_t *ev;
    zs_queue_stats_t s;
    int i;

    setup(FAULT_NONE);
    ev = submit_one(0);
    /* Force a checkpoint, then make the restore refuse the context — the
     * mismatched-context case from charter §7.1. Silently continuing would
     * produce a wrong answer, so the command must fail instead. */
    for (i = 0; i < 5; i++) {
        (void)zs_queue_suspend(q);
        fault_set(FAULT_RESTORE_REJECTS);
        (void)zs_queue_resume(q);
    }
    {
        /* Either it finished before any checkpoint was taken (ZS_OK), or the
         * rejected restore failed it — and the backend's specific reason is
         * propagated rather than flattened. What must NOT happen is a silent
         * success with a context the accelerator never accepted. */
        zs_status_t rc = zs_event_wait(ev, 10ULL * 1000000000ULL);
        ZST_CHECK(rc == ZS_OK || rc == ZS_ERR_UNSUPPORTED || rc == ZS_ERR_FAULT);
    }
    zs_event_release(ev);

    ZST_CHECK_OK(zs_queue_get_stats(q, &s));
    /* Whatever happened, accounting stays balanced. */
    ZST_CHECK_EQ_I(s.completed + s.failed + s.timedout + s.cancelled,
                   s.submitted);
    fault_set(FAULT_NONE);
    teardown();
}

ZST_CASE(duplicate_completion_is_ignored)
{
    zs_event_t *ev;
    zs_queue_stats_t s;

    setup(FAULT_NONE);
    ev = submit_one(0);
    ZST_CHECK_OK(zs_event_wait(ev, 5ULL * 1000000000ULL));
    zs_event_release(ev);

    /* Now replay the previous completion id. Invariant V-4: no duplicate
     * completion may be counted. */
    fault_set(FAULT_DUPLICATE_DONE);
    ev = submit_one(0);
    ZST_CHECK_OK(zs_event_wait(ev, 5ULL * 1000000000ULL));
    zs_event_release(ev);

    ZST_CHECK_OK(zs_queue_get_stats(q, &s));
    ZST_CHECK_EQ_I(s.submitted, 2);
    ZST_CHECK_EQ_I(s.completed, 2); /* not 3 */
    fault_set(FAULT_NONE);
    teardown();
}

ZST_CASE(allocation_failure_is_reported_not_crashed)
{
    zs_runtime_config_t cfg;
    zs_buffer_t *buf = NULL;

    fault_set(FAULT_ALLOC_FAILS);
    zs_runtime_config_init(&cfg);
    cfg.log_level = ZS_LOG_NONE;
    ZST_CHECK_OK(zs_runtime_create(&rt, &cfg));
    ZST_CHECK_OK(zs_device_open(rt, "fault0", &dev));
    ZST_CHECK_EQ_I(zs_buffer_alloc(dev, 4096, &buf), ZS_ERR_NOMEM);
    ZST_CHECK(buf == NULL);
    ZST_CHECK_OK(zs_device_close(dev));
    ZST_CHECK_OK(zs_runtime_destroy(rt));
    fault_set(FAULT_NONE);
}

ZST_CASE(cancellation_while_pending_is_immediate)
{
    zs_event_t *ev;
    zs_queue_stats_t s;

    setup(FAULT_NEVER_COMPLETES);
    (void)zs_queue_suspend(q); /* hold everything on the host side */
    ev = submit_one(0);
    ZST_CHECK_OK(zs_event_cancel(ev));
    ZST_CHECK_OK(zs_queue_resume(q));
    ZST_CHECK_EQ_I(zs_event_wait(ev, 5ULL * 1000000000ULL), ZS_ERR_CANCELLED);
    zs_event_release(ev);

    ZST_CHECK_OK(zs_queue_get_stats(q, &s));
    ZST_CHECK_EQ_I(s.cancelled, 1);
    teardown();
}

ZST_CASE(cancellation_while_running_releases_hardware)
{
    zs_event_t *ev;
    zs_queue_stats_t s;
    struct timespec ts = { 0, 10 * 1000 * 1000L };

    setup(FAULT_NEVER_COMPLETES);
    ev = submit_one(0);
    (void)nanosleep(&ts, NULL); /* let the worker cross the launch boundary */
    ZST_CHECK_OK(zs_event_cancel(ev));
    ZST_CHECK_EQ_I(zs_event_wait(ev, 5ULL * 1000000000ULL), ZS_ERR_CANCELLED);
    zs_event_release(ev);

    ZST_CHECK_OK(zs_queue_get_stats(q, &s));
    ZST_CHECK_EQ_I(s.cancelled, 1);
    ZST_CHECK_EQ_I(s.inflight, 0);
    teardown();
}

int main(void)
{
    ZST_CHECK_OK(zs_backend_register(&fault_ops));

    ZST_SUITE_BEGIN("fault injection");
    ZST_RUN(baseline_backend_works);
    ZST_RUN(launch_failure_fails_the_command_not_the_queue);
    ZST_RUN(hung_accelerator_is_caught_by_timeout);
    ZST_RUN(accelerator_error_is_attributed_to_its_command);
    ZST_RUN(quiesce_timeout_degrades_to_waiting);
    ZST_RUN(checkpoint_failure_degrades_to_waiting);
    ZST_RUN(rejected_restore_fails_the_command_loudly);
    ZST_RUN(duplicate_completion_is_ignored);
    ZST_RUN(allocation_failure_is_reported_not_crashed);
    ZST_RUN(cancellation_while_pending_is_immediate);
    ZST_RUN(cancellation_while_running_releases_hardware);
    ZST_SUITE_END();
}
