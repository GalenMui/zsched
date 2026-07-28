/*
 * zsched — policy registry and shared helpers.
 * SPDX-License-Identifier: Apache-2.0
 */

#define _POSIX_C_SOURCE 200809L

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "zsched/policy.h"

#define ZS_MAX_POLICIES 24

static const zs_policy_ops_t *g_policies[ZS_MAX_POLICIES];
static size_t g_policy_count;
static pthread_mutex_t g_policy_mtx = PTHREAD_MUTEX_INITIALIZER;

zs_status_t zs_policy_register(const zs_policy_ops_t *ops)
{
    size_t i;

    if (ops == NULL || ops->name == NULL || ops->create == NULL ||
        ops->destroy == NULL || ops->schedule == NULL) {
        return ZS_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&g_policy_mtx);
    for (i = 0; i < g_policy_count; i++) {
        if (strcmp(g_policies[i]->name, ops->name) == 0) {
            pthread_mutex_unlock(&g_policy_mtx);
            return ZS_ERR_BUSY;
        }
    }
    if (g_policy_count >= ZS_MAX_POLICIES) {
        pthread_mutex_unlock(&g_policy_mtx);
        return ZS_ERR_NOMEM;
    }
    g_policies[g_policy_count++] = ops;
    pthread_mutex_unlock(&g_policy_mtx);
    return ZS_OK;
}

const zs_policy_ops_t *zs_policy_find(const char *name)
{
    size_t i;
    const zs_policy_ops_t *found = NULL;

    if (name == NULL) return NULL;
    pthread_mutex_lock(&g_policy_mtx);
    for (i = 0; i < g_policy_count; i++) {
        if (strcmp(g_policies[i]->name, name) == 0) {
            found = g_policies[i];
            break;
        }
    }
    pthread_mutex_unlock(&g_policy_mtx);
    return found;
}

size_t zs_policy_count(void)
{
    size_t n;
    pthread_mutex_lock(&g_policy_mtx);
    n = g_policy_count;
    pthread_mutex_unlock(&g_policy_mtx);
    return n;
}

const zs_policy_ops_t *zs_policy_at(size_t idx)
{
    const zs_policy_ops_t *p = NULL;
    pthread_mutex_lock(&g_policy_mtx);
    if (idx < g_policy_count) p = g_policies[idx];
    pthread_mutex_unlock(&g_policy_mtx);
    return p;
}

/* ------------------------------------------------------------------ */
/* Shared helpers                                                      */
/* ------------------------------------------------------------------ */

uint32_t zs_policy_effective_weight(const zs_sched_entity_t *e)
{
    static const uint32_t by_priority[ZS_PRIORITY_MAX] = { 1, 2, 4, 8, 16 };

    /* An explicit weight always wins, including weight == 1. Only a zero
     * weight means "unspecified", in which case priority sets the share. */
    if (e->weight != 0) return e->weight;
    if (e->priority < ZS_PRIORITY_MAX) return by_priority[e->priority];
    return 1;
}

uint64_t zs_policy_remaining_ns(const zs_sched_entity_t *e)
{
    uint64_t n = (uint64_t)e->pending + (uint64_t)e->inflight;
    if (e->estimated_ns == 0) return 0;
    /* Saturating: a client claiming an absurd estimate must not wrap. */
    if (n != 0 && e->estimated_ns > UINT64_MAX / n) return UINT64_MAX;
    return n * e->estimated_ns;
}

int64_t zs_policy_laxity_ns(const zs_sched_entity_t *e, uint64_t now_ns)
{
    uint64_t remaining;

    if (e->deadline_ns == 0) return INT64_MAX;
    remaining = zs_policy_remaining_ns(e);
    if (e->deadline_ns <= now_ns) return INT64_MIN / 2; /* already late */
    {
        uint64_t slack = e->deadline_ns - now_ns;
        if (remaining >= slack) {
            uint64_t over = remaining - slack;
            if (over > (uint64_t)INT64_MAX) return INT64_MIN / 2;
            return -(int64_t)over;
        }
        {
            uint64_t v = slack - remaining;
            return v > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)v;
        }
    }
}

zs_status_t zs_policy_emit_exclusive(const zs_sched_snapshot_t *snap,
                                     uint64_t winner_id,
                                     zs_sched_decision_t *out, size_t cap,
                                     size_t *count)
{
    size_t i;
    size_t n = 0;

    for (i = 0; i < snap->count; i++) {
        const zs_sched_entity_t *e = &snap->entities[i];
        zs_sched_action_t act;

        if (e->state == ZS_QUEUE_IDLE) continue;
        act = (e->queue_id == winner_id) ? ZS_ACTION_RESUME : ZS_ACTION_SUSPEND;

        if (n >= cap) {
            *count = n;
            return ZS_ERR_OVERFLOW;
        }
        out[n].queue_id = e->queue_id;
        out[n].action = act;
        n++;
    }
    *count = n;
    return ZS_OK;
}
