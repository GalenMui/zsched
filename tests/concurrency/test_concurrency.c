#define _POSIX_C_SOURCE 200809L

/*
 * zsched — concurrency and multi-client stress tests.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Intended to be run under ThreadSanitizer (-DZS_SANITIZE_THREAD=ON) as well as
 * plain; TSan is what turns "it did not crash this time" into evidence.
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>

#include "../../backends/sim.h"
#include "../zstest.h"
#include "zsched/zsched.h"

#define NCLIENTS 6
#define NJOBS 40
#define UNITS 1024

static zs_runtime_t *rt;
static zs_device_t *dev;

static void sleep_us(long us)
{
    struct timespec ts;
    ts.tv_sec = us / 1000000L;
    ts.tv_nsec = (us % 1000000L) * 1000L;
    (void)nanosleep(&ts, NULL);
}

static void setup(const char *policy)
{
    zs_runtime_config_t cfg;
    zs_runtime_config_init(&cfg);
    cfg.log_level = ZS_LOG_NONE;
    cfg.policy = policy;
    ZST_CHECK_OK(zs_runtime_create(&rt, &cfg));
    ZST_CHECK_OK(zs_device_open(rt, "sim0", &dev));
}

static void teardown(void)
{
    ZST_CHECK_OK(zs_device_close(dev));
    ZST_CHECK_OK(zs_runtime_destroy(rt));
}

typedef struct {
    int id;
    int submitted;
    int completed;
    int rejected;
    int mismatches;
    zs_priority_t prio;
} client_t;

/* One client == one queue == one thread, mirroring the multi-process model. */
static void *client_main(void *arg)
{
    client_t *c = arg;
    zs_queue_config_t qc;
    zs_queue_t *q = NULL;
    zs_buffer_t *in, *out;
    zs_job_desc_t job;
    uint32_t expect[UNITS];
    uint32_t *ip;
    int i;

    zs_queue_config_init(&qc);
    qc.accelerator = (c->id % 2) ? "sim_scan" : "sim_vector";
    qc.client_id = (uint32_t)c->id;
    qc.hints.priority = c->prio;
    qc.capacity = 32;
    if (zs_queue_create(dev, &qc, &q) != ZS_OK) return NULL;

    if (zs_buffer_alloc(dev, UNITS * sizeof(uint32_t), &in) != ZS_OK) return NULL;
    if (zs_buffer_alloc(dev, UNITS * sizeof(uint32_t), &out) != ZS_OK) return NULL;
    ip = zs_buffer_map(in);
    for (i = 0; i < UNITS; i++) ip[i] = (uint32_t)(i + c->id);
    zs_sim_reference(ZS_SIM_OP_SCALE, ip, expect, UNITS, 3);

    zs_job_desc_init(&job);
    job.input = in;
    job.output = out;
    job.opcode = ZS_SIM_OP_SCALE;
    job.params[0] = 3;
    job.hints.work_units = UNITS;
    job.hints.priority = c->prio;

    for (i = 0; i < NJOBS; i++) {
        zs_event_t *ev = NULL;
        zs_status_t rc = zs_submit(q, &job, &ev);
        if (rc == ZS_ERR_BUSY) {
            c->rejected++;
            sleep_us(200);
            continue;
        }
        if (rc != ZS_OK) break;
        c->submitted++;
        if (zs_event_wait(ev, 30ULL * 1000000000ULL) == ZS_OK) {
            c->completed++;
        }
        zs_event_release(ev);
    }

    /* Only the stateless queues have a comparable per-element output. */
    if ((c->id % 2) == 0) {
        const uint32_t *op = zs_buffer_map(out);
        for (i = 0; i < UNITS; i++) {
            if (op[i] != expect[i]) c->mismatches++;
        }
    }

    /* Queue first: destroying it retires every outstanding command and so
     * unpins the buffers. Freeing first would be refused (ZS_ERR_BUSY). */
    (void)zs_queue_destroy(q);
    (void)zs_buffer_free(in);
    (void)zs_buffer_free(out);
    return NULL;
}

