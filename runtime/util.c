/*
 * zsched — logging, time, enum strings, small containers.
 * SPDX-License-Identifier: Apache-2.0
 */

#define _POSIX_C_SOURCE 200809L

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "internal.h"

/* ------------------------------------------------------------------ */
/* Version                                                             */
/* ------------------------------------------------------------------ */

uint32_t zs_version(void) { return ZS_VERSION; }

const char *zs_version_string(void)
{
    return "0.1.0";
}

/* ------------------------------------------------------------------ */
/* Logging                                                             */
/* ------------------------------------------------------------------ */

static zs_log_level_t g_log_level = ZS_LOG_WARN;
static zs_log_fn g_log_fn;
static void *g_log_user;
static pthread_mutex_t g_log_mtx = PTHREAD_MUTEX_INITIALIZER;

void zs_log_set(zs_log_level_t lvl, zs_log_fn fn, void *user)
{
    pthread_mutex_lock(&g_log_mtx);
    g_log_level = lvl;
    g_log_fn = fn;
    g_log_user = user;
    pthread_mutex_unlock(&g_log_mtx);
}

static const char *level_tag(zs_log_level_t lvl)
{
    switch (lvl) {
    case ZS_LOG_ERROR: return "ERROR";
    case ZS_LOG_WARN:  return "WARN ";
    case ZS_LOG_INFO:  return "INFO ";
    case ZS_LOG_DEBUG: return "DEBUG";
    case ZS_LOG_TRACE: return "TRACE";
    default:           return "?????";
    }
}

void zs_log(zs_log_level_t lvl, const char *fmt, ...)
{
    zs_log_fn fn;
    void *user;
    char buf[512];
    va_list ap;

    pthread_mutex_lock(&g_log_mtx);
    if (lvl > g_log_level) {
        pthread_mutex_unlock(&g_log_mtx);
        return;
    }
    fn = g_log_fn;
    user = g_log_user;
    pthread_mutex_unlock(&g_log_mtx);

    va_start(ap, fmt);
    (void)vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (fn != NULL) {
        fn(lvl, buf, user);
    } else {
        (void)fprintf(stderr, "[zsched %s] %s\n", level_tag(lvl), buf);
    }
}

/* ------------------------------------------------------------------ */
/* Time                                                                */
/* ------------------------------------------------------------------ */

uint64_t zs_now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

uint64_t zs_deadline_ns(uint64_t timeout_ns)
{
    uint64_t now = zs_now_ns();
    uint64_t out;
    if (timeout_ns == UINT64_MAX || zs_add_ovf_u64(now, timeout_ns, &out)) {
        return UINT64_MAX;
    }
    return out;
}

/* ------------------------------------------------------------------ */
/* Enum strings                                                        */
/* ------------------------------------------------------------------ */

const char *zs_status_string(zs_status_t st)
{
    switch (st) {
    case ZS_OK:              return "ok";
    case ZS_ERR_INVALID_ARG: return "invalid argument";
    case ZS_ERR_NOMEM:       return "out of memory";
    case ZS_ERR_NOT_FOUND:   return "not found";
    case ZS_ERR_BUSY:        return "busy";
    case ZS_ERR_TIMEOUT:     return "timeout";
    case ZS_ERR_CANCELLED:   return "cancelled";
    case ZS_ERR_IO:          return "io error";
    case ZS_ERR_UNSUPPORTED: return "unsupported";
    case ZS_ERR_STATE:       return "invalid state";
    case ZS_ERR_OVERFLOW:    return "overflow";
    case ZS_ERR_FAULT:       return "accelerator fault";
    case ZS_ERR_SHUTDOWN:    return "shutting down";
    case ZS_ERR_QUOTA:       return "quota exceeded";
    case ZS_ERR_INFEASIBLE:  return "infeasible";
    default:                 return "unknown status";
    }
}

const char *zs_preempt_level_string(zs_preempt_level_t lvl)
{
    switch (lvl) {
    case ZS_PREEMPT_NONE:       return "none";
    case ZS_PREEMPT_BLOCK:      return "block(Lv1)";
    case ZS_PREEMPT_DEACTIVATE: return "deactivate(Lv2)";
    case ZS_PREEMPT_RESTART:    return "restart(Lv3a)";
    case ZS_PREEMPT_RESTORE:    return "restore(Lv3b)";
    default:                    return "unknown";
    }
}

