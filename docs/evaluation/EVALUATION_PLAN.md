# Evaluation Plan

**Status:** `implemented` and executed against the simulated backend.
**No result is board-measured** (E-4). Every number below is marked `simulated`.

Harness: `benchmarks/zsbench.c`. Raw output: `results/bench_sim.csv`.

## 1. Baselines

| Baseline | How it is realised | Why |
| --- | --- | --- |
| Unscheduled execution | policy `fifo` — grants every queue, never suspends | charter §8.1 "direct unscheduled execution" |
| Lv1 block-only | `ZS_PREEMPT_BLOCK` | isolates host-side control |
| Lv2 command-boundary | `ZS_PREEMPT_DEACTIVATE` | XSched's implemented FPGA ceiling |
| Lv3a restart | `ZS_PREEMPT_RESTART` | **XSched's actual Lv3 semantics** |
| Lv3b restore | `ZS_PREEMPT_RESTORE` | this project's contribution |

Comparing Lv3a against Lv3b on the same workload is the point: they differ only
in whether work is discarded.

## 2. Workloads

One **foreground** client — periodic (1 ms + jitter), latency-sensitive, short
jobs (2 048 units), 20 ms deadline, `ZS_CLASS_LATENCY` — against N **background**
clients running long jobs (32 768 units) continuously, half of them with bursty
arrivals. Jitter and burst phase come from a seeded PRNG so runs are reproducible.

## 3. Metrics

Latency mean/p50/p95/p99/max for the foreground client; deadline miss count;
aggregate throughput; Jain's fairness index over per-client service time;
preemption count; total context-save time; max context bytes.

## 4. Results (`simulated`, seed 20260728, 4 clients × 30 jobs)

### 4.1 Policy comparison at Lv3b

| Policy | fg p50 | fg p99 | fg max | throughput | fairness | preemptions |
| --- | --- | --- | --- | --- | --- | --- |
| fifo (unscheduled) | 1.129 ms | 2.136 ms | 2.893 ms | 239.3/s | 0.781 | 0 |
| rr | 7.799 ms | 10.415 ms | 23.466 ms | 71.6/s | 0.754 | 637 |
| fp | 0.668 ms | 1.655 ms | 2.490 ms | 81.3/s | 0.366 | 82 |
| aging | 1.028 ms | 11.114 ms | 20.440 ms | 94.0/s | 0.603 | 99 |
| wrr | 3.372 ms | 4.422 ms | 6.111 ms | 99.9/s | 0.758 | 556 |
| wfq | 1.012 ms | 1.327 ms | 1.556 ms | 116.7/s | 0.371 | 47 |
| srpt | 1.044 ms | 1.603 ms | 1.680 ms | 110.4/s | 0.463 | 41 |
| edf | 0.899 ms | 173.630 ms | 450.608 ms | 109.4/s | **0.997** | 21 |
| llf | 1.026 ms | 1.565 ms | 2.657 ms | 120.7/s | 0.387 | 47 |
| **class** | **0.717 ms** | **0.961 ms** | **1.158 ms** | 117.8/s | 0.374 | 45 |
| adaptive | 0.972 ms | 1.299 ms | 1.557 ms | 113.4/s | 0.390 | 46 |

**Readings.**

1. **Class scheduling has the best foreground tail in this run.** Against
   `fifo` at 1.129 ms p50 / 2.136 ms p99, `class` reaches 0.717 ms / 0.961 ms
   (1.57× and 2.22× lower respectively). This is a simulated relative result,
   not an FPGA latency claim.
2. **`fifo` has the highest throughput (239.3/s).** Avoiding preemption and
   policy-driven queue switches is materially cheaper in this host model; the
   best scheduled throughput is 120.7/s (`llf`).
3. **Round robin is harmful for latency-sensitive work** (7.799 ms p50,
   10.415 ms p99) while paying 637 preemptions. Fair resource sharing is not a
   substitute for a foreground-aware policy.
4. **EDF's near-perfect fairness is paired with severe tail outliers** (173.630
   ms p99, five misses). Thirty foreground samples are too few to generalize
   from this outlier-heavy row, but it must not be hidden.
5. Policy ranking changes across runs because this backend uses host sleeps and
   OS scheduling. The CSV is reproducible evidence, not a claim that `class` is
   universally optimal.

