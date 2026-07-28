# Bibliography

Sources are grouped by evidentiary weight. Within this project, a design decision may cite a
**[P]** or **[D]** source as evidence; **[X]** and **[I]** sources may motivate but not justify.

| Tag | Class |
| --- | --- |
| **[P]** | Peer-reviewed paper |
| **[X]** | Preprint / not peer-reviewed |
| **[D]** | Official vendor documentation or specification |
| **[A]** | Software artifact / source repository |
| **[I]** | Informal (forum, wiki, blog) |

**Read status:** `full` = read in full; `partial` = specific sections read; `abstract` = abstract or
secondary description only.

---

## Primary — accelerator scheduling

**[P] Shen, W., Han, M., Liu, J., Chen, R., Chen, H.** *XSched: Preemptive Scheduling for Diverse
XPUs.* 19th USENIX Symposium on Operating Systems Design and Implementation (OSDI '25), pp. 671–692,
Boston MA, July 2025. ISBN 978-1-939133-47-2.
<https://www.usenix.org/conference/osdi25/presentation/shen-weihang> · PDF:
<https://www.usenix.org/system/files/osdi25-shen-weihang.pdf> · **Read: full**
> The foundational reference. Defines XQueue (`submit`/`wait`/`suspend`/`resume`) and the three-level
> hardware model (Lv1 block / Lv2 deactivate / Lv3 interrupt). Artifact badges: Available, Functional,
> Reproduced. Critically for us, Table 3 records Xilinx FPGA support as **Lv1 only**, Lv2 as
> supportable-but-unimplemented, and Lv3 as unsupportable *on the OpenCL/XRT stack*; and §6.3 admits
> Lv3 is implemented by **restarting idempotent kernels**, not resuming them.

**[A] XpuOS/xsched.** GitHub, Apache-2.0. <https://github.com/XpuOS/xsched> · **Read: partial**
(`include/`, `preempt/include/.../hw_queue.h`, `platforms/README.md`, `sched/src/policy/`)
> Authoritative for the porting contract. `platforms/` contains no Xilinx/Zynq backend. The C API
> (`XQueueCreate`/`XQueueSubmit`/`XQueueSuspend`/…) is already C-compatible, which helps our C11 port.
> Apache-2.0 permits derivation and upstream contribution.

**[D] XSched documentation.** `docs/xsched-intro-2025-en.md` in the above repo. **Read: abstract**

---

## Primary — FPGA preemption and checkpointing

**[X] Malik, A. A., Karabulut, E., Aysu, A.** *EPOCH: Enabling Preemption Operation for Context
Saving in Heterogeneous FPGA Systems.* arXiv:2501.16205 [cs.DC], submitted 27 Jan 2025,
rev. 6 May 2025. Licence CC BY-NC-ND 4.0. <https://arxiv.org/abs/2501.16205> · **Read: abstract**
> Reports arbitrary-clock-cycle interruption and state capture on **ZynQ-XC7Z020** — our exact
> device — at **62.2 µs save / 67.4 µs restore per frame**, covering LUTs, FFs, BRAMs and DSPs, with
> logic synchronised into a common clock domain. **No public artifact located.** Sets the target and
> the honesty bar for our Lv3b work. Full-text reading is a top-priority action.

**[P] Attia, K. M., Betz, V.** *Feel Free to Interrupt: Safe Task Stopping to Enable FPGA
Checkpointing and Context Switching.* ACM Transactions on Reconfigurable Technology and Systems
(TRETS) **13**(1), 2020. <https://dl.acm.org/doi/10.1145/3372491> · **Read: abstract**
> The correctness theory our safe-point protocol rests on: stopping at an arbitrary time causes
> **deadlock and data-loss hazards**; the paper derives design rules and *task wrappers* enforcing
> them, at **1.8 % area and no timing overhead**. Highest-value full-text target after EPOCH.

**[P] Attia, K. M., Betz, V.** *Safe Task Interruption for FPGAs.* FPL 2019.
<https://ieeexplore.ieee.org/document/8735510> · **Read: abstract** — precursor to the above.

**[P] *StateMover*.* ACM/SIGDA ISFPGA 2020. <https://dl.acm.org/doi/abs/10.1145/3373087.3375307>
· **Read: abstract** — moves state between FPGA and simulator via readback; evidence that
frame-level state extraction is tractable in practice.

**[P] *Context Save and Restore of Partial Reconfiguration Regions for Xilinx FPGAs.*** 2020.
**Read: abstract** — direct precedent for readback-based region checkpointing.

**[P] *Task-based preemptive scheduling on FPGAs leveraging partial reconfiguration.*** Concurrency
and Computation: Practice and Experience, 2023. <https://onlinelibrary.wiley.com/doi/full/10.1002/cpe.7867>
· **Read: abstract** — PR-based preemption; useful as the "state is lost" baseline we improve on.

**[P] Landgraf, J., Yang, T., et al.** *Compiler-Driven FPGA Virtualization with SYNERGY.* ASPLOS
2021. <https://arxiv.org/pdf/2109.02484> · **Read: abstract** — the toolchain path to *automatic*
context extraction; model for our Stage-7 generated checkpoint logic.

---

## Primary — FPGA operating systems, shells, virtualization

**[P] Korolija, D., Roscoe, T., Alonso, G.** *Do OS abstractions make sense on FPGAs?* OSDI 2020
(Coyote). <https://www.usenix.org/system/files/osdi20-korolija.pdf> · **Read: abstract**

**[X] Ramhorst, B., et al.** *Coyote v2: Raising the Level of Abstraction for Data Center FPGAs.*
arXiv:2504.21538, 2025. <https://arxiv.org/pdf/2504.21538> · **Read: abstract**
**[A] fpgasystems/Coyote**, Apache-2.0. <https://github.com/fpgasystems/Coyote>
> Reference open shell: unified virtual memory, multi-tenancy, run-time reconfiguration, networking.
> Targets Alveo, not Zynq-7000 — architecture transfers, code does not.

**[P] Khawaja, A., et al.** *Sharing, Protection, and Compatibility for Reconfigurable Fabric with
AmorphOS.* OSDI 2018. **Read: abstract**

**[P] Lim, K., et al.** *Apiary: An OS for the Modern FPGA.* HotOS 2025 (Workshop on Hot Topics in
Operating Systems). <https://dl.acm.org/doi/10.1145/3713082.3730385> · PDF:
<https://homes.cs.washington.edu/~mgiordan/papers/apiary.pdf> · **Read: abstract**
> Hardware microkernel with a message-passing layer providing security, virtualization, threaded
> execution and IPC. **A workshop position paper** — cite as inspiration, not as feasibility evidence.

**[A] TUM-DSE/microShell.** <https://github.com/TUM-DSE/microShell> · **Read: abstract**
> Microkernel principles for FPGA acceleration: dynamic IPC, capability-enforced isolation,
> component-aware scheduling. Closest open implementation of the Architecture-F idea.

**[P] *vFPIO: A Virtual I/O Abstraction for FPGA-accelerated I/O Devices.*** USENIX ATC 2024.
**Read: abstract**

**[P] *A Hypervisor for Shared-Memory FPGA Platforms.*** ASPLOS 2020. **Read: abstract**

---

## Platform documentation (Zynq-7000 / 7-series)

**[D] AMD/Xilinx UG585** — *Zynq-7000 SoC Technical Reference Manual.*
<https://docs.amd.com/r/en-US/ug585-zynq-7000-SoC-TRM> · **Read: partial (PCAP throughput, DevC)**
> Authoritative for PS architecture, AXI GP/HP/ACP ports, SCU, GIC, DevC/PCAP, timers.

**[D] AMD/Xilinx UG470** — *7 Series FPGAs Configuration User Guide.* · **Read: abstract**
> Frame format (101 words × 32 b = 404 B), readback command sequences (`WRITE_FAR`, `READ_FAR`),
> `GCAPTURE`/`GRESTORE` semantics. The reference for any readback-based checkpointing.

**[D] AMD/Xilinx UG953** — *Vivado Design Suite 7 Series FPGA and Zynq Libraries Guide*,
`CAPTUREE2` primitive. <https://docs.amd.com/r/2022.2-English/ug953-vivado-7series-libraries/CAPTUREE2>
· **Read: partial**
> **Load-bearing quotation:** *"Only register (flip-flop and latch) states can be captured; although
> LUT RAM, SRL, and block RAM states are readback, they cannot be captured."* This is the sentence
> that makes DSP48 register coverage an open question (experiment F-5).

**[D] AMD/Xilinx UG909** — *Vivado Design Suite User Guide: Dynamic Function eXchange*, incl.
"DFX through ICAP for Zynq Devices". **Read: abstract**

**[D] AMD/Xilinx XAPP1231** — *Partial Reconfiguration of a Hardware Accelerator with Vivado.*
<https://docs.amd.com/v/u/en-US/xapp1231-partial-reconfig-hw-accelerator-vivado> · **Read: abstract**

**[D] AMD/Xilinx DS190** — *Zynq-7000 SoC Data Sheet: Overview.* · Device resource totals for
XC7Z020 (53,200 LUT / 106,400 FF / 140 BRAM36 / 220 DSP).

**[A] Xilinx/embeddedsw** — `XilinxProcessorIPLib/drivers/devcfg/src/xdevcfg.h`.
<https://github.com/Xilinx/embeddedsw> · **Read: abstract** — the DevC/PCAP driver API, including
readback support; the reference for how PCAP transfers are actually issued.

**[P] *High-speed PCAP configuration scrubbing on Zynq-7000 All Programmable SoCs.*** FPL 2016.
<https://ieeexplore.ieee.org/document/7577301/> · **Read: abstract**
> Evidence that PCAP readback at speed is a demonstrated technique on our exact device family.

**[P] Vipin, K., Fahmy, S. A.** *ZyCAP: Efficient Partial Reconfiguration Management on the Xilinx
Zynq.* IEEE Embedded Systems Letters, 2014. **Read: abstract** — Zynq PR throughput baseline.

**[P] *VR-ZYCAP: A Versatile Resource-Level ICAP Controller for ZYNQ SoC.*** Electronics (MDPI)
10(8):899, 2021. <https://www.mdpi.com/2079-9292/10/8/899> · **Read: abstract**

**[P] *On the Malicious Potential of Xilinx's Internal Configuration Access Port (ICAP).*** ACM
TRETS, 2023. <https://dl.acm.org/doi/10.1145/3633204> · **Read: abstract**
> Relevant as a security caveat: ICAP access is a powerful primitive; a multi-tenant design that
> exposes it must reason about misuse.

---

## Host / kernel runtime design

**[A] Linux DRM GPU scheduler** — `drivers/gpu/drm/scheduler/`, GPL-2.0, in-tree. **Read: abstract**
> Scheduling entities, run-queues, `dma_fence` dependency tracking. The model for our Stage-6 driver.

**[A] io_uring** — Linux kernel, submission/completion rings. **Read: abstract**
**[D] virtio specification** — virtqueue descriptor rings. **Read: abstract**
**[D] Linux UIO** — `Documentation/driver-api/uio-howto.rst`. **Read: abstract**
> The mechanism that makes a user-space runtime with real interrupt delivery possible (audit §2).

**[D] CUDA Programming Guide (streams/events); HIP; Intel Level Zero; OpenCL 3.0; Vulkan compute
queues.** **Read: abstract** — the hwQueue archetypes XSched wraps.

**[P] Kato, S., et al.** *TimeGraph: GPU Scheduling for Real-Time Multi-Tasking Environments.*
USENIX ATC 2011. **Read: abstract**
**[P] Han, M., et al.** *REEF: Microsecond-Scale Preemption for Concurrent GPU-accelerated DNN
Inferences.* OSDI 2022. **Read: abstract** — restart-based GPU preemption; the closest analogue to
XSched's Lv3, and the baseline our Lv3b improves upon.
**[P] Chen, G., et al.** *EffiSha: A Software Framework for Enabling Efficient Preemptive Scheduling
of GPU.* PPoPP 2017. **Read: abstract** — source-level cooperative chunking precedent.
**[P] Wu, B., et al.** *FLEP: Enabling Flexible and Efficient Preemption on GPUs.* ASPLOS 2017.
**Read: abstract**

---

## Internal evidence (this project)

- `docs/bringup/ENVIRONMENT_EVIDENCE.md` — Stage-0 measurements, 2026-07-28.
- `~/projects/zynq-streaming-accelerator` @ `50deb11` — routed PYNQ-Z2 bitstream, Vivado 2025.2,
  WNS +0.499 ns @ 100 MHz. Read-only reference; **not** modified by this project.
- `~/projects/ccsds-ar4ja-ldpc-decoder` @ `e900233` — `constraints/pynq_z2.xdc` reference.

---

## Reading queue (ordered by decision impact)

1. **Attia & Betz, TRETS 2020** — full text. Determines the safe-point protocol and hazard tests.
2. **EPOCH, arXiv:2501.16205** — full text. Determines whether readback capture is reproducible and
   what the real Lv3b cost target is.
3. **UG470 ch. 6** — full text. Determines whether partial readback is addressable as we need.
4. **XSched `sched/src/policy/*.cpp`** — determines our policy interface shape.
5. **Coyote v2** — shell service decomposition.
6. **Negative results / abandonment reports on FPGA context switching** — *not yet searched;* the
   most valuable missing input.
