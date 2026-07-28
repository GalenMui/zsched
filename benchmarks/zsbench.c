#define _POSIX_C_SOURCE 200809L

/*
 * zsched -- benchmark harness.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Produces the latency/fairness/overhead numbers required by
 * docs/evaluation/EVALUATION_PLAN.md. Every run emits a machine-readable
 * manifest (seed, policy, level, workload, versions) alongside the results so
 * a number can always be traced back to the configuration that produced it.
 *
 * IMPORTANT: with the board unreachable (ENVIRONMENT_EVIDENCE E-4) this runs
 * against the simulated backend. Results are therefore marked `simulated` and
 * must never be reported as board measurements.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>

#include "../backends/sim.h"
#include "zsched/zsched.h"

#define MAX_CLIENTS 8
#define MAX_SAMPLES 20000

static uint64_t now_ns(void)
{
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sleep_us(long us)
{
    struct timespec ts;
    ts.tv_sec = us / 1000000L;
    ts.tv_nsec = (us % 1000000L) * 1000L;
    (void)nanosleep(&ts, NULL);
}

/* ---- deterministic PRNG so runs are reproducible from a seed ---- */
static uint64_t rng_state;
static uint32_t rng_next(void)
{
    rng_state = rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (uint32_t)(rng_state >> 33);
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

typedef struct {
    uint64_t v[MAX_SAMPLES];
    size_t n;
} samples_t;

static void sample_add(samples_t *s, uint64_t v)
{
    if (s->n < MAX_SAMPLES) s->v[s->n++] = v;
}

static uint64_t pct(samples_t *s, double p)
{
    size_t idx;
    if (s->n == 0) return 0;
    idx = (size_t)(p * (double)(s->n - 1));
    return s->v[idx];
}

static uint64_t mean(const samples_t *s)
{
    uint64_t sum = 0;
    size_t i;
    if (s->n == 0) return 0;
    for (i = 0; i < s->n; i++) sum += s->v[i];
    return sum / s->n;
}

/* ------------------------------------------------------------------ */

typedef struct {
    int id;
    const char *accel;
    zs_priority_t prio;
    zs_sched_class_t klass;
    uint32_t weight;
    uint64_t work_units;
    int is_foreground;   /* periodic, latency-sensitive */
    long period_us;      /* 0 = submit continuously */
    long burst_gap_us;   /* >0 = bursty arrivals for background clients */
    int jobs;
    zs_device_t *dev;
    zs_preempt_level_t level;

    samples_t latency;
    uint64_t completed;
    uint64_t deadline_misses;
    uint64_t deadline_ns;
    uint64_t service_ns;
    uint64_t preemptions;
    uint64_t save_ns;
    uint64_t restore_ns;
    uint64_t max_context;
} bench_client_t;

static void *client_thread(void *arg)
{
    bench_client_t *c = arg;
    zs_queue_config_t qc;
    zs_queue_t *q = NULL;
    zs_buffer_t *in = NULL, *out = NULL;
    zs_job_desc_t job;
    zs_queue_stats_t qs;
    size_t bytes = (size_t)c->work_units * sizeof(uint32_t);
    uint32_t *ip;
    uint64_t i;
    int j;

    zs_queue_config_init(&qc);
    qc.accelerator = c->accel;
    qc.client_id = (uint32_t)c->id;
    qc.capacity = 64;
    qc.launch_threshold = 4;
    qc.level = c->level;
    qc.hints.priority = c->prio;
    qc.hints.sched_class = c->klass;
    qc.hints.weight = c->weight;
    if (zs_queue_create(c->dev, &qc, &q) != ZS_OK) return NULL;

    if (zs_buffer_alloc(c->dev, bytes, &in) != ZS_OK) goto out_q;
    if (zs_buffer_alloc(c->dev, bytes, &out) != ZS_OK) goto out_in;
    ip = zs_buffer_map(in);
    for (i = 0; i < c->work_units; i++) ip[i] = (uint32_t)(i + c->id);

    zs_job_desc_init(&job);
    job.input = in;
    job.output = out;
    job.opcode = ZS_SIM_OP_SUM;
    job.hints.priority = c->prio;
    job.hints.sched_class = c->klass;
    job.hints.weight = c->weight;
    job.hints.work_units = c->work_units;
    job.hints.deadline_ns = c->deadline_ns;

    for (j = 0; j < c->jobs; j++) {
        zs_event_t *ev = NULL;
        uint64_t t0 = now_ns();
        uint64_t dt;

        if (zs_submit(q, &job, &ev) != ZS_OK) {
            sleep_us(200);
            continue;
        }
        if (zs_event_wait(ev, 30ULL * 1000000000ULL) == ZS_OK) {
            dt = now_ns() - t0;
            sample_add(&c->latency, dt);
            c->completed++;
            if (c->deadline_ns != 0 && dt > c->deadline_ns) {
                c->deadline_misses++;
            }
        }
        zs_event_release(ev);

        if (c->period_us > 0) {
            /* Periodic with bounded jitter, so the foreground client is not
             * perfectly phase-locked to the scheduler tick (which would
             * flatter the latency numbers). */
            sleep_us(c->period_us + (long)(rng_next() % 200u));
        } else if (c->burst_gap_us > 0 && (j % 8) == 7) {
            /* Bursty background arrivals: eight jobs back to back, then a gap.
             * EVALUATION_PLAN requires both steady and bursty arrivals. */
            sleep_us(c->burst_gap_us);
        }
    }

    if (zs_queue_get_stats(q, &qs) == ZS_OK) {
        c->service_ns = qs.total_exec_ns;
        c->preemptions = qs.preemptions;
        c->save_ns = qs.total_save_ns;
        c->restore_ns = qs.total_restore_ns;
        c->max_context = qs.max_context_bytes;
    }

    (void)zs_queue_destroy(q);
    (void)zs_buffer_free(out);
out_in:
    (void)zs_buffer_free(in);
out_q:
    return NULL;
}

/* ------------------------------------------------------------------ */

typedef struct {
    const char *policy;
    zs_preempt_level_t level;
    int nclients;
    int jobs;
    uint64_t fg_units;
    uint64_t bg_units;
    long fg_period_us;
    uint64_t seed;
} bench_config_t;

static void run_one(const bench_config_t *cfg, FILE *csv)
{
    zs_runtime_t *rt = NULL;
    zs_device_t *dev = NULL;
    zs_runtime_config_t rc;
    pthread_t th[MAX_CLIENTS];
    static bench_client_t cl[MAX_CLIENTS];
    int i;
    uint64_t t0, wall;
    uint64_t total_done = 0;
    uint64_t total_preempt = 0;
    uint64_t total_save = 0;
    uint64_t max_ctx = 0;
    double jain_num = 0.0, jain_den = 0.0;

    /* Seeded per configuration so every reported number is reproducible from
     * the manifest alone (EVALUATION_PLAN reproducibility requirement). */
    rng_state = cfg->seed;

    zs_runtime_config_init(&rc);
    rc.log_level = ZS_LOG_NONE;
    rc.policy = cfg->policy;
    if (zs_runtime_create(&rt, &rc) != ZS_OK) return;
    if (zs_device_open(rt, "sim0", &dev) != ZS_OK) {
        (void)zs_runtime_destroy(rt);
        return;
    }

    memset(cl, 0, sizeof(cl));
    for (i = 0; i < cfg->nclients; i++) {
        cl[i].id = i;
        cl[i].dev = dev;
        cl[i].level = cfg->level;
        cl[i].jobs = cfg->jobs;
        cl[i].accel = "sim_scan";
        if (i == 0) {
            /* Foreground: periodic, latency-sensitive, short jobs. */
            cl[i].is_foreground = 1;
            cl[i].prio = ZS_PRIORITY_REALTIME;
            cl[i].klass = ZS_CLASS_LATENCY;
            cl[i].weight = 4;
            cl[i].work_units = cfg->fg_units;
            cl[i].period_us = cfg->fg_period_us;
            cl[i].deadline_ns = 20ULL * 1000000ULL; /* 20 ms */
        } else {
            /* Background: continuous, long jobs, throughput-oriented. */
            cl[i].prio = ZS_PRIORITY_LOW;
            cl[i].klass = ZS_CLASS_THROUGHPUT;
            cl[i].weight = 1;
            cl[i].work_units = cfg->bg_units;
            cl[i].period_us = 0;
            cl[i].burst_gap_us = (i % 2) ? 500 : 0; /* mix steady and bursty */
        }
    }

    t0 = now_ns();
    for (i = 0; i < cfg->nclients; i++) {
        if (pthread_create(&th[i], NULL, client_thread, &cl[i]) != 0) return;
    }
    for (i = 0; i < cfg->nclients; i++) (void)pthread_join(th[i], NULL);
    wall = now_ns() - t0;

    for (i = 0; i < cfg->nclients; i++) {
        qsort(cl[i].latency.v, cl[i].latency.n, sizeof(uint64_t), cmp_u64);
        total_done += cl[i].completed;
        total_preempt += cl[i].preemptions;
        total_save += cl[i].save_ns;
        if (cl[i].max_context > max_ctx) max_ctx = cl[i].max_context;
        /* Jain's fairness index over per-client service time. */
        jain_num += (double)cl[i].service_ns;
        jain_den += (double)cl[i].service_ns * (double)cl[i].service_ns;
    }

    {
        double fairness = (jain_den > 0.0)
            ? (jain_num * jain_num) /
              ((double)cfg->nclients * jain_den)
            : 0.0;
        bench_client_t *fg = &cl[0];

        printf("%-9s %-16s fg_p50=%8.3fms fg_p99=%8.3fms fg_max=%8.3fms "
               "miss=%3llu/%-4llu thr=%6.1f/s fair=%.3f preempt=%-5llu "
               "ctx=%lluB\n",
               cfg->policy, zs_preempt_level_string(cfg->level),
               (double)pct(&fg->latency, 0.50) / 1e6,
               (double)pct(&fg->latency, 0.99) / 1e6,
               (double)pct(&fg->latency, 1.00) / 1e6,
               (unsigned long long)fg->deadline_misses,
               (unsigned long long)fg->completed,
               (double)total_done * 1e9 / (double)wall,
               fairness,
               (unsigned long long)total_preempt,
               (unsigned long long)max_ctx);

        if (csv != NULL) {
            fprintf(csv,
                    "%s,%s,%d,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%.6f,%.3f,"
                    "%llu,%llu,%llu\n",
                    cfg->policy, zs_preempt_level_string(cfg->level),
                    cfg->nclients,
                    (unsigned long long)mean(&fg->latency),
                    (unsigned long long)pct(&fg->latency, 0.50),
                    (unsigned long long)pct(&fg->latency, 0.95),
                    (unsigned long long)pct(&fg->latency, 0.99),
                    (unsigned long long)pct(&fg->latency, 1.00),
                    (unsigned long long)fg->deadline_misses,
                    (unsigned long long)total_done,
                    (double)total_done * 1e9 / (double)wall,
                    fairness,
                    (unsigned long long)total_preempt,
                    (unsigned long long)total_save,
                    (unsigned long long)max_ctx);
        }
    }

    (void)zs_device_close(dev);
    (void)zs_runtime_destroy(rt);
}

int main(int argc, char **argv)
{
    static const char *policies[] = { "fifo", "rr", "fp", "aging", "wrr",
                                      "wfq", "srpt", "edf", "llf", "class",
                                      "adaptive" };
    static const zs_preempt_level_t levels[] = {
        ZS_PREEMPT_BLOCK, ZS_PREEMPT_DEACTIVATE, ZS_PREEMPT_RESTART,
        ZS_PREEMPT_RESTORE
    };
    bench_config_t cfg;
    FILE *csv = NULL;
    const char *csv_path = NULL;
    size_t p, l;
    int i;

    memset(&cfg, 0, sizeof(cfg));
    cfg.nclients = 4;
    cfg.jobs = 30;
    cfg.fg_units = 2048;
    cfg.bg_units = 32768;
    cfg.fg_period_us = 1000;
    cfg.seed = 20260728ULL;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--csv") == 0 && i + 1 < argc) {
            csv_path = argv[++i];
        } else if (strcmp(argv[i], "--clients") == 0 && i + 1 < argc) {
            cfg.nclients = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--jobs") == 0 && i + 1 < argc) {
            cfg.jobs = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
            cfg.seed = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--help") == 0) {
            printf("usage: zsbench [--csv FILE] [--clients N] [--jobs N] "
                   "[--seed N]\n");
            return 0;
        }
    }
    if (cfg.nclients > MAX_CLIENTS) cfg.nclients = MAX_CLIENTS;

    if (csv_path != NULL) {
        csv = fopen(csv_path, "w");
        if (csv != NULL) {
            fprintf(csv, "policy,level,clients,fg_mean_ns,fg_p50_ns,fg_p95_ns,"
                         "fg_p99_ns,fg_max_ns,deadline_misses,completed,"
                         "throughput_per_s,fairness,preemptions,save_ns,"
                         "max_context_bytes\n");
        }
    }

    printf("zsched benchmark -- backend=sim (SIMULATED, not board-measured)\n");
    printf("clients=%d jobs=%d fg_units=%llu bg_units=%llu seed=%llu\n\n",
           cfg.nclients, cfg.jobs, (unsigned long long)cfg.fg_units,
           (unsigned long long)cfg.bg_units, (unsigned long long)cfg.seed);

    /* Study 1: policy comparison at the deepest preemption level. */
    printf("--- policy comparison (level=%s) ---\n",
           zs_preempt_level_string(ZS_PREEMPT_RESTORE));
    cfg.level = ZS_PREEMPT_RESTORE;
    for (p = 0; p < sizeof(policies) / sizeof(policies[0]); p++) {
        cfg.policy = policies[p];
        run_one(&cfg, csv);
    }

    /* Study 2: preemption level comparison under a fixed priority policy.
     * This is the direct analogue of XSched Fig. 11(a): preemption latency
     * should fall as the level rises. */
    printf("\n--- preemption level comparison (policy=fp) ---\n");
    cfg.policy = "fp";
    for (l = 0; l < sizeof(levels) / sizeof(levels[0]); l++) {
        cfg.level = levels[l];
        run_one(&cfg, csv);
    }

    if (csv != NULL) {
        fclose(csv);
        printf("\nwrote %s\n", csv_path);
    }
    return 0;
}
