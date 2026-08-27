# zsched Architecture

This document is the frozen, first-principles description of zsched as it exists
in this repository. It is written for a reader who has never seen the project.
Everything here is traceable to source, tests, or synthesis artifacts in the
tree; where a number is a simulation or an offline-implementation result, it is
labelled as such. No claim here is a hardware-in-the-loop measurement — the
PYNQ-Z2 board was unavailable, and nothing has executed on silicon.

- ABI source of truth: [`driver/zsched_abi.h`](driver/zsched_abi.h)
- Public runtime API: [`include/zsched/zsched.h`](include/zsched/zsched.h)
- Companion detail docs live under [`docs/`](docs/); this file is the top-level map.

---

## 1. The problem

A single FPGA accelerator on a small SoC is a **shared, non-preemptible
resource**. Once a command is handed to the fabric it runs to completion. If a
long, low-priority job owns the accelerator, every latency-sensitive job waits
for the whole thing to finish. Head-of-line blocking is unbounded in the length
of the running command.

Big GPUs solve this with hardware command queues, doorbells, and context
switching. Small SoC accelerators usually cannot preempt at all: they have one
command register set, one completion, and no way to save and reload mid-command
state.

**zsched builds the smallest credible GPU-style control structure on a
Zynq-7000** — multiple command queues, shared-memory descriptor rings,
interrupt-driven completions — and adds the one thing commodity accelerators
lack: **exact, bit-identical mid-command checkpoint and resume**. A job can be
paused at a safe point, its architectural state saved into a small tagged
PL-local context slot, another queue's job run on the same accelerator, and the
first job resumed to a result identical to the uninterrupted run.

The organizing principle is a strict split:

> **Policy is in software. Mechanism is in hardware.**
> The PL arbitrates among simultaneously-eligible queues with plain round
> robin. It never implements EDF, priority, or fairness. Software decides which
> queues are eligible; hardware only shares the accelerator among whatever
> software has enabled.

---

## 2. Inputs and outputs of the scheduler

**Inputs**

- **Jobs** submitted to a queue (`zs_submit`): an opcode, input/output buffers,
  scalar params, and advisory **hints** (priority, scheduling class, absolute
  deadline, period, estimated execution time, fair-share weight, preemptible
  flag). Hints are explicitly *not trusted*; the runtime cross-checks
  `estimated_ns` against an EMA of observed execution time.
- **Queue configuration**: accelerator name, bounded capacity, launch
  threshold (max in-flight), batch size, requested preemption level.
- **Policy selection**: one of 11 named policies, swappable at runtime.

**Outputs**

- **Scheduling decisions**: for each queue, grant the device (RESUME) or
  withhold it (SUSPEND). The default set grants exactly one queue and suspends
  the rest (`zs_policy_emit_exclusive`).
- **Command completions**: terminal state (COMPLETED / FAILED / CANCELLED /
  TIMEDOUT), result metadata, and per-command statistics (queue delay, exec
  time, preempt/restore counts, save/restore latency, context bytes).

The scheduler is a **pure decision function over an immutable snapshot**. It
never touches hardware, never blocks, never allocates on the hot path, and is
deterministic given the same snapshot and the same `now`. That determinism is
what lets `tests/unit/test_policy.c` replay traces and assert exact schedules
without a board.

---

## 3. System layers

```text
 applications
     │  libzsched public API  (submit / wait / suspend / resume / cancel)
     ▼
┌──────────────────────────────────────────────────────────────────────┐
│  C11 runtime (libzsched)                                              │
│    • per-queue worker + poller threads                                │
│    • bounded command pool, intrusive pending/inflight FIFOs           │
│    • scheduler thread → policy vtable (11 policies)                    │
│    • backend vtable: launch/poll/deactivate/interrupt/quiesce/…       │
└──────────────────────────────────────────────────────────────────────┘
     │                                   │
     │ sim backend                       │ driver-ring (mmio) backend
     │ (deterministic, board-free)       ▼
     │                          /dev/zsched  — Linux misc char driver, ABI v3
     │                              │  queue create · coherent buf alloc ·
     │                              │  submit · wait · queue control · mmap
     │                              ▼
     │                          coherent DDR rings  — per-queue SQ + CQ (64 B each)
     │                              │  producer/consumer pointers via AXI-Lite CSR
     ▼                              ▼
 (host model)             PL queue manager + AXI descriptor engine
                          (zs_queue_subsystem_axi)
                              │  round robin over eligible queues;
                              │  fetch 64 B descriptor over AXI4
                              ▼
                          preemption / checkpoint controller (zs_preempt_ctrl)
                              ├── per-queue tagged checkpoint slot {ver,queue,cmd,accel}
                              ▼
                          checkpointable accelerator (zs_accel_scan: sum / CRC32)
                              │  payload streamed over an AXI-stream boundary
                              │  (vendor AXI DataMover; not custom RTL)
                              ▼
                          completion writer → CQ ring + IRQ → driver wakes waiters
```

