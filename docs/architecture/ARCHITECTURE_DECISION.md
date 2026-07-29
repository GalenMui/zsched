# Architecture Decision Record

**Status:** `designed`. Decision made on evidence from `ENVIRONMENT_EVIDENCE.md`,
`ZYNQ_CAPABILITY_AUDIT.md`, and `XSCHED_DEEP_DIVE.md`.
**Date:** 2026-07-28.

---

## 1. Forces

Five facts from the research phase constrain every option:

- **F1 — The board is unreachable** (E-4, E-5). No JTAG, no network route. Any architecture whose
  first working milestone requires the board delivers nothing today.
- **F2 — The toolchain is fully proven for this part** (E-1, E-3): a routed 100 MHz PYNQ-Z2
  bitstream already exists on this host. RTL and synthesis work is *low* risk; board work is
  *blocked* risk. These are different risks and should be scheduled differently.
- **F3 — Cache maintenance is privileged**, but coherent-allocation and ACP escape routes exist
  (audit §5). A kernel module is therefore a *performance* decision, not a *feasibility* gate.
- **F4 — Lv2 is only meaningful if a real hwQueue exists in PL** (audit §4). Without a PL-side
  descriptor fetcher, Lv2 collapses into Lv1 and one of XSched's three levels is vacuous.
- **F5 — The research contribution lives at Lv3b** (deep dive §7, §3.3): XSched's FPGA support is
  Lv1-only, its Lv2 for FPGA is unimplemented, its Lv3 for FPGA is declared impossible, and its
  Lv3 *anywhere* is restart-based. True save/restore on an FPGA is the open ground.

---

## 2. Candidates evaluated

| | Architecture | One-line |
| --- | --- | --- |
| **A** | Linux user-space runtime | C library + daemon, MMIO via UIO, shared-memory rings |
| **B** | Kernel-managed scheduler | char device, `ioctl`/`mmap`/`poll`, DRM-scheduler-like |
| **C** | Split runtime + FPGA scheduling shell | host C control plane + PL command processor/queue manager |
| **D** | Bare-metal / RTOS control plane | ARM core drives everything, no Linux |
| **E** | Hybrid AMP | Linux on CPU0, real-time scheduler on CPU1, IPIs + shared memory |
| **F** | FPGA-resident microkernel | Apiary-style message-passing hardware kernel |

### 2.1 Comparison

Scored 1–5 (5 = best). "Feasibility evidence" is weighted heavily because charter §12.3 requires
evidence, and because F1 makes unverifiable choices dangerous.

| Criterion | A | B | C | D | E | F |
| --- | --- | --- | --- | --- | --- | --- |
| Max preemption level reachable | 3 (Lv1/Lv3a) | 4 | **5** (Lv1–Lv3b) | 4 | 4 | 5 |
| C implementation depth | 4 | **5** | **5** | 4 | 5 | 3 |
| Architectural novelty | 2 | 3 | **5** | 2 | 4 | **5** |
| FPGA resource cost (5 = cheap) | **5** | **5** | 3 | **5** | **5** | 1 |
| Latency | 3 | 4 | 4 | **5** | **5** | 4 |
| Determinism | 2 | 3 | 4 | **5** | **5** | 4 |
| Isolation | 2 | **5** | 4 | 1 | 3 | **5** |
| Complexity (5 = simple) | **5** | 3 | 3 | 3 | 2 | 1 |
| Portability | 4 | 3 | 3 | 1 | 1 | 2 |
| Debuggability | **5** | 2 | 4 | 2 | 1 | 2 |
| Extension potential | 3 | 4 | **5** | 2 | 4 | **5** |
| Research value | 2 | 3 | **5** | 1 | 4 | **5** |
| XSched-concept compatibility | 4 | 4 | **5** | 3 | 4 | 3 |
| **Feasibility evidence today** | **5** | 2 | **4** | 2 | 2 | 1 |
| **Progress possible while board is down** | **5** | 2 | **4** | 1 | 1 | 2 |

### 2.2 Why each non-selected option loses

- **B (kernel-first).** Rejected *as the starting point*, not on difficulty (charter §12.2 forbids
  that reasoning) but on **sequencing**: the driver must match the board's exact kernel version,
  which is unknown and unknowable while F1 holds (A-2/A-3). Building a driver against a guessed
  kernel is unverifiable work. F3 removes the feasibility argument for doing it first. **Retained
  as a committed Stage-6 deliverable** once the board is up.
