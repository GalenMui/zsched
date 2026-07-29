# zsched — Preemptive Accelerator Scheduling for Zynq

A C11 accelerator-scheduling runtime, deterministic simulation backend, and a
checkpointable Verilog accelerator/control pair targeting the Zynq-7000. The
runtime implements priority, fairness, deadline, and preemption policies; the
hardware/software integration needed to run those policies against a PYNQ-Z2
has not been built.

The design is grounded in **XSched** (Shen et al., OSDI '25) and in the FPGA checkpointing
literature (Attia & Betz, TRETS '20; EPOCH, arXiv '25).

---

## Status

| Deliverable | Status |
| --- | --- |
| Research package + architecture decision | ✅ `researched` / `designed` |
| C11 runtime, 11 scheduling policies, backend abstraction | ✅ `implemented` |
| All four preemption levels incl. **Lv3b exact resumption** | ✅ runtime/simulation `implemented`, `verified` |
| RTL: preemption controller + checkpointable accelerator | ✅ `simulated`, `routed` |
| Linux driver + ABI | ⚠️ standalone source present; not connected to a runtime backend and never loaded |
| Benchmarks + evaluation | ✅ `simulated` |
| Technical report | ✅ written |
| Board measurements | ❌ **blocked** — board unreachable |

Every claim carries a status marker: `researched · designed · implemented · simulated ·
synthesized · routed · board-tested · benchmarked · verified · blocked`.

**No result is `board-tested`.** The PYNQ-Z2 is unreachable — see
[`ENVIRONMENT_EVIDENCE.md`](docs/bringup/ENVIRONMENT_EVIDENCE.md) findings E-4/E-5.

### Verification

```
7 test suites, ~900 checks + 15 RTL checks — all passing
  plain build .................. pass
  AddressSanitizer + UBSan ..... pass
  ThreadSanitizer .............. pass
  RTL equivalence (iverilog) ... pass
  Verilator lint ............... clean
  cppcheck ..................... clean
```

`./scripts/run_tests.sh` runs every gate. Six real defects were found by these tools rather
than by inspection — see [`TECHNICAL_REPORT.md`](docs/report/TECHNICAL_REPORT.md) §8.2.

### Headline measurements

| Quantity | Value | Status |
| --- | --- | --- |
| Preemption controller area | **24 LUT (0.045 %), 41 FF**, Fmax 272 MHz | `routed` |
| Accelerator + controller | 330 LUT (0.62 %), timing met at 100 MHz | `routed` |
| Context size | **72 bytes** | `measured` |
| Safe-point latency | ≤ 64 cycles (~640 ns); idle quiesce 2 cycles | `simulated` |
| Foreground p99 vs unscheduled | **2.06× better** (0.725 ms vs 1.490 ms) | `simulated` |
| Throughput cost of scheduling | ~2.5× | `simulated` |

For scale: EPOCH reports **62.2 µs per configuration frame** on this same device. Our entire
context is smaller than one 404-byte frame.

---

## The gap this project addresses

XSched provides a portable preemptive scheduling framework for accelerators, built on a
**preemptible command queue (XQueue)** and a **three-level hardware model**:

| Level | Capability | Preemption latency |
| --- | --- | --- |
| Lv1 | block launching of *pending* commands | ≈ N·T (N = in-flight threshold) |
| Lv2 | deactivate the queue, stopping *in-flight* commands | ≈ 1·T |
| Lv3 | interrupt the *running* command | 32 µs, independent of T |

Two facts, established from the paper and its source, define the opening:

1. **XSched's FPGA support is Lv1 only.** Its Table 3 marks Lv2-for-FPGA as supportable but
   unimplemented, and Lv3-for-FPGA as unsupportable. That judgement is made about the opaque
   OpenCL/XRT kernel model — and the repository contains no Xilinx or Zynq backend at all.
2. **XSched's Lv3, everywhere, is restart-based.** Paper §6.3: NVIDIA GPUs cannot resume an aborted
   kernel, so XSched restarts *manually-certified idempotent* kernels from the beginning.

When the accelerator RTL is ours to author, neither limitation is fundamental. This project targets:

> **Lv3b — interruption with exact resumption.** Bounded preemption latency *and* no lost work,
> with no idempotence requirement — strictly stronger than the reference implementation's Lv3.

See [`docs/research/XSCHED_DEEP_DIVE.md`](docs/research/XSCHED_DEEP_DIVE.md) §7 for the evidence.

---

## Implemented architecture

The working system is in-process. Application threads submit through
`libzsched`; runtime worker/poller threads evaluate one of eleven policies and
invoke the `zs_backend_ops_t` vtable. Only `backends/sim.c` is registered in the
default build.

```
 application threads
        │ zs_submit / event waits
        ▼
 libzsched (runtime/, policies/)
   bounded queue rings + worker/poller threads
        │ zs_backend_ops_t
        ▼
 backends/sim.c
   sim_vector | sim_scan | sim_pipeline
   chunk safe points + 72-byte saved context
```

Two additional implementation artifacts are tested separately from that path:

- `rtl/shell/zs_preempt_ctrl.v` and `rtl/accelerators/zs_accel_scan.v` are
  connected by `rtl/sim/tb_preempt_equivalence.v` and have been routed
  out-of-context on `xc7z020clg400-1`;
- `driver/zsched_drv.c` and `driver/zsched_abi.h` define a Linux character
  driver/ABI, but no backend calls it and it has not been compiled for or loaded
  on the target board.

The multi-process `zschedd` daemon, shared-memory IPC, MMIO/UIO backend,
AXI4-Lite CSR block, PL descriptor fetcher, context DMA, and event log shown in
the design documents remain planned integration work. In particular,
`ZS_WITH_MMIO=ON` currently names `backends/mmio.c`, which does not exist, so the
option is not a usable hardware build.

Rationale, scoring against five alternatives (kernel-first, bare-metal, AMP, FPGA microkernel), and
the register of retained advanced goals with their triggers:
[`docs/architecture/ARCHITECTURE_DECISION.md`](docs/architecture/ARCHITECTURE_DECISION.md).

The architecture decision and trade study are retained in the linked document;
the status labels there distinguish this intended split design from the
in-process implementation above.

---

## Quick start

```sh
make            # build
make test       # unit + integration + concurrency + fault injection
make check      # everything: tests + ASan + TSan + RTL + lint
make rtl-sim    # RTL preemption equivalence testbench
make synth      # expensive Vivado OOC place/route; not needed for normal use
make bench      # benchmark sweep -> results/bench_sim.csv

./build/zsctl info sim0     # what can this device actually do?
./build/zsctl policies      # list scheduling policies
```

## Documentation

**Research**
- [`RESEARCH_PLAN.md`](docs/research/RESEARCH_PLAN.md) — thesis, method, phases, risks
- [`XSCHED_DEEP_DIVE.md`](docs/research/XSCHED_DEEP_DIVE.md) — XQueue semantics, the three-level
  model, the HAL porting contract, and exactly what XSched does and does not do for FPGAs
- [`RELATED_SYSTEMS.md`](docs/research/RELATED_SYSTEMS.md) — comparison matrix across accelerator
  scheduling, FPGA preemption, FPGA operating systems, and GPU/kernel runtimes
- [`ZYNQ_CAPABILITY_AUDIT.md`](docs/research/ZYNQ_CAPABILITY_AUDIT.md) — every mechanism classified
  as directly supported / needs RTL / needs kernel work / uncertain / unsupported-with-reason
- [`FEASIBILITY_EXPERIMENTS.md`](docs/research/FEASIBILITY_EXPERIMENTS.md) — pre-registered
  experiments, each with a falsifiable outcome and an "if it fails" branch
- [`OPEN_RESEARCH_QUESTIONS.md`](docs/research/OPEN_RESEARCH_QUESTIONS.md) — Q1–Q8, ranked
- [`BIBLIOGRAPHY.md`](docs/research/BIBLIOGRAPHY.md) — annotated, with read-status per source

**Architecture**
- [`ARCHITECTURE_DECISION.md`](docs/architecture/ARCHITECTURE_DECISION.md) — six candidates scored
- [`SYSTEM_ARCHITECTURE.md`](docs/architecture/SYSTEM_ARCHITECTURE.md)
- [`COMMAND_LIFECYCLE.md`](docs/architecture/COMMAND_LIFECYCLE.md) — the state machine and its invariants
- [`CONCURRENCY_MODEL.md`](docs/architecture/CONCURRENCY_MODEL.md) — threads, lock order, ownership
- [`MEMORY_MODEL.md`](docs/architecture/MEMORY_MODEL.md) — coherence, and why cache maintenance forces a driver

**Preemption**
- [`PREEMPTION_MODEL.md`](docs/preemption/PREEMPTION_MODEL.md) — the capability hierarchy and safe-point protocol
- [`CONTEXT_FORMAT.md`](docs/preemption/CONTEXT_FORMAT.md)
- [`ARBITRARY_CHECKPOINTING_INVESTIGATION.md`](docs/preemption/ARBITRARY_CHECKPOINTING_INVESTIGATION.md) — why readback is an extension, with evidence

**API, verification, evaluation, report**
- [`RUNTIME_API.md`](docs/api/RUNTIME_API.md) · [`DRIVER_ABI.md`](docs/api/DRIVER_ABI.md)
- [`VERIFICATION_PLAN.md`](docs/verification/VERIFICATION_PLAN.md) — invariants V-1…V-12
- [`EVALUATION_PLAN.md`](docs/evaluation/EVALUATION_PLAN.md) — results, including the inconclusive ones
- [`TECHNICAL_REPORT.md`](docs/report/TECHNICAL_REPORT.md)
- [`ENVIRONMENT_EVIDENCE.md`](docs/bringup/ENVIRONMENT_EVIDENCE.md) · [`PYNQ_Z2_BRINGUP.md`](docs/bringup/PYNQ_Z2_BRINGUP.md)

---

## Target platform

| | |
| --- | --- |
| Board | TUL PYNQ-Z2 |
| Device | `xc7z020clg400-1` — 53,200 LUT · 106,400 FF · 140 × BRAM36 (630 KB) · 220 DSP48E1 |
| PS | Dual Cortex-A9 @ 650 MHz, 512 MB DDR3, **no IOMMU** |
| Tools | Vivado / Vitis 2025.2, Verilator 5.051, Yosys, Icarus, gcc 11 / clang 14 |

The repository's own `scripts/synth_xc7z020.tcl` targets the raw part
out-of-context because PYNQ-Z2 board files are absent. The checked local routed
result for `zs_accel_scan` meets its 100 MHz constraint; it is not a full PS/PL
design or a board result.

---

## Relationship to other work

- **XSched** (Apache-2.0) — the abstraction this project adapts. Not vendored; studied and
  reimplemented in C11. Upstreaming a Zynq backend is a stated aspiration, not a claim.

---

## Non-goals

- Not a wrapper around PYNQ's Python APIs.
- Not a reproduction of EPOCH — no public artifact exists; its results are a *target*, not a base.
- Not a datacenter FPGA shell; the constrained-device setting is the point.

---

## Licence

Apache-2.0 — see [`LICENSE`](LICENSE).