static void run_clients(const char *policy)
{
    pthread_t th[NCLIENTS];
    client_t cl[NCLIENTS];
    int i;
    int total_completed = 0;

    setup(policy);
    for (i = 0; i < NCLIENTS; i++) {
        memset(&cl[i], 0, sizeof(cl[i]));
        cl[i].id = i;
        cl[i].prio = (i == 0) ? ZS_PRIORITY_REALTIME : ZS_PRIORITY_NORMAL;
        ZST_CHECK_EQ_I(pthread_create(&th[i], NULL, client_main, &cl[i]), 0);
    }
    for (i = 0; i < NCLIENTS; i++) {
        (void)pthread_join(th[i], NULL);
    }
    for (i = 0; i < NCLIENTS; i++) {
        /* Every submitted command must reach a terminal state — no client may
         * be left waiting. Invariant V-3 under concurrency. */
        ZST_CHECK_EQ_I(cl[i].completed, cl[i].submitted);
        ZST_CHECK_EQ_I(cl[i].mismatches, 0);
        total_completed += cl[i].completed;
    }
    /* Every client must make progress: no starvation, even under fixed
     * priority, because the high-priority client's jobs are finite. */
    for (i = 0; i < NCLIENTS; i++) {
        ZST_CHECK(cl[i].completed > 0);
    }
    ZST_CHECK(total_completed > 0);
    teardown();
}

ZST_CASE(multi_client_fifo) { run_clients("fifo"); }
ZST_CASE(multi_client_fixed_priority) { run_clients("fp"); }
ZST_CASE(multi_client_round_robin) { run_clients("rr"); }
ZST_CASE(multi_client_weighted_fair) { run_clients("wfq"); }
ZST_CASE(multi_client_aging) { run_clients("aging"); }

/* ------------------------------------------------------------------ */

typedef struct {
    zs_queue_t *q;
    atomic_int stop;
} churn_t;

static void *suspend_churn(void *arg)
{
    churn_t *c = arg;
    while (!atomic_load(&c->stop)) {
        (void)zs_queue_suspend(c->q);
        sleep_us(100);
        (void)zs_queue_resume(c->q);
        sleep_us(100);
    }
    return NULL;
}

static void *submit_churn(void *arg)
{
    churn_t *c = arg;
    zs_job_desc_t job;
    int i;

    zs_job_desc_init(&job);
    job.opcode = ZS_SIM_OP_COPY;
    job.hints.work_units = 256;
    for (i = 0; i < 500 && !atomic_load(&c->stop); i++) {
        zs_event_t *ev = NULL;
        if (zs_submit(c->q, &job, &ev) == ZS_OK) {
            (void)zs_event_wait(ev, 5ULL * 1000000000ULL);
            zs_event_release(ev);
        }
    }
    return NULL;
}

ZST_CASE(submit_and_suspend_race)
{
    zs_queue_config_t qc;
    zs_queue_t *q = NULL;
    pthread_t t1, t2;
    churn_t c;
    zs_queue_stats_t s;

    setup("fifo");
    zs_queue_config_init(&qc);
    qc.accelerator = "sim_vector";
    qc.capacity = 16;
    ZST_CHECK_OK(zs_queue_create(dev, &qc, &q));

    /* Suspension and submission race continuously. The invariant under test is
     * that accounting stays balanced no matter how they interleave. */
    c.q = q;
    atomic_init(&c.stop, 0);
    ZST_CHECK_EQ_I(pthread_create(&t1, NULL, suspend_churn, &c), 0);
    ZST_CHECK_EQ_I(pthread_create(&t2, NULL, submit_churn, &c), 0);
    (void)pthread_join(t2, NULL);
    atomic_store(&c.stop, 1);
    (void)pthread_join(t1, NULL);
    (void)zs_queue_resume(q);

    ZST_CHECK_OK(zs_queue_wait_idle(q, 30ULL * 1000000000ULL));
    ZST_CHECK_OK(zs_queue_get_stats(q, &s));
    ZST_CHECK_EQ_I(s.completed + s.cancelled + s.failed + s.timedout,
                   s.submitted);
    ZST_CHECK_EQ_I(s.pending, 0);
    ZST_CHECK_EQ_I(s.inflight, 0);

    ZST_CHECK_OK(zs_queue_destroy(q));
    teardown();
}