const char *zs_cmd_state_string(zs_cmd_state_t st)
{
    switch (st) {
    case ZS_CMD_NEW:        return "new";
    case ZS_CMD_PENDING:    return "pending";
    case ZS_CMD_INFLIGHT:   return "inflight";
    case ZS_CMD_RUNNING:    return "running";
    case ZS_CMD_SUSPENDING: return "suspending";
    case ZS_CMD_SUSPENDED:  return "suspended";
    case ZS_CMD_COMPLETED:  return "completed";
    case ZS_CMD_CANCELLED:  return "cancelled";
    case ZS_CMD_FAILED:     return "failed";
    case ZS_CMD_TIMEDOUT:   return "timedout";
    default:                return "unknown";
    }
}

const char *zs_queue_state_string(zs_queue_state_t st)
{
    switch (st) {
    case ZS_QUEUE_IDLE:      return "idle";
    case ZS_QUEUE_READY:     return "ready";
    case ZS_QUEUE_RUNNING:   return "running";
    case ZS_QUEUE_SUSPENDED: return "suspended";
    default:                 return "unknown";
    }
}

/* ------------------------------------------------------------------ */
/* Command state machine                                               */
/* ------------------------------------------------------------------ */

int zs_cmd_state_is_terminal(zs_cmd_state_t st)
{
    return st == ZS_CMD_COMPLETED || st == ZS_CMD_CANCELLED ||
           st == ZS_CMD_FAILED || st == ZS_CMD_TIMEDOUT;
}

int zs_cmd_transition_valid(zs_cmd_state_t from, zs_cmd_state_t to)
{
    if (from < 0 || from >= ZS_CMD_STATE_MAX) return 0;
    if (to < 0 || to >= ZS_CMD_STATE_MAX) return 0;
    if (zs_cmd_state_is_terminal(from)) {
        return 0; /* terminal is absorbing: invariant V-2 */
    }

    switch (from) {
    case ZS_CMD_NEW:
        return to == ZS_CMD_PENDING || to == ZS_CMD_CANCELLED;
    case ZS_CMD_PENDING:
        return to == ZS_CMD_INFLIGHT || to == ZS_CMD_CANCELLED ||
               to == ZS_CMD_TIMEDOUT || to == ZS_CMD_FAILED;
    case ZS_CMD_INFLIGHT:
        return to == ZS_CMD_RUNNING || to == ZS_CMD_SUSPENDING ||
               to == ZS_CMD_COMPLETED || to == ZS_CMD_CANCELLED ||
               to == ZS_CMD_FAILED || to == ZS_CMD_TIMEDOUT ||
               to == ZS_CMD_PENDING; /* Lv2 flush returns it to pending */
    case ZS_CMD_RUNNING:
        return to == ZS_CMD_COMPLETED || to == ZS_CMD_SUSPENDING ||
               to == ZS_CMD_FAILED || to == ZS_CMD_TIMEDOUT ||
               to == ZS_CMD_CANCELLED;
    case ZS_CMD_SUSPENDING:
        return to == ZS_CMD_SUSPENDED || to == ZS_CMD_COMPLETED ||
               to == ZS_CMD_FAILED || to == ZS_CMD_CANCELLED ||
               to == ZS_CMD_TIMEDOUT;
    case ZS_CMD_SUSPENDED:
        return to == ZS_CMD_PENDING || to == ZS_CMD_CANCELLED ||
               to == ZS_CMD_FAILED || to == ZS_CMD_TIMEDOUT;
    default:
        return 0;
    }
}

zs_status_t zs_command_set_state(zs_command_t *c, zs_cmd_state_t to)
{
    if (!zs_cmd_transition_valid(c->state, to)) {
        ZS_ERROR("illegal command transition %s -> %s (cmd %llu)",
                 zs_cmd_state_string(c->state), zs_cmd_state_string(to),
                 (unsigned long long)c->hw.id);
        return ZS_ERR_STATE;
    }
    c->state = to;
    return ZS_OK;
}

/* ------------------------------------------------------------------ */
/* Config defaults                                                     */
/* ------------------------------------------------------------------ */

void zs_hints_init(zs_hints_t *h)
{
    if (h == NULL) return;
    memset(h, 0, sizeof(*h));
    h->priority = ZS_PRIORITY_NORMAL;
    h->sched_class = ZS_CLASS_BEST_EFFORT;
    h->weight = 0; /* 0 => derive from priority; see zs_policy_effective_weight */
    h->preemptible = 1;
}

