# Zynq-7000 / PYNQ-Z2 Capability Audit

**Status:** `researched` + `measured` where marked. Target: **TUL PYNQ-Z2, XC7Z020-1CLG400**
(Artix-7 class PL, dual Cortex-A9 @ 650 MHz, 512 MB DDR3).

Every mechanism below is classified per charter §2.5:

| Class | Meaning |
| --- | --- |
| **DS** | Directly supported |
| **RTL** | Supported, requires custom RTL |
| **KRN** | Supported, requires kernel work |
| **TC** | Requires toolchain modification |
| **SIM** | A simulation-only mechanism |
| **UNC** | Uncertain — requires a feasibility experiment |
| **NO** | Unsupported, with documented reason |

Board is **not currently reachable** (`ENVIRONMENT_EVIDENCE.md` E-4), so no row below is
`board-tested`. Rows marked `measured` were verified on the host toolchain.

---

## 1. PL resource budget — the hard ceiling

XC7Z020 (from Xilinx DS190 / UG585):

| Resource | Total | Notes |
| --- | --- | --- |
| LUTs | 53,200 | |
| Flip-flops | 106,400 | |
| BRAM | 140 × 36 Kb = **4.9 Mb (630 KB)** | the binding constraint for context storage |
| DSP48E1 | 220 | |
| Config frames | ~10,000 frames; frame = **101 words × 32 b = 404 B** | 7-series frame size, UG470 |

**Implication C-1:** total PL configuration memory is roughly 4 MB. A *full* device readback is
therefore several MB — far too slow for per-preemption context capture. **Only partial,
frame-targeted readback of the accelerator's own region is viable.** This is precisely why EPOCH
reports its cost *per frame* (62.2 µs) rather than per device.

**Implication C-2:** 630 KB of BRAM is a real constraint on both accelerator working sets and
on-chip context storage. Context of any size must spill to DDR.

---

## 2. Processing system and host-side mechanisms

| Mechanism | Class | Evidence / reasoning |
| --- | --- | --- |
| Dual Cortex-A9 @ 650 MHz, SMP Linux | **DS** | Standard PYNQ image. Both cores available. |
| CPU affinity / `pthread_setaffinity_np` | **DS** | Standard glibc; used to pin the scheduler thread. |
| AXI GP0/GP1 (32-bit master, PS→PL) | **DS** | The AXI4-Lite control path. Proven in sibling repo (E-3). |
| AXI HP0–HP3 (64-bit, PL→DDR, **non-coherent**) | **DS** | High-bandwidth DMA path. Requires explicit cache maintenance. |
| AXI ACP (64-bit, **coherent** via SCU) | **DS** (hardware) / **UNC** (benefit) | Coherent with L1/L2, avoids cache maintenance, but shares L2 bandwidth and can thrash. Whether ACP beats HP+flush for our access pattern is **experiment F-6**. |
| PL→PS interrupts (IRQ_F2P, 16 lines) | **DS** | Routed to GIC. The completion-notification path. |
| `/dev/mem` MMIO from user space | **DS** | What PYNQ uses. Works, but no IRQ delivery and no protection. |
| **UIO** (`uio_pdrv_genirq`) — MMIO + **blocking IRQ via `read()`** | **DS** | In-tree driver; needs a device-tree node. Gives user-space interrupt delivery *without writing a kernel module*. **This is the single most important enabler for a user-space runtime.** |
| Custom character driver (`ioctl`/`mmap`/`poll`) | **KRN** | ABI-v2 source and an injected userspace transport are implemented. Compilation against the exact PYNQ 3.0.1 kernel, module load, and board transactions remain blocked on A-2/A-3. |
| VFIO | **NO** | VFIO platform-device support requires an SMMU/IOMMU for safe DMA. **Zynq-7000 has no IOMMU** on the PS-PL path. `vfio-platform` with `enable_unsafe_noiommu_mode` is possible but offers no isolation over UIO. Documented reason: no IOMMU. |
| CMA / `dma_alloc_coherent` | **KRN** | Standard. PYNQ's `allocate()` is a CMA wrapper exposing a physical address. |
| **udmabuf / PYNQ `pynq.allocate`** | **DS** | Gives physically-contiguous, DMA-capable buffers with known physical addresses from user space. |
| DMA-BUF import/export | **KRN** | Available in-kernel; only worth it if we cross subsystems. Low priority. |
| Cache clean/invalidate from user space | **KRN** | ARMv7 cache maintenance ops (`DCCMVAC`/`DCIMVAC`) are **privileged**. User space must go through the driver, or use coherent (uncached) mappings, or ACP. **This is a decisive architectural constraint** (see §5). |
| Memory barriers (`DMB`/`DSB`) | **DS** | Unprivileged; usable from the runtime for MMIO/descriptor ordering. |
| ARM Global Timer (64-bit, CPU-clock/2) | **DS** | ~325 MHz → ~3 ns resolution. The timestamp source for all our measurements. Readable from PL0 if enabled. |
| TTC / private timers | **DS** | For timeslice interrupts. |
| PMU cycle counters (PMCCNTR) | **KRN**→**DS** | Needs one-time kernel enable of user-mode access; then unprivileged reads. |
| Inter-processor interrupts (SGIs) | **KRN** | For an AMP split. |
| PREEMPT_RT on Zynq-7000 | **UNC** | RT patches exist for 4.x/5.x Xilinx kernels but PYNQ images are not RT. Would require rebuilding the kernel. Deferred; measure jitter on stock first. |
| Bare-metal / AMP on core 1 | **UNC** | Classic Zynq AMP (Linux on CPU0, bare-metal on CPU1) is well documented but a large integration cost. **Retained as a stretch goal**, not v1. |

