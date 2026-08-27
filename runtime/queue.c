/*
 * zsched — the preemptible command queue (XQueue analogue).
 * SPDX-License-Identifier: Apache-2.0
 *
 * This file implements the mechanism the whole project rests on: the split
 * between *submit* (accepted by the runtime, still host-controlled) and
 * *launch* (handed to hardware, no longer host-controlled). Everything the
 * scheduler can do follows from keeping commands on the host side of that line
 * for as long as usefully possible.
 *
 * Threads per queue:
 *   worker  — launches pending commands, honours suspension. Owns the launch
 *             path. Never blocks while holding a backend call.
 *   poller  — drains completions from the backend and retires commands.
 *
 * Lock order (must be observed to stay deadlock-free):
 *   runtime->mtx  ->  queue->mtx  ->  event->mtx
 * A backend call is never made while holding runtime->mtx.
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "internal.h"

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static void cond_wait_ns(pthread_cond_t *cv, pthread_mutex_t *mtx,
                         uint64_t ns)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return;
    }
    ts.tv_sec += (time_t)(ns / 1000000000ULL);
    ts.tv_nsec += (long)(ns % 1000000000ULL);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    (void)pthread_cond_timedwait(cv, mtx, &ts);
}

/** Recompute the externally visible queue state. Caller holds q->mtx. */
static void queue_refresh_state(zs_queue_t *q)
{
    zs_queue_state_t prev = q->state;

    if (q->suspend_requested) {
        q->state = ZS_QUEUE_SUSPENDED;
    } else if (q->pending.count == 0 && q->inflight.count == 0) {
        q->state = ZS_QUEUE_IDLE;
    } else if (q->inflight.count > 0) {
        q->state = ZS_QUEUE_RUNNING;
    } else {
        q->state = ZS_QUEUE_READY;
    }

    if (prev == ZS_QUEUE_IDLE && q->state != ZS_QUEUE_IDLE) {
        q->enqueue_ns = zs_now_ns();
    }
    if (q->state == ZS_QUEUE_IDLE && prev != ZS_QUEUE_IDLE) {
        pthread_cond_broadcast(&q->cv_idle);
    }
}

/** Retire a command to a terminal state. Caller holds q->mtx. */
static void queue_retire(zs_queue_t *q, zs_command_t *c, zs_cmd_state_t st,
                         zs_status_t status)
{
    uint64_t now = zs_now_ns();

    if (zs_command_set_state(c, st) != ZS_OK) {
        /* Defensive: a double-retire would corrupt accounting. Invariant V-2
         * says terminal is absorbing, so refuse rather than double-count. */
        return;
    }

    c->stats.complete_ns = now;
    c->stats.final_state = st;
    if (c->running_since_ns != 0) {
        c->stats.exec_ns += now - c->running_since_ns;
        c->running_since_ns = 0;
    }

    switch (st) {
    case ZS_CMD_COMPLETED: q->stats.completed++; break;
    case ZS_CMD_CANCELLED: q->stats.cancelled++; break;
    case ZS_CMD_FAILED:    q->stats.failed++; break;
    case ZS_CMD_TIMEDOUT:  q->stats.timedout++; break;
    default: break;
    }
    q->stats.total_exec_ns += c->stats.exec_ns;
    q->stats.total_queue_delay_ns += c->stats.queue_delay_ns;
    q->stats.total_suspended_ns += c->stats.suspended_ns;
    q->stats.total_preempt_ns += c->stats.preempt_ns;
    q->stats.total_save_ns += c->stats.save_ns;
    q->stats.total_restore_ns += c->stats.restore_ns;
    if (c->stats.context_bytes > q->stats.max_context_bytes) {
        q->stats.max_context_bytes = c->stats.context_bytes;
    }

    /* Learn the real execution time. This is what lets a policy override a
     * client that lies about estimated_ns (see OPEN_RESEARCH_QUESTIONS Q7). */
    if (st == ZS_CMD_COMPLETED && c->stats.exec_ns > 0) {
        if (q->ema_exec_ns == 0) {
            q->ema_exec_ns = c->stats.exec_ns;
        } else {
            /* EMA with alpha = 1/4, integer-safe. */
            q->ema_exec_ns = (q->ema_exec_ns * 3 + c->stats.exec_ns) / 4;
        }
    }

    if (c->event != NULL) {
        zs_event_signal(c->event, st, status, &c->stats);
        zs_event_runtime_release(c->event);
        c->event = NULL;
    }
    /* Before the command can be recycled, the backend must be guaranteed to
     * have dropped every reference to it. Completion and checkpoint paths
     * already release their slot, but cancellation, timeout and shutdown paths
     * may not have — and recycling a command the accelerator still points at
     * is a use-after-free that only shows up under load. cancel() is
     * idempotent and cheap, so issue it unconditionally for anything that was
     * ever launched. This also establishes the happens-before edge between the
     * backend's lock and the pool, which ThreadSanitizer requires. */
    if (c->stats.launch_ns != 0 && q->ops->cancel != NULL) {
        (void)q->ops->cancel(q->hwq, c->hw.id);
    }

    /* Unpin buffers only now that the command is genuinely finished with the
     * hardware — not when it was cancelled, and not when it was suspended. */
    if (c->in_buf != NULL) {
        (void)atomic_fetch_sub(&c->in_buf->refs, 1);
        c->in_buf = NULL;
    }
    if (c->out_buf != NULL) {
        (void)atomic_fetch_sub(&c->out_buf->refs, 1);
        c->out_buf = NULL;
    }
    zs_cmd_pool_put(&q->pool, c);
}