- **D (bare-metal).** Best determinism, but abandons Linux, multi-process clients, and the entire
  multi-client/isolation half of the charter (§4.5, §4.9). It also cannot host the benchmark
  harness. Rejected as primary; its *value* (deterministic timing) is captured by E as an extension.
- **E (AMP).** Genuinely attractive for scheduler jitter, and the charter explicitly asks for it.
  But it is an *optimisation of the control plane*, and it presupposes a working control plane.
  It also compounds F1: AMP bring-up is board-only work. **Retained as a stretch goal** with a
  measurement-driven trigger (adopt if measured scheduler jitter on stock Linux exceeds budget).
- **F (FPGA microkernel).** Highest novelty, but XC7Z020 has 53 K LUTs and 630 KB BRAM (audit §1).
  A message-passing hardware microkernel *plus* multiple accelerators *plus* checkpoint logic does
  not credibly fit, and spending the area there buys isolation we can get more cheaply in software.
  **Not rejected outright** — a reduced form (hardware queue manager + per-client access control in
  the shell) is exactly what C's PL shell grows into. Recorded as `blocked-by-area`, revisit after
  the first utilisation measurement.
- **A (pure user space).** Wins today, loses tomorrow: it cannot reach Lv2 (F4 — no PL hwQueue) and
  cannot reach Lv3b (needs RTL). It is a *component* of the answer, not the answer.

---

## 3. Decision

> **Primary architecture: C — a split runtime with an FPGA scheduling shell, whose host control
> plane is initially realised as Architecture A (user-space, UIO-based) and which absorbs
> Architecture B's kernel driver at Stage 6.**

This is not a compromise between A and C; it is C, with the observation that C's *host* half is
A's deliverable and can be built and fully tested first.

### 3.1 The system

```
 ┌─ application process ────────────┐   ┌─ application process ──┐
 │ libzsched  (C11, opaque handles) │   │ libzsched              │
 │   zs_queue → pending ring        │   │                        │
 │   agent thread ── events ──┐     │   │        ── events ──┐   │
 └────────────┬───────────────┼─────┘   └───────────┬────────┼───┘
              │ submit        │ shm IPC             │        │
              ▼               ▼                     ▼        ▼
        ╔═══════════════════════════════════════════════════════╗
        ║  zschedd — scheduling daemon (separate process)        ║
        ║    global XQueue status · pluggable policy · hints     ║
        ║    control plane only — commands never transit here    ║
        ╚═══════════════════════╤═══════════════════════════════╝
                                │ suspend/resume decisions
              ┌─────────────────┴──────────────────┐
              │ backend interface (vtable struct)  │
              ├──────────┬───────────┬─────────────┤
              │ sim      │ uio/mmio  │ kernel drv  │   ← Stage 2 / 3 / 6
              └──────────┴─────┬─────┴─────────────┘
                               │ AXI4-Lite (GP0) + AXI-HP
        ╔══════════════════════▼════════════════════════════════╗
        ║  PL: zsched shell (xc7z020)                           ║
        ║   descriptor fetcher (= hwQueue)  ← Lv2 deactivate    ║
        ║   preemption controller          ← Lv3 interrupt      ║
        ║   context DMA (export/import)    ← Lv3b save/restore  ║
        ║   event log + free-running cycle counter  ← metrics   ║
        ║   ┌────────────┬────────────┬────────────┐            ║
        ║   │ accel A    │ accel B    │ accel C    │            ║
        ║   │ stateless  │ stateful   │ deep-pipe  │            ║
        ║   └────────────┴────────────┴────────────┘            ║
        ╚═══════════════════════════════════════════════════════╝
```

### 3.2 Division of responsibility (charter §1.4)

| Concern | Location | Why |
| --- | --- | --- |
| Public API, buffers, events | `libzsched` in-process | Zero IPC on the fast path |
| Command pending buffer, progressive launching | `libzsched` worker thread | XSched's XPreempt design; keeps launch off the daemon |
| Policy decisions | `zschedd` daemon | Global view across processes; swappable; testable headless |
| Command → descriptor translation | backend | Accelerator-specific |
| **Which command runs next in hardware** | **PL descriptor fetcher** | Must be able to stop dequeuing without host round-trip (F4) |
| Safe-point detection, quiesce | **accelerator wrapper (RTL)** | Only the datapath knows when state is stable |
| Context serialise/deserialise | **accelerator + context DMA (RTL)** | Only the datapath knows what state *is* |
| Cache maintenance | coherent alloc (v1) → kernel driver (Stage 6) | F3 |
| Timestamping | PL counter + host CLOCK_MONOTONIC_RAW | Audit §6 |

