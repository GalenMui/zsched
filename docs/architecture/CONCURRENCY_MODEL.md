# Concurrency Model

**Status:** `implemented`, verified clean under ThreadSanitizer.

## 1. Threads

| Thread | Count | Role |
| --- | --- | --- |
| Application | N | calls `zs_submit()`, `zs_event_wait()` |
| Queue worker | 1 per queue | launches pending commands; honours suspension |
| Queue poller | 1 per queue | drains completions; runs the timeout sweep |
| Scheduler | 1 per runtime | snapshots queues, runs the policy, applies decisions |

Separating the worker from the poller is deliberate: completion handling must not
block the launch path, which is what allows interrupt-driven completion on real
hardware without stalling submission.

## 2. Locks and ordering

```
   rt->mtx  ──►  q->mtx  ──►  ev->mtx
```

This order is **never** inverted. Two consequences are load-bearing:

1. **A backend call is never made while `rt->mtx` is held.** The scheduler
   copies its decisions out, drops `rt->mtx`, then applies suspend/resume.
   Otherwise a slow `quiesce()` would block queue creation.
2. **The policy call *is* made under `rt->mtx`.** This is what makes
   `zs_runtime_set_policy()` safe against a concurrent `schedule()` — ASan
   caught the use-after-free when it was not. It is sound only because the
   policy contract forbids blocking, allocating, or calling back into the
   runtime, so the critical section is short and cannot invert the order.

## 3. The backend concurrency contract

**`poll()` runs concurrently with `launch()` on the same hwQueue**, and the
Lv2/Lv3 hooks may be invoked from the scheduler thread at any time. Backends
must be internally synchronised.

This is stated emphatically because `backend.h` originally claimed the opposite.
TSan proved it wrong. The separate completion thread is the design we want, so
the documentation was corrected rather than the design.

## 4. Ownership and lifetime

| Object | Ownership |
| --- | --- |
| `zs_command_t` | queue's bounded pool; recycled on retire |
| `zs_event_t` | **refcounted** — one reference for the caller, one for the runtime. May outlive its queue. |
| context blob | runtime; allocated by `checkpoint()`, freed on recycle |
| `zs_buffer_t` | caller, but **refcounted against live commands** — `zs_buffer_free()` returns `ZS_ERR_BUSY` while hardware may still touch it |

Two hazards, both found by sanitizers rather than by inspection:

- **Event outliving its queue.** A caller may hold an event long after the queue
  is destroyed. Refcounting makes that safe; `test_runtime.c:
  event_outlives_its_queue` proves it under ASan.
- **Backend outliving the command.** A recycled command could still be pointed
  at by the backend. `queue_retire()` now issues `cancel()` for any launched
  command before returning it to the pool, which both drops the pointer and
  establishes the happens-before edge TSan requires.

## 5. Shutdown

`zs_queue_destroy()` is the only ordering that matters to callers:

1. unregister from the scheduler (it stops being scheduled)
2. set `stopping`, broadcast, join worker and poller
3. reset the backend
4. retire every remaining command as `CANCELLED`, signalling every event
5. free the pool, destroy the queue

Step 4 is what guarantees **no waiter is ever stranded** (V-3). `zs_device_close()`
refuses while queues exist and `zs_runtime_destroy()` refuses while devices
exist, so the ordering cannot be got wrong silently.