/** Build the in-flight log the backend needs for reactivate/restart/restore. */
static zs_status_t build_log(zs_queue_t *q, zs_cmd_log_t *log)
{
    zs_command_t *c;
    size_t i = 0;

    log->count = 0;
    log->cmds = NULL;
    if (q->inflight.count == 0) {
        return ZS_OK;
    }
    log->cmds = calloc(q->inflight.count, sizeof(*log->cmds));
    if (log->cmds == NULL) return ZS_ERR_NOMEM;

    for (c = q->inflight.head; c != NULL; c = c->next) {
        log->cmds[i++] = &c->hw;
    }
    log->count = i;
    return ZS_OK;
}

static void free_log(zs_cmd_log_t *log)
{
    free(log->cmds);
    log->cmds = NULL;
    log->count = 0;
}

/* ------------------------------------------------------------------ */
/* Preemption                                                          */
/* ------------------------------------------------------------------ */

/*
 * Apply the deepest preemption mechanism the queue's level allows.
 *
 * The levels are *additive*, exactly as in XSched: the worker-thread block is
 * always in effect, and higher levels merely shorten how long we must wait for
 * work already handed to hardware. A backend that implements a level badly
 * therefore degrades to correct-but-slow rather than incorrect.
 *
 * Caller holds q->mtx.
 */
static zs_status_t queue_preempt_locked(zs_queue_t *q)
{
    zs_status_t rc = ZS_OK;
    uint64_t t0;

    q->stats.suspend_requests++;

    if (q->level >= ZS_PREEMPT_DEACTIVATE && q->ops->deactivate != NULL) {
        rc = q->ops->deactivate(q->hwq);
        if (rc != ZS_OK) {
            ZS_WARN("queue %llu: deactivate failed: %s",
                    (unsigned long long)q->id, zs_status_string(rc));
        }
    }

    if (q->level == ZS_PREEMPT_RESTART && q->ops->interrupt != NULL) {
        uint64_t interrupt_ns;
        /* Lv3a: abort and lose the work. Only valid for idempotent commands,
         * which is why we refuse it when the caller marked the job
         * non-preemptible. */
        t0 = zs_now_ns();
        rc = q->ops->interrupt(q->hwq);
        interrupt_ns = zs_now_ns() - t0;
        if (rc == ZS_OK) {
            zs_command_t *c;
            uint64_t now = zs_now_ns();
            for (c = q->inflight.head; c != NULL; c = c->next) {
                if (c->state == ZS_CMD_RUNNING || c->state == ZS_CMD_INFLIGHT) {
                    (void)zs_command_set_state(c, ZS_CMD_SUSPENDING);
                    if (c->running_since_ns != 0) {
                        c->stats.exec_ns += now - c->running_since_ns;
                        c->running_since_ns = 0;
                    }
                    c->stats.preempt_ns += interrupt_ns;
                    c->stats.preempt_count++;
                    q->stats.preemptions++;
                    q->preempt_cost_ns = interrupt_ns;
                    (void)zs_command_set_state(c, ZS_CMD_SUSPENDED);
                }
            }
        }
    } else if (q->level == ZS_PREEMPT_RESTORE && q->ops->quiesce != NULL &&
               q->ops->checkpoint != NULL) {
        uint64_t quiesce_ns;
        /* Lv3b: reach a safe point, then export the running command's state so
         * it can resume exactly where it stopped. This is the path that makes
         * preemption free of lost work. */
        t0 = zs_now_ns();
        rc = q->ops->quiesce(q->hwq, 100ULL * 1000ULL * 1000ULL);
        quiesce_ns = zs_now_ns() - t0;
        if (rc == ZS_OK) {
            zs_command_t *c;
            for (c = q->inflight.head; c != NULL; c = c->next) {
                if (c->state != ZS_CMD_RUNNING && c->state != ZS_CMD_INFLIGHT) {
                    continue;
                }
                /* Checkpoint FIRST, and only commit the state transition once
                 * the context is safely exported. Transitioning to SUSPENDING
                 * up front would strand the command if the export failed:
                 * SUSPENDING has no legal path back to RUNNING, so it could
                 * neither be resumed nor retired by the completion path. */
                t0 = zs_now_ns();
                if (q->ops->checkpoint(q->hwq, &c->hw) == ZS_OK) {
                    uint64_t save_ns = zs_now_ns() - t0;
                    uint64_t now = zs_now_ns();
                    (void)zs_command_set_state(c, ZS_CMD_SUSPENDING);
                    if (c->running_since_ns != 0) {
                        c->stats.exec_ns += now - c->running_since_ns;
                        c->running_since_ns = 0;
                    }
                    c->stats.preempt_ns += quiesce_ns;
                    c->stats.save_ns += save_ns;
                    c->stats.preempt_count++;
                    if (c->hw.context_bytes > c->stats.context_bytes) {
                        c->stats.context_bytes = c->hw.context_bytes;
                    }
                    q->stats.preemptions++;
                    q->preempt_cost_ns = quiesce_ns + save_ns;
                    (void)zs_command_set_state(c, ZS_CMD_SUSPENDED);
                } else {
                    /* Export refused — most often because the command finished
                     * between quiesce and checkpoint. Leave it in flight and
                     * let the completion path retire it normally. Preemption
                     * degrades to waiting, which is honest and still correct. */
                    ZS_DEBUG("queue %llu: no checkpoint for cmd %llu; it will "
                             "run to completion",
                             (unsigned long long)q->id,
                             (unsigned long long)c->hw.id);
                }
            }
        } else {
            ZS_WARN("queue %llu: quiesce failed: %s",
                    (unsigned long long)q->id, zs_status_string(rc));
        }
    }

    /* Suspended commands go back to pending so they are re-launched (Lv3a) or
     * restored (Lv3b) when the scheduler grants the device again. */
    {
        zs_command_t *c = q->inflight.head;
        zs_command_t *next;
        uint64_t now = zs_now_ns();

        while (c != NULL) {
            next = c->next;
            if (c->state == ZS_CMD_SUSPENDED) {
                (void)zs_cmd_list_remove(&q->inflight, c);
                (void)zs_command_set_state(c, ZS_CMD_PENDING);
                c->suspended_since_ns = now;
                zs_cmd_list_push_front(&q->pending, c);
            }
            c = next;
        }
    }

    queue_refresh_state(q);
    return rc;
}