### 3.3 Preemption levels this architecture targets

| Level | Mechanism here | Status |
| --- | --- | --- |
| Lv1 | Host blocks launching; progressive threshold | `designed` — pure software, no board needed |
| Lv2 | Deactivate bit stops the PL descriptor fetcher | `designed` — needs the shell |
| Lv3a | Abort running command, relaunch from the in-flight log (XSched-equivalent, restart-based, idempotent only) | `designed` |
| **Lv3b** | **Pause request → safe point → quiesced → context export over AXI → restore later, exact resumption, no lost work, no idempotence requirement** | `designed` — **the contribution** |

Lv3b is *strictly stronger than XSched's Lv3*, which restarts idempotent kernels from the beginning
(deep dive §3.3). Claiming this requires proving bit-exact output equality between preempted and
uninterrupted runs (charter §7.4) — that proof obligation is written into `VERIFICATION_PLAN.md`.

---

## 4. What is retained from the other architectures

Charter §12.2 forbids silently deleting advanced goals. Explicit register:

| Capability | From | Status | Trigger / blocker |
| --- | --- | --- | --- |
| Kernel char driver, `ioctl`/`mmap`/`poll`, DMA buffer mgmt | B | **committed** (Stage 6) | Blocked on A-2 (board) + A-3 (cross-toolchain) for kernel version |
| Explicit cache-sync ioctls, streaming DMA | B | **committed** (Stage 6) | Same |
| Per-client contexts + quotas enforced in kernel | B | **experimental** | After Stage 6 |
| AMP: RT scheduler pinned to CPU1, IPI signalling | E | **stretch** | Adopt if measured scheduler jitter on stock Linux exceeds budget |
| Bare-metal deterministic control plane | D | **blocked-by-scope** | Conflicts with multi-process clients; only as an ablation |
| Hardware priority queues / queue manager in PL | C/F | **experimental** | After first utilisation measurement |
| Capability-based per-client isolation in PL | F | **blocked-by-area** | 53 K LUT budget; revisit post-measurement |
| Message-passing hardware microkernel | F | **blocked-by-area** | Documented: XC7Z020 area (audit §1) |
| Arbitrary-cycle capture via PCAP readback + CAPTUREE2 | — | **experimental** | F-4, F-5; no public EPOCH artifact |
| Partial reconfiguration / accelerator hot-swap | — | **experimental** | F-7 (licence check) |
| Accelerator-context migration between instances | — | **experimental** | Requires Lv3b first; then it is nearly free |
| Multiple accelerator classes | — | **committed** | Stage 8 |

---

## 5. Consequences and sequencing

The decision implies this order, chosen so that **F1 blocks as little as possible**:

1. **Stage 2 — host runtime + policies + simulated backend.** Fully testable natively with
   ASan/UBSan/TSan. Deterministic simulated accelerator with programmable safe-point behaviour.
   *No board needed.* This exercises Lv1 and the entire policy subsystem.
2. **Stage 3/5 RTL, partially implemented.** `zs_preempt_ctrl` and the stateful
   `zs_accel_scan` safe-point/context path are simulated and routed. The
   descriptor fetcher and additional accelerator classes were not built, so Lv2
   remains degenerate and the intended shell is incomplete.
3. **Stage 4 — multi-client, cancellation, shutdown.** Host-side. *No board needed.*
4. **Stage 6+ — board bring-up, kernel driver, real measurement.** Gated on A-2.

The one thing this ordering cannot produce without the board is **board-measured numbers**. Per
charter §12.4 those will be reported as `simulated` / `synthesized` / `routed` until E-4 is fixed,
and never as `board-tested`.

### 5.1 Accepted risks

| Risk | Mitigation |
| --- | --- |
| Board never becomes available → no hardware results | RTL results still reportable as `routed` + cycle-accurate simulation; the contribution (Lv3b mechanism, area, cycle costs) survives. Stated as a threat to validity. |
| Simulated backend flatters the scheduler | Simulated backend is calibrated against RTL cycle counts, and is never the sole evidence for a preemption claim. |
| PL shell area crowds out accelerators | Utilisation measured at Stage 3 before committing to Stage 8 multi-accelerator. |
| Lv3b context proves larger than expected for the deep-pipeline accelerator | That is a *result*, not a failure — the context-size/latency tradeoff is an explicit study (charter §8.4). |
