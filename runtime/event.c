/*
 * zsched — events (command completion handles).
 * SPDX-License-Identifier: Apache-2.0
 *
 * An event is refcounted because its lifetime is genuinely shared: the caller
 * may hold it long after the runtime has recycled the command it tracked, and
 * the runtime must be able to signal it even if the caller has already gone.
 * Two references at birth (caller + runtime); freed when both are dropped.
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "internal.h"

zs_event_t *zs_event_create(void)
{
    zs_event_t *ev = calloc(1, sizeof(*ev));
    if (ev == NULL) return NULL;

    if (pthread_mutex_init(&ev->mtx, NULL) != 0) {
        free(ev);
        return NULL;
    }
    if (pthread_cond_init(&ev->cv, NULL) != 0) {
        (void)pthread_mutex_destroy(&ev->mtx);
        free(ev);
        return NULL;
    }
    atomic_init(&ev->refs, 2u);
    ev->state = ZS_CMD_NEW;
    ev->status = ZS_OK;
    return ev;
}

static void event_free(zs_event_t *ev)
{
    (void)pthread_cond_destroy(&ev->cv);
    (void)pthread_mutex_destroy(&ev->mtx);
    free(ev);
}

static void event_unref(zs_event_t *ev)
{
    if (ev == NULL) return;
    if (atomic_fetch_sub(&ev->refs, 1u) == 1u) {
        event_free(ev);
    }
}

void zs_event_release(zs_event_t *ev)
{
    event_unref(ev);
}

void zs_event_runtime_release(zs_event_t *ev)
{
    event_unref(ev);
}

void zs_event_signal(zs_event_t *ev, zs_cmd_state_t st, zs_status_t status,
                     const zs_cmd_stats_t *stats)
{
    if (ev == NULL) return;

    pthread_mutex_lock(&ev->mtx);
    ev->state = st;
    ev->status = status;
    if (stats != NULL) {
        ev->stats = *stats;
    }
    ev->stats.final_state = st;
    pthread_cond_broadcast(&ev->cv);
    pthread_mutex_unlock(&ev->mtx);
}

static zs_status_t status_for_state(zs_cmd_state_t st, zs_status_t stored)
{
    switch (st) {
    case ZS_CMD_COMPLETED: return ZS_OK;
    case ZS_CMD_CANCELLED: return ZS_ERR_CANCELLED;
    case ZS_CMD_TIMEDOUT:  return ZS_ERR_TIMEOUT;
    case ZS_CMD_FAILED:    return stored != ZS_OK ? stored : ZS_ERR_FAULT;
    default:               return ZS_ERR_TIMEOUT;
    }
}

zs_status_t zs_event_wait(zs_event_t *ev, uint64_t timeout_ns)
{
    zs_status_t rc;
    uint64_t deadline;

    if (ev == NULL) return ZS_ERR_INVALID_ARG;

    deadline = zs_deadline_ns(timeout_ns);

    pthread_mutex_lock(&ev->mtx);
    while (!zs_cmd_state_is_terminal(ev->state)) {
        uint64_t now = zs_now_ns();
        struct timespec ts;
        uint64_t remain;
        int prc;

        if (now >= deadline) {
            pthread_mutex_unlock(&ev->mtx);
            return ZS_ERR_TIMEOUT;
        }
        if (deadline == UINT64_MAX) {
            prc = pthread_cond_wait(&ev->cv, &ev->mtx);
            if (prc != 0) {
                pthread_mutex_unlock(&ev->mtx);
                return ZS_ERR_IO;
            }
            continue;
        }

        /* pthread_cond_timedwait wants an absolute CLOCK_REALTIME time, but our
         * deadline is CLOCK_MONOTONIC. Convert via the remaining interval; the
         * loop re-checks the monotonic deadline so drift cannot cause an early
         * or infinite wait. */
        remain = deadline - now;
        if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
            pthread_mutex_unlock(&ev->mtx);
            return ZS_ERR_IO;
        }
        ts.tv_sec += (time_t)(remain / 1000000000ULL);
        ts.tv_nsec += (long)(remain % 1000000000ULL);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        prc = pthread_cond_timedwait(&ev->cv, &ev->mtx, &ts);
        if (prc != 0 && prc != ETIMEDOUT && prc != EINTR) {
            pthread_mutex_unlock(&ev->mtx);
            return ZS_ERR_IO;
        }
    }
    rc = status_for_state(ev->state, ev->status);
    pthread_mutex_unlock(&ev->mtx);
    return rc;
}

zs_status_t zs_event_query(zs_event_t *ev, zs_cmd_state_t *out)
{
    if (ev == NULL || out == NULL) return ZS_ERR_INVALID_ARG;
    pthread_mutex_lock(&ev->mtx);
    *out = ev->state;
    pthread_mutex_unlock(&ev->mtx);
    return ZS_OK;
}

zs_status_t zs_event_get_stats(zs_event_t *ev, zs_cmd_stats_t *out)
{
    zs_status_t rc = ZS_OK;

    if (ev == NULL || out == NULL) return ZS_ERR_INVALID_ARG;
    pthread_mutex_lock(&ev->mtx);
    if (!zs_cmd_state_is_terminal(ev->state)) {
        rc = ZS_ERR_STATE;
    } else {
        *out = ev->stats;
    }
    pthread_mutex_unlock(&ev->mtx);
    return rc;
}

zs_status_t zs_event_cancel(zs_event_t *ev)
{
    zs_status_t rc = ZS_OK;

    if (ev == NULL) return ZS_ERR_INVALID_ARG;
    pthread_mutex_lock(&ev->mtx);
    if (zs_cmd_state_is_terminal(ev->state)) {
        rc = ZS_ERR_STATE;
    } else {
        ev->cancel_requested = true;
    }
    pthread_mutex_unlock(&ev->mtx);
    return rc;
}

/** Internal: has the caller asked for cancellation? */
bool zs_event_cancel_requested(zs_event_t *ev)
{
    bool v;
    if (ev == NULL) return false;
    pthread_mutex_lock(&ev->mtx);
    v = ev->cancel_requested;
    pthread_mutex_unlock(&ev->mtx);
    return v;
}
