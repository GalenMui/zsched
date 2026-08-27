/* ABI-v3 driver-ring backend tests. SPDX-License-Identifier: Apache-2.0 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../../backends/mmio.h"
#include "../../driver/zsched_abi.h"
#include "../zstest.h"
#include "zsched/zsched.h"

#define FQ_DEPTH (1u << ZSCHED_MAX_RING_ORDER)
typedef struct { void *data; size_t size; bool used; } fake_buffer_t;
typedef struct {
    struct zsched_submit jobs[FQ_DEPTH];
    struct zsched_hw_completion cpls[FQ_DEPTH];
    uint32_t order, entries, prod, cons, cq_prod, cq_cons;
    uint32_t index, crc, safe_cycles, preemptions, restores;
    uint64_t accum, cycles;
    struct zsched_submit current;
    bool created, enabled, active, ctx_valid;
} fake_queue_t;
typedef struct {
    pthread_mutex_t mtx;
    fake_buffer_t bufs[ZSCHED_MAX_BUFS];
    fake_queue_t qs[ZSCHED_MAX_HW_QUEUES];
    unsigned opens, closes;
    bool absent, bad_abi, stall, freeze_after_start, fail_next, malformed_next;
} fake_device_t;
static fake_device_t g = { .mtx = PTHREAD_MUTEX_INITIALIZER };

static int ferr(int e) { errno = e; return -1; }
static uint32_t crc_step(uint32_t crc, uint32_t value)
{
    int bit;
    crc ^= value;
    for (bit = 0; bit < 32; bit++) crc = (crc & 1u) ? (crc >> 1) ^ 0xedb88320u : crc >> 1;
    return crc;
}
static void clear_fake(void)
{
    uint32_t i;
    pthread_mutex_lock(&g.mtx);
    for (i = 0; i < ZSCHED_MAX_BUFS; i++) free(g.bufs[i].data);
    memset(g.bufs, 0, sizeof(g.bufs)); memset(g.qs, 0, sizeof(g.qs));
    g.absent = false; g.bad_abi = false; g.stall = false;
    g.freeze_after_start = false;
    g.fail_next = false; g.malformed_next = false;
    pthread_mutex_unlock(&g.mtx);
}
/* Injection flags are read by the poller thread under g.mtx, so the main
 * thread must publish them under the same lock to stay TSan-clean. */