The runtime is transport-agnostic. The **same** runtime, policies, command
lifecycle, and preemption logic drive either the simulated backend or the real
driver-ring backend; only the `zs_backend_ops` vtable differs.

### 3.1 Runtime (C11, `runtime/`, `policies/`, `backends/`)

- **`zs_runtime`** owns devices, queues, the active policy, and one scheduler
  thread (`runtime/runtime.c`).
- **`zs_queue`** is the preemptible command queue (the XQueue analogue). Each
  queue owns two threads (`runtime/queue.c`):
  - a **worker** that launches pending commands, keeping at most
    `launch_threshold` in flight; and
  - a **poller** that drains completions from the backend and retires commands.
  Separating them keeps interrupt-driven completion off the launch path.
- **Command pool**: a bounded free-list of `zs_command` (no `malloc` on the hot
  path). Pending and in-flight commands live on intrusive FIFOs.
- **Events** (`runtime/event.c`): reference-counted; the caller owns its
  reference from the moment `zs_submit` returns, so an event may outlive the
  command it tracks.
- **Buffers**: pinned (`atomic_int refs`) while any command can use them;
  `zs_buffer_free` refuses with `ZS_ERR_BUSY` while pinned. This is what stops a
  cancelled or suspended command from having its memory pulled out from under
  the accelerator.

### 3.2 Policy subsystem (`policies/`, `include/zsched/policy.h`)

Eleven deterministic built-in policies register at startup:

| Name | Idea |
| --- | --- |
| `fifo` | first-come queue order |
| `rr` | round-robin timeslicing |
| `fp` | fixed priority |
| `aging` | priority with starvation aging |
| `wrr` | weighted round robin |
| `wfq` | weighted fair queuing (vruntime) |
| `srpt` | shortest remaining processing time |
| `edf` | earliest deadline first |
| `llf` | least laxity first |
| `class` | scheduling-class tiers |
| `adaptive` | class-aware blend that reacts to load |

A policy implements `schedule()` over a `zs_sched_snapshot` and may optionally
implement `recv_hint`, `tick_interval`, and `admit` (admission control). Shared
helpers (`zs_policy_laxity_ns`, `zs_policy_remaining_ns`,
`zs_policy_emit_exclusive`) keep policies comparable.

### 3.3 Backend vtable (`include/zsched/backend.h`)

A backend adapts one transport to the scheduler. Contract highlights:

- `launch()` **must not block** — write a descriptor/register and return.
- **Levels are additive**: a backend advertising `max_level = N` implements
  every hook for levels ≤ N.
- **poll() runs concurrently with launch()** on the same hwq (separate threads),
  so backends must be internally synchronised — a requirement ThreadSanitizer
  forced during development.

Backends present:

- **`sim`** (`backends/sim.c`): a deterministic host model that exercises
  Lv1/Lv2/Lv3a/Lv3b, used for all benchmarks and most tests. Board-independent.
- **`mmio` / driver-ring** (`backends/mmio.c`): talks to `/dev/zsched` over ABI
  v3 — creates hardware queues, allocates coherent buffers, submits descriptors,
  waits on completions. Advertises the real accelerator (`zynq0` / `scan0`).
- **`builtin`** (`backends/builtin.c`): registers the built-ins at runtime
  creation.

---

## 4. Preemption model

The capability ladder is adapted from **XSched (Shen et al., OSDI '25, Table
2)**, with one deliberate extension. XSched's Lv3 *restarts* idempotent commands
from the beginning because GPUs cannot resume from an interruption point. An
FPGA whose RTL we author can do better, so Lv3 is split:

| Level | Name | Mechanism | Cost |
| --- | --- | --- | --- |
| 0 | `NONE` | no host control once submitted | — |
| 1 | `BLOCK` | withhold launch of pending commands | ~ threshold × command_time |
| 2 | `DEACTIVATE` | stop the hwQueue selecting commands | ~ 1 × command_time |
| 3a | `RESTART` | interrupt running cmd, relaunch (needs idempotence, work lost) | safe-point latency + relaunch |
| 3b | `RESTORE` | interrupt + **exact** resume from a saved context | quiesce + context transfer |

