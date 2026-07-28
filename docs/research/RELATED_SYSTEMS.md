# Related Systems

**Status:** `researched`. Sources are classified in `BIBLIOGRAPHY.md` as peer-reviewed / preprint /
documentation / informal. Claims marked *(unverified)* were taken from an abstract or a secondary
description and have **not** been checked against the full text; they must not be used as evidence
for a design decision without promotion to verified.

---

## 1. Master matrix

| System | Year | Venue | Target HW | Runtime model | Preemption level | Context mechanism | Policies | Virtualization | Source | Relevance |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| **XSched** | 2025 | OSDI | GPU/NPU/ASIC/FPGA (10 XPUs) | XQueue + daemon + shim | **Lv1–Lv3**; FPGA = Lv1 only | none (Lv3 = restart of idempotent kernels) | FP, BP, SRTF, EDF, laxity, MLFQ, CFS | process-level, no HW isolation | Apache-2.0, `XpuOS/xsched` | **Primary** — the abstraction we adapt |
| **EPOCH** | 2025 | arXiv preprint | **Zynq XC7Z020**, cloud FPGA | framework + shell | arbitrary-cycle | config readback; LUT/FF/BRAM/DSP *(unverified)* | — | multi-tenant | **none found** (CC BY-NC-ND) | **Primary** — same device, the Lv3b upper bound |
| **Feel Free to Interrupt** (Attia & Betz) | 2020 | ACM TRETS 13(1) | FPGA (generic) | task wrappers | safe-point / arbitrary | design rules + wrappers; **1.8 % area, no timing overhead** | — | — | paper only | **Primary** — the correctness theory for our safe-point protocol |
| Safe Task Interruption for FPGAs (Attia & Betz) | 2019 | FPL | FPGA | task wrappers | safe-point | as above | — | — | paper only | Precursor to the above |
| StateMover | 2020 | FPGA (ISFPGA) | Xilinx | state transfer | n/a (debug) | readback ↔ simulator state | — | — | paper only | Evidence that frame-level state extraction is tractable |
| Context Save/Restore of PR Regions | 2020 | — | Xilinx | PR-region checkpoint | region-level | config readback of PR region | — | PR slots | paper only | Direct precedent for readback checkpointing |
| **Coyote / Coyote v2** | 2020 / 2025 | OSDI '20 / arXiv | Alveo (U55C etc.) | OS-like shell | none (spatial) | n/a | — | **vFPGAs, unified virtual memory, MMU, PR** | **Apache-2.0, `fpgasystems/Coyote`** | **High** — reference shell architecture |
| AmorphOS | 2018 | OSDI | Alveo/F1 | morphlets + zones | none (spatial) | n/a | admission | cross-program protection, dynamic scaling | open | High — multi-tenancy model |
| **Apiary** | 2025 | HotOS | direct-attached FPGA | **hardware microkernel + message passing** | threaded execution | — | — | capabilities, HW OS services | paper (UW/MSR) | **High** — Architecture F inspiration |
| microShell (TUM-DSE) | 2024– | — | cloud FPGA | microkernel shell | component-aware sched | — | component-aware | **capability-enforced isolation, dynamic IPC** | open, GitHub | High — closest open microkernel shell |
| SYNERGY | 2021 | ASPLOS | FPGA | compiler-driven | **context switch via compiler transformation** | compiler-inserted state extraction | — | virtualization | paper | **High** — the "TC" (toolchain) path to automatic checkpointing |
| vFPIO | 2024 | USENIX ATC | FPGA + I/O devices | virtual I/O abstraction | none | n/a | — | virtual I/O handles | open | Medium — virtual handle design |
| ZyCAP | 2014 | — | **Zynq-7000** | PR manager | n/a | n/a | — | PR | paper | **High** — Zynq PR/ICAP throughput baseline |
| VR-ZYCAP | 2021 | Electronics (MDPI) | Zynq SoC | resource-level ICAP ctrl | n/a | n/a | — | PR | paper | Medium — ICAP controller design |
| Task-based preemptive scheduling via PR | 2023 | CCPE | FPGA | PR-based preemption | task-level | reload bitstream (state lost) | preemptive | PR slots | paper | Medium — shows PR-only preemption loses state |
| **Linux DRM `gpu_scheduler`** | ongoing | kernel | GPUs | kernel scheduling entities | driver-dependent | driver | FIFO + priority, fences | per-fd contexts | GPL-2.0, in-tree | **High** — the kernel-side design to imitate at Stage 6 |
| TimeGraph | 2011 | USENIX ATC | NVIDIA (DRI) | kernel GPU sched | command-boundary | none | priority, reservation | — | — | Medium — historical baseline |
| REEF | 2022 | OSDI | AMD GPU | reset-based | **kill + restart** | none (idempotent) | RT + best-effort | — | open | Medium — restart-based preemption precedent |
| EffiSha / FLEP | 2017 | PPoPP / ASPLOS | NVIDIA | **source/PTX transformation** | block-boundary | persistent-thread drain | — | — | — | Medium — cooperative-chunking precedent |
| io_uring | 2019– | kernel | storage | SQ/CQ shared rings | n/a | n/a | — | — | GPL | **High** — submission/completion ring design |
| virtio / virtqueue | — | spec | virtual devices | descriptor rings | n/a | n/a | — | — | open | High — descriptor ring semantics |
| CUDA streams / HIP / Level Zero / OpenCL queues | — | vendor docs | GPU/FPGA | async queues + events | vendor | vendor | vendor | contexts | docs | High — the hwQueue archetypes XSched wraps |