---

## 3. Configuration / reconfiguration mechanisms — the Lv3b question

This section decides whether EPOCH-style arbitrary-cycle checkpointing is reachable.

| Mechanism | Class | Evidence |
| --- | --- | --- |
| **PCAP** (Processor Configuration Access Port) via DevC | **DS** | UG585 ch. 6. PS-side DMA engine to/from configuration memory. Exposed on Linux as `/dev/xdevcfg` (older kernels) or fpga-manager. Used for full and **partial** bitstream load. |
| **PCAP readback** of configuration frames | **UNC (high confidence yes)** | The DevC/PCAP path supports readback (`xdevcfg` driver has readback support; XAPP1230-class scrubbing work uses PCAP readback on Zynq-7000). Community reports of difficulty with *partial* readback exist — hence UNC, resolved by **experiment F-4**. |
| **ICAP / AXI HWICAP** (PL-side config access) | **RTL** | Available on 7-series, instantiated as AXI HWICAP IP. **Mutually exclusive with PCAP**: on Zynq the PS owns the config port by default; `PCAP_PR` in `devcfg_ctrl` must be cleared to hand control to ICAP. Adds PL area. |
| **CAPTUREE2 primitive + GCAPTURE** | **RTL** | UG953. Captures **flip-flop and latch state** into configuration memory so it can be read back. **Critical limitation, quoted from UG953: "Only register (flip-flop and latch) states can be captured; although LUT RAM, SRL, and block RAM states are readback, they cannot be captured."** |
| BRAM content readback | **DS (via readback)** | BRAM contents live in configuration frames and are read back directly — no capture needed. |
| LUTRAM / SRL16 content readback | **DS (via readback)** | Same: readback-visible, capture not applicable. |
| **DSP48E1 internal pipeline registers** | **UNC** | DSP registers are *not* CLB flip-flops. Whether GCAPTURE covers them is **not established** by UG953's wording. **Experiment F-5.** If not covered, checkpointable accelerators must keep DSP pipelines drainable or DSP-register-free at safe points. |
| Partial Reconfiguration (DFX) on XC7Z020 | **UNC (licence)** | DFX is supported on 7-series in Vivado, but historically required a **separate PR licence**. Vivado 2025.2 ML Standard licensing for 7-series DFX must be checked — **experiment F-7**. Not on the critical path: PR is an *extension*, not a substitute for execution preemption (charter §5.7). |
| Bitstream compression / frame addressing (`WRITE_FAR`/`READ_FAR`) | **DS (documented)** | UG470 ch. 6 documents the readback command sequence and frame addressing for 7-series. |