static void fake_set_flag(bool *field, bool value)
{
    pthread_mutex_lock(&g.mtx);
    *field = value;
    pthread_mutex_unlock(&g.mtx);
}
static int f_open(const char *path, int flags)
{
    (void)flags;
    pthread_mutex_lock(&g.mtx);
    if (g.absent || strcmp(path, ZS_MMIO_DEFAULT_DEVICE) != 0) {
        pthread_mutex_unlock(&g.mtx); return ferr(ENOENT);
    }
    g.opens++; pthread_mutex_unlock(&g.mtx); return 77;
}
static int f_close(int fd)
{
    if (fd != 77) return ferr(EBADF);
    pthread_mutex_lock(&g.mtx); g.closes++; pthread_mutex_unlock(&g.mtx); return 0;
}
static int f_info(void *arg)
{
    struct zsched_info *i = arg;
    memset(i, 0, sizeof(*i));
    i->abi_version = g.bad_abi ? ZSCHED_ABI_VERSION + 1u : ZSCHED_ABI_VERSION;
    i->struct_bytes = sizeof(*i); i->hw_id = ZSCHED_HW_ID;
    i->max_level = ZSCHED_LEVEL_RESTORE; i->queue_count = ZSCHED_MAX_HW_QUEUES;
    i->default_ring_order = ZSCHED_DEFAULT_RING_ORDER;
    i->max_ring_order = ZSCHED_MAX_RING_ORDER; i->max_bufs = ZSCHED_MAX_BUFS;
    i->descriptor_bytes = sizeof(struct zsched_hw_descriptor);
    i->completion_bytes = sizeof(struct zsched_hw_completion);
    i->clock_hz = ZSCHED_CLOCK_HZ; return 0;
}
static int f_buf_alloc(void *arg)
{
    struct zsched_buf_req *r = arg; uint32_t i;
    if (!r->size || r->flags) return ferr(EINVAL);
    for (i = 0; i < ZSCHED_MAX_BUFS; i++) if (!g.bufs[i].used) {
        g.bufs[i].data = calloc(1, (size_t)r->size);
        if (!g.bufs[i].data) return ferr(ENOMEM);
        g.bufs[i].size = (size_t)r->size; g.bufs[i].used = true;
        r->handle = i; r->phys = 0; return 0;
    }
    return ferr(ENOSPC);
}
static int f_buf_free(void *arg)
{
    struct zsched_buf_free_req *r = arg;
    if (r->handle >= ZSCHED_MAX_BUFS || !g.bufs[r->handle].used) return ferr(EINVAL);
    free(g.bufs[r->handle].data); memset(&g.bufs[r->handle], 0, sizeof(g.bufs[r->handle])); return 0;
}
static int f_qcreate(void *arg)
{
    struct zsched_queue_create *r = arg; uint32_t id;
    if (r->ring_order < ZSCHED_MIN_RING_ORDER || r->ring_order > ZSCHED_MAX_RING_ORDER) return ferr(EINVAL);
    if (r->queue_id == UINT32_MAX) {
        for (id = 0; id < ZSCHED_MAX_HW_QUEUES && g.qs[id].created; id++) { }
    } else id = r->queue_id;
    if (id >= ZSCHED_MAX_HW_QUEUES) return ferr(ENOSPC);
    if (g.qs[id].created) return ferr(EBUSY);
    memset(&g.qs[id], 0, sizeof(g.qs[id]));
    g.qs[id].created = true; g.qs[id].order = r->ring_order;
    g.qs[id].entries = 1u << r->ring_order; g.qs[id].crc = UINT32_MAX;
    r->queue_id = id; r->ring_entries = g.qs[id].entries;
    r->descriptor_bytes = 64; r->completion_bytes = 64; return 0;
}
static int f_qdestroy(void *arg)
{
    struct zsched_queue_destroy *r = arg;
    if (r->queue_id >= ZSCHED_MAX_HW_QUEUES || !g.qs[r->queue_id].created) return ferr(EINVAL);
    if (g.qs[r->queue_id].active || g.qs[r->queue_id].prod != g.qs[r->queue_id].cons) return ferr(EBUSY);
    memset(&g.qs[r->queue_id], 0, sizeof(g.qs[r->queue_id])); return 0;
}
static int f_submit(void *arg)
{
    const struct zsched_submit *r = arg; fake_queue_t *q;
    if (r->queue_id >= ZSCHED_MAX_HW_QUEUES) return ferr(EINVAL);
    q = &g.qs[r->queue_id];
    if (!q->created || !q->enabled) return ferr(EBUSY);
    if (r->src_handle >= ZSCHED_MAX_BUFS || r->dst_handle >= ZSCHED_MAX_BUFS ||
        !g.bufs[r->src_handle].used || !g.bufs[r->dst_handle].used ||
        !r->work_count || (r->opcode != ZS_MMIO_OP_SUM && r->opcode != ZS_MMIO_OP_CRC)) return ferr(EINVAL);
    if ((uint32_t)(q->prod - q->cons) >= q->entries) return ferr(EAGAIN);
    q->jobs[q->prod & (FQ_DEPTH - 1u)] = *r; q->prod++; return 0;
}
static void complete_current(uint32_t qid, uint16_t status, uint32_t error)
{
    fake_queue_t *q = &g.qs[qid]; struct zsched_hw_completion *c;
    uint32_t *out = g.bufs[q->current.dst_handle].data;
    if (status == ZSCHED_CPL_SUCCESS) {
        if (q->current.opcode == ZS_MMIO_OP_SUM) { out[0] = (uint32_t)q->accum; out[1] = (uint32_t)(q->accum >> 32); }
        else out[0] = ~q->crc;
    }
    c = &q->cpls[q->cq_prod & (FQ_DEPTH - 1u)]; memset(c, 0, sizeof(*c));
    c->version = g.malformed_next ? 99u : ZSCHED_COMPLETION_VERSION;
    c->queue_id = (uint16_t)qid; c->status = status; c->cmd_id = q->current.cmd_id;
    c->exec_cycles = q->cycles; c->work_done = q->index;
    c->safe_point_cycles = q->safe_cycles; c->preemptions = q->preemptions;
    c->restores = q->restores; c->error_code = error; c->sequence = q->cq_prod;
    g.malformed_next = false; q->cq_prod++; q->active = false;
    q->ctx_valid = false; memset(&q->current, 0, sizeof(q->current));
}
static void progress_queue(uint32_t qid)
{
    fake_queue_t *q = &g.qs[qid]; uint32_t n;
    if (g.stall || !q->enabled) return;
    if (!q->active && !q->ctx_valid && q->cons != q->prod) {
        q->current = q->jobs[q->cons & (FQ_DEPTH - 1u)]; q->cons++;
        if (q->current.flags & ZS_DESC_F_CANCELLED) { complete_current(qid, ZSCHED_CPL_CANCELLED, 0); return; }
        q->index = 0; q->accum = 0; q->crc = UINT32_MAX; q->cycles = 0; q->active = true;
    }
    if (!q->active) return;
    if (g.freeze_after_start) return;
    for (n = 0; n < 16 && q->index < q->current.work_count; n++) {
        const uint32_t *in = g.bufs[q->current.src_handle].data;
        uint32_t v = in[q->index++];
        if (q->current.opcode == ZS_MMIO_OP_SUM) q->accum += v; else q->crc = crc_step(q->crc, v);
        q->cycles++;
    }
    if (q->index == q->current.work_count) {
        uint32_t e = g.fail_next ? ZSCHED_HWERR_BAD_DESCRIPTOR : 0;
        uint16_t s = g.fail_next ? ZSCHED_CPL_ERROR : ZSCHED_CPL_SUCCESS;
        g.fail_next = false; complete_current(qid, s, e);
    }
}
static int f_qcontrol(void *arg)
{
    struct zsched_queue_control *r = arg; fake_queue_t *q;
    if (r->queue_id >= ZSCHED_MAX_HW_QUEUES || !g.qs[r->queue_id].created) return ferr(EINVAL);
    q = &g.qs[r->queue_id];
    switch (r->op) {
    case ZSCHED_QUEUE_DISABLE: q->enabled = false; break;
    case ZSCHED_QUEUE_ENABLE: q->enabled = true; break;
    case ZSCHED_QUEUE_PREEMPT:
        if (!q->active) return ferr(EBUSY);
        while (q->index < q->current.work_count && (q->index & 63u)) {
            const uint32_t *in = g.bufs[q->current.src_handle].data; uint32_t v = in[q->index++];
            if (q->current.opcode == ZS_MMIO_OP_SUM) q->accum += v; else q->crc = crc_step(q->crc, v);
            q->cycles++; q->safe_cycles++;
        }
        if (q->index == q->current.work_count) { complete_current(r->queue_id, ZSCHED_CPL_SUCCESS, 0); return ferr(EBUSY); }
        q->active = false; q->ctx_valid = true; q->preemptions++; break;
    case ZSCHED_QUEUE_RESUME:
        if (!q->ctx_valid || q->current.cmd_id != r->cmd_id) return ferr(ESTALE);
        q->ctx_valid = false; q->active = true; q->enabled = true; q->restores++; break;
    case ZSCHED_QUEUE_ABORT:
        if (q->active && (!r->cmd_id || q->current.cmd_id == r->cmd_id)) complete_current(r->queue_id, ZSCHED_CPL_CANCELLED, 0);
        else {
            uint32_t n;
            bool found = false;
            for (n = q->cons; n != q->prod; n++) {
                struct zsched_submit *job = &q->jobs[n & (FQ_DEPTH - 1u)];
                if (job->cmd_id == r->cmd_id) {
                    job->flags |= ZS_DESC_F_CANCELLED;
                    found = true;
                    break;
                }
            }
            if (!found) return ferr(ENOENT);
        }
        break;
    case ZSCHED_QUEUE_RESET:
        q->active = false; q->ctx_valid = false; q->prod = q->cons = q->cq_prod = q->cq_cons = 0; q->enabled = true; break;
    default: return ferr(EINVAL);
    }
    r->state = (q->enabled ? ZS_QSTATE_ENABLED : 0) | (q->active ? ZS_QSTATE_RUNNING : 0) |
               (q->ctx_valid ? ZS_QSTATE_QUIESCED | ZS_QSTATE_CTX_VALID : 0);
    r->safe_point_cycles = q->safe_cycles; return 0;
}
static int f_qstate(void *arg)
{
    struct zsched_queue_state *s = arg; fake_queue_t *q;
    if (s->queue_id >= ZSCHED_MAX_HW_QUEUES || !g.qs[s->queue_id].created) return ferr(EINVAL);
    q = &g.qs[s->queue_id]; memset((char *)s + sizeof(s->queue_id), 0, sizeof(*s) - sizeof(s->queue_id));
    s->state = (q->enabled ? ZS_QSTATE_ENABLED : 0) | (q->active ? ZS_QSTATE_RUNNING : 0) |
               (q->ctx_valid ? ZS_QSTATE_QUIESCED | ZS_QSTATE_CTX_VALID : 0);
    s->ring_entries = q->entries; s->sq_prod = q->prod; s->sq_cons = q->cons;
    s->cq_prod = q->cq_prod; s->cq_cons = q->cq_cons; s->current_cmd_id = q->current.cmd_id;
    if (q->ctx_valid) { s->context_version = ZSCHED_CONTEXT_VERSION; s->context_cmd_id = q->current.cmd_id; s->context_accel_id = ZSCHED_ACCEL_ID_SCAN; }
    return 0;
}
static int f_wait(void *arg)
{
    struct zsched_wait_req *r = arg; fake_queue_t *q; struct timespec ts = { 0, 200000L };
    if (r->queue_id >= ZSCHED_MAX_HW_QUEUES || !g.qs[r->queue_id].created) return ferr(EINVAL);
    q = &g.qs[r->queue_id]; progress_queue(r->queue_id);
    if (q->cq_cons == q->cq_prod) { pthread_mutex_unlock(&g.mtx); (void)nanosleep(&ts, NULL); pthread_mutex_lock(&g.mtx); return ferr(ETIMEDOUT); }
    {
        struct zsched_hw_completion c = q->cpls[q->cq_cons & (FQ_DEPTH - 1u)]; q->cq_cons++;
        if (c.version != ZSCHED_COMPLETION_VERSION) return ferr(EPROTO);
        r->status = c.status; r->error_code = c.error_code; r->cmd_id = c.cmd_id;
        r->exec_cycles = c.exec_cycles; r->work_done = c.work_done; r->safe_point_cycles = c.safe_point_cycles;
        r->preemptions = c.preemptions; r->restores = c.restores; r->sequence = c.sequence;
    }
    return 0;
}
static int f_ioctl(int fd, unsigned long request, void *arg)
{
    int rc;
    if (fd != 77 || arg == NULL) return ferr(EINVAL);
    pthread_mutex_lock(&g.mtx);
    if (request == ZSCHED_IOC_INFO) rc = f_info(arg);
    else if (request == ZSCHED_IOC_BUF_ALLOC) rc = f_buf_alloc(arg);
    else if (request == ZSCHED_IOC_BUF_FREE) rc = f_buf_free(arg);
    else if (request == ZSCHED_IOC_BUF_SYNC) rc = 0;
    else if (request == ZSCHED_IOC_QUEUE_CREATE) rc = f_qcreate(arg);
    else if (request == ZSCHED_IOC_QUEUE_DESTROY) rc = f_qdestroy(arg);
    else if (request == ZSCHED_IOC_QUEUE_CONTROL) rc = f_qcontrol(arg);
    else if (request == ZSCHED_IOC_SUBMIT) rc = f_submit(arg);
    else if (request == ZSCHED_IOC_WAIT) rc = f_wait(arg);
    else if (request == ZSCHED_IOC_QUEUE_STATE) rc = f_qstate(arg);
    else rc = ferr(ENOTTY);
    pthread_mutex_unlock(&g.mtx); return rc;
}
static void *f_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset)
{
    long page = sysconf(_SC_PAGESIZE); uint32_t h;
    (void)addr; (void)prot; (void)flags;
    if (fd != 77 || page <= 0 || offset < 0 || offset % page) { errno = EINVAL; return MAP_FAILED; }
    h = (uint32_t)(offset / page);
    if (h >= ZSCHED_MAX_BUFS || !g.bufs[h].used || length > g.bufs[h].size) { errno = EINVAL; return MAP_FAILED; }
    return g.bufs[h].data;
}
static int f_munmap(void *addr, size_t length) { (void)addr; (void)length; return 0; }
static const zs_mmio_transport_t transport = {
    .open_fn = f_open, .close_fn = f_close, .ioctl_fn = f_ioctl,
    .mmap_fn = f_mmap, .munmap_fn = f_munmap,
};