Levels 1–2 are pure software mechanisms in the runtime. The launch threshold is
what bounds Lv1 latency to `threshold × command_time` (progressive launching,
adapted from XSched Fig. 6). **Lv3b is the research contribution**: the custom
accelerator RTL is instrumented to reach a safe point, hold its architectural
state stable while quiesced, export it, and later import it and continue to a
bit-identical result.

---

## 5. Key data structures

### 5.1 Descriptor and completion (ABI v3, 64 B each)

Both are exactly one 64-byte cache line, versioned and aligned
(`driver/zsched_abi.h`):

```c
struct zsched_hw_descriptor {  /* SQ entry */
    u32 version; u16 opcode; u16 flags; u64 cmd_id;
    u64 src_addr; u64 dst_addr; u32 work_count;
    u32 src_bytes; u32 dst_bytes; u32 params[4]; u32 reserved;
};
struct zsched_hw_completion { /* CQ entry */
    u32 version; u16 queue_id; u16 status; u64 cmd_id;
    u64 result_metadata; u64 exec_cycles; u64 work_done;
    u32 safe_point_cycles; u32 preemptions; u32 restores;
    u32 error_code; u32 sequence; u32 reserved;
};
```

### 5.2 Submission / completion rings

Per queue, the **driver** owns two coherent DDR rings: a submission queue (SQ)
of descriptors and a completion queue (CQ) of completions. Depth is
`2^ring_order`, `ring_order ∈ [2, 8]` (default 6 = 64 entries). Each ring has
monotonic 32-bit producer/consumer pointers exposed as AXI-Lite CSRs.

**Stale-entry protection** is by monotonic pointers *plus* a full expected
sequence carried in every completion: `slot = counter & (entries − 1)`, and the
driver rejects any completion whose `sequence` field does not match the expected
value. This makes ring wrap and stale slots safe without a valid bit.

### 5.3 Checkpoint context

Two representations, deliberately different:

- **RTL architectural state — 16 bytes** (`CTX[0..3]`): running sum (64-bit),
  non-final-inverted CRC32 state, index of the next input word. This is the
  exact state exported/imported by `zs_accel_scan` at a 64-word safe point.
- **Driver-side guarded envelope — 80 bytes** (`zs_mmio_context_v1_t`): the
  16-byte payload plus command tags (opcode, total, version) and an FNV-1a
  checksum at a compile-time-fixed offset 76. `restore()` rejects a context
  whose version or accelerator does not match — silently accepting a foreign
  context would violate a stated invariant.
- The **simulator** keeps its own older 72-byte private context; that is why
  `results/bench_sim.csv` reports `max_context_bytes = 72`.

Context lives in a **small PL-local register file**, one slot per queue, tagged
`{version, queue, cmd, accel}`. There is no spilling to DDR: four shallow slots
total a few kilobits; forcing them into BRAM would waste blocks and add
synchronous-read latency to restore.

---

## 6. Control / scheduling flow

### 6.1 Scheduler pass (`zs_runtime_schedule_once`)

1. Under `rt->mtx`, pin every queue (`atomic_fetch_add(refs)`) and snapshot it.
   Pinning under the same lock that guards unregistration guarantees a queue
   that has been unregistered can never be pinned.
2. Call `policy->schedule(snapshot, decisions)` **while still holding
   `rt->mtx`** — this is what makes `zs_runtime_set_policy` safe, and it is
   sound only because the policy contract forbids blocking/allocating/calling
   back, so the critical section cannot invert the `rt->mtx → q->mtx` order.
3. Release `rt->mtx`, then apply SUSPEND/RESUME decisions. Applying them
   *outside* the lock is what stops a slow backend quiesce from deadlocking
   against queue creation.
4. Drop the pins.

The scheduler thread wakes on a policy-defined tick or on `zs_runtime_notify`
(event-driven), whichever comes first.

### 6.2 Command state machine (`include/zsched/zsched.h`)

```text
NEW → PENDING → INFLIGHT → RUNNING → COMPLETED
                   │           │
                   │           ├─ SUSPENDING → SUSPENDED → PENDING   (resume)
                   └───────────┴─ CANCELLED / FAILED / TIMEDOUT
```

`PENDING` is the state that makes scheduling possible: the host still owns the
command and can reorder, hold, or cancel it. `INFLIGHT`/`RUNNING` are on the
hardware. Suspension returns a command to `PENDING` so it is re-launched (Lv3a)
or restored (Lv3b). Transitions are validated by `zs_cmd_transition_valid`.

---

## 7. End-to-end: one command, driver-ring path

1. Application calls `zs_submit(queue, job)`; the command enters the host-side
   PENDING buffer (asynchronous — submit and launch are split).
2. The queue worker, subject to the scheduler, launches it: the driver-ring
   backend issues `ZSCHED_IOC_SUBMIT`.
