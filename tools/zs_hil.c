/*
 * zsched -- one-accelerator hardware checkpoint smoke and timing test.
 * SPDX-License-Identifier: Apache-2.0
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../backends/mmio.h"
#include "zsched/zsched.h"

#define NS_PER_SECOND 1000000000ULL

typedef struct hil_stack {
    zs_runtime_t *rt;
    zs_device_t *dev;
    zs_queue_t *q;
    zs_buffer_t *input;
    zs_buffer_t *output;
} hil_stack_t;

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * NS_PER_SECOND + (uint64_t)ts.tv_nsec;
}

static void delay_us(uint32_t usec)
{
    struct timespec ts = { (time_t)(usec / 1000000u),
                           (long)(usec % 1000000u) * 1000L };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

static zs_status_t wait_inflight(zs_queue_t *q, uint64_t timeout_ns)
{
    uint64_t deadline = monotonic_ns() + timeout_ns;
    do {
        zs_queue_stats_t stats;
        zs_status_t rc = zs_queue_get_stats(q, &stats);
        if (rc != ZS_OK) return rc;
        if (stats.inflight != 0) return ZS_OK;
        if (stats.completed || stats.failed || stats.cancelled || stats.timedout)
            return ZS_ERR_STATE;
        delay_us(20);
    } while (monotonic_ns() < deadline);
    return ZS_ERR_TIMEOUT;
}

static void cleanup(hil_stack_t *s)
{
    if (s->q != NULL) (void)zs_queue_destroy(s->q);
    if (s->output != NULL) (void)zs_buffer_free(s->output);
    if (s->input != NULL) (void)zs_buffer_free(s->input);
    if (s->dev != NULL) (void)zs_device_close(s->dev);
    if (s->rt != NULL) (void)zs_runtime_destroy(s->rt);
}

static int fail_status(const char *what, zs_status_t rc)
{
    fprintf(stderr, "%s: %s (%d)\n", what, zs_status_string(rc), (int)rc);
    return 1;
}

static int parse_u32(const char *text, uint32_t *out)
{
    char *end = NULL;
    unsigned long value;
    errno = 0;
    value = strtoul(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value > UINT32_MAX)
        return -1;
    *out = (uint32_t)value;
    return 0;
}

static void usage(const char *program)
{
    fprintf(stderr,
            "usage: %s [--units 1..4096] [--pause-us N] "
            "[--preemptions N]\n", program);
}

int main(int argc, char **argv)
{
    uint32_t units = 4096;
    uint32_t pause_us = 50;
    uint32_t preemptions = 1;
    hil_stack_t s = { 0 };
    zs_runtime_config_t runtime_cfg;
    zs_queue_config_t queue_cfg;
    zs_job_desc_t job;
    zs_event_t *event = NULL;
    zs_cmd_stats_t clean_stats, resumed_stats;
    zs_status_t zrc;
    uint64_t expected = 0, clean_result, resumed_result;
    uint64_t clean_wall_ns, resumed_wall_ns, begin_ns;
    int64_t wall_delta_ns;
    uint32_t i;
    int rc = 1;

    for (i = 1; i < (uint32_t)argc; i++) {
        uint32_t *target = NULL;
        if (strcmp(argv[i], "--units") == 0) target = &units;
        else if (strcmp(argv[i], "--pause-us") == 0) target = &pause_us;
        else if (strcmp(argv[i], "--preemptions") == 0) target = &preemptions;
        else {
            usage(argv[0]);
            return 2;
        }
        if (++i >= (uint32_t)argc || parse_u32(argv[i], target) != 0) {
            usage(argv[0]);
            return 2;
        }
    }
    if (units == 0 || units > 4096 || preemptions == 0) {
        usage(argv[0]);
        return 2;
    }

    zs_runtime_config_init(&runtime_cfg);
    runtime_cfg.scheduler_enabled = 0;
    runtime_cfg.log_level = ZS_LOG_WARN;
    zrc = zs_runtime_create(&s.rt, &runtime_cfg);
    if (zrc != ZS_OK) return fail_status("runtime create", zrc);
    zrc = zs_device_open(s.rt, "zynq0", &s.dev);
    if (zrc != ZS_OK) { fail_status("open zynq0", zrc); goto out; }

    zs_queue_config_init(&queue_cfg);
    queue_cfg.accelerator = ZS_MMIO_ACCEL;
    queue_cfg.capacity = 2;
    queue_cfg.launch_threshold = 1;
    queue_cfg.batch_size = 1;
    queue_cfg.level = ZS_PREEMPT_RESTORE;
    zrc = zs_queue_create(s.dev, &queue_cfg, &s.q);
    if (zrc != ZS_OK) { fail_status("queue create", zrc); goto out; }
    if (zs_queue_get_preempt_level(s.q) != ZS_PREEMPT_RESTORE) {
        fprintf(stderr, "device did not negotiate checkpoint/restore level\n");
        goto out;
    }
    zrc = zs_buffer_alloc(s.dev, (size_t)units * sizeof(uint32_t), &s.input);
    if (zrc != ZS_OK) { fail_status("input allocation", zrc); goto out; }
    zrc = zs_buffer_alloc(s.dev, sizeof(uint64_t), &s.output);
    if (zrc != ZS_OK) { fail_status("output allocation", zrc); goto out; }

    for (i = 0; i < units; i++) {
        uint32_t value = i * UINT32_C(2654435761) + UINT32_C(17);
        ((uint32_t *)zs_buffer_map(s.input))[i] = value;
        expected += value;
    }
    zrc = zs_buffer_sync_to_device(s.input);
    if (zrc != ZS_OK) { fail_status("input sync", zrc); goto out; }

    zs_job_desc_init(&job);
    job.input = s.input;
    job.output = s.output;
    job.input_bytes = (size_t)units * sizeof(uint32_t);
    job.output_bytes = sizeof(uint64_t);
    job.opcode = ZS_MMIO_OP_SUM;
    job.hints.work_units = units;
    job.timeout_ns = 5 * NS_PER_SECOND;

    begin_ns = monotonic_ns();
    zrc = zs_submit(s.q, &job, &event);
    if (zrc != ZS_OK) { fail_status("clean submit", zrc); goto out; }
    zrc = zs_event_wait(event, 6 * NS_PER_SECOND);
    clean_wall_ns = monotonic_ns() - begin_ns;
    if (zrc != ZS_OK) { fail_status("clean wait", zrc); goto out; }
    zrc = zs_event_get_stats(event, &clean_stats);
    if (zrc != ZS_OK) { fail_status("clean stats", zrc); goto out; }
    zrc = zs_buffer_sync_from_device(s.output);
    if (zrc != ZS_OK) { fail_status("clean output sync", zrc); goto out; }
    clean_result = *(uint64_t *)zs_buffer_map(s.output);
    zs_event_release(event);
    event = NULL;
    if (clean_result != expected) {
        fprintf(stderr, "clean result mismatch: got=%" PRIu64
                        " expected=%" PRIu64 "\n", clean_result, expected);
        goto out;
    }

    *(uint64_t *)zs_buffer_map(s.output) = 0;
    begin_ns = monotonic_ns();
    zrc = zs_submit(s.q, &job, &event);
    if (zrc != ZS_OK) { fail_status("checkpointed submit", zrc); goto out; }
    for (i = 0; i < preemptions; i++) {
        zrc = wait_inflight(s.q, NS_PER_SECOND);
        if (zrc != ZS_OK) { fail_status("wait for live work", zrc); goto out; }
        delay_us(pause_us);
        zrc = zs_queue_suspend(s.q);
        if (zrc != ZS_OK) { fail_status("checkpoint suspend", zrc); goto out; }
        zrc = zs_queue_resume(s.q);
        if (zrc != ZS_OK) { fail_status("checkpoint resume", zrc); goto out; }
    }
    zrc = zs_event_wait(event, 6 * NS_PER_SECOND);
    resumed_wall_ns = monotonic_ns() - begin_ns;
    if (zrc != ZS_OK) { fail_status("checkpointed wait", zrc); goto out; }
    zrc = zs_event_get_stats(event, &resumed_stats);
    if (zrc != ZS_OK) { fail_status("checkpointed stats", zrc); goto out; }
    zrc = zs_buffer_sync_from_device(s.output);
    if (zrc != ZS_OK) { fail_status("checkpointed output sync", zrc); goto out; }
    resumed_result = *(uint64_t *)zs_buffer_map(s.output);

    if (resumed_result != expected || resumed_result != clean_result ||
        resumed_stats.preempt_count != preemptions ||
        resumed_stats.restore_count != preemptions) {
        fprintf(stderr, "checkpoint equivalence failed: result=%" PRIu64
                        " clean=%" PRIu64 " expected=%" PRIu64
                        " preempts=%u restores=%u\n", resumed_result,
                clean_result, expected, resumed_stats.preempt_count,
                resumed_stats.restore_count);
        goto out;
    }
    wall_delta_ns = resumed_wall_ns >= clean_wall_ns
                        ? (int64_t)(resumed_wall_ns - clean_wall_ns)
                        : -(int64_t)(clean_wall_ns - resumed_wall_ns);

    printf("zsched_hil_contract=2 device=zynq0 accelerator=%s units=%u "
           "preemptions=%u\n", ZS_MMIO_ACCEL, units, preemptions);
    printf("result_clean=%" PRIu64 " result_resumed=%" PRIu64
           " reference=%" PRIu64 " equivalent=yes\n",
           clean_result, resumed_result, expected);
    printf("clean_wall_ns=%" PRIu64 " resumed_wall_ns=%" PRIu64
           " wall_delta_ns=%" PRId64 "\n", clean_wall_ns, resumed_wall_ns,
           wall_delta_ns);
    printf("clean_exec_ns=%" PRIu64 " resumed_exec_ns=%" PRIu64 "\n",
           clean_stats.exec_ns, resumed_stats.exec_ns);
    printf("preempt_request_to_quiesced_ns=%" PRIu64
           " checkpoint_export_and_abort_ns=%" PRIu64
           " context_restore_write_ns=%" PRIu64 "\n",
           resumed_stats.preempt_ns, resumed_stats.save_ns,
           resumed_stats.restore_ns);
    printf("control_path_overhead_ns=%" PRIu64 " suspended_ns=%" PRIu64
           " context_bytes=%" PRIu64 "\n",
           resumed_stats.preempt_ns + resumed_stats.save_ns +
               resumed_stats.restore_ns,
           resumed_stats.suspended_ns, resumed_stats.context_bytes);
    printf("RESULT=PASS\n");
    rc = 0;

out:
    if (event != NULL) zs_event_release(event);
    cleanup(&s);
    return rc;
}
