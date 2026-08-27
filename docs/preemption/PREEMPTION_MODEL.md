# Preemption Model

**Status:** `implemented` in the simulator and the ABI-v3 queue-driven hardware
path; mock and RTL integration tests pass, including preemption/resume across
multiple hardware queues. The pipelined queue manager routes OOC with positive
slack at 100 MHz; board validation is pending. The capability hierarchy below is
unchanged from earlier milestones.

This document defines zsched's capability hierarchy, the safe-point protocol, and
exactly what each level does and does not guarantee. Charter §12.4 governs the
language used here: restart is never called restoration, and waiting for
completion is never called preemption.

---

## 1. Capability hierarchy

Adapted from XSched's three-level hardware model (OSDI '25, Table 2), with Lv3
split because XSched's own Lv3 does not restore state.

| Level | Enum | Targets | Mechanism | Work lost? | Latency |
| --- | --- | --- | --- | --- | --- |
| **Lv1** | `ZS_PREEMPT_BLOCK` | *pending* commands | Host withholds launch | none | ≈ `threshold × T` |
| **Lv2** | `ZS_PREEMPT_DEACTIVATE` | *in-flight* commands | hwQueue stops selecting | none | ≈ `1 × T` |
| **Lv3a** | `ZS_PREEMPT_RESTART` | *running* command | Abort; relaunch from start | **all progress on that command** | safe-point + relaunch |
| **Lv3b** | `ZS_PREEMPT_RESTORE` | *running* command | Quiesce → export context → restore | **none** | safe-point + context transfer |

`T` = one command's execution time. The Lv1/Lv2 rows reproduce XSched's Fig. 11
scaling; the Lv3 rows are independent of `T`, which is the entire reason to
build them for long-running FPGA kernels.

### 1.1 Why Lv3 is split

XSched §6.3 states plainly that NVIDIA GPUs cannot resume an aborted kernel, so
XSched "only preempts idempotent kernels and restarts them from the beginning".
That is a real mechanism with a real cost, and it is what `ZS_PREEMPT_RESTART`
models. It is **not** context restoration:

- it requires the command to be idempotent (a human must certify this);
- it discards all progress, so preempting a nearly-finished command is maximally
  expensive;
- it is simply wrong for stateful work — a running sum restarted from zero after
  consuming half its input produces a wrong answer.

`ZS_PREEMPT_RESTORE` has none of those properties, because we author the RTL and
can therefore expose the architectural state. Both are implemented, and
`tests/integration/test_preemption.c` exercises each under the conditions where
it is valid.

### 1.2 Levels are additive

`suspend()` composes rather than switches:

```
suspend(q):  q.suspended = true                    // Lv1 always
             if level >= Lv2: deactivate(hwq)
             if level == Lv3a: interrupt(hwq)
             if level == Lv3b: quiesce(hwq); checkpoint(each running cmd)
```

A backend that implements a level badly therefore degrades to
correct-but-slow, never to incorrect. This property is inherited from XSched and
is deliberately preserved; the fault-injection suite proves it by making
`quiesce` and `checkpoint` fail and checking that results are still correct.

### 1.3 Capability is reported, not assumed

Each accelerator reports `max_level` at runtime
(`zs_accel_info_t.max_level`). A queue's requested level is **clamped** to what
the backend actually offers, and an explicit request above the maximum is
refused with `ZS_ERR_UNSUPPORTED`. The three reference accelerators genuinely
differ, which keeps this honest:

| Accelerator | Max level | Why |
| --- | --- | --- |
| `sim_vector` / `zs_accel_vector` | Lv3b | stateless, trivially chunkable |
| `sim_scan` / hardware `scan0` | Lv3b | stateful, but state is small and nameable |
| `sim_pipeline` | Lv2 | deep pipeline; no cheap safe point mid-command |

---

## 2. The safe-point protocol

The core of Lv3b. Implemented in `rtl/shell/zs_preempt_ctrl.v`.

```
   host                    controller                 datapath
    |                          |                          |
    |-- pause_req = 1 -------->|                          |
    |                          |-- issue_en = 0 --------->|   stop starting
    |                          |                          |   new chunks
    |                          |<-- (finishes chunk) -----|
    |                          |<-- at_safe_point = 1 ----|
    |<-- quiesced = 1 ---------|                          |   STATE STABLE
    |                          |                          |
    |        queue manager captures tagged local context |
    |                          |                          |
    |-- pause_req = 0 -------->|                          |
    |-- resume_req ----------->|-- ctx_load ------------->|   reinstate
    |                          |-- issue_en = 1 --------->|   continue
```

### 2.1 The one invariant

> **INV-CTX-STABLE** — while `quiesced` is asserted, no register forming part of
> the exported context may change.