3. The driver validates opaque buffer handles and parameters, translates handles
   to DMA addresses, and writes a 64-byte descriptor into the coherent SQ ring.
4. `dma_wmb()`, then the driver advances the SQ producer pointer (an AXI-Lite
   CSR write — **the doorbell**).
5. When this queue wins round robin, the PL queue manager fetches the descriptor
   over AXI4 and dispatches it to the accelerator.
6. The accelerator streams payload (vendor DataMover) and runs, checkpointing on
   a preempt request at the next 64-word safe point.
7. On completion the manager writes a 64-byte completion into the CQ ring,
   advances the CQ producer, and raises `ZS_IRQ_COMPLETION`.
8. The driver ISR W1C-acks the cause and wakes the waiter; `ZSCHED_IOC_WAIT`
   drains one completion, validates its monotonic sequence, and releases the
   pinned buffers.

A preemption between another queue's job is the same flow with a detour at step
6: `quiesce → checkpoint (export 16 B) → run other queue → restore (import) →
continue`, producing a bit-identical result.

---

## 8. Hardware (RTL, `rtl/`)

Three custom blocks compose into `zs_queue_scan_top`:

- **`zs_queue_subsystem_axi`** — the queue manager. An AXI4-Lite control slave
  (global CSRs at `0x000`, four per-queue windows at `0x100`, 0x40 each), a
  focused AXI4 memory master that reads descriptors and writes completions as
  **aligned single beats**, round-robin queue selection, four tagged checkpoint
  slots, the IRQ block, and hardware event counters.
- **`zs_preempt_ctrl`** — the safe-point quiesce / abort / restore handshake,
  maintaining `INV-CTX-STABLE` (context stable while quiesced).
- **`zs_accel_scan`** — a stateful **sum (op 2)** / order-sensitive **CRC32 (op
  3)** engine that exports and imports exact architectural state at 64-input-word
  safe points.

**Payload movement is deliberately out of scope for the custom RTL.** The queue
manager fetches only descriptors and writes only completions. In the offline
Zynq block design a **vendor AXI DataMover MM2S** channel on PS HP1 streams
payload to the accelerator; the ring master uses HP0. A preemption interlock
drains and discards the abandoned MM2S tail (via TLAST/status) before another
queue may own the stream. In simulation the DataMover is modelled independently
from descriptor memory.

---

## 9. What is implemented vs. experimental

| Area | Status |
| --- | --- |
| C11 runtime, deterministic simulator, 11 policies | **implemented**; native + ASan/UBSan/TSan clean |
| `libzsched` driver-ring backend (`zynq0`/`scan0`) | **implemented**; injected-driver tests pass |
| Linux char driver: queues, coherent rings, IRQ, mmap | **implemented**; not target-compiled (no PYNQ kernel tree here) |
| Fixed-width driver/PL ABI v3 | **implemented**; layout/error/race tests pass |
| PL queue manager + AXI descriptor/completion engine | **implemented**; 3510-check directed+randomized sim passes |
| Integrated queue/DataMover/preemption boundary | **implemented**; 774-check switch/drain/restore/error sim passes |
| Exact save/switch/restore across queues (Lv3b) | **verified** in RTL sim + mock backend |
| Formal checkpoint/controller proofs | k-induction prove + BMC + cover pass |
| OOC synth + P&R on `xc7z020` | **routed, 100 MHz met** (§10) |
| Integrated PS7/PL implementation | **routed at 100 MHz**; BIT/HWH/XSA emitted |
| PYNQ-Z2 hardware bring-up | **pending — board unavailable, nothing run on silicon** |
| Arbitrary-cycle checkpoint of third-party IP | **not attempted**; safe points are at 64-word boundaries in instrumented RTL only |

---

## 10. Verification and measured results

All numbers below trace to artifacts in this tree. Simulation results are
simulation results; routed netlists are offline implementation, not board
measurements.

**Software (`make test`, 9/9 CTest, ~6 s):** state, policy, containers,
runtime, preemption, concurrency, fault injection, mmio/driver-ring integration,
and the RTL checkpoint-integration aggregate. Warnings-as-errors, ASan/UBSan,
TSan, cppcheck reported clean by `scripts/run_tests.sh`.

**RTL simulation (`make rtl`, 4,332 checks total, 0 failures):**

| Testbench | Checks | Coverage |
| --- | --- | --- |
| `tb_preempt_equivalence` | 15 | save→abort→restore reproduces uninterrupted sum/CRC |
| `tb_axi_checkpoint_integration` | 33 | randomized live-point checkpoint equivalence |
| `tb_queue_subsystem` | 3510 | 4 queues, ring wrap, activation, IRQ, backpressure, malformed descriptors, CQ-full |
| `tb_queue_scan_top` | 774 | MM2S addr/BTT, checkpoint-tail discard, queue switch, restore, DataMover error |

