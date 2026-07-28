# zsched — Preemptive Accelerator Scheduling for Zynq

A research project investigating whether operating-system scheduling abstractions — priority,
fairness, deadlines, **preemption** — can be extended to programmable-logic accelerators on a
heterogeneous Zynq-7000 SoC (TUL PYNQ-Z2, `xc7z020clg400-1`).

The design is grounded in **XSched** (Shen et al., OSDI '25) and in the FPGA checkpointing
literature (Attia & Betz, TRETS '20; EPOCH, arXiv '25).

---

## Status

**Phase 1 of 11 complete: research package and architecture decision.**

No runtime code exists yet — deliberately. The project charter requires the architecture to be
chosen on evidence before implementation begins.

| Deliverable | Status |
| --- | --- |
| Stage-0 environment evidence | ✅ `measured` |
| XSched deep dive (paper read in full + source inspected) | ✅ `researched` |
| Related-systems matrix | ✅ `researched` |
| Zynq/PYNQ-Z2 capability audit | ✅ `researched` |
| Feasibility experiment plan | ✅ `designed` |
| Open research questions | ✅ `researched` |
| Architecture decision | ✅ `designed` |
| Host runtime, scheduler, RTL, driver | ⬜ not started |

Every claim in this repository carries a status marker:
`researched · designed · implemented · simulated · synthesized · routed · board-tested ·
benchmarked · verified · blocked`.

**No result is `board-tested`.** The PYNQ-Z2 is currently unreachable — see
[`docs/bringup/ENVIRONMENT_EVIDENCE.md`](docs/bringup/ENVIRONMENT_EVIDENCE.md) finding E-4.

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

## Selected architecture

**Split runtime with an FPGA scheduling shell**, whose host control plane is realised first as a
user-space runtime and which absorbs a kernel driver at Stage 6.

```
 app process ── libzsched (C11) ──┐ events        ┌── zschedd daemon ──┐
   zs_queue → pending ring        ├──── shm IPC ──┤  policy · hints    │
   worker thread (progressive)    │               │  global XQ status  │
   agent                          │◀── decisions ─└────────────────────┘
        │ backend vtable: sim | uio/mmio | kernel driver
        ▼ AXI4-Lite (GP0) + AXI-HP
 ┌─ PL: zsched shell (xc7z020) ───────────────────────────────┐
 │  descriptor fetcher (hwQueue)   ← Lv2 deactivate           │
 │  preemption controller          ← Lv3 interrupt            │
 │  context DMA export/import      ← Lv3b save/restore        │
 │  event log + cycle counter      ← metrics                  │
 │  accel: stateless │ stateful │ deep-pipeline               │
 └────────────────────────────────────────────────────────────┘
```

Rationale, scoring against five alternatives (kernel-first, bare-metal, AMP, FPGA microkernel), and
the register of retained advanced goals with their triggers:
[`docs/architecture/ARCHITECTURE_DECISION.md`](docs/architecture/ARCHITECTURE_DECISION.md).

The architecture was chosen so that the **critical path is board-free**: the host runtime, the
policy subsystem, the RTL, and the Lv3b correctness proof can all be built and verified without
physical hardware.

---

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

**Architecture and bring-up**
- [`ARCHITECTURE_DECISION.md`](docs/architecture/ARCHITECTURE_DECISION.md)
- [`ENVIRONMENT_EVIDENCE.md`](docs/bringup/ENVIRONMENT_EVIDENCE.md) — Stage-0 measurements

---

## Target platform

| | |
| --- | --- |
| Board | TUL PYNQ-Z2 |
| Device | `xc7z020clg400-1` — 53,200 LUT · 106,400 FF · 140 × BRAM36 (630 KB) · 220 DSP48E1 |
| PS | Dual Cortex-A9 @ 650 MHz, 512 MB DDR3, **no IOMMU** |
| Tools | Vivado / Vitis 2025.2, Verilator 5.051, Yosys, Icarus, gcc 11 / clang 14 |

Toolchain support for this part is `measured`: `get_parts` confirms the device, and a sibling
project has a placed-and-routed PYNQ-Z2 bitstream from this same Vivado install closing timing at
100 MHz (WNS +0.499 ns). PYNQ-Z2 *board files* are absent, so builds target the raw part with
project-supplied XDC.

---

## Relationship to other work

- **XSched** (Apache-2.0) — the abstraction this project adapts. Not vendored; studied and
  reimplemented in C11. Upstreaming a Zynq backend is a stated aspiration, not a claim.
- **Sibling repositories** under `~/projects` are **read-only references** for the PYNQ-Z2 build
  flow and constraints. This project does not modify them.

---

## Non-goals

- Not a wrapper around PYNQ's Python APIs.
- Not a reproduction of EPOCH — no public artifact exists; its results are a *target*, not a base.
- Not a datacenter FPGA shell; the constrained-device setting is the point.

---

## Licence

Apache-2.0 — see [`LICENSE`](LICENSE).
