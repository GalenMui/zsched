/* zsched -- ABI-v3 Linux character-driver backend. SPDX-License-Identifier: Apache-2.0 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../driver/zsched_abi.h"
#include "../runtime/internal.h"
#include "mmio.h"

_Static_assert(sizeof(struct zsched_hw_descriptor) == 64, "descriptor ABI drift");
_Static_assert(sizeof(struct zsched_hw_completion) == 64, "completion ABI drift");
_Static_assert(sizeof(struct zsched_info) == 48, "info ABI drift");
_Static_assert(sizeof(struct zsched_submit) == 64, "submit ABI drift");
_Static_assert(sizeof(struct zsched_wait_req) == 64, "wait ABI drift");
_Static_assert(sizeof(struct zsched_queue_state) == 64, "queue state ABI drift");
_Static_assert(sizeof(zs_mmio_context_v1_t) == 64, "context envelope drift");

typedef struct {
    int fd;
    char name[32];
    struct zsched_info info;
    zs_mmio_transport_t transport;
} mmio_device_t;

typedef struct {
    mmio_device_t *dev;
    uint32_t handle;
    void *mapping;
    size_t bytes;
} mmio_buffer_t;

struct zs_hw_queue {
    mmio_device_t *dev;
    pthread_mutex_t mtx;
    pthread_cond_t cv;
    uint32_t id;
    uint32_t ring_entries;
    zs_preempt_level_t level;
    bool deactivated;
    bool restore_pending;
    uint64_t restore_id;
    uint64_t current_id;
};

static int real_open(const char *p, int f) { return open(p, f); }
static int real_close(int fd) { return close(fd); }
static int real_ioctl(int fd, unsigned long r, void *a) { return ioctl(fd, r, a); }
static void *real_mmap(void *a, size_t n, int p, int f, int fd, off_t o)
{ return mmap(a, n, p, f, fd, o); }
static int real_munmap(void *a, size_t n) { return munmap(a, n); }
static const zs_mmio_transport_t g_real_transport = {
    .open_fn = real_open, .close_fn = real_close, .ioctl_fn = real_ioctl,
    .mmap_fn = real_mmap, .munmap_fn = real_munmap,
};
static pthread_mutex_t g_transport_mtx = PTHREAD_MUTEX_INITIALIZER;
static zs_mmio_transport_t g_test_transport;
static bool g_has_test_transport;

void zs_mmio_set_transport_for_test(const zs_mmio_transport_t *t)
{
    pthread_mutex_lock(&g_transport_mtx);
    if (t == NULL) { memset(&g_test_transport, 0, sizeof(g_test_transport)); g_has_test_transport = false; }
    else { g_test_transport = *t; g_has_test_transport = true; }
    pthread_mutex_unlock(&g_transport_mtx);
}

static zs_status_t status_from_errno(int e)
{
    switch (e) {
    case EINVAL: return ZS_ERR_INVALID_ARG;
    case ENOMEM: return ZS_ERR_NOMEM;
    case ENOENT: case ENODEV: case ENXIO: return ZS_ERR_NOT_FOUND;
    case EBUSY: case EAGAIN: case ENOSPC: return ZS_ERR_BUSY;
    case ETIMEDOUT: return ZS_ERR_TIMEOUT;
    case ECANCELED: return ZS_ERR_CANCELLED;
    case EOPNOTSUPP: case ENOTTY: case EPROTO: return ZS_ERR_UNSUPPORTED;
    case EDQUOT: return ZS_ERR_QUOTA;
    default: return ZS_ERR_IO;
    }
}

static zs_status_t mmio_call(mmio_device_t *d, unsigned long r, void *a)
{
    if (d->transport.ioctl_fn(d->fd, r, a) == 0) return ZS_OK;
    return status_from_errno(errno);
}

static uint32_t checksum_context(const zs_mmio_context_v1_t *ctx)
{
    const unsigned char *p = (const unsigned char *)ctx;
    uint32_t h = UINT32_C(2166136261);
    size_t i;
    for (i = 0; i < offsetof(zs_mmio_context_v1_t, checksum); i++) {
        h ^= p[i]; h *= UINT32_C(16777619);
    }
    return h;
}

static uint32_t timeout_ms(uint64_t ns)
{
    uint64_t ms = (ns + UINT64_C(999999)) / UINT64_C(1000000);
    if (ms == 0) ms = 1;
    return ms > UINT32_MAX ? UINT32_MAX : (uint32_t)ms;
}

static zs_status_t mmio_probe(const char *name, void **priv)
{
    mmio_device_t *d;
    zs_mmio_transport_t t;
    const char *path;
    zs_status_t rc;
    if (name == NULL || priv == NULL || strcmp(name, "zynq0") != 0) return ZS_ERR_NOT_FOUND;
    pthread_mutex_lock(&g_transport_mtx);
    t = g_has_test_transport ? g_test_transport : g_real_transport;
    pthread_mutex_unlock(&g_transport_mtx);
    if (t.open_fn == NULL || t.close_fn == NULL || t.ioctl_fn == NULL ||
        t.mmap_fn == NULL || t.munmap_fn == NULL) return ZS_ERR_INVALID_ARG;
    path = getenv(ZS_MMIO_DEVICE_ENV);
    if (path == NULL || path[0] == '\0') path = ZS_MMIO_DEFAULT_DEVICE;
    d = calloc(1, sizeof(*d));
    if (d == NULL) return ZS_ERR_NOMEM;
    d->transport = t;
    d->fd = t.open_fn(path, O_RDWR | O_CLOEXEC);
    if (d->fd < 0) { rc = status_from_errno(errno); free(d); return rc; }
    rc = mmio_call(d, ZSCHED_IOC_INFO, &d->info);
    if (rc != ZS_OK) goto fail;
    if (d->info.abi_version != ZSCHED_ABI_VERSION ||
        d->info.struct_bytes != sizeof(d->info) || d->info.hw_id != ZSCHED_HW_ID ||
        d->info.queue_count == 0 || d->info.queue_count > ZSCHED_MAX_HW_QUEUES ||
        d->info.descriptor_bytes != sizeof(struct zsched_hw_descriptor) ||
        d->info.completion_bytes != sizeof(struct zsched_hw_completion) ||
        d->info.max_level < ZSCHED_LEVEL_RESTORE) { rc = ZS_ERR_UNSUPPORTED; goto fail; }
    (void)snprintf(d->name, sizeof(d->name), "%s", name);
    *priv = d;
    return ZS_OK;
fail:
    (void)t.close_fn(d->fd); free(d); return rc;
}

static void mmio_release(void *priv)
{
    mmio_device_t *d = priv;
    if (d != NULL) { (void)d->transport.close_fn(d->fd); free(d); }
}

static zs_status_t mmio_get_info(void *priv, zs_device_info_t *out)
{
    mmio_device_t *d = priv;
    if (d == NULL || out == NULL) return ZS_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    (void)snprintf(out->name, sizeof(out->name), "%s", d->name);
    (void)snprintf(out->backend, sizeof(out->backend), "driver-ring");
    out->accel_count = 1; out->clock_hz = d->info.clock_hz;
    return ZS_OK;
}

static zs_status_t mmio_list_accels(void *priv, zs_accel_info_t *out,
                                     size_t cap, size_t *count)
{
    mmio_device_t *d = priv;
    if (d == NULL || count == NULL || (cap != 0 && out == NULL)) return ZS_ERR_INVALID_ARG;
    *count = cap == 0 ? 0 : 1;
    if (cap == 0) return ZS_OK;
    memset(out, 0, sizeof(*out));
    (void)snprintf(out->name, sizeof(out->name), "%s", ZS_MMIO_ACCEL);
    out->max_level = ZS_PREEMPT_RESTORE;
    out->queue_depth = 1u << d->info.default_ring_order;
    out->context_bytes = sizeof(zs_mmio_context_v1_t);
    out->safe_point_ns = UINT64_C(1000000000) * ZSCHED_CHUNK_WORDS / d->info.clock_hz;
    out->supports_dynamic_level = 1; out->instance_count = 1;
    return ZS_OK;
}

static zs_status_t mmio_buf_alloc(void *priv, size_t bytes, void **host,
                                   uint64_t *token, void **buf_priv)
{
    mmio_device_t *d = priv;
    mmio_buffer_t *b;
    struct zsched_buf_req req;
    long page_size;
    off_t offset;
    zs_status_t rc;
    if (d == NULL || host == NULL || token == NULL || buf_priv == NULL ||
        bytes == 0 || bytes > UINT32_MAX) return ZS_ERR_INVALID_ARG;
    page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) return ZS_ERR_IO;
    b = calloc(1, sizeof(*b)); if (b == NULL) return ZS_ERR_NOMEM;
    memset(&req, 0, sizeof(req)); req.size = bytes;
    rc = mmio_call(d, ZSCHED_IOC_BUF_ALLOC, &req);
    if (rc != ZS_OK) { free(b); return rc; }
    if (req.handle >= d->info.max_bufs || req.handle > (uint32_t)(INT64_MAX / page_size)) {
        struct zsched_buf_free_req fr = { .handle = req.handle };
        (void)mmio_call(d, ZSCHED_IOC_BUF_FREE, &fr); free(b); return ZS_ERR_OVERFLOW;
    }
    offset = (off_t)req.handle * (off_t)page_size;
    b->mapping = d->transport.mmap_fn(NULL, bytes, PROT_READ | PROT_WRITE,
                                      MAP_SHARED, d->fd, offset);
    if (b->mapping == MAP_FAILED) {
        struct zsched_buf_free_req fr = { .handle = req.handle };
        rc = status_from_errno(errno); (void)mmio_call(d, ZSCHED_IOC_BUF_FREE, &fr); free(b); return rc;
    }
    b->dev = d; b->handle = req.handle; b->bytes = bytes;
    *host = b->mapping; *token = req.handle; *buf_priv = b;
    return ZS_OK;
}

static void mmio_buf_free(void *priv, void *buf_priv)
{
    mmio_device_t *d = priv; mmio_buffer_t *b = buf_priv;
    struct zsched_buf_free_req req;
    if (d == NULL || b == NULL) return;
    req.handle = b->handle; req.reserved = 0;
    (void)d->transport.munmap_fn(b->mapping, b->bytes);
    (void)mmio_call(d, ZSCHED_IOC_BUF_FREE, &req); free(b);
}

static zs_status_t mmio_buf_sync(void *priv, void *buf_priv, uint32_t dir)
{
    mmio_device_t *d = priv; mmio_buffer_t *b = buf_priv;
    struct zsched_sync_req req;
    if (d == NULL || b == NULL) return ZS_ERR_INVALID_ARG;
    memset(&req, 0, sizeof(req)); req.handle = b->handle; req.direction = dir; req.length = b->bytes;
    return mmio_call(d, ZSCHED_IOC_BUF_SYNC, &req);
}
static zs_status_t mmio_buf_sync_to(void *p, void *b) { return mmio_buf_sync(p, b, ZSCHED_SYNC_TO_DEVICE); }
static zs_status_t mmio_buf_sync_from(void *p, void *b) { return mmio_buf_sync(p, b, ZSCHED_SYNC_FROM_DEVICE); }

static uint32_t order_for_depth(mmio_device_t *d, uint32_t depth)
{
    uint32_t order = ZSCHED_MIN_RING_ORDER, entries = 1u << order;
    if (depth == 0) depth = 1u << d->info.default_ring_order;
    while (entries < depth && order < d->info.max_ring_order) { order++; entries <<= 1; }
    return order;
}

static zs_status_t queue_control(zs_hw_queue_t *q, uint32_t op, uint64_t id, uint64_t wait_ns,
                                  struct zsched_queue_control *result)
{
    struct zsched_queue_control req;
    zs_status_t rc;
    memset(&req, 0, sizeof(req)); req.queue_id = q->id; req.op = op;
    req.timeout_ms = timeout_ms(wait_ns); req.cmd_id = id;
    rc = mmio_call(q->dev, ZSCHED_IOC_QUEUE_CONTROL, &req);
    if (result != NULL) *result = req;
    return rc;
}

static zs_status_t mmio_hwq_create(void *priv, const char *accel, uint32_t depth,
                                    zs_hw_queue_t **out)
{
    mmio_device_t *d = priv; zs_hw_queue_t *q; struct zsched_queue_create req;
    zs_status_t rc;
    if (d == NULL || accel == NULL || out == NULL) return ZS_ERR_INVALID_ARG;
    if (strcmp(accel, ZS_MMIO_ACCEL) != 0) return ZS_ERR_NOT_FOUND;
    q = calloc(1, sizeof(*q)); if (q == NULL) return ZS_ERR_NOMEM;
    memset(&req, 0, sizeof(req)); req.queue_id = UINT32_MAX; req.ring_order = order_for_depth(d, depth);
    rc = mmio_call(d, ZSCHED_IOC_QUEUE_CREATE, &req);
    if (rc != ZS_OK) { free(q); return rc; }
    q->dev = d; q->id = req.queue_id; q->ring_entries = req.ring_entries; q->level = ZS_PREEMPT_RESTORE;
    if (pthread_mutex_init(&q->mtx, NULL) != 0 || pthread_cond_init(&q->cv, NULL) != 0) {
        struct zsched_queue_destroy dr = { .queue_id = q->id };
        (void)mmio_call(d, ZSCHED_IOC_QUEUE_DESTROY, &dr); free(q); return ZS_ERR_NOMEM;
    }
    rc = queue_control(q, ZSCHED_QUEUE_ENABLE, 0, 0, NULL);
    if (rc != ZS_OK) {
        struct zsched_queue_destroy dr = { .queue_id = q->id };
        (void)pthread_cond_destroy(&q->cv); (void)pthread_mutex_destroy(&q->mtx);
        (void)mmio_call(d, ZSCHED_IOC_QUEUE_DESTROY, &dr); free(q); return rc;
    }
    *out = q; return ZS_OK;
}

static zs_status_t mmio_reset(zs_hw_queue_t *q);
static void mmio_hwq_destroy(zs_hw_queue_t *q)
{
    struct zsched_queue_destroy req;
    if (q == NULL) return;
    (void)mmio_reset(q); req.queue_id = q->id; req.flags = 0;
    (void)mmio_call(q->dev, ZSCHED_IOC_QUEUE_DESTROY, &req);
    (void)pthread_cond_destroy(&q->cv); (void)pthread_mutex_destroy(&q->mtx); free(q);
}
static zs_preempt_level_t mmio_hwq_max_level(zs_hw_queue_t *q) { (void)q; return ZS_PREEMPT_RESTORE; }
static zs_status_t mmio_hwq_set_level(zs_hw_queue_t *q, zs_preempt_level_t l)
{
    if (q == NULL || l < ZS_PREEMPT_BLOCK || l > ZS_PREEMPT_RESTORE) return ZS_ERR_UNSUPPORTED;
    pthread_mutex_lock(&q->mtx); q->level = l; pthread_mutex_unlock(&q->mtx); return ZS_OK;
}

static zs_status_t mmio_launch(zs_hw_queue_t *q, zs_hw_command_t *cmd)
{
    struct zsched_submit req; uint64_t units; bool resume; zs_status_t rc;
    if (q == NULL || cmd == NULL) return ZS_ERR_INVALID_ARG;
    units = cmd->work_units != 0 ? cmd->work_units : cmd->input_bytes / sizeof(uint32_t);
    if (units == 0 || units > ZSCHED_MAX_INPUT_WORDS || units > UINT32_MAX ||
        cmd->input == NULL || cmd->output == NULL || cmd->input_bytes < units * sizeof(uint32_t) ||
        (cmd->opcode != ZS_MMIO_OP_SUM && cmd->opcode != ZS_MMIO_OP_CRC) ||
        cmd->input_phys >= q->dev->info.max_bufs || cmd->output_phys >= q->dev->info.max_bufs) return ZS_ERR_INVALID_ARG;
    pthread_mutex_lock(&q->mtx);
    if (q->deactivated) { pthread_mutex_unlock(&q->mtx); return ZS_ERR_BUSY; }
    resume = q->restore_pending && q->restore_id == cmd->id;
    pthread_mutex_unlock(&q->mtx);
    if (resume) rc = queue_control(q, ZSCHED_QUEUE_RESUME, cmd->id, 0, NULL);
    else {
        size_t i;
        memset(&req, 0, sizeof(req)); req.queue_id = q->id; req.cmd_id = cmd->id;
        req.opcode = cmd->opcode; req.work_count = (uint32_t)units;
        req.src_handle = (uint32_t)cmd->input_phys; req.dst_handle = (uint32_t)cmd->output_phys;
        req.src_bytes = (uint32_t)cmd->input_bytes; req.dst_bytes = (uint32_t)cmd->output_bytes;
        req.flags = ZS_DESC_F_PREEMPTIBLE;
        for (i = 0; i < 4; i++) req.params[i] = cmd->params[i];
        rc = mmio_call(q->dev, ZSCHED_IOC_SUBMIT, &req);
    }
    if (rc == ZS_OK) {
        pthread_mutex_lock(&q->mtx); q->current_id = cmd->id;
        if (resume) { q->restore_pending = false; q->restore_id = 0; }
        pthread_mutex_unlock(&q->mtx);
    }
    return rc;
}

static zs_status_t mmio_sync(zs_hw_queue_t *q, uint64_t wait_ns)
{
    uint64_t deadline = zs_deadline_ns(wait_ns);
    if (q == NULL) return ZS_ERR_INVALID_ARG;
    for (;;) {
        struct zsched_queue_state s;
        memset(&s, 0, sizeof(s)); s.queue_id = q->id;
        if (mmio_call(q->dev, ZSCHED_IOC_QUEUE_STATE, &s) != ZS_OK) return ZS_ERR_IO;
        if (s.sq_prod == s.sq_cons && (s.state & ZS_QSTATE_RUNNING) == 0) return ZS_OK;
        if (zs_now_ns() >= deadline) return ZS_ERR_TIMEOUT;
        { struct timespec ts = { .tv_sec = 0, .tv_nsec = 1000000L }; (void)nanosleep(&ts, NULL); }
    }
}

static zs_status_t mmio_poll(zs_hw_queue_t *q, zs_completion_t *out, size_t cap,
                              size_t *count, uint64_t wait_ns)
{
    struct zsched_wait_req req; zs_status_t rc;
    if (q == NULL || count == NULL || (cap != 0 && out == NULL)) return ZS_ERR_INVALID_ARG;
    *count = 0; if (cap == 0) return ZS_OK;
    memset(&req, 0, sizeof(req)); req.queue_id = q->id; req.timeout_ms = timeout_ms(wait_ns);
    rc = mmio_call(q->dev, ZSCHED_IOC_WAIT, &req); if (rc != ZS_OK) return rc;
    out[0].id = req.cmd_id;
    out[0].status = req.status == ZSCHED_CPL_SUCCESS ? ZS_OK :
                    (req.status == ZSCHED_CPL_CANCELLED ? ZS_ERR_CANCELLED : ZS_ERR_FAULT);
    out[0].exec_ns = req.exec_cycles * UINT64_C(1000000000) / q->dev->info.clock_hz;
    out[0].work_done = req.work_done; *count = 1;
    pthread_mutex_lock(&q->mtx);
    if (q->current_id == req.cmd_id) q->current_id = 0;
    pthread_cond_broadcast(&q->cv); pthread_mutex_unlock(&q->mtx);
    return ZS_OK;
}

static zs_status_t mmio_deactivate(zs_hw_queue_t *q)
{
    zs_status_t rc;
    if (q == NULL) return ZS_ERR_INVALID_ARG;
    rc = queue_control(q, ZSCHED_QUEUE_DISABLE, 0, 0, NULL);
    if (rc == ZS_OK) { pthread_mutex_lock(&q->mtx); q->deactivated = true; pthread_mutex_unlock(&q->mtx); }
    return rc;
}
static zs_status_t mmio_reactivate(zs_hw_queue_t *q, const zs_cmd_log_t *log)
{
    zs_status_t rc; (void)log;
    if (q == NULL) return ZS_ERR_INVALID_ARG;
    rc = queue_control(q, ZSCHED_QUEUE_ENABLE, 0, 0, NULL);
    if (rc == ZS_OK) { pthread_mutex_lock(&q->mtx); q->deactivated = false; pthread_mutex_unlock(&q->mtx); }
    return rc;
}
static zs_status_t mmio_interrupt(zs_hw_queue_t *q)
{
    if (q == NULL) return ZS_ERR_INVALID_ARG;
    return queue_control(q, ZSCHED_QUEUE_ABORT, 0, 0, NULL);
}
static zs_status_t mmio_restart(zs_hw_queue_t *q, const zs_cmd_log_t *log)
{
    size_t i; if (q == NULL || log == NULL) return ZS_ERR_INVALID_ARG;
    for (i = 0; i < log->count; i++) log->cmds[i]->progress = 0;
    return ZS_OK;
}
static zs_status_t mmio_quiesce(zs_hw_queue_t *q, uint64_t wait_ns)
{
    if (q == NULL) return ZS_ERR_INVALID_ARG;
    return queue_control(q, ZSCHED_QUEUE_PREEMPT, 0, wait_ns, NULL);
}
static zs_status_t mmio_checkpoint(zs_hw_queue_t *q, zs_hw_command_t *cmd)
{
    struct zsched_queue_state s; zs_mmio_context_v1_t *ctx;
    uint64_t units;
    if (q == NULL || cmd == NULL) return ZS_ERR_INVALID_ARG;
    memset(&s, 0, sizeof(s)); s.queue_id = q->id;
    if (mmio_call(q->dev, ZSCHED_IOC_QUEUE_STATE, &s) != ZS_OK) return ZS_ERR_IO;
    if ((s.state & ZS_QSTATE_CTX_VALID) == 0 || s.context_cmd_id != cmd->id ||
        s.context_version != ZSCHED_CONTEXT_VERSION || s.context_accel_id != ZSCHED_ACCEL_ID_SCAN)
        return ZS_ERR_STATE;
    units = cmd->work_units != 0 ? cmd->work_units : cmd->input_bytes / sizeof(uint32_t);
    ctx = calloc(1, sizeof(*ctx)); if (ctx == NULL) return ZS_ERR_NOMEM;
    ctx->magic = ZS_MMIO_CONTEXT_MAGIC; ctx->version = ZS_MMIO_CONTEXT_VERSION;
    ctx->accel_id = ZSCHED_ACCEL_ID_SCAN; ctx->queue_id = q->id; ctx->cmd_id = cmd->id;
    ctx->opcode = cmd->opcode; ctx->work_count = (uint32_t)units; ctx->progress = cmd->progress;
    ctx->checksum = checksum_context(ctx);
    free(cmd->context); cmd->context = ctx; cmd->context_bytes = sizeof(*ctx);
    cmd->context_version = ZS_MMIO_CONTEXT_VERSION;
    return ZS_OK;
}
static zs_status_t mmio_restore(zs_hw_queue_t *q, zs_hw_command_t *cmd)
{
    const zs_mmio_context_v1_t *ctx; uint64_t units;
    if (q == NULL || cmd == NULL || cmd->context == NULL ||
        cmd->context_bytes != sizeof(*ctx) || cmd->context_version != ZS_MMIO_CONTEXT_VERSION)
        return ZS_ERR_UNSUPPORTED;
    ctx = cmd->context; units = cmd->work_units != 0 ? cmd->work_units : cmd->input_bytes / sizeof(uint32_t);
    if (ctx->magic != ZS_MMIO_CONTEXT_MAGIC || ctx->version != ZS_MMIO_CONTEXT_VERSION ||
        ctx->accel_id != ZSCHED_ACCEL_ID_SCAN || ctx->queue_id != q->id || ctx->cmd_id != cmd->id ||
        ctx->opcode != cmd->opcode || ctx->work_count != units || ctx->checksum != checksum_context(ctx))
        return ZS_ERR_UNSUPPORTED;
    pthread_mutex_lock(&q->mtx); q->restore_pending = true; q->restore_id = cmd->id; pthread_mutex_unlock(&q->mtx);
    return ZS_OK;
}
static zs_status_t mmio_cancel(zs_hw_queue_t *q, uint64_t id)
{
    if (q == NULL) return ZS_ERR_INVALID_ARG;
    return queue_control(q, ZSCHED_QUEUE_ABORT, id, 0, NULL);
}
static zs_status_t mmio_reset(zs_hw_queue_t *q)
{
    zs_status_t rc;
    if (q == NULL) return ZS_ERR_INVALID_ARG;
    rc = queue_control(q, ZSCHED_QUEUE_RESET, 0, 0, NULL);
    pthread_mutex_lock(&q->mtx); q->current_id = 0; q->restore_pending = false;
    q->restore_id = 0; q->deactivated = false; pthread_cond_broadcast(&q->cv); pthread_mutex_unlock(&q->mtx);
    return rc;
}
static zs_status_t mmio_progress(zs_hw_queue_t *q, uint32_t *ppm)
{ (void)q; (void)ppm; return ZS_ERR_UNSUPPORTED; }

static const zs_backend_ops_t g_mmio_ops = {
    .name = "driver-ring", .probe = mmio_probe, .release = mmio_release,
    .get_info = mmio_get_info, .list_accels = mmio_list_accels,
    .buf_alloc = mmio_buf_alloc, .buf_free = mmio_buf_free,
    .buf_sync_to_device = mmio_buf_sync_to, .buf_sync_from_device = mmio_buf_sync_from,
    .hwq_create = mmio_hwq_create, .hwq_destroy = mmio_hwq_destroy,
    .hwq_max_level = mmio_hwq_max_level, .hwq_set_level = mmio_hwq_set_level,
    .launch = mmio_launch, .sync = mmio_sync, .poll = mmio_poll,
    .deactivate = mmio_deactivate, .reactivate = mmio_reactivate,
    .interrupt = mmio_interrupt, .restart = mmio_restart,
    .quiesce = mmio_quiesce, .checkpoint = mmio_checkpoint, .restore = mmio_restore,
    .cancel = mmio_cancel, .reset = mmio_reset, .progress = mmio_progress,
};
const zs_backend_ops_t *zs_backend_mmio(void) { return &g_mmio_ops; }
