/*
 * zsched -- command-line control and inspection tool.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The analogue of XSched's XCLI: inspect what the runtime can do, and exercise
 * it without writing a program. Useful mainly for confirming that a backend
 * reports the capabilities you think it does before you trust a benchmark.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../backends/sim.h"
#include "zsched/policy.h"
#include "zsched/zsched.h"

static int cmd_policies(void)
{
    size_t i;

    zs_policy_register_builtin();
    printf("%-10s  %s\n", "POLICY", "DESCRIPTION");
    for (i = 0; i < zs_policy_count(); i++) {
        const zs_policy_ops_t *p = zs_policy_at(i);
        if (p == NULL) continue;
        printf("%-10s  %s\n", p->name,
               p->description != NULL ? p->description : "");
    }
    return 0;
}

static int cmd_info(const char *devname)
{
    zs_runtime_t *rt = NULL;
    zs_device_t *dev = NULL;
    zs_runtime_config_t cfg;
    zs_device_info_t di;
    zs_accel_info_t ai[16];
    size_t n = 0;
    size_t i;
    zs_status_t rc;

    zs_runtime_config_init(&cfg);
    cfg.log_level = ZS_LOG_ERROR;
    rc = zs_runtime_create(&rt, &cfg);
    if (rc != ZS_OK) {
        fprintf(stderr, "runtime create: %s\n", zs_status_string(rc));
        return 1;
    }
    rc = zs_device_open(rt, devname, &dev);
    if (rc != ZS_OK) {
        fprintf(stderr, "open '%s': %s\n", devname, zs_status_string(rc));
        (void)zs_runtime_destroy(rt);
        return 1;
    }

    if (zs_device_get_info(dev, &di) == ZS_OK) {
        printf("device   : %s\n", di.name);
        printf("backend  : %s\n", di.backend);
        printf("clock    : %llu Hz\n", (unsigned long long)di.clock_hz);
    }

    if (zs_device_list_accels(dev, ai, 16, &n) == ZS_OK) {
        printf("\n%-14s %-16s %6s %10s %10s %s\n", "ACCELERATOR",
               "MAX LEVEL", "DEPTH", "CTX BYTES", "SAFE PT", "MIGRATE");
        for (i = 0; i < n; i++) {
            printf("%-14s %-16s %6u %10llu %8lluns %s\n", ai[i].name,
                   zs_preempt_level_string(ai[i].max_level),
                   ai[i].queue_depth,
                   (unsigned long long)ai[i].context_bytes,
                   (unsigned long long)ai[i].safe_point_ns,
                   ai[i].supports_migration ? "yes" : "no");
        }
    }

    (void)zs_device_close(dev);
    (void)zs_runtime_destroy(rt);
    return 0;
}

static int cmd_run(const char *devname, const char *accel, const char *policy,
                   int njobs, unsigned long units)
{
    zs_runtime_t *rt = NULL;
    zs_device_t *dev = NULL;
    zs_queue_t *q = NULL;
    zs_buffer_t *in = NULL, *out = NULL;
    zs_runtime_config_t cfg;
    zs_queue_config_t qc;
    zs_job_desc_t job;
    zs_queue_stats_t st;
    int i;
    int rc = 1;

    zs_runtime_config_init(&cfg);
    cfg.log_level = ZS_LOG_ERROR;
    cfg.policy = policy;
    if (zs_runtime_create(&rt, &cfg) != ZS_OK) return 1;
    if (zs_device_open(rt, devname, &dev) != ZS_OK) goto out_rt;

    zs_queue_config_init(&qc);
    qc.accelerator = accel;
    if (zs_queue_create(dev, &qc, &q) != ZS_OK) {
        fprintf(stderr, "queue create failed (is '%s' a valid accelerator?)\n",
                accel);
        goto out_dev;
    }
    printf("queue level: %s\n",
           zs_preempt_level_string(zs_queue_get_preempt_level(q)));

    if (zs_buffer_alloc(dev, units * sizeof(uint32_t), &in) != ZS_OK) goto out_q;
    if (zs_buffer_alloc(dev, units * sizeof(uint32_t), &out) != ZS_OK) goto out_in;
    {
        uint32_t *ip = zs_buffer_map(in);
        unsigned long k;
        for (k = 0; k < units; k++) ip[k] = (uint32_t)k;
    }

    zs_job_desc_init(&job);
    job.input = in;
    job.output = out;
    job.opcode = ZS_SIM_OP_SUM;
    job.hints.work_units = units;

    for (i = 0; i < njobs; i++) {
        (void)zs_submit(q, &job, NULL);
    }
    if (zs_queue_wait_idle(q, 60ULL * 1000000000ULL) != ZS_OK) {
        fprintf(stderr, "timed out waiting for idle\n");
    }
    if (zs_queue_get_stats(q, &st) == ZS_OK) {
        printf("submitted=%llu completed=%llu failed=%llu cancelled=%llu\n",
               (unsigned long long)st.submitted,
               (unsigned long long)st.completed,
               (unsigned long long)st.failed,
               (unsigned long long)st.cancelled);
        printf("preemptions=%llu restores=%llu max_context=%lluB\n",
               (unsigned long long)st.preemptions,
               (unsigned long long)st.restores,
               (unsigned long long)st.max_context_bytes);
        printf("exec_total=%.3fms queue_delay_total=%.3fms\n",
               (double)st.total_exec_ns / 1e6,
               (double)st.total_queue_delay_ns / 1e6);
    }
    rc = 0;

    (void)zs_queue_destroy(q);
    q = NULL;
    (void)zs_buffer_free(out);
out_in:
    (void)zs_buffer_free(in);
out_q:
    if (q != NULL) (void)zs_queue_destroy(q);
out_dev:
    (void)zs_device_close(dev);
out_rt:
    (void)zs_runtime_destroy(rt);
    return rc;
}

static void usage(void)
{
    printf("zsctl -- zsched control tool (v%s)\n\n", zs_version_string());
    printf("  zsctl policies                 list scheduling policies\n");
    printf("  zsctl info [DEVICE]            device and accelerator "
           "capabilities\n");
    printf("  zsctl run [OPTIONS]            submit jobs and report stats\n");
    printf("\nrun options:\n");
    printf("  --device NAME   (default sim0)\n");
    printf("  --accel NAME    (default sim_scan)\n");
    printf("  --policy NAME   (default fifo)\n");
    printf("  --jobs N        (default 8)\n");
    printf("  --units N       (default 4096)\n");
}

int main(int argc, char **argv)
{
    const char *device = "sim0";
    const char *accel = "sim_scan";
    const char *policy = "fifo";
    int jobs = 8;
    unsigned long units = 4096;
    int i;

    if (argc < 2) { usage(); return 1; }

    for (i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) device = argv[++i];
        else if (strcmp(argv[i], "--accel") == 0 && i + 1 < argc) accel = argv[++i];
        else if (strcmp(argv[i], "--policy") == 0 && i + 1 < argc) policy = argv[++i];
        else if (strcmp(argv[i], "--jobs") == 0 && i + 1 < argc) jobs = atoi(argv[++i]);
        else if (strcmp(argv[i], "--units") == 0 && i + 1 < argc) units = strtoul(argv[++i], NULL, 10);
        else if (argv[i][0] != '-') device = argv[i];
    }

    if (strcmp(argv[1], "policies") == 0) return cmd_policies();
    if (strcmp(argv[1], "info") == 0) return cmd_info(device);
    if (strcmp(argv[1], "run") == 0)
        return cmd_run(device, accel, policy, jobs, units);

    usage();
    return 1;
}