/* ------------------------------------------------------------------ */

#define NCANCEL_JOBS 128

typedef struct {
    zs_event_t *events[NCANCEL_JOBS];
    atomic_uint published;
    atomic_int failures;
    atomic_int completed;
    atomic_int cancelled;
} cancel_race_t;

static void *cancel_churn(void *arg)
{
    cancel_race_t *c = arg;
    unsigned int i;

    for (i = 0; i < NCANCEL_JOBS; i++) {
        zs_status_t cancel_rc;
        zs_status_t wait_rc;

        while (atomic_load_explicit(&c->published, memory_order_acquire) <= i) {
            sleep_us(50);
        }

        cancel_rc = zs_event_cancel(c->events[i]);
        if (cancel_rc != ZS_OK && cancel_rc != ZS_ERR_STATE) {
            atomic_fetch_add(&c->failures, 1);
        }

        wait_rc = zs_event_wait(c->events[i], 30ULL * 1000000000ULL);
        if (wait_rc == ZS_ERR_CANCELLED) {
            atomic_fetch_add(&c->cancelled, 1);
        } else if (wait_rc == ZS_OK) {
            /* Completion may win the documented best-effort cancel race. */
            atomic_fetch_add(&c->completed, 1);
        } else {
            atomic_fetch_add(&c->failures, 1);
        }
        zs_event_release(c->events[i]);
    }
    return NULL;
}

ZST_CASE(submit_and_cancel_race)
{
    zs_queue_config_t qc;
    zs_queue_t *q = NULL;
    zs_job_desc_t job;
    zs_queue_stats_t s;
    cancel_race_t c;
    pthread_t canceller;
    unsigned int i;

    setup("fifo");
    zs_queue_config_init(&qc);
    qc.accelerator = "sim_vector";
    qc.capacity = 64;
    ZST_CHECK_OK(zs_queue_create(dev, &qc, &q));

    memset(&c, 0, sizeof(c));
    atomic_init(&c.published, 0);
    atomic_init(&c.failures, 0);
    atomic_init(&c.completed, 0);
    atomic_init(&c.cancelled, 0);

    zs_job_desc_init(&job);
    job.opcode = ZS_SIM_OP_COPY;
    job.hints.work_units = 64 * 1024;

    ZST_CHECK_EQ_I(pthread_create(&canceller, NULL, cancel_churn, &c), 0);
    for (i = 0; i < NCANCEL_JOBS; i++) {
        zs_status_t rc;

        do {
            rc = zs_submit(q, &job, &c.events[i]);
            if (rc == ZS_ERR_BUSY) sleep_us(50);
        } while (rc == ZS_ERR_BUSY);

        if (rc != ZS_OK) {
            atomic_fetch_add(&c.failures, 1);
            c.events[i] = NULL;
        }
        atomic_store_explicit(&c.published, i + 1, memory_order_release);
    }
    (void)pthread_join(canceller, NULL);

    ZST_CHECK_OK(zs_queue_wait_idle(q, 30ULL * 1000000000ULL));
    ZST_CHECK_OK(zs_queue_get_stats(q, &s));
    ZST_CHECK_EQ_I(atomic_load(&c.failures), 0);
    ZST_CHECK(atomic_load(&c.cancelled) > 0);
    ZST_CHECK_EQ_I(atomic_load(&c.completed) + atomic_load(&c.cancelled),
                   NCANCEL_JOBS);
    ZST_CHECK_EQ_I(s.completed + s.cancelled + s.failed + s.timedout,
                   s.submitted);
    ZST_CHECK_EQ_I(s.pending, 0);
    ZST_CHECK_EQ_I(s.inflight, 0);

    ZST_CHECK_OK(zs_queue_destroy(q));
    teardown();
}

typedef struct {
    zs_event_t *ev;
    zs_status_t rc;
} waiter_t;

