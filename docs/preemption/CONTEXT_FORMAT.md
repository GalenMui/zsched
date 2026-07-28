# Context Format

**Status:** `implemented` (v1).

A context is a **versioned, self-describing, rejectable** blob. It is opaque to
the scheduler and meaningful only to the accelerator that produced it.

## 1. Layout (v1)

```c
struct zs_context_v1 {
    uint32_t magic;        /* 0x5A534331 "ZSC1" */
    uint32_t version;      /* 1 */
    char     accel[32];    /* producing accelerator name */
    uint64_t cmd_id;       /* the command this belongs to */
    uint64_t units_done;   /* resume point */
    uint64_t accum;        /* accelerator state: 64-bit accumulator */
    uint32_t crc;          /* accelerator state: CRC32 register */
};                         /* 72 bytes total, 16 of which are datapath state */
```

## 2. Rejection is mandatory, not optional

`restore()` **must** reject a context that does not match, with
`ZS_ERR_UNSUPPORTED`. All four checks are required:

| Check | Guards against |
| --- | --- |
| `magic` | garbage or uninitialised memory |
| `version` | a context saved by a different build |
| `accel` | restoring a scan context into a vector accelerator |
| `cmd_id` | restoring command A's state into command B |

Silently accepting a mismatched context would produce a wrong answer with no
error anywhere — the worst possible failure mode for a system whose entire claim
is result preservation. `test_faults.c: rejected_restore_fails_the_command_loudly`
checks that a rejected restore **fails the command** rather than continuing.

## 3. Versioning

`version` is bumped whenever the layout or the meaning of any field changes. A
backend accepts only versions it understands. There is deliberately no
translation layer: a context is a short-lived object (microseconds to
milliseconds), never persisted, so forward compatibility is not worth its
complexity.

## 4. Why this and not configuration readback

| | This format | Readback |
| --- | --- | --- |
| Size | **72 B** | ≥ 404 B per frame, many frames |
| Cost | sub-µs over AXI4-Lite | **62.2 µs/frame** (EPOCH, same device) |
| Requires | instrumented RTL | nothing |

The tradeoff is generality for speed. See
`ARBITRARY_CHECKPOINTING_INVESTIGATION.md`.

## 5. Migration

Because the context names its accelerator *type* rather than its *instance*, a
context can in principle be restored on any compatible instance — which is
accelerator migration essentially for free once Lv3b exists. `zs_accel_info_t`
carries `supports_migration` for this. **Status: `designed`, not implemented.**