typedef struct { zs_runtime_t *rt; zs_device_t *dev; zs_queue_t *q; zs_buffer_t *in, *out; } stack_t;
static zs_status_t make_stack(stack_t *s, size_t words)
{
    zs_runtime_config_t rcfg; zs_queue_config_t qcfg; zs_status_t rc;
    memset(s, 0, sizeof(*s)); zs_runtime_config_init(&rcfg); rcfg.log_level = ZS_LOG_NONE; rcfg.scheduler_enabled = 0;
    if ((rc = zs_runtime_create(&s->rt, &rcfg)) != ZS_OK) return rc;
    if ((rc = zs_device_open(s->rt, "zynq0", &s->dev)) != ZS_OK) return rc;
    zs_queue_config_init(&qcfg); qcfg.accelerator = ZS_MMIO_ACCEL; qcfg.capacity = 16; qcfg.launch_threshold = 4; qcfg.level = ZS_PREEMPT_RESTORE;
    if ((rc = zs_queue_create(s->dev, &qcfg, &s->q)) != ZS_OK) return rc;
    if ((rc = zs_buffer_alloc(s->dev, words * sizeof(uint32_t), &s->in)) != ZS_OK) return rc;
    return zs_buffer_alloc(s->dev, sizeof(uint64_t), &s->out);
}
static void destroy_stack(stack_t *s)
{
    if (s->q) ZST_CHECK_OK(zs_queue_destroy(s->q));
    if (s->in) ZST_CHECK_OK(zs_buffer_free(s->in));
    if (s->out) ZST_CHECK_OK(zs_buffer_free(s->out));
    if (s->dev) ZST_CHECK_OK(zs_device_close(s->dev));
    if (s->rt) ZST_CHECK_OK(zs_runtime_destroy(s->rt));
}
static uint64_t fill(stack_t *s, size_t words)
{
    uint32_t *p = zs_buffer_map(s->in); uint64_t sum = 0; size_t i;
    for (i = 0; i < words; i++) { p[i] = (uint32_t)(i * 2654435761u + 17u); sum += p[i]; }
    return sum;
}
static bool wait_fake_active(uint32_t qid)
{
    struct timespec pause = { 0, 1000000L };
    unsigned attempts;
    for (attempts = 0; attempts < 2000; attempts++) {
        bool active;
        pthread_mutex_lock(&g.mtx);
        active = qid < ZSCHED_MAX_HW_QUEUES && g.qs[qid].active;
        pthread_mutex_unlock(&g.mtx);
        if (active) return true;
        (void)nanosleep(&pause, NULL);
    }
    return false;
}