**Formal:** unbounded controller safety/progress by k-induction, plus checkpoint
BMC and cover reachability (`rtl/formal/`, `make formal`).

**Synthesis — OOC `zs_queue_subsystem_axi`, `xc7z020clg400-1`, 100 MHz**
(`build/final/synth/summary.txt`):

| Metric | Value |
| --- | --- |
| Slice LUTs / registers | 5726 / 6054 |
| BRAM / DSP | 0 / 0 |
| WNS / TNS | **+0.127 ns** / 0.000 ns |
| Timing at 100 MHz | **met** |

The reproduced unpipelined baseline was WNS −4.375 ns / 1,910 failing endpoints
(`build/synth/summary.txt`). Timing was closed **architecturally** — registering
queue selection, ring-mask/offset generation, base addition, and CQ occupancy,
and replacing the dynamic queue search with a four-entry rotating priority
encoder — with **no timing exceptions or clock relaxation**. Every iteration is
recorded in [`docs/implementation/TIMING_CLOSURE.md`](docs/implementation/TIMING_CLOSURE.md).

**Integrated PS7/PL overlay (`build/final/overlay/`):** routed WNS **+0.402 ns**,
WHS +0.020 ns, 0 failing endpoints, 6,167 LUT / 6,070 FF / 1.5 BRAM (vendor
DataMover FIFO) / 0 DSP, 0 DRC errors. BIT/HWH/XSA emitted; SHA-256 recorded in
`TIMING_CLOSURE.md`. **Not board-executed.**

**Scheduler behaviour (`results/bench_sim.csv`, simulator backend):** the 11
policies plus the four preemption levels for `fp`, over 4 clients × 120 jobs.
These are host-simulator latencies (host-machine dependent), used to compare
policy/level behaviour — foreground p50/p95/p99, deadline misses, throughput,
fairness, preemptions, and save latency — **not** PYNQ numbers.

---

## 11. Performance considerations and tradeoffs

- **Round-robin critical path.** The original arbitration+address cone was the
  timing bottleneck (17 logic levels, route-dominated). Splitting it into
  registered stages and using a fixed 4-entry rotating priority encoder closed
  timing; the residual worst path is now the occupancy-high-water comparison
  into sticky IRQ generation, not arbitration.
- **Context in registers, not BRAM.** Four shallow, independently-updated
  checkpoint slots map naturally to a register file. Forcing BRAM would waste
  blocks and add read latency to restore. OOC BRAM = 0 is expected, not a
  missing feature.
- **Custom RTL moves only descriptors/completions.** Bulk payload DMA is vendor
  IP. This keeps the custom AXI master simple (aligned single beats) and lets
  the timing/verification effort focus on scheduling and checkpoint correctness.
- **Safe points at 64-word granularity.** Checkpoint targets explicitly
  instrumented RTL, not arbitrary-cycle capture of third-party IP. This bounds
  preempt latency to the distance to the next safe point and keeps the exported
  state tiny (16 B).
- **Single physical accelerator.** With one `scan0` instance, Lv2 (deactivate)
  is degenerate when only one queue is eligible; the interesting behaviour is at
  Lv3b across multiple eligible queues.

---

## 12. Relationship to prior work (as supported by the repo)

The design borrows XSched's structure directly and cites it in-source: the
three-level preemption model (`include/zsched/zsched.h`), the small
`schedule()/recv_hint()` policy contract (`include/zsched/policy.h`), the
HwQueue/XAL backend abstraction (`include/zsched/backend.h`), and progressive
launching to bound Lv1 latency (`runtime/queue.c`). The extension over XSched is
**Lv3b exact resume**, made possible because the accelerator RTL is authored
here rather than a black-box GPU. See
[`docs/research/XSCHED_DEEP_DIVE.md`](docs/research/XSCHED_DEEP_DIVE.md).

---

## 13. Boundaries and non-goals

- Simulation results are never presented as PYNQ latency; a routed netlist is
  not hardware-in-the-loop.
- Hardware round robin is a resource-sharing mechanism, not a policy.
- The custom RTL moves descriptors and completions only; bulk DMA is vendor IP.
- Checkpointing targets instrumented RTL at 64-word safe points, not arbitrary
  capture of third-party IP.
- Context is PL-local registers; no DDR spill this milestone.
- No daemon, multi-process isolation, general DMA engine, migration, or web UI.