static void *waiter_main(void *arg)
{
    waiter_t *w = arg;
    w->rc = zs_event_wait(w->ev, 30ULL * 1000000000ULL);
    return NULL;
}

ZST_CASE(concurrent_waiters_on_one_event)
{
    zs_queue_config_t qc;
    zs_queue_t *q = NULL;
    zs_buffer_t *in, *out;
    zs_job_desc_t job;
    zs_event_t *ev = NULL;
    pthread_t th[4];
    waiter_t waiters[4];
    int i;

    setup("fifo");
    zs_queue_config_init(&qc);
    qc.accelerator = "sim_vector";
    ZST_CHECK_OK(zs_queue_create(dev, &qc, &q));
    ZST_CHECK_OK(zs_buffer_alloc(dev, UNITS * sizeof(uint32_t), &in));
    ZST_CHECK_OK(zs_buffer_alloc(dev, UNITS * sizeof(uint32_t), &out));

    zs_job_desc_init(&job);
    job.input = in;
    job.output = out;
    job.opcode = ZS_SIM_OP_COPY;
    job.hints.work_units = UNITS;
    ZST_CHECK_OK(zs_submit(q, &job, &ev));

    /* zs_event_wait is documented MT-safe; several threads must all be woken
     * by the single completion broadcast. */
    for (i = 0; i < 4; i++) {
        waiters[i].ev = ev;
        waiters[i].rc = ZS_ERR_TIMEOUT;
        ZST_CHECK_EQ_I(pthread_create(&th[i], NULL, waiter_main, &waiters[i]), 0);
    }
    for (i = 0; i < 4; i++) {
        (void)pthread_join(th[i], NULL);
        ZST_CHECK_EQ_I(waiters[i].rc, ZS_OK);
    }
    ZST_CHECK_OK(zs_event_wait(ev, 30ULL * 1000000000ULL));

    zs_event_release(ev);
    ZST_CHECK_OK(zs_queue_destroy(q));
    ZST_CHECK_OK(zs_buffer_free(in));
    ZST_CHECK_OK(zs_buffer_free(out));
    teardown();
}

ZST_CASE(policy_swap_while_running)
{
    zs_queue_config_t qc;
    zs_queue_t *q = NULL;
    zs_job_desc_t job;
    zs_queue_stats_t s;
    static const char *names[] = { "fifo", "fp", "rr", "wfq", "srpt", "edf",
                                   "llf", "aging", "class", "adaptive", "wrr" };
    int i;

    setup("fifo");
    zs_queue_config_init(&qc);
    qc.accelerator = "sim_vector";
    qc.capacity = 64;
    ZST_CHECK_OK(zs_queue_create(dev, &qc, &q));

    zs_job_desc_init(&job);
    job.opcode = ZS_SIM_OP_COPY;
    job.hints.work_units = 512;

    /* Hot-swapping the policy while work is in flight must not lose or
     * duplicate a command. */
    for (i = 0; i < 60; i++) {
        (void)zs_submit(q, &job, NULL);
        ZST_CHECK_OK(zs_runtime_set_policy(rt, names[i % 11]));
    }
    (void)zs_queue_resume(q);
    ZST_CHECK_OK(zs_queue_wait_idle(q, 30ULL * 1000000000ULL));
    ZST_CHECK_OK(zs_queue_get_stats(q, &s));
    ZST_CHECK_EQ_I(s.completed + s.cancelled + s.failed + s.timedout,
                   s.submitted);

    ZST_CHECK_OK(zs_queue_destroy(q));
    teardown();
}

int main(void)
{
    ZST_SUITE_BEGIN("concurrency and multi-client");
    ZST_RUN(multi_client_fifo);
    ZST_RUN(multi_client_fixed_priority);
    ZST_RUN(multi_client_round_robin);
    ZST_RUN(multi_client_weighted_fair);
    ZST_RUN(multi_client_aging);
    ZST_RUN(submit_and_suspend_race);
    ZST_RUN(submit_and_cancel_race);
    ZST_RUN(concurrent_waiters_on_one_event);
    ZST_RUN(policy_swap_while_running);
    ZST_SUITE_END();
}