ZST_CASE(abi_v3_layout_is_fixed)
{
    ZST_CHECK_EQ_I(ZSCHED_ABI_VERSION, 3); ZST_CHECK_EQ_I(sizeof(struct zsched_hw_descriptor), 64);
    ZST_CHECK_EQ_I(sizeof(struct zsched_hw_completion), 64); ZST_CHECK_EQ_I(sizeof(struct zsched_info), 48);
    ZST_CHECK_EQ_I(sizeof(struct zsched_submit), 64); ZST_CHECK_EQ_I(sizeof(struct zsched_wait_req), 64);
    ZST_CHECK_EQ_I(sizeof(struct zsched_queue_state), 64); ZST_CHECK_EQ_I(sizeof(zs_mmio_context_v1_t), 64);
}
ZST_CASE(abi_mismatch_is_rejected)
{
    zs_runtime_t *rt = NULL; zs_device_t *dev = NULL; zs_runtime_config_t c;
    zs_runtime_config_init(&c); c.log_level = ZS_LOG_NONE; fake_set_flag(&g.bad_abi, true);
    ZST_CHECK_OK(zs_runtime_create(&rt, &c)); ZST_CHECK_EQ_I(zs_device_open(rt, "zynq0", &dev), ZS_ERR_UNSUPPORTED);
    ZST_CHECK_OK(zs_runtime_destroy(rt)); fake_set_flag(&g.bad_abi, false);
}
ZST_CASE(four_queues_and_invalid_fifth)
{
    const zs_backend_ops_t *ops = zs_backend_mmio(); void *d = NULL; zs_hw_queue_t *q[5] = { 0 }; size_t i;
    ZST_CHECK_OK(ops->probe("zynq0", &d));
    for (i = 0; i < 4; i++) ZST_CHECK_OK(ops->hwq_create(d, ZS_MMIO_ACCEL, 4, &q[i]));
    ZST_CHECK_EQ_I(ops->hwq_create(d, ZS_MMIO_ACCEL, 4, &q[4]), ZS_ERR_BUSY);
    for (i = 0; i < 4; i++) ops->hwq_destroy(q[i]);
    ops->release(d);
}
ZST_CASE(invalid_queue_buffer_and_ring_full_are_rejected)
{
    struct zsched_submit s; struct zsched_queue_create qc; struct zsched_buf_req b; int i;
    memset(&s, 0, sizeof(s)); s.queue_id = 9; ZST_CHECK_EQ_I(f_ioctl(77, ZSCHED_IOC_SUBMIT, &s), -1); ZST_CHECK_EQ_I(errno, EINVAL);
    memset(&qc, 0, sizeof(qc)); qc.queue_id = UINT32_MAX; qc.ring_order = 2; ZST_CHECK_EQ_I(f_ioctl(77, ZSCHED_IOC_QUEUE_CREATE, &qc), 0);
    { struct zsched_queue_control c = { .queue_id = qc.queue_id, .op = ZSCHED_QUEUE_ENABLE }; ZST_CHECK_EQ_I(f_ioctl(77, ZSCHED_IOC_QUEUE_CONTROL, &c), 0); }
    memset(&b, 0, sizeof(b)); b.size = 1024; ZST_CHECK_EQ_I(f_ioctl(77, ZSCHED_IOC_BUF_ALLOC, &b), 0);
    memset(&s, 0, sizeof(s)); s.queue_id = qc.queue_id; s.opcode = 2; s.work_count = 4; s.src_handle = b.handle; s.dst_handle = ZSCHED_MAX_BUFS; s.src_bytes = 16; s.dst_bytes = 8;
    ZST_CHECK_EQ_I(f_ioctl(77, ZSCHED_IOC_SUBMIT, &s), -1); ZST_CHECK_EQ_I(errno, EINVAL);
    s.dst_handle = b.handle;
    for (i = 0; i < 4; i++) { s.cmd_id = (uint64_t)i + 1; ZST_CHECK_EQ_I(f_ioctl(77, ZSCHED_IOC_SUBMIT, &s), 0); }
    s.cmd_id = 9; ZST_CHECK_EQ_I(f_ioctl(77, ZSCHED_IOC_SUBMIT, &s), -1); ZST_CHECK_EQ_I(errno, EAGAIN);
    { struct zsched_queue_control c = { .queue_id = qc.queue_id, .op = ZSCHED_QUEUE_RESET }; ZST_CHECK_EQ_I(f_ioctl(77, ZSCHED_IOC_QUEUE_CONTROL, &c), 0); }
    { struct zsched_queue_destroy d = { .queue_id = qc.queue_id }; ZST_CHECK_EQ_I(f_ioctl(77, ZSCHED_IOC_QUEUE_DESTROY, &d), 0); }
    { struct zsched_buf_free_req f = { .handle = b.handle }; ZST_CHECK_EQ_I(f_ioctl(77, ZSCHED_IOC_BUF_FREE, &f), 0); }
}
ZST_CASE(queue_suspend_resume_exact_result_and_context_tag)
{
    enum { WORDS = 512 }; stack_t s; zs_job_desc_t j; zs_event_t *e = NULL; zs_cmd_stats_t st; uint64_t expected;
    ZST_CHECK_OK(make_stack(&s, WORDS)); expected = fill(&s, WORDS); zs_job_desc_init(&j);
    j.input = s.in; j.output = s.out; j.opcode = ZS_MMIO_OP_SUM; j.hints.work_units = WORDS;
    fake_set_flag(&g.freeze_after_start, true);
    ZST_CHECK_OK(zs_submit(s.q, &j, &e));
    ZST_CHECK(wait_fake_active(0));
    ZST_CHECK_OK(zs_queue_suspend(s.q)); ZST_CHECK_OK(zs_queue_resume(s.q));
    fake_set_flag(&g.freeze_after_start, false);
    ZST_CHECK_OK(zs_event_wait(e, UINT64_C(5000000000))); ZST_CHECK_EQ_I(*(uint64_t *)zs_buffer_map(s.out), expected);
    ZST_CHECK_OK(zs_event_get_stats(e, &st)); ZST_CHECK_EQ_I(st.preempt_count, 1); ZST_CHECK_EQ_I(st.restore_count, 1); ZST_CHECK_EQ_I(st.context_bytes, 64);
    zs_event_release(e); destroy_stack(&s);
}
ZST_CASE(timeout_error_repeated_wait_and_malformed_completion)
{
    enum { WORDS = 128 }; stack_t s; zs_job_desc_t j; zs_event_t *e = NULL;
    ZST_CHECK_OK(make_stack(&s, WORDS)); (void)fill(&s, WORDS); zs_job_desc_init(&j);
    j.input = s.in; j.output = s.out; j.opcode = 2; j.hints.work_units = WORDS; j.timeout_ns = UINT64_C(5000000);
    fake_set_flag(&g.stall, true); ZST_CHECK_OK(zs_submit(s.q, &j, &e)); ZST_CHECK_EQ_I(zs_event_wait(e, UINT64_C(2000000000)), ZS_ERR_TIMEOUT); zs_event_release(e); fake_set_flag(&g.stall, false);
    j.timeout_ns = 0; fake_set_flag(&g.fail_next, true); ZST_CHECK_OK(zs_submit(s.q, &j, &e)); ZST_CHECK_EQ_I(zs_event_wait(e, UINT64_C(2000000000)), ZS_ERR_FAULT);
    ZST_CHECK_EQ_I(zs_event_wait(e, 0), ZS_ERR_FAULT); zs_event_release(e);
    fake_set_flag(&g.malformed_next, true); ZST_CHECK_OK(zs_submit(s.q, &j, &e)); ZST_CHECK_EQ_I(zs_event_wait(e, UINT64_C(2000000000)), ZS_ERR_TIMEOUT); zs_event_release(e);
    destroy_stack(&s);
}
ZST_CASE(corrupt_context_is_rejected_before_resume)
{
    const zs_backend_ops_t *ops = zs_backend_mmio(); void *d = NULL, *ip = NULL, *op = NULL, *in = NULL, *out = NULL;
    uint64_t it = 0, ot = 0; zs_hw_queue_t *q = NULL; zs_hw_command_t c;
    memset(&c, 0, sizeof(c)); ZST_CHECK_OK(ops->probe("zynq0", &d));
    ZST_CHECK_OK(ops->buf_alloc(d, 512, &in, &it, &ip)); ZST_CHECK_OK(ops->buf_alloc(d, 8, &out, &ot, &op));
    ZST_CHECK_OK(ops->hwq_create(d, ZS_MMIO_ACCEL, 4, &q)); c.id = 77; c.opcode = 2; c.input = in; c.output = out;
    c.input_phys = it; c.output_phys = ot; c.input_bytes = 512; c.output_bytes = 8; c.work_units = 128;
    ZST_CHECK_OK(ops->launch(q, &c)); { zs_completion_t x; size_t n; ZST_CHECK_EQ_I(ops->poll(q, &x, 1, &n, 1), ZS_ERR_TIMEOUT); }
    ZST_CHECK_OK(ops->quiesce(q, UINT64_C(1000000))); ZST_CHECK_OK(ops->checkpoint(q, &c));
    ((zs_mmio_context_v1_t *)c.context)->cmd_id++; ZST_CHECK_EQ_I(ops->restore(q, &c), ZS_ERR_UNSUPPORTED);
    free(c.context); ops->hwq_destroy(q); ops->buf_free(d, op); ops->buf_free(d, ip); ops->release(d);
}

int main(void)
{
    zs_mmio_set_transport_for_test(&transport); clear_fake();
    ZST_SUITE_BEGIN("ABI-v3 queue driver backend");
    ZST_RUN(abi_v3_layout_is_fixed); ZST_RUN(abi_mismatch_is_rejected);
    ZST_RUN(four_queues_and_invalid_fifth); ZST_RUN(invalid_queue_buffer_and_ring_full_are_rejected);
    ZST_RUN(queue_suspend_resume_exact_result_and_context_tag);
    ZST_RUN(timeout_error_repeated_wait_and_malformed_completion);
    ZST_RUN(corrupt_context_is_rejected_before_resume);
    clear_fake(); zs_mmio_set_transport_for_test(NULL); ZST_SUITE_END();
}
