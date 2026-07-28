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

## 4. Results (`simulated`, seed 20260728, 4 clients × 20 jobs)

### 4.1 Policy comparison at Lv3b

| Policy | fg p50 | fg p99 | fg max | throughput | fairness | preemptions |
| --- | --- | --- | --- | --- | --- | --- |
| fifo (unscheduled) | 1.127 ms | 1.490 ms | 1.532 ms | 373.5/s | 0.781 | 0 |
| rr | 5.596 ms | 9.750 ms | 9.777 ms | 119.4/s | 0.675 | 257 |
| fp | 0.709 ms | 0.969 ms | 0.980 ms | 136.6/s | 0.779 | 29 |
| aging | 0.692 ms | 0.825 ms | 0.971 ms | 135.8/s | 0.782 | 68 |
| wrr | 3.112 ms | 3.718 ms | 3.832 ms | 127.3/s | **0.924** | 309 |
| wfq | 0.667 ms | 0.753 ms | 0.831 ms | 141.6/s | 0.779 | 32 |
| srpt | 0.702 ms | 0.832 ms | 0.923 ms | 143.1/s | 0.780 | 30 |
| edf | 0.681 ms | 1.083 ms | 1.209 ms | 145.1/s | 0.779 | 28 |
| llf | 0.661 ms | 0.791 ms | 0.868 ms | 145.0/s | 0.779 | 31 |
| class | 0.686 ms | 0.994 ms | 2.418 ms | 136.7/s | 0.778 | 33 |
| **adaptive** | **0.609 ms** | **0.725 ms** | 0.815 ms | 142.4/s | 0.779 | 30 |

**Readings.**

1. **Scheduling helps the foreground substantially.** Unscheduled `fifo` gives
   1.127 ms p50 / 1.490 ms p99; `adaptive` gives 0.609 ms / 0.725 ms — a **1.85×
   p50 and 2.06× p99 improvement**. That is the same order as XSched's reported
   2.10× p99 improvement for fixed priority, which is a useful sanity check that
   the mechanism is behaving as the literature predicts.
2. **`fifo` has the highest throughput (373.5/s) and the worst foreground
   latency.** This is the fundamental trade and it should not be hidden: not
   preempting means never paying a context switch. Any policy that improves tail
   latency here costs roughly 2.5× aggregate throughput.
3. **Round robin is actively harmful for latency-sensitive work** (5.6 ms p50,
   9.8 ms p99) — it gives the foreground client no priority at all while still
   paying 257 preemptions. A fair scheduler is not automatically a good one.
4. **`wrr` buys the best fairness (0.924 vs ~0.78) and pays 5× in foreground
   latency.** This is the fairness-versus-urgency tension charter §8.5 asks to
   demonstrate, and it is visible in a single table row pair.
5. **`adaptive` wins on latency** by declining preemptions that cannot pay for
   themselves. XSched has no equivalent mechanism.

### 4.2 Preemption level comparison (policy `fp`)

| Level | fg p50 | fg p99 | throughput | preemptions | max context |
| --- | --- | --- | --- | --- | --- |
| Lv1 block | 0.659 ms | 0.801 ms | **194.4/s** | 0 | 0 B |
| Lv2 deactivate | 0.649 ms | 0.843 ms | 139.5/s | 0 | 0 B |
| Lv3a restart | 0.683 ms | 0.953 ms | 135.4/s | 27 | 0 B |
| Lv3b restore | 0.655 ms | 0.887 ms | 145.1/s | 33 | **72 B** |

**Reading, stated honestly.** At this workload the levels are **not**
distinguishable in foreground latency — the differences are within run-to-run
noise. That is a negative result and it is expected: the simulated command time
is short (~0.2 ms), so `threshold × T` at Lv1 is already small. XSched's Fig. 11
shows the levels separating as `T` grows; our workload does not yet stress that
regime.

What the table *does* show is that **Lv3b costs no throughput relative to Lv3a
while preserving work** (145.1/s vs 135.4/s, and 72 B of context vs discarding
partial results). The correctness advantage is free at this scale.

**The level study is therefore incomplete**, and knowingly so. Making it
conclusive needs long commands where preemption latency dominates — which is
exactly the regime a real FPGA kernel occupies and the simulated backend
currently does not. This is the highest-priority follow-up.

## 5. Context and area (`routed`, Vivado 2025.2, `xc7z020clg400-1`)

| Quantity | Value |
| --- | --- |
| Context size | **72 B** (16 B datapath state + versioned header) |
| Preemption controller | **24 LUT (0.045 %) / 41 FF (0.039 %)**, Fmax 272 MHz |
| Accelerator + controller | 330 LUT (0.62 %) / 170 FF (0.16 %), Fmax 136.7 MHz |
| Safe-point latency | ≤ 64 cycles ≈ 640 ns; idle quiesce 2 cycles |

Against EPOCH's 62.2 µs/frame on the same device, RTL-native export is roughly
two orders of magnitude cheaper.

## 6. Reproducibility

```sh
cmake -S . -B build -G Ninja && ninja -C build
./build/zsbench --clients 4 --jobs 20 --seed 20260728 --csv results/bench_sim.csv
```

Pinned: `zsched` commit hash, Vivado 2025.2, gcc 11.4.0, seed 20260728,
backend `sim`. The seed drives all jitter and burst phasing.

## 7. Threats to validity

1. **The backend is simulated.** Timings come from `nanosleep` on a Linux host,
   not from an accelerator. Absolute numbers mean little; *relative* comparisons
   between policies and levels — same harness, same workload — are the claim.
2. **Host is x86_64, target is a 650 MHz Cortex-A9.** Scheduler overhead will be
   materially worse on the target (Q4). Untested (F-8, F-10).
3. **Short commands** compress the differences between preemption levels (§4.2).
4. **Small sample** — 20 jobs per client, one seed. p99 over 20 samples is
   really p95-ish. Multi-seed runs are needed before quoting tail numbers
   confidently.
5. **No power measurement.** PYNQ-Z2 exposes no current-sense rails; would need
   an external meter.