### 3.1 Assessment of arbitrary-cycle checkpointing (EPOCH-style)

**EPOCH** (Malik, Karabulut, Aysu — arXiv:2501.16205, Jan 2025, rev. May 2025) reports exactly
our device: **ZynQ-XC7Z020**, context save **62.2 µs/frame** and restore **67.4 µs/frame**,
capturing "look-up tables, flip-flops, block-RAMs, and digital signal processing units", with all
logic synchronised into a common clock domain to avoid timing violations on interruption.

Mechanism reconstruction (EPOCH's abstract does not name the mechanism; this is our inference from
the 7-series primitives it must be using):

```
  stop/gate the accelerator clock
      → assert CAPTURE (CAPTUREE2)         : FF/latch state → config memory
      → frame-addressed readback via PCAP  : FFs + BRAM + LUTRAM frames → DDR
      → [restore] partial bitstream write back via PCAP, then GRESTORE
      → release clock
```

**Honest position (charter §12.3/§12.4).** This is *plausible and evidence-backed at the primitive
level*, but four things are unresolved and must not be assumed:

1. **Artifact availability.** No public source repository for EPOCH has been located. Licence on
   the paper is CC BY-NC-ND 4.0 (paper text only, no code grant). → We cannot reproduce; we can
   only re-derive. Tracked in `docs/preemption/ARBITRARY_CHECKPOINTING_INVESTIGATION.md`.
2. **DSP48 coverage** (§3, UNC) — EPOCH claims DSP state; UG953 does not obviously grant it.
3. **Restore correctness.** Writing FF state back requires GRESTORE semantics and a
   glitch-free clock restart. Untested here.
4. **Cost.** 62 µs *per frame*. An accelerator spanning e.g. 40 frames would cost ~2.5 ms to save —
   **two orders of magnitude worse than a purpose-built context-export FSM**, which can push a
   few hundred bytes over AXI in ~1 µs.

**Consequence for the architecture.** Configuration-readback checkpointing is a *research
extension*, not the primary preemption mechanism. The primary mechanism must be **RTL-native
context export** (Lv3b): the accelerator itself serialises its architectural state through AXI.
That is faster, portable, verifiable in simulation, and does not depend on undocumented tool
behaviour. Readback-based capture is retained as the **generality experiment** — the thing that
would let us checkpoint an accelerator whose RTL we did *not* instrument.

---

## 4. What an "hwQueue" can be on this platform

XSched assumes a device queue exists. On a bare AXI accelerator it does not. Options:

| Option | Class | Assessment |
| --- | --- | --- |
| **A. Host-side ring in DDR, PL reads descriptors** | RTL | A real hwQueue. PL fetches descriptors over AXI-HP. Enables genuine Lv2 "stop dequeuing" — the deactivate bit stops the fetcher. Moderate RTL cost. |
| **B. Host-side software queue, single job register set in PL** | RTL (trivial) | Degenerate hwQueue with depth 1. Lv1 is then *free* and Lv2 collapses into Lv1 (nothing is ever "in flight but not running"). Simplest, and honest. |
| **C. Hardware queue manager in PL with priority queues** | RTL (large) | Architecture C/F territory. Highest research value, highest area. |

**Finding:** the choice of hwQueue determines whether Lv2 is *meaningful* at all. With option B,
Lv2 ≡ Lv1. With option A, Lv2 is real and matches XSched's semantics exactly. This is a primary
input to the architecture decision.

---

## 5. Cache and coherence — the constraint that shapes the driver decision

The chain of facts:

1. AXI HP ports are **not coherent** with the A9 L1/L2 caches.
2. Therefore host buffers must be cleaned before PL reads and invalidated after PL writes.
3. ARMv7 cache-maintenance instructions are **privileged (PL1)**.
4. Therefore a **pure user-space runtime cannot do cache maintenance**.

Escape routes, all viable:

- **(i) Uncached coherent buffers** — `dma_alloc_coherent` / PYNQ `allocate()` maps the buffer
  non-cacheable. No maintenance needed. Cost: **CPU access to those buffers is slow** (no caching).
  Acceptable when the CPU only fills input once and reads output once; bad if the CPU touches the
  buffer repeatedly.
- **(ii) ACP port** — hardware coherence via the SCU. No maintenance, CPU keeps caching. Cost:
  L2 bandwidth contention, and ACP is 64-bit shared.
- **(iii) Kernel driver exposing explicit sync ioctls** — `DMA_BUF_IOCTL_SYNC`-style. Full control,
  best performance, requires KRN work.

**Ticket-6 decision:** the minimal backend uses (i) through a custom character
driver: `dma_alloc_coherent`, driver-owned `mmap`, and bounded PIO into the
shell's input BRAM. UIO remains a possible future control-only transport, but it
does not supply this buffer contract by itself. The driver source is mock-tested;
target-kernel compilation and board validation remain pending.

---

## 6. Timing / measurement capability

| Need | Mechanism | Class |
| --- | --- | --- |
| ns-resolution host timestamps | ARM Global Timer / `clock_gettime(CLOCK_MONOTONIC_RAW)` | DS |
| PL-side cycle timestamps | free-running counter in the shell, sampled into event records | RTL |
| Interrupt latency | PL counter latched at IRQ assert vs. host timestamp at handler entry | RTL + DS |
| Safe-point latency | PL counter: pause-request assert → quiesced assert | RTL |
| Context save/restore latency | PL counter around the export/import FSM | RTL |
| CPU utilisation | `/proc/stat`, `getrusage` | DS |
| Power | **NO** on stock PYNQ-Z2 — no on-board current-sense rails exposed. Would need an external meter. Documented reason: hardware lacks INA-class sensors on the PYNQ-Z2. |
| FPGA area / Fmax | Vivado utilisation + timing reports | DS (`measured`, E-3) |

**Note:** because a PL-side free-running counter is needed for nearly every preemption metric, the
**shell must include a timestamp/event-log unit from day one**. Retrofitting measurement is the
classic way these projects end up unable to substantiate their claims.

---

## 7. Summary — what gates what

| Capability | Verdict |
| --- | --- |
| Build and route a PS+PL design for XC7Z020 | **DS, measured** (E-1, E-3) |
| AXI4-Lite control + AXI-Stream/HP data | **DS, measured** (E-3) |
| User-space MMIO + interrupts without a kernel module | **DS** via UIO, retained as an alternative rather than the Ticket-6 path |
| Cache-coherent host buffers without a kernel module | **DS** via coherent alloc or ACP |
| Lv1 preemption (block launch) | **DS** — pure host-side software |
| Lv2 preemption (deactivate hwQueue) | **RTL** — requires a real PL-side descriptor fetcher (§4 option A) |
| Lv3a preemption (interrupt + restart) | **RTL**, source and board-independent tests implemented — abort + relaunch from command log |
| **Lv3b preemption (interrupt + true context save/restore)** | **RTL**, ABI/backend/shell source, board-independent tests, and routed overlay implemented; board validation pending |
| Arbitrary-cycle capture via config readback | **UNC** — F-4, F-5; extension only, not the primary path |
| Partial reconfiguration | **UNC (licence)** — F-7; extension |
| Board-level measurement of any of the above | **BLOCKED** — E-4 |
| Power measurement | **NO** — no sense rails on PYNQ-Z2 |
| IOMMU-based isolation | **NO** — Zynq-7000 has no IOMMU on the PS-PL path |