/** Caller holds q->mtx. */
static zs_status_t queue_unpreempt_locked(zs_queue_t *q)
{
    zs_cmd_log_t log;
    zs_status_t rc = ZS_OK;

    if (build_log(q, &log) != ZS_OK) {
        return ZS_ERR_NOMEM;
    }

    if (q->level >= ZS_PREEMPT_DEACTIVATE && q->ops->reactivate != NULL) {
        rc = q->ops->reactivate(q->hwq, &log);
    }
    if (q->level == ZS_PREEMPT_RESTART && q->ops->restart != NULL) {
        rc = q->ops->restart(q->hwq, &log);
    }
    free_log(&log);

    queue_refresh_state(q);
    pthread_cond_broadcast(&q->cv_worker);
    return rc;
}

zs_status_t zs_queue_apply_suspend(zs_queue_t *q)
{
    zs_status_t rc;

    pthread_mutex_lock(&q->mtx);
    if (q->suspend_requested || q->stopping) {
        pthread_mutex_unlock(&q->mtx);
        return ZS_OK;
    }
    q->suspend_requested = true;
    rc = queue_preempt_locked(q);
    pthread_mutex_unlock(&q->mtx);
    return rc;
}

zs_status_t zs_queue_apply_resume(zs_queue_t *q)
{
    zs_status_t rc;

    pthread_mutex_lock(&q->mtx);
    if (!q->suspend_requested || q->stopping) {
        pthread_mutex_unlock(&q->mtx);
        return ZS_OK;
    }
    q->suspend_requested = false;
    q->last_run_ns = zs_now_ns();
    rc = queue_unpreempt_locked(q);
    pthread_mutex_unlock(&q->mtx);
    return rc;
}

zs_status_t zs_queue_suspend(zs_queue_t *q)
{
    if (q == NULL) return ZS_ERR_INVALID_ARG;
    return zs_queue_apply_suspend(q);
}

zs_status_t zs_queue_resume(zs_queue_t *q)
{
    if (q == NULL) return ZS_ERR_INVALID_ARG;
    return zs_queue_apply_resume(q);
}

/* ------------------------------------------------------------------ */
/* Worker thread — progressive command launching                       */
/* ------------------------------------------------------------------ */