---

## 2. Reusable ideas, by source

### From XSched (adopt)
- `submit` ≠ `launch`; a host-side pending buffer is what creates schedulability.
- Progressive command launching with an in-flight `THRESHOLD` — the throughput/latency knob.
- Levels are **additive**, so a weak backend degrades gracefully (deep dive §4.2).
- Backend receives the in-flight `CommandLog` on reactivate/restore — the framework owns memory of
  outstanding work, so the backend stays stateless.
- Control/data plane separation: the daemon sees *events*, never commands.

### From Attia & Betz (adopt — this is our correctness foundation)
Their central result is that **stopping a task at an arbitrary time causes hazards — deadlock and
data loss** — and that these can be eliminated by design rules enforced in a *task wrapper*, at
**1.8 % area and no timing penalty**. This is the strongest available evidence that our safe-point
protocol is both necessary and cheap, and it gives us a published hazard taxonomy to test against
rather than inventing one. Our `rtl/shell/` wrapper is a direct descendant.

### From EPOCH (target, do not assume)
Same device as ours; establishes that arbitrary-cycle capture on XC7Z020 is *possible*. Provides
the number our RTL-native mechanism must beat: **62.2 µs save / 67.4 µs restore per frame**. No
artifact located → we re-derive rather than reproduce (`ARBITRARY_CHECKPOINTING_INVESTIGATION.md`).

### From SYNERGY (target for Stage 7)
Compiler-driven context switching is the automatic path: instead of hand-instrumenting each
accelerator, transform the design to expose state. Our Stage-7 goal — *generated* checkpoint
serialisation logic — is the same idea at RTL level.

### From Coyote / AmorphOS / Apiary / microShell (shell design)
- vFPGA / virtual accelerator handle as the unit of allocation.
- Shell provides the reusable services; application logic stays small.
- Capability-enforced isolation and message passing (Apiary, microShell) — the right long-term
  model, deferred here on **area** grounds (audit §1), not on merit.

### From Linux DRM scheduler + io_uring + virtio (host/kernel design)
- Scheduling *entities* with per-fd contexts, fences for dependency tracking, run-queues per
  priority — the shape our Stage-6 driver should take rather than inventing one.
- SQ/CQ shared-memory rings with head/tail indices and explicit memory barriers — the shape our
  submission path should take. Notably these give **bounded queues and backpressure by
  construction**, which the charter requires (§4.2).

---

## 3. Where this project sits

| Axis | Prior art | This project |
| --- | --- | --- |
| Portable preemptive accelerator scheduling | XSched — but FPGA support is Lv1-only via OpenCL/XRT | Extends the model to a **bare AXI Zynq-7000 accelerator**, where no hwQueue exists and must be built |
| FPGA preemption | Attia & Betz (safe stopping theory); EPOCH (readback capture); SYNERGY (compiler); PR-based (state lost) | Combines safe-stopping wrappers with an **RTL-native context export path**, driven by an XSched-style scheduler |
| Lv3 semantics | XSched Lv3 = **restart** of idempotent kernels; PR-based preemption = **state lost** | **Lv3b = exact resumption**, no lost work, no idempotence requirement |
| FPGA OS / shells | Coyote, AmorphOS, Apiary — spatial multi-tenancy, no execution preemption | **Temporal** multi-tenancy with preemption, on a small edge SoC rather than a datacenter card |
| Platform | Alveo/F1/U55C datacenter cards | **XC7Z020**, 53 K LUT, 630 KB BRAM — resource-constrained, which makes the area cost of preemption a *first-class result* rather than a rounding error |

**The gap this project addresses:** nobody has built an XSched-style *portable, policy-driven,
multi-client* preemptive scheduler on top of *true* FPGA context save/restore. XSched has the
scheduler and no FPGA preemption; the FPGA-preemption literature has mechanisms and no scheduler.

---

## 4. Honest limitations of this survey

- EPOCH, Attia & Betz, StateMover, SYNERGY, AmorphOS, REEF and the PR-preemption paper were read
  at **abstract/secondary level only** in this pass. Rows derived from them are marked *(unverified)*
  where a specific technical claim is load-bearing. Full-text reading of Attia & Betz TRETS 2020
  and EPOCH is the highest-value next research action, because those two directly determine our
  safe-point protocol and our Lv3b cost target.
- No search has yet been done for **negative results** — papers reporting that FPGA context
  switching was abandoned as impractical. Those would be the most useful correction to this plan.
- Apiary is a HotOS position paper (workshop), not a full system evaluation; it should be cited as
  a design inspiration, not as evidence of feasibility.
