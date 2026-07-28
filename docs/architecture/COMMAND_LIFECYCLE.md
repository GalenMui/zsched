# Command Lifecycle

**Status:** `implemented` and exhaustively tested (`tests/unit/test_state.c`).

The state machine is the contract between the runtime, the scheduler and the
backend. It is enforced in code by `zs_cmd_transition_valid()`, not merely
documented — an illegal transition is refused and logged rather than performed.

## 1. States

```
   NEW
    │ submit
    ▼
  PENDING ◄──────────────────────────┐
    │ launch                         │ resume
    ▼                                │
  INFLIGHT ──────────► PENDING       │   (Lv2 flush returns work to pending)
    │ hardware starts                │
    ▼                                │
  RUNNING                            │
    │ pause_req                      │
    ▼                                │
  SUSPENDING ──► SUSPENDED ──────────┘
    │
    ├──► COMPLETED   ┐
    ├──► CANCELLED   │ terminal, absorbing (V-2)
    ├──► FAILED      │
    └──► TIMEDOUT    ┘
```

| State | Meaning | Who owns the command |
| --- | --- | --- |
| `NEW` | allocated, not yet accepted | runtime |
| `PENDING` | accepted, in the host-side buffer | **runtime — this is what makes scheduling possible** |
| `INFLIGHT` | launched to the hwQueue | backend |
| `RUNNING` | executing | accelerator |
| `SUSPENDING` | quiesce requested, checkpoint in progress | runtime + backend |
| `SUSPENDED` | context exported and stable | runtime |
| terminal | finished, one way or another | nobody; recycled |

## 2. The submit/launch split

The single most important property: **`zs_submit()` does not launch.** It places
the command in a bounded host-side buffer. A separate worker thread launches it
later, subject to the scheduler and to the in-flight threshold.

This is inherited directly from XSched (deep dive §2) and is the reason host
control exists at all: once a command is launched it has escaped to hardware,
and only Lv2/Lv3 mechanisms can reach it.

## 3. Invariants

- **V-2** Terminal states are absorbing. Checked exhaustively over all state
  pairs, not by example.
- **V-3** Every state has a path to a terminal state. Checked by reachability
  analysis over the transition relation, so a future edit that creates a dead
  end fails the test rather than hanging a user.
- **V-5** `completed + cancelled + failed + timedout == submitted`, always.

## 4. Where each transition happens

| Transition | Code |
| --- | --- |
| `NEW → PENDING` | `zs_submit()` |
| `PENDING → INFLIGHT` | `queue_worker()` after the launch threshold check |
| `INFLIGHT → RUNNING` | `queue_worker()` immediately after `launch()` returns |
| `RUNNING → SUSPENDING → SUSPENDED` | `queue_preempt_locked()`, **only after `checkpoint()` succeeds** |
| `SUSPENDED → PENDING` | `queue_preempt_locked()` sweep, pushed to the *front* so it keeps its place |
| `* → COMPLETED/FAILED` | `queue_poller()` from a backend completion |
| `* → TIMEDOUT` | `queue_poller()` timeout sweep |
| `* → CANCELLED` | `zs_event_cancel()`, `zs_queue_cancel_pending()`, `zs_queue_destroy()` |

### 4.1 Why the checkpoint happens before the transition

An earlier version moved the command to `SUSPENDING` first, then attempted the
checkpoint. When the checkpoint failed — most often because the command had
finished between quiesce and checkpoint — the command was stuck: `SUSPENDING`
has no legal edge back to `RUNNING`, so it could neither resume nor be retired
by the completion path, and every waiter hung.

The fix is ordering: export first, and only commit the state transition once the
context is safely captured. If the export fails, the command stays in flight and
completes normally. `tests/fault_injection/test_faults.c:
checkpoint_failure_degrades_to_waiting` is the regression guard.