### 4.2 Preemption level comparison (policy `fp`)

| Level | fg p50 | fg p99 | throughput | preemptions | max context |
| --- | --- | --- | --- | --- | --- |
| Lv1 block | 0.918 ms | 1.284 ms | **127.0/s** | 0 | 0 B |
| Lv2 deactivate | 1.074 ms | 1.818 ms | 116.0/s | 0 | 0 B |
| Lv3a restart | **0.723 ms** | **0.959 ms** | 124.1/s | 44 | 0 B |
| Lv3b restore | 0.861 ms | 1.402 ms | 107.6/s | 45 | **72 B** |

**Reading, stated honestly.** At this workload the levels are **not**
distinguishable in foreground latency — the differences are within run-to-run
noise. That is a negative result and it is expected: the simulated command time
is short (~0.2 ms), so `threshold × T` at Lv1 is already small. XSched's Fig. 11
shows the levels separating as `T` grows; our workload does not yet stress that
regime.

What the table *does* show is the expected correctness distinction: Lv3b keeps
72 B of simulator context while Lv3a discards partial state. In this run Lv3b
is also slower than Lv3a (107.6/s vs 124.1/s), so no "free checkpoint" claim is
made.

**The level study is therefore incomplete**, and knowingly so. Making it
conclusive needs long commands where preemption latency dominates — which is
exactly the regime a real FPGA kernel occupies and the simulated backend
currently does not. This is the highest-priority follow-up.

## 5. Hardware-backend evaluation plan

The 72-byte values in §4 are the simulator's private context. The ABI-v3
hardware backend uses a 16-byte raw context and an **80-byte** checksummed runtime
envelope (`zs_mmio_context_v1_t`), mirrored by a per-queue tagged local register
slot in the PL. Mock timing is used only to verify that all scopes are
populated; it is not a latency result.

The old v2 routed results are superseded. The current ABI-v3 queue manager was
first reproduced at WNS −4.375 ns/TNS −3403.145 ns, then pipelined. OOC route
now passes 100 MHz at WNS +0.127 ns/TNS 0, WHS +0.098 ns, with 5,726 LUTs,
6,054 registers, zero BRAM, and no DSPs. The full PS7/HP0/HP1/DataMover design
routes at WNS +0.402 ns/TNS 0, WHS +0.020 ns/THS 0, with 6,167 LUTs, 6,070
registers, 1.5 DataMover BRAM tiles, and no DSPs. These implementation metrics
remain separate from simulated runtime measurements.

When the board is reachable, `zs-hil` compares one uninterrupted job with one
or more genuine save/abort/restore cycles and reports:

- PAUSE request through quiesced acknowledgement;
- stable context read plus synchronous abort;
- validated context write;
- their sum as control-path overhead;
- suspended duration, hardware execution segments, clean/resumed wall time,
  and wall delta.

Run a clean one-job smoke first, then at least 100 post-warm-up samples at fixed
4096 words, 100 MHz, and 64-word chunks. Record raw
median/p95/p99 plus failures. A run with zero actual preemptions is invalid.

## 6. Reproducibility

```sh
make BUILD=build/final bench
# equivalent benchmark invocation:
./build/final/cmake/zsbench --clients 4 --jobs 30 --seed 20260728 --csv results/bench_sim.csv
```

Pinned for the simulator result: repository snapshot, gcc 11.4.0, seed 20260728,
backend `sim`. The seed drives all jitter and burst phasing.

## 7. Threats to validity

1. **The backend is simulated.** Timings come from `nanosleep` on a Linux host,
   not from an accelerator. Absolute numbers mean little; *relative* comparisons
   between policies and levels — same harness, same workload — are the claim.
2. **Host is x86_64, target is a 650 MHz Cortex-A9.** Scheduler overhead will be
   materially worse on the target (Q4). Untested (F-8, F-10).
3. **Short commands** compress the differences between preemption levels (§4.2).
4. **Small sample** — 30 jobs per client, one seed. p99 is dominated by one
   observation. Multi-seed runs are needed before quoting tail numbers
   confidently.
5. **No power measurement.** PYNQ-Z2 exposes no current-sense rails; would need
   an external meter.
6. **Physical integration is not HIL.** Synthesis/implementation pass, but the
   target module/host build and HIL are pending; neither routed timing nor mock
   equivalence supplies board transaction or overhead evidence.
