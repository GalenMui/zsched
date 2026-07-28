# Research Plan

**Status:** `designed`. Living document — updated as evidence arrives.

---

## 1. Thesis

> An XSched-style preemptible command-queue abstraction can be extended to a bare AXI FPGA
> accelerator on a resource-constrained Zynq-7000 SoC, and — because the RTL is ours to author —
> can reach a level of preemption that the reference implementation declares unreachable:
> **interruption with exact resumption**, no lost work, no idempotence requirement.

This is falsifiable. It fails if F-1 shows results are not preserved, or if F-3 shows the mechanism
does not fit XC7Z020 alongside useful accelerators, or if F-2 shows resumption always costs more
than restarting.

---

## 2. What the research phase established

| Finding | Source | Consequence |
| --- | --- | --- |
| XSched's FPGA support is **Lv1 only**, via generic OpenCL; there is no Xilinx/Zynq backend | Paper Table 3 + repo `platforms/` | This is not a port. The hwQueue must be built in RTL. |
| XSched's Lv2-for-FPGA is `●` — supportable, **unimplemented** | Paper Table 3 | Open ground. |
| XSched's Lv3-for-FPGA is `○` — declared unsupportable | Paper Table 3 | Judgement about the *OpenCL stack*, not about FPGAs. Contestable. |
| XSched's Lv3 **anywhere** is restart of idempotent kernels | Paper §6.3 | Exact resumption is stronger than the state of the art. |
| Preemption latency: Lv1 ≈ N·T, Lv2 ≈ 1·T, Lv3 = **32 µs, independent of T** | Paper Fig. 11 | For long FPGA kernels only Lv3 bounds latency. Motivates Lv3b. |
| Synchronous execution costs 8.2 %–151.3 %; progressive launching with a threshold fixes it | Paper Fig. 5, 6, 11(c) | Adopt progressive launching; the threshold is our granularity knob. |
| Safe stopping at arbitrary times causes **deadlock and data-loss hazards**, fixable by wrappers at **1.8 % area** | Attia & Betz, TRETS 2020 | Our safe-point protocol has a published correctness foundation and a cheap precedent. |
| Arbitrary-cycle capture demonstrated on **XC7Z020** at 62.2 µs save / 67.4 µs restore **per frame** | EPOCH, arXiv:2501.16205 | The general mechanism exists on our exact device — and it is slow enough that RTL-native export should beat it by ~10×. |
| `CAPTUREE2` captures **FF/latch only**; BRAM/LUTRAM readback-visible; **DSP48 coverage unknown** | UG953 | Readback capture has a documented gap → F-5. |
| Cache maintenance is **privileged** on ARMv7, but coherent-alloc and ACP escape routes exist | UG585 + ARM ARM | A kernel module is a *performance* choice, not a feasibility gate. |
| Zynq-7000 has **no IOMMU** on the PS–PL path | UG585 | Hardware-enforced client isolation is unavailable; isolation must be policy- and driver-level. |
| Vivado 2025.2 supports `xc7z020clg400-1`; a routed 100 MHz PYNQ-Z2 bitstream already exists on this host | E-1, E-3 (`measured`) | RTL/synthesis risk is low. |
| **The board is unreachable; no JTAG under WSL2** | E-4, E-5 (`measured`) | No `board-tested` claims. Architecture chosen so the critical path is board-free. |

---

## 3. Method

**Evidence discipline.** Every claim in this repository carries one of:
`researched · designed · implemented · simulated · synthesized · routed · board-tested ·
benchmarked · verified · blocked`. Charter §12.4 governs: restart is never called restoration;
waiting for completion is never called preemption; multi-client FIFO is never called virtualization.

**Source discipline.** `BIBLIOGRAPHY.md` records read-status (`full`/`partial`/`abstract`) for every
source. A design decision may cite peer-reviewed papers and vendor documentation as evidence;
preprints and informal sources may motivate but not justify.

**Infeasibility discipline.** Charter §12.3 — before any capability is reduced: name the exact
mechanism, check platform docs and prior artifacts, build the smallest feasibility experiment,
record the actual error or resource result, investigate one alternative, and state what would make
it feasible. `FEASIBILITY_EXPERIMENTS.md` pre-registers the "if it fails" branch for each.

---

## 4. Phases

| Phase | Content | Board? | Status |
| --- | --- | --- | --- |
| **0** | Environment and evidence capture | no | **done** — `ENVIRONMENT_EVIDENCE.md` |
| **1** | Deep research + architecture decision | no | **done** — this package |
| **2** | Host runtime: command model, policies, simulated backend, native tests + sanitizers | no | next |
| **3** | RTL: shell + descriptor fetcher + one accelerator; Verilator/Icarus verification | no | after 2 |
| **4** | Multi-client, cancellation, quotas, clean shutdown | no | |
| **5** | Cooperative preemption: safe points + exact context restore (**F-1, F-2**) | no | **critical path** |
| **6** | Board bring-up, kernel driver, DMA, cache strategy (**F-6, F-9, F-10**) | **yes** | blocked on A-2 |
| **7** | Advanced checkpointing: generated instrumentation (Q5); readback capture (**F-4, F-5**) | partly | |
| **8** | Multiple accelerator classes, capability matching, migration | no | |
| **9** | Deadlines, laxity, runtime estimation, admission control, adaptive preemption (Q2) | no | |
| **10** | Full evaluation against baselines | partly | |
| **11** | Technical report, artifact, tagged release | no | |

Phases 2–5 and 8–9 are board-free by construction. Only phase 6, parts of 7, and the hardware half
of 10 depend on A-2.

---

## 5. Immediate next actions

1. **Stage 2 kickoff** — `include/zsched/` public API, command state machine, policy interface,
   simulated backend. Native build with `-Wall -Wextra -Werror`, ASan/UBSan/TSan, unit tests.
2. **F-1 harness design** — the preempt-at-every-safe-point equivalence test, written *before* the
   RTL it tests.
3. **A-1** — install `clang-tidy` and turn on the static-analysis gate.
4. **Read Attia & Betz TRETS 2020 in full** — it directly determines the safe-point protocol.
5. **A-2** — pursue board access in parallel; it is the long pole for phase 6 and nothing else.

---

## 6. Risks

| Risk | Severity | Mitigation |
| --- | --- | --- |
| Board never becomes available | high | Critical path is board-free; results reported as `simulated`/`routed`; stated as a threat to validity, not concealed |
| Lv3b context proves large for deep-pipeline accelerators | medium | That is a *result* (Q2), not a failure |
| PL area insufficient for shell + multiple accelerators | medium | F-3 measures before Stage 8 commits |
| EPOCH not reproducible (no artifact) | low | Readback capture is an extension; RTL-native export is the primary path |
| Scope sprawl across 11 stages | high | Every stage has an explicit deliverable and status marker; advanced goals are *registered* with triggers (`ARCHITECTURE_DECISION.md` §4) rather than silently dropped or silently pursued |