void zs_runtime_config_init(zs_runtime_config_t *cfg)
{
    if (cfg == NULL) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->log_level = ZS_LOG_WARN;
    cfg->policy = "fifo";
    cfg->scheduler_enabled = 1;
    cfg->tick_ns = 1000000ULL; /* 1 ms */
}

void zs_queue_config_init(zs_queue_config_t *cfg)
{
    if (cfg == NULL) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->capacity = 256;
    cfg->launch_threshold = 4;
    cfg->batch_size = 1;
    cfg->level = ZS_PREEMPT_RESTORE; /* request the best; clamped to backend */
    zs_hints_init(&cfg->hints);
}

void zs_job_desc_init(zs_job_desc_t *job)
{
    if (job == NULL) return;
    memset(job, 0, sizeof(*job));
    zs_hints_init(&job->hints);
}

/* ------------------------------------------------------------------ */
/* Command pool                                                        */
/* ------------------------------------------------------------------ */

zs_status_t zs_cmd_pool_init(zs_cmd_pool_t *p, uint32_t capacity)
{
    size_t bytes;
    uint32_t i;

    if (capacity == 0) return ZS_ERR_INVALID_ARG;
    if (zs_mul_ovf_size((size_t)capacity, sizeof(zs_command_t), &bytes)) {
        return ZS_ERR_OVERFLOW;
    }
    p->storage = calloc(capacity, sizeof(zs_command_t));
    if (p->storage == NULL) return ZS_ERR_NOMEM;

    p->capacity = capacity;
    p->in_use = 0;
    p->free_list = NULL;
    /* Build the free list back-to-front so allocation order is ascending. */
    for (i = capacity; i > 0; i--) {
        p->storage[i - 1].next = p->free_list;
        p->free_list = &p->storage[i - 1];
    }
    return ZS_OK;
}

void zs_cmd_pool_fini(zs_cmd_pool_t *p)
{
    free(p->storage);
    p->storage = NULL;
    p->free_list = NULL;
    p->capacity = 0;
    p->in_use = 0;
}

zs_command_t *zs_cmd_pool_get(zs_cmd_pool_t *p)
{
    zs_command_t *c = p->free_list;
    if (c == NULL) return NULL;
    p->free_list = c->next;
    p->in_use++;
    memset(c, 0, sizeof(*c));
    return c;
}

void zs_cmd_pool_put(zs_cmd_pool_t *p, zs_command_t *c)
{
    /* Context blobs are runtime-owned; releasing here keeps ownership in one
     * place and makes leaks impossible to miss under ASan. */
    free(c->hw.context);
    c->hw.context = NULL;
    c->hw.context_bytes = 0;
    c->next = p->free_list;
    p->free_list = c;
    p->in_use--;
}

/* ------------------------------------------------------------------ */
/* Intrusive list                                                      */
/* ------------------------------------------------------------------ */

void zs_cmd_list_init(zs_cmd_list_t *l)
{
    l->head = NULL;
    l->tail = NULL;
    l->count = 0;
}

void zs_cmd_list_push(zs_cmd_list_t *l, zs_command_t *c)
{
    c->next = NULL;
    if (l->tail != NULL) {
        l->tail->next = c;
    } else {
        l->head = c;
    }
    l->tail = c;
    l->count++;
}

void zs_cmd_list_push_front(zs_cmd_list_t *l, zs_command_t *c)
{
    c->next = l->head;
    l->head = c;
    if (l->tail == NULL) {
        l->tail = c;
    }
    l->count++;
}

zs_command_t *zs_cmd_list_pop(zs_cmd_list_t *l)
{
    zs_command_t *c = l->head;
    if (c == NULL) return NULL;
    l->head = c->next;
    if (l->head == NULL) {
        l->tail = NULL;
    }
    l->count--;
    c->next = NULL;
    return c;
}

bool zs_cmd_list_remove(zs_cmd_list_t *l, zs_command_t *c)
{
    zs_command_t **pp = &l->head;
    zs_command_t *prev = NULL;

    while (*pp != NULL) {
        if (*pp == c) {
            *pp = c->next;
            if (l->tail == c) {
                l->tail = prev;
            }
            l->count--;
            c->next = NULL;
            return true;
        }
        prev = *pp;
        pp = &(*pp)->next;
    }
    return false;
}
