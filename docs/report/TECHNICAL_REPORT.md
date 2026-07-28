# zsched: Preemptive Accelerator Scheduling with Exact Resumption on a Zynq-7000 SoC

**Technical report, v0.1 — 2026-07-28**
Galen Mui

---

## Abstract

Accelerator hardware schedulers are non-preemptive, which causes priority
inversion and unpredictable tail latency when a device is shared. XSched
(OSDI '25) addresses this with a portable preemptible command-queue abstraction
and a three-level hardware capability model, and demonstrates it across ten
accelerators. Its FPGA support, however, is **Level-1 only** — obtained as a side
effect of a generic OpenCL adapter — and its Level-3 mechanism, on every platform,
**restarts idempotent kernels from the beginning** rather than resuming them.

We ask whether an FPGA can do better, on the grounds that when the accelerator
RTL is ours to author, its architectural state is a design parameter rather than
an opaque blob. We present **zsched**, a C11 accelerator scheduling runtime for
the Zynq-7000 (PYNQ-Z2, XC7Z020) that implements four preemption levels,
including **Lv3b: interruption with exact resumption** — bounded preemption
latency with no lost work and no idempotence requirement.

We demonstrate bit-exact result preservation across repeated preemption of a
*stateful* accelerator, in both a C runtime and RTL simulation, with tests that
also assert the preemption mechanism actually fired. The preemption controller
costs **24 LUTs and 41 flip-flops** (under 0.05 % of an XC7Z020) at 272 MHz, and
a context is **72 bytes** — roughly two orders of magnitude cheaper than the
62.2 µs-per-frame configuration readback reported by EPOCH on the same device.
Against unscheduled execution, scheduling improves foreground p99 latency by
**2.06×**, at a cost of roughly 2.5× aggregate throughput.

**The target board was unreachable throughout this work.** No result here is
board-measured, and the architecture was chosen so that the critical path — the
correctness claim included — could be established without it.

---

## 1. Motivation

A single accelerator shared between a latency-sensitive foreground task and a
throughput-oriented background task is the common case at the edge, and the case
hardware schedulers handle worst. Without preemption, a long background command
blocks an urgent one for its entire duration.

XSched's insight is that the host can regain control by interposing a buffer in
front of the device queue: commands are *submitted* to a host-side queue and
*launched* to hardware later, so scheduling decisions remain possible. The
question this project asks is what happens at the other end — once a command is
already executing, how cheaply can it be stopped, and must its work be thrown
away?

---

## 2. Background: what XSched does and does not provide

Read in full from the OSDI '25 proceedings and cross-checked against the source
at `XpuOS/xsched`.

**XQueue** exposes `submit` / `wait` / `suspend` / `resume`. **The multi-level
hardware model** defines Lv1 (block pending commands), Lv2 (deactivate the
hardware queue), Lv3 (interrupt the running command), with preemption latency
scaling as `N·T`, `1·T`, and constant respectively.

Two facts define our opening, both from primary sources:

1. **Table 3** records Xilinx FPGA support via OpenCL as Lv1-only, with Lv2
   marked supportable-but-unimplemented and Lv3 marked **not supportable**. The
   repository contains no Xilinx or Zynq backend. The single FPGA evaluated is a
   datacenter-class VU9P running vector addition.
2. **§6.3** states that NVIDIA GPUs cannot resume an aborted kernel, so XSched
   "only preempts idempotent kernels and restarts them from the beginning".

The `○` against FPGA Lv3 is a judgement about the *OpenCL/XRT software stack*,
where a kernel is an opaque compiled object. It is not a property of FPGAs.

---

## 3. Design goals and non-goals

**Goals.** A reusable C11 runtime, not a workload harness. Pluggable policies
testable without hardware. A capability model that reports what each accelerator
can actually do. Exact resumption where the accelerator supports it. Honest
degradation everywhere else.

**Non-goals.** Not a PYNQ Python wrapper. Not an EPOCH reproduction — no artifact
exists to reproduce. Not a datacenter shell; the constrained-device setting is
the point, because it makes the *area cost* of preemption a first-class result
rather than a rounding error.

---

## 4. Architecture

A split runtime: a C11 library in-process, a scheduler that sees only queue
*status* and never individual commands, a backend vtable, and a PL shell.

The scheduler/data-plane separation is inherited from XSched and matters more
here: on a 650 MHz Cortex-A9, per-command IPC would dominate.

**Progressive command launching** (adapted from XSched Fig. 6) keeps at most
`threshold` commands in flight. This is the knob trading preemption latency
against pipelining; XSched measures the naive synchronous alternative at
8.2 %–151.3 % overhead.

---

## 5. Capability model

| Level | Mechanism | Work lost | Idempotence required |
| --- | --- | --- | --- |
| Lv1 `BLOCK` | withhold launch | none | no |
| Lv2 `DEACTIVATE` | stop queue selection | none | no |
| **Lv3a `RESTART`** | abort + relaunch | **all progress** | **yes** |
| **Lv3b `RESTORE`** | quiesce + export + import | **none** | **no** |

Splitting Lv3 is the model's one substantive departure from XSched, and it is
forced by honesty: charter §12.4 forbids calling restart "context restoration",
and by that standard XSched's Lv3 is a restart mechanism. Both are implemented so
the difference can be measured rather than argued.

Levels are additive, so a weak backend degrades to correct-but-slow. Capability
is *reported* per accelerator and requests are clamped; the three reference
accelerators genuinely differ (one is Lv2-only), which keeps the model honest.

---

## 6. The safe-point protocol

```
host: pause_req ──► controller: issue_en=0 ──► datapath drains its chunk
                                          ──► at_safe_point ──► quiesced
                    host reads context over AXI (state is STABLE)
host: pause_req=0, resume_req ──► ctx_load ──► issue_en=1 ──► continue
```

**INV-CTX-STABLE:** while `quiesced` is asserted, no register forming part of the
exported context may change. It holds by construction and is checked every cycle
by the RTL testbench.

### 6.1 A bug worth reporting

The first implementation dropped `issue_en` and expected the datapath to stop
immediately. Two failures followed, and the second is the interesting one:

- stopping mid-chunk leaves the accumulator half-updated, so the captured state
  is not stable;
- since `at_safe_point` *is* a chunk boundary, a datapath frozen mid-chunk never
  reaches one — **every quiesce timed out**.

The correct rule is the one Attia & Betz derive (TRETS '20): stop only at a
declared safe point. `issue_en` gates *starting* a chunk; the current chunk always
runs to completion. This is a small change with a large consequence, and it was
found by the testbench rather than by inspection.

---

## 7. Implementation

~4 700 lines of C11 (runtime, 11 policies, backends, tests, benchmark), ~450
lines of Verilog, ~600 lines of kernel driver.

Engineering discipline: opaque handles, documented thread safety per function,
bounded queues, overflow-checked arithmetic, deterministic cleanup, warnings as
errors with an aggressive flag set, and ASan/UBSan/TSan in CI configurations.

---

## 8. Correctness

Twelve numbered invariants (V-1…V-12), each cited from the code that enforces it
and the test that checks it. Notable ones: terminal states are absorbing
(checked exhaustively over all state pairs); every state reaches a terminal state
(checked by reachability, so a future edit that creates a dead end fails a test
rather than hanging a user); buffers cannot be freed while hardware references
them.

**V-12 deserves emphasis:** a preemption test that only checks output can pass
vacuously if nothing was preempted. Every preemption test therefore asserts the
mechanism fired; the RTL testbench fails a stride whose preemption count is zero
even when the checksum is correct.

### 8.1 The central experiment

A **stateful** accelerator — a running 64-bit sum, and separately an
order-sensitive CRC32 — is preempted repeatedly and compared bit-for-bit against
an uninterrupted run. Statefulness is the point: restart-from-zero, dropped
partial state, or a replayed chunk each produce a different checksum.

- **Host:** 8 cases across all four levels, including 30 suspend/resume cycles on
  one command and two queues alternating so each repeatedly checkpoints while the
  other runs.
- **RTL:** 14 preemption strides for sum and CRC, plus idle-quiesce. In the RTL
  test the saved context is written back over the live state before resuming, so
  a `restore` that did nothing would leave corruption and fail.

All pass. Total ~900 host checks and 15 RTL checks.

### 8.2 What the sanitizers found

Six real defects, none found by reading the code:

| Found by | Defect |
| --- | --- |
| unit test | `weight == 1` was treated as "unspecified", so priority-derived weights silently overrode explicit ones and broke two fair-share policies |
| unit test | smooth weighted round robin clamped credits at zero; SWRR credits must be signed |
| integration test | a failed checkpoint marked the command COMPLETED but never retired it, hanging every waiter |
| **ASan** | `zs_runtime_set_policy()` could free a policy the scheduler thread was executing |
| **TSan** | a recycled command could still be referenced by the backend |
| **ASan, ~1 run in 20** | the scheduler holds a bare queue pointer across the `rt->mtx` release, so a concurrent `zs_queue_destroy()` could free it mid-suspend. Queues are now refcounted. |

The last one is worth dwelling on: it is a direct consequence of a deliberate
design choice (release `rt->mtx` before backend calls, so a slow `quiesce()`
cannot block queue creation), and it was invisible in normal runs. It took a
sanitizer plus repetition to surface.

TSan additionally disproved a documented claim: `backend.h` asserted that hooks
are never called concurrently for one hardware queue, but `poll()` genuinely runs
alongside `launch()`. The documentation was wrong, not the design.

---

## 9. Evaluation

`simulated` and `routed`; **not board-measured**.

### 9.1 Scheduling versus not scheduling

| | fg p50 | fg p99 | throughput |
| --- | --- | --- | --- |
| unscheduled (`fifo`) | 1.127 ms | 1.490 ms | 373.5/s |
| `adaptive` | **0.609 ms** | **0.725 ms** | 142.4/s |

**2.06× p99 improvement**, comparable to XSched's reported 2.10× for fixed
priority — a useful sign the mechanism behaves as the literature predicts. The
cost is real and stated: ~2.5× aggregate throughput, because not preempting
never pays a context switch.

Round robin is *worse than not scheduling* for latency-sensitive work (5.6 ms
p50) while still paying 257 preemptions. Weighted round robin buys the best
fairness (0.924 vs ~0.78) and pays 5× in foreground latency — the
fairness-versus-urgency tension, visible in one table.

### 9.2 Cost of preemption support

| Quantity | Value |
| --- | --- |
| Preemption controller | **24 LUT (0.045 %), 41 FF (0.039 %)**, Fmax **272 MHz** |
| Accelerator + controller | 330 LUT (0.62 %), 170 FF, Fmax 136.7 MHz, timing met at 100 MHz |
| Context size | **72 B** |
| Safe-point latency | ≤ 64 cycles ≈ 640 ns; idle quiesce 2 cycles |

Attia & Betz report 1.8 % area for safe-stopping wrappers; ours is an order of
magnitude inside that. EPOCH reports 62.2 µs *per frame* for readback capture on
this same device; our entire context is smaller than one 404-byte frame.

### 9.3 A negative result

Across preemption levels at our workload, foreground latency is **not**
distinguishable — differences are within noise. This is expected: simulated
command time is ~0.2 ms, so even Lv1's `threshold × T` is small. XSched's Fig. 11
shows levels separating as `T` grows; our workload does not reach that regime.

The level study is therefore **incomplete, and knowingly so**. What it does show
is that Lv3b costs no throughput relative to Lv3a while preserving work — the
correctness advantage is free at this scale.

---

## 10. Limitations

1. **No board measurements.** The PYNQ-Z2 was unreachable (no network route, and
   WSL2 provides no USB passthrough so no JTAG). Nothing is marked `board-tested`.
2. **Timings are from a simulated backend on x86_64**, not from an accelerator on
   a 650 MHz Cortex-A9. Relative comparisons are the claim; absolute numbers are
   not.
3. **The kernel driver has never been loaded.** It is published for review of its
   architecture and ABI.
4. **Safe points are chunk boundaries, not arbitrary cycles.** This is strictly
   weaker than EPOCH's guarantee, and the latency bound reflects it.
5. **Lv3b requires instrumented RTL.** Checkpointing third-party IP needs
   configuration readback, which is unproven here (F-4, F-5).
6. **The PL descriptor fetcher is not built**, so Lv2 is currently degenerate —
   with a depth-1 register set, nothing is ever "in flight but not running".
7. **Small samples, one seed.** p99 over 20 jobs is really p95.
8. **clang-tidy is not installed**; formal properties are designed, not
   discharged; no fuzzing yet.

---

## 11. Threats to validity

The simulated backend is the main one: it was written by the same author as the
runtime and could share a misconception. Three things mitigate it — the RTL
testbench is an independent implementation of the same protocol and agrees; the
CRC32 is bit-identical between the C reference and the Verilog, so software and
hardware cross-check; and the fault-injection backend is deliberately hostile.

Second: the preemption tests would pass vacuously if preemption never fired, so
every one asserts it did.

Third: the author chose both the workload and the metric. The unfavourable
results — throughput cost, round robin's failure, the inconclusive level study —
are reported alongside the favourable ones for that reason.

---

## 12. Related work

**XSched** (OSDI '25) — the abstraction adapted here; FPGA support Lv1-only,
Lv3 restart-based. **Attia & Betz** (TRETS '20) — safe-stopping hazard theory and
1.8 %-area wrappers; the correctness foundation our protocol follows.
**EPOCH** (arXiv '25) — arbitrary-cycle capture on XC7Z020 at 62.2 µs/frame; no
public artifact, so a target rather than a baseline. **SYNERGY** (ASPLOS '21) —
compiler-driven context extraction, the automatic path we have not taken.
**Coyote, AmorphOS, Apiary** — FPGA OS abstractions providing *spatial*
multi-tenancy; this work is *temporal*. **REEF** (OSDI '22) — restart-based GPU
preemption, the closest analogue to Lv3a.

**Positioning.** XSched has the scheduler and no FPGA preemption; the
FPGA-preemption literature has mechanisms and no scheduler. This work connects
them, and in doing so reaches a preemption level the reference implementation
reports as unreachable.

---

## 13. Contribution, stated precisely

**Implemented and demonstrated:** an XSched-style preemptible queue abstraction
in C11 for a bare AXI Zynq-7000 accelerator, with exact-resumption preemption
verified bit-exact on stateful workloads in both software and RTL, at a measured
cost of 24 LUTs and 72 bytes of context.

**Adapted:** XQueue semantics, progressive launching, the additive level model,
the framework-owns-outstanding-work pattern.

**Original:** the Lv3a/Lv3b split and its demonstration; the RTL safe-point
protocol and its area/latency characterisation on XC7Z020; cost-aware preemption
suppression (`adaptive`), which XSched has no equivalent of; the observation that
a preemption level's meaningfulness depends on the queue implementation, not only
the hardware.

**Not claimed:** any board measurement; arbitrary-cycle capture; reproduction of
EPOCH; that the level study is conclusive.

---

## 14. Future work

Ordered by value: resolve board access (A-2) — it gates every hardware claim;
extend the level study to long commands where preemption latency dominates; build
the PL descriptor fetcher so Lv2 stops being degenerate; run F-4/F-5 to settle
whether configuration readback works here and whether DSP48 registers are
capturable (vendor documentation and EPOCH's abstract disagree); and pursue
generated checkpoint instrumentation (Q5), which is the highest-ceiling question
in the project.

---

## 15. Reproducibility

```sh
cmake -S . -B build -G Ninja && ninja -C build && (cd build && ctest)
cmake -S . -B build-asan -DZS_SANITIZE_ADDRESS=ON && ninja -C build-asan
iverilog -g2012 -o tb -s tb_preempt_equivalence \
    rtl/shell/*.v rtl/accelerators/*.v rtl/sim/*.v && ./tb
vivado -mode batch -source scripts/synth_xc7z020.tcl -tclargs build/synth
./build/zsbench --seed 20260728 --csv results/bench_sim.csv
```

Pinned: Vivado/Vitis 2025.2, gcc 11.4.0, Verilator 5.051, Icarus (oss-cad-suite),
part `xc7z020clg400-1`, seed 20260728.

---

## 16. Bibliography

See `docs/research/BIBLIOGRAPHY.md`, which records read-status (`full` /
`partial` / `abstract`) for every source, so the reader can tell which claims
rest on a full reading and which on an abstract.