Everything else is bookkeeping; this is what makes the exported context
meaningful. It holds by construction because the only place the context is
written is guarded by `may_consume`, which is false whenever the controller has
dropped `issue_en` and the datapath has finished its chunk. It is additionally
checked by directed testbenches and a bounded formal harness. Controller
command legality/progress properties pass unbounded k-induction.

### 2.2 Draining, and why freezing is wrong

The first implementation dropped `issue_en` and expected the datapath to stop
immediately. That was wrong in a way worth recording, because the testbench
caught it and the failure mode is instructive:

- stopping mid-chunk leaves the accumulator half-updated — the state is *not*
  stable, so capturing it would restore to a wrong answer;
- worse, `at_safe_point` is defined as a chunk boundary, so a datapath frozen
  mid-chunk **never reaches one** and every quiesce times out.

The correct rule, and the one Attia & Betz (TRETS '20) derive: a task may only
be stopped at a *declared safe point*, so `issue_en` gates the start of a new
chunk while the current chunk always runs to completion. The datapath signals
`may_consume = issue_en || (chunk_cnt != 0)`.

### 2.3 Behaviour in the awkward cases

Charter §5.4 asks for each of these explicitly.

| Situation | Behaviour |
| --- | --- |
| pause while idle | `at_safe_point` is asserted when inactive, so quiesce completes in ~2 cycles rather than timing out. Tested. |
| pause during startup | Same: no chunk in progress, immediate safe point. |
| pause mid-chunk | Chunk drains to its boundary, then quiesces. Bounded by chunk length. |
| pause during output backpressure | The datapath cannot advance, so the chunk cannot finish; the quiesce timer expires and `quiesce_fail` is raised. The runtime then degrades to waiting. **Honest failure, not a fabricated context.** |
| repeated pause requests | `pause_req` is a level, not a pulse. Re-asserting while quiesced is a no-op. |
| cancellation while paused | The runtime retires the command and issues `cancel` to the backend; the controller returns to `S_RUN` on `pause_req` deassert. |
| reset while paused | `rst_n` returns the controller to `S_RUN` and clears all state. Any exported context is stale and is rejected on restore by its command-id check. |
| timeout before safe point | `quiesce_fail` latches; the controller resumes normal issuing. The runtime logs it and lets the command finish. |
| completion at the requested terminal safe point | Completion wins over checkpoint capture and retires normally. A terminal `index == work_count` context is never saved/restored. |
| outstanding MM2S tail after checkpoint | The integrated wrapper drains/discards through TLAST and consumes status before admitting another queue, then restore reissues only the remaining payload. |
| malformed / foreign context | Rejected before `CTX_WRITE` with `ZS_ERR_UNSUPPORTED`; magic, version, accelerator, command, opcode, length, index bound, and checksum must match. |

---

## 3. Costs and bounds

### 3.1 Physical area/timing

Vivado 2025.2 places and routes the pipelined ABI-v3 queue manager
(`zs_queue_subsystem_axi`) OOC at a 10 ns target: 5,726 LUTs, 6,054 registers,
zero BRAM, no DSPs, WNS +0.127 ns, TNS 0, and WHS +0.098 ns. The reproduced
baseline was WNS −4.375 ns/TNS −3403.145 ns; explicit selection, ring-offset,
address-add, and CQ-occupancy stages closed the cone without exceptions. The
retired v2 reports are superseded. OOC excludes PS/interconnect/DataMover and
top-level effects, so the routed integrated overlay remains final timing
authority. See `docs/implementation/TIMING_CLOSURE.md`.

### 3.2 Context size

The raw architectural context is 16 bytes. The hardware backend's complete
versioned and checksummed runtime envelope is **80 bytes**, measured by ABI
layout tests and `max_context_bytes` in the three-preemption mock equivalence
case. The simulator's private legacy envelope remains 72 bytes.

### 3.3 Safe-point bound

Safe points occur every 64 consumed words. With continuously valid payload this
is at most 64 datapath cycles (0.64 µs at 100 MHz). AXI/DataMover backpressure
can extend that latency, and the quiesce timeout makes the failure explicit if
the current chunk cannot drain. `SAFEPT` reports the actual pause-to-quiesced
count; only a board distribution can replace the no-backpressure bound with
measured percentiles.

---

## 4. What is *not* claimed

- No result here is board-measured. The board is unreachable (E-4).
- Lv3b is demonstrated for accelerators **we instrumented**. Checkpointing
  uninstrumented third-party IP would require configuration readback, which is
  unproven on this platform (experiments F-4, F-5).
- Arbitrary-*cycle* capture is **not** implemented. Our safe points are chunk
  boundaries, which is a strictly weaker guarantee than EPOCH's arbitrary-cycle
  interruption, and the preemption latency bound reflects that.
- The `sim_pipeline` class deliberately does **not** support Lv3b. Not every
  accelerator can, and the model reports that rather than pretending.