/*
 * Adapted from XSched Fig. 6. Keeping at most `launch_threshold` commands in
 * flight is what bounds Lv1 preemption latency to threshold * command_time
 * while still pipelining enough to avoid the 8%-151% overhead that naive
 * synchronous launching costs (XSched Fig. 5a).
 */
static void *queue_worker(void *arg)
{
    zs_queue_t *q = arg;

    pthread_mutex_lock(&q->mtx);
    for (;;) {
        zs_command_t *c;
        uint32_t launched_this_round = 0;

        while (!q->stopping &&
               (q->suspend_requested || q->pending.count == 0 ||
                q->inflight.count >= q->launch_threshold)) {
            /* Time spent parked here while suspended is the queue's share of
             * scheduling delay; attribute it to the pending commands. */
            cond_wait_ns(&q->cv_worker, &q->mtx, 2ULL * 1000ULL * 1000ULL);
            if (q->stopping) break;
        }
        if (q->stopping) break;

        while (launched_this_round < q->batch_size &&
               q->pending.count > 0 &&
               q->inflight.count < q->launch_threshold &&
               !q->suspend_requested && !q->stopping) {
            zs_status_t rc;
            uint64_t now;

            c = zs_cmd_list_pop(&q->pending);
            if (c == NULL) break;

            now = zs_now_ns();
            if (c->suspended_since_ns != 0) {
                c->stats.suspended_ns += now - c->suspended_since_ns;
                c->suspended_since_ns = 0;
            }
            if (c->timeout_at_ns != 0 && now >= c->timeout_at_ns) {
                queue_retire(q, c, ZS_CMD_TIMEDOUT, ZS_ERR_TIMEOUT);
                continue;
            }
            if (c->event != NULL && zs_event_cancel_requested(c->event)) {
                queue_retire(q, c, ZS_CMD_CANCELLED, ZS_ERR_CANCELLED);
                continue;
            }

            if (zs_command_set_state(c, ZS_CMD_INFLIGHT) != ZS_OK) {
                queue_retire(q, c, ZS_CMD_FAILED, ZS_ERR_STATE);
                continue;
            }

            if (c->stats.launch_ns == 0) {
                c->stats.launch_ns = now;
                c->stats.queue_delay_ns = now - c->stats.submit_ns;
            }

            /* Restore a previously checkpointed context before relaunching, so
             * the command continues rather than restarts. */
            if (c->hw.context != NULL && q->ops->restore != NULL) {
                uint64_t t0 = zs_now_ns();
                rc = q->ops->restore(q->hwq, &c->hw);
                if (rc == ZS_OK) {
                    c->stats.restore_ns += zs_now_ns() - t0;
                    c->stats.restore_count++;
                    q->stats.restores++;
                } else {
                    ZS_WARN("queue %llu: restore rejected for cmd %llu: %s",
                            (unsigned long long)q->id,
                            (unsigned long long)c->hw.id, zs_status_string(rc));
                    queue_retire(q, c, ZS_CMD_FAILED, rc);
                    continue;
                }
            }

            /* The backend contract says launch() must not block, so it is safe
             * to hold q->mtx across it. */
            rc = q->ops->launch(q->hwq, &c->hw);
            if (rc != ZS_OK) {
                queue_retire(q, c, ZS_CMD_FAILED, rc);
                continue;
            }

            now = zs_now_ns();
            if (c->stats.start_ns == 0) c->stats.start_ns = now;
            c->running_since_ns = now;
            (void)zs_command_set_state(c, ZS_CMD_RUNNING);
            zs_cmd_list_push(&q->inflight, c);
            q->stats.launched++;
            launched_this_round++;
        }

        queue_refresh_state(q);
    }
    pthread_mutex_unlock(&q->mtx);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Poller thread — completion drain                                    */
/* ------------------------------------------------------------------ */

static void *queue_poller(void *arg)
{
    zs_queue_t *q = arg;
    zs_completion_t batch[ZS_COMPLETION_BATCH];

    for (;;) {
        size_t n = 0;
        size_t i;
        zs_status_t rc;
        bool stopping;
        bool retired = false;

        pthread_mutex_lock(&q->mtx);
        stopping = q->stopping;
        pthread_mutex_unlock(&q->mtx);
        if (stopping) break;

        rc = q->ops->poll(q->hwq, batch, ZS_COMPLETION_BATCH, &n,
                          1ULL * 1000ULL * 1000ULL);
        if (rc != ZS_OK && rc != ZS_ERR_TIMEOUT) {
            ZS_WARN("queue %llu: poll failed: %s", (unsigned long long)q->id,
                    zs_status_string(rc));
        }

        pthread_mutex_lock(&q->mtx);
        for (i = 0; i < n; i++) {
            zs_command_t *c;
            zs_command_t *found = NULL;

            for (c = q->inflight.head; c != NULL; c = c->next) {
                if (c->hw.id == batch[i].id) {
                    found = c;
                    break;
                }
            }
            if (found == NULL) {
                /* A completion for a command we already retired (e.g. it was
                 * cancelled). Dropping it is correct, but worth recording: a
                 * storm of these means the backend is double-reporting. */
                ZS_TRACE("queue %llu: stale completion for cmd %llu",
                         (unsigned long long)q->id,
                         (unsigned long long)batch[i].id);
                continue;
            }
            (void)zs_cmd_list_remove(&q->inflight, found);
            if (batch[i].exec_ns > 0) {
                found->stats.exec_ns += batch[i].exec_ns;
                found->running_since_ns = 0;
            }
            if (batch[i].status == ZS_OK) {
                queue_retire(q, found, ZS_CMD_COMPLETED, ZS_OK);
            } else if (batch[i].status == ZS_ERR_CANCELLED) {
                queue_retire(q, found, ZS_CMD_CANCELLED, ZS_ERR_CANCELLED);
            } else {
                queue_retire(q, found, ZS_CMD_FAILED, batch[i].status);
            }
            retired = true;
        }

        /* Cancellation and timeout sweep: requests against already-launched
         * work must reach the backend too, not merely wait for completion.
         * Invariant V-3 requires every accepted command to terminate. */
        {
            uint64_t now = zs_now_ns();
            zs_command_t *c = q->inflight.head;
            zs_command_t *next;

            while (c != NULL) {
                next = c->next;
                if (c->event != NULL && zs_event_cancel_requested(c->event)) {
                    if (q->ops->cancel != NULL) {
                        (void)q->ops->cancel(q->hwq, c->hw.id);
                    }
                    (void)zs_cmd_list_remove(&q->inflight, c);
                    queue_retire(q, c, ZS_CMD_CANCELLED, ZS_ERR_CANCELLED);
                    retired = true;
                } else if (c->timeout_at_ns != 0 && now >= c->timeout_at_ns) {
                    if (q->ops->cancel != NULL) {
                        (void)q->ops->cancel(q->hwq, c->hw.id);
                    }
                    (void)zs_cmd_list_remove(&q->inflight, c);
                    queue_retire(q, c, ZS_CMD_TIMEDOUT, ZS_ERR_TIMEOUT);
                    retired = true;
                }
                c = next;
            }
        }

        if (retired) {
            queue_refresh_state(q);
            pthread_cond_broadcast(&q->cv_worker);
        }
        pthread_mutex_unlock(&q->mtx);

        if (retired) {
            zs_runtime_notify(q->rt);
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Public queue API                                                    */
/* ------------------------------------------------------------------ */

zs_status_t zs_queue_create(zs_device_t *dev, const zs_queue_config_t *cfg,
                            zs_queue_t **out)
{
    zs_queue_config_t defaults;
    zs_queue_t *q;
    zs_status_t rc;
    uint32_t depth;
    zs_accel_info_t accel_info;

    if (dev == NULL || out == NULL) return ZS_ERR_INVALID_ARG;
    if (cfg == NULL) {
        zs_queue_config_init(&defaults);
        cfg = &defaults;
    }
    if (cfg->accelerator == NULL) return ZS_ERR_INVALID_ARG;

    q = calloc(1, sizeof(*q));
    if (q == NULL) return ZS_ERR_NOMEM;

    q->dev = dev;
    q->rt = dev->rt;
    q->ops = dev->ops;
    q->dev_priv = dev->priv;
    q->client_id = cfg->client_id;
    q->capacity = cfg->capacity != 0 ? cfg->capacity : 256;
    q->launch_threshold = cfg->launch_threshold != 0 ? cfg->launch_threshold : 4;
    q->batch_size = cfg->batch_size != 0 ? cfg->batch_size : 1;
    q->hints = cfg->hints;
    q->state = ZS_QUEUE_IDLE;
    atomic_init(&q->refs, 1); /* the creator's reference */

    (void)snprintf(q->accel, sizeof(q->accel), "%s", cfg->accelerator);

    /* A one-command hardware shell cannot accept the runtime's default four
     * in-flight commands.  Clamp to the discovered physical depth before the
     * worker starts; treating backend BUSY as a command failure would violate
     * the accepted-command lifecycle contract. */
    if (zs_device_get_accel(dev, cfg->accelerator, &accel_info) == ZS_OK &&
        accel_info.queue_depth > 0 &&
        q->launch_threshold > accel_info.queue_depth) {
        q->launch_threshold = accel_info.queue_depth;
    }

    if (pthread_mutex_init(&q->mtx, NULL) != 0) { rc = ZS_ERR_NOMEM; goto fail_free; }
    if (pthread_cond_init(&q->cv_worker, NULL) != 0) { rc = ZS_ERR_NOMEM; goto fail_mtx; }
    if (pthread_cond_init(&q->cv_idle, NULL) != 0) { rc = ZS_ERR_NOMEM; goto fail_cvw; }

    rc = zs_cmd_pool_init(&q->pool, q->capacity);
    if (rc != ZS_OK) goto fail_cvi;
    zs_cmd_list_init(&q->pending);
    zs_cmd_list_init(&q->inflight);

    depth = q->launch_threshold;
    rc = q->ops->hwq_create(dev->priv, q->accel, depth, &q->hwq);
    if (rc != ZS_OK) goto fail_pool;

    q->max_level = q->ops->hwq_max_level != NULL
                       ? q->ops->hwq_max_level(q->hwq)
                       : ZS_PREEMPT_BLOCK;
    q->level = cfg->level < q->max_level ? cfg->level : q->max_level;
    if (q->level < ZS_PREEMPT_BLOCK) q->level = ZS_PREEMPT_BLOCK;
    if (q->ops->hwq_set_level != NULL) {
        (void)q->ops->hwq_set_level(q->hwq, q->level);
    }

    rc = zs_runtime_register_queue(q->rt, q);
    if (rc != ZS_OK) goto fail_hwq;

    if (pthread_create(&q->worker, NULL, queue_worker, q) != 0) {
        rc = ZS_ERR_NOMEM;
        goto fail_reg;
    }
    q->worker_started = true;
    if (pthread_create(&q->poller, NULL, queue_poller, q) != 0) {
        rc = ZS_ERR_NOMEM;
        goto fail_worker;
    }
    q->poller_started = true;

    atomic_fetch_add(&dev->queue_refs, 1);
    *out = q;
    ZS_INFO("queue %llu created: accel=%s level=%s threshold=%u cap=%u",
            (unsigned long long)q->id, q->accel,
            zs_preempt_level_string(q->level), q->launch_threshold,
            q->capacity);
    return ZS_OK;

fail_worker:
    pthread_mutex_lock(&q->mtx);
    q->stopping = true;
    pthread_cond_broadcast(&q->cv_worker);
    pthread_mutex_unlock(&q->mtx);
    (void)pthread_join(q->worker, NULL);
fail_reg:
    zs_runtime_unregister_queue(q->rt, q);
    (void)atomic_fetch_sub(&q->refs, 1);
    zs_queue_wait_unreferenced(q);
fail_hwq:
    q->ops->hwq_destroy(q->hwq);
fail_pool:
    zs_cmd_pool_fini(&q->pool);
fail_cvi:
    (void)pthread_cond_destroy(&q->cv_idle);
fail_cvw:
    (void)pthread_cond_destroy(&q->cv_worker);
fail_mtx:
    (void)pthread_mutex_destroy(&q->mtx);
fail_free:
    free(q);
    return rc;
}

zs_status_t zs_queue_destroy(zs_queue_t *q)
{
    zs_command_t *c;

    if (q == NULL) return ZS_ERR_INVALID_ARG;

    /* Unregister first so the scheduler stops taking new references, then wait
     * for any pass already in flight to release the one it holds. Without this
     * the scheduler can be mid-suspend on a pointer we are about to free --
     * a use-after-free that only surfaces under load (found by ASan, ~1 run in
     * 20 of the concurrency suite). */
    zs_runtime_unregister_queue(q->rt, q);
    (void)atomic_fetch_sub(&q->refs, 1);
    zs_queue_wait_unreferenced(q);

    pthread_mutex_lock(&q->mtx);
    q->stopping = true;
    pthread_cond_broadcast(&q->cv_worker);
    pthread_cond_broadcast(&q->cv_idle);
    pthread_mutex_unlock(&q->mtx);

    if (q->worker_started) (void)pthread_join(q->worker, NULL);
    if (q->poller_started) (void)pthread_join(q->poller, NULL);

    /* Cancel anything still outstanding so no waiter is stranded.
     * Invariant V-3: every accepted command reaches a terminal state. */
    pthread_mutex_lock(&q->mtx);
    if (q->ops->reset != NULL) {
        (void)q->ops->reset(q->hwq);
    }
    while ((c = zs_cmd_list_pop(&q->inflight)) != NULL) {
        queue_retire(q, c, ZS_CMD_CANCELLED, ZS_ERR_CANCELLED);
    }
    while ((c = zs_cmd_list_pop(&q->pending)) != NULL) {
        queue_retire(q, c, ZS_CMD_CANCELLED, ZS_ERR_CANCELLED);
    }
    pthread_mutex_unlock(&q->mtx);

    q->ops->hwq_destroy(q->hwq);
    zs_cmd_pool_fini(&q->pool);
    (void)pthread_cond_destroy(&q->cv_idle);
    (void)pthread_cond_destroy(&q->cv_worker);
    (void)pthread_mutex_destroy(&q->mtx);
    atomic_fetch_sub(&q->dev->queue_refs, 1);
    free(q);
    return ZS_OK;
}

zs_status_t zs_submit(zs_queue_t *q, const zs_job_desc_t *job,
                      zs_event_t **out_event)
{
    zs_command_t *c;
    zs_event_t *ev = NULL;
    uint64_t now;

    if (q == NULL || job == NULL) return ZS_ERR_INVALID_ARG;
    if (job->input_bytes > 0 && job->input == NULL) return ZS_ERR_INVALID_ARG;
    if (job->output_bytes > 0 && job->output == NULL) return ZS_ERR_INVALID_ARG;

    /* Bounds validation before anything is committed. A caller asking the
     * accelerator to read past the end of a buffer must be refused here, not
     * discovered by the DMA engine. */
    if (job->input != NULL && job->input_bytes > zs_buffer_size(job->input)) {
        return ZS_ERR_INVALID_ARG;
    }
    if (job->output != NULL && job->output_bytes > zs_buffer_size(job->output)) {
        return ZS_ERR_INVALID_ARG;
    }

    if (out_event != NULL) {
        ev = zs_event_create();
        if (ev == NULL) return ZS_ERR_NOMEM;
    }

    pthread_mutex_lock(&q->mtx);
    if (q->stopping) {
        pthread_mutex_unlock(&q->mtx);
        if (ev != NULL) { zs_event_release(ev); zs_event_runtime_release(ev); }
        return ZS_ERR_SHUTDOWN;
    }

    c = zs_cmd_pool_get(&q->pool);
    if (c == NULL) {
        pthread_mutex_unlock(&q->mtx);
        if (ev != NULL) { zs_event_release(ev); zs_event_runtime_release(ev); }
        return ZS_ERR_BUSY; /* bounded queue: backpressure, not unbounded growth */
    }

    now = zs_now_ns();
    c->queue = q;
    c->event = ev;
    c->hints = job->hints;
    c->state = ZS_CMD_NEW;
    c->stats.submit_ns = now;
    c->timeout_at_ns = job->timeout_ns != 0 ? zs_deadline_ns(job->timeout_ns) : 0;

    c->hw.id = ++q->next_cmd_id;
    c->hw.opcode = job->opcode;
    memcpy(c->hw.params, job->params, sizeof(c->hw.params));
    c->hw.work_units = job->hints.work_units;
    if (job->input != NULL) {
        c->in_buf = job->input;
        (void)atomic_fetch_add(&job->input->refs, 1);
        c->hw.input = job->input->host;
        c->hw.input_phys = job->input->phys;
        c->hw.input_bytes = job->input_bytes != 0 ? job->input_bytes
                                                  : job->input->bytes;
    }
    if (job->output != NULL) {
        c->out_buf = job->output;
        (void)atomic_fetch_add(&job->output->refs, 1);
        c->hw.output = job->output->host;
        c->hw.output_phys = job->output->phys;
        c->hw.output_bytes = job->output_bytes != 0 ? job->output_bytes
                                                    : job->output->bytes;
    }

    if (zs_command_set_state(c, ZS_CMD_PENDING) != ZS_OK) {
        if (c->in_buf != NULL) (void)atomic_fetch_sub(&c->in_buf->refs, 1);
        if (c->out_buf != NULL) (void)atomic_fetch_sub(&c->out_buf->refs, 1);
        zs_cmd_pool_put(&q->pool, c);
        pthread_mutex_unlock(&q->mtx);
        if (ev != NULL) { zs_event_release(ev); zs_event_runtime_release(ev); }
        return ZS_ERR_STATE;
    }

    zs_cmd_list_push(&q->pending, c);
    q->stats.submitted++;
    queue_refresh_state(q);
    pthread_cond_broadcast(&q->cv_worker);
    pthread_mutex_unlock(&q->mtx);

    zs_runtime_notify(q->rt);

    if (out_event != NULL) *out_event = ev;
    return ZS_OK;
}

zs_status_t zs_queue_wait_idle(zs_queue_t *q, uint64_t timeout_ns)
{
    uint64_t deadline;
    zs_status_t rc = ZS_OK;

    if (q == NULL) return ZS_ERR_INVALID_ARG;
    deadline = zs_deadline_ns(timeout_ns);

    pthread_mutex_lock(&q->mtx);
    while (q->pending.count > 0 || q->inflight.count > 0) {
        uint64_t now = zs_now_ns();
        if (q->stopping) { rc = ZS_ERR_SHUTDOWN; break; }
        if (now >= deadline) { rc = ZS_ERR_TIMEOUT; break; }
        cond_wait_ns(&q->cv_idle, &q->mtx,
                     deadline == UINT64_MAX
                         ? 10ULL * 1000ULL * 1000ULL
                         : (deadline - now > 10000000ULL ? 10000000ULL
                                                         : deadline - now));
    }
    pthread_mutex_unlock(&q->mtx);
    return rc;
}

zs_status_t zs_queue_query(zs_queue_t *q, zs_queue_state_t *out)
{
    if (q == NULL || out == NULL) return ZS_ERR_INVALID_ARG;
    pthread_mutex_lock(&q->mtx);
    *out = q->state;
    pthread_mutex_unlock(&q->mtx);
    return ZS_OK;
}

zs_status_t zs_queue_set_hints(zs_queue_t *q, const zs_hints_t *h)
{
    if (q == NULL || h == NULL) return ZS_ERR_INVALID_ARG;
    pthread_mutex_lock(&q->mtx);
    q->hints = *h;
    pthread_mutex_unlock(&q->mtx);
    zs_runtime_hint(q->rt, q->id, h);
    zs_runtime_notify(q->rt);
    return ZS_OK;
}

zs_status_t zs_queue_set_preempt_level(zs_queue_t *q, zs_preempt_level_t lvl)
{
    zs_status_t rc = ZS_OK;

    if (q == NULL) return ZS_ERR_INVALID_ARG;
    if (lvl < ZS_PREEMPT_BLOCK || lvl > ZS_PREEMPT_RESTORE) {
        return ZS_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&q->mtx);
    if (lvl > q->max_level) {
        rc = ZS_ERR_UNSUPPORTED;
    } else {
        q->level = lvl;
        if (q->ops->hwq_set_level != NULL) {
            rc = q->ops->hwq_set_level(q->hwq, lvl);
        }
    }
    pthread_mutex_unlock(&q->mtx);
    return rc;
}

zs_preempt_level_t zs_queue_get_preempt_level(zs_queue_t *q)
{
    zs_preempt_level_t l;
    if (q == NULL) return ZS_PREEMPT_NONE;
    pthread_mutex_lock(&q->mtx);
    l = q->level;
    pthread_mutex_unlock(&q->mtx);
    return l;
}

zs_status_t zs_queue_cancel_pending(zs_queue_t *q)
{
    zs_command_t *c;

    if (q == NULL) return ZS_ERR_INVALID_ARG;
    pthread_mutex_lock(&q->mtx);
    while ((c = zs_cmd_list_pop(&q->pending)) != NULL) {
        queue_retire(q, c, ZS_CMD_CANCELLED, ZS_ERR_CANCELLED);
    }
    queue_refresh_state(q);
    pthread_mutex_unlock(&q->mtx);
    return ZS_OK;
}

void zs_queue_wait_unreferenced(zs_queue_t *q)
{
    /* A scheduler pass is bounded: the policy cannot block, and quiesce has a
     * timeout, so this terminates. Spinning with a short sleep is simpler and
     * cheaper than a condvar for a wait this rare and this short. */
    while (atomic_load(&q->refs) > 0) {
        struct timespec ts = { 0, 100000L }; /* 100 us */
        (void)nanosleep(&ts, NULL);
    }
}

zs_status_t zs_queue_get_stats(zs_queue_t *q, zs_queue_stats_t *out)
{
    if (q == NULL || out == NULL) return ZS_ERR_INVALID_ARG;
    pthread_mutex_lock(&q->mtx);
    *out = q->stats;
    out->pending = q->pending.count;
    out->inflight = q->inflight.count;
    pthread_mutex_unlock(&q->mtx);
    return ZS_OK;
}

void zs_queue_snapshot(zs_queue_t *q, zs_sched_entity_t *e, uint64_t now_ns)
{
    memset(e, 0, sizeof(*e));
    pthread_mutex_lock(&q->mtx);
    e->queue_id = q->id;
    e->client_id = q->client_id;
    e->state = q->state;
    e->priority = q->hints.priority;
    e->sched_class = q->hints.sched_class;
    e->weight = q->hints.weight; /* 0 => policy derives from priority */
    e->deadline_ns = q->hints.deadline_ns;
    e->period_ns = q->hints.period_ns;
    /* Prefer the learned EMA over the client's claim. A client that understates
     * its runtime cannot keep an SJF policy fooled past the first command. */
    e->estimated_ns = q->ema_exec_ns != 0 ? q->ema_exec_ns
                                          : q->hints.estimated_ns;
    e->preemptible = q->hints.preemptible;
    e->pending = q->pending.count;
    e->inflight = q->inflight.count;
    e->enqueue_ns = q->enqueue_ns;
    e->last_run_ns = q->last_run_ns;
    e->service_ns = q->service_ns;
    e->vruntime_ns = q->vruntime_ns;
    e->completed = q->stats.completed;
    e->level = q->level;
    e->preempt_cost_ns = q->preempt_cost_ns;
    (void)now_ns;
    pthread_mutex_unlock(&q->mtx);
}
