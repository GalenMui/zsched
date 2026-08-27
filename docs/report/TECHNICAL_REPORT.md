# ZSCHED: a checkpoint-preemptible Zynq accelerator path

**Technical report v0.5 — 2026-08-26**

> **Revision v0.5.** The architecture is now the ABI-v3 queue-driven subsystem:
> four hardware command queues, driver-owned coherent SQ/CQ rings, a PL queue
> manager with a focused AXI descriptor/completion engine, interrupt-driven
> completions, hardware event counters, and per-queue tagged local checkpoint
> slots. Sections 3–4 and 9–10 reflect v3. The retired v2 one-shot PIO shell is
> preserved only as narrative history where noted. See README.md,
> docs/api/DRIVER_ABI.md, and docs/bringup/BOARD_BRINGUP.md for the current
> contract.

## Abstract

ZSCHED adapts XSched's host-controlled accelerator queue and capability model to
Zynq-7000, splitting interrupt-level preemption into restart (Lv3a) and exact
restore (Lv3b). The project established a C11 runtime, deterministic simulator,
11 policies, and checkpoint RTL, and this milestone turns the host/device
boundary into a realistic queue-driven subsystem: a versioned descriptor/
completion contract, four hardware command queues in coherent DDR rings, a PL
queue manager that fetches descriptors and writes completions over a focused
AXI4 master, interrupt and event-counter logic, per-queue exact-checkpoint local
slots, an exclusive Linux driver that owns all hardware-visible memory, a
registered driver-ring runtime backend, mockable transport tests, and a hardware
smoke/measurement program. Policy stays in software; the PL round robin is only
a resource-sharing mechanism.

Clean and repeatedly-checkpointed executions of a stateful workload are bit-exact
in the driver-ring backend under an injected driver transport. A directed +
randomized queue-subsystem testbench (3,510 checks) covers four queues, ring wrap,
randomized occupancy, activation/deactivation, preemption in different phases,
resume after another queue runs, multiple stored contexts, reset, AXI
backpressure, malformed descriptors, and completion-ring-full. An independent AXI
integration test executes save → abort → context write → resume at directed and
randomized live points and matches uninterrupted sum and CRC results. Controller
safety/progress properties pass k-induction; context properties pass bounded
model checking. A 774-check integrated top-level test additionally covers
DataMover command generation, drain/discard of a preempted MM2S tail, switching
queues, restore from the checkpoint source offset, exact completion data, and
DataMover error propagation.

Vivado 2025.2 places and routes both the ABI-v3 queue manager out-of-context and
the complete PS7/GP0/HP0/HP1/DataMover/IRQ design for `xc7z020clg400-1` at a
100 MHz target; §10 records the fresh figures. The integrated design emits a
bitstream, HWH, and XSA after routed timing/DRC gates. The PYNQ-Z2 remains
unreachable: the driver has not been compiled against the target PYNQ 3.0.1
kernel and no HIL or physical overhead measurement exists. Accordingly this
result is implementation-ready but **not hardware validated**, and the
historical v2 accelerator-only synthesis figures are superseded.

## 1. Motivation and model

Host-side submission buffering keeps commands controllable until launch. Once a
long command is running, however, blocking or queue deactivation cannot bound
urgent-job delay. XSched's Lv3 aborts and restarts certified idempotent work. An
FPGA accelerator whose architectural state is explicit can instead resume.

| Level | Mechanism | Lost progress | Requirement |
| --- | --- | --- | --- |
| Lv1 `BLOCK` | withhold host-pending launch | none | host queue |
| Lv2 `DEACTIVATE` | prevent queue selection | none | hardware queue |
| Lv3a `RESTART` | abort and relaunch at zero | all partial work | idempotence |
| Lv3b `RESTORE` | quiesce, save, abort, restore | none | explicit safe context |

The levels remain additive. Failure to quiesce or export leaves work in flight
to complete; uncertain restore fails loudly.

## 2. Missing boundary found

Before Ticket 6, only `backends/sim.c` was registered. The documented MMIO
option named a nonexistent source. Driver ABI v1 and the controller/datapath
were independent artifacts: no AXI slave, input path, context transaction,
runtime hook, PYNQ overlay, or HIL tool joined them. Old Vivado evidence was also
mischaracterized: the script read the controller but synthesized only
`zs_accel_scan`, while its summary counted LUT primitive instances and reported
zero FFs instead of parsing routed logical utilization.

The v2 milestone first closed this boundary with one exclusive depth-1
accelerator, PIO input, and register context, proving exact checkpoint semantics
without descriptor DMA. The v3 milestone (this report) generalizes it to the
realistic control structure: four hardware queues, coherent descriptor and
completion rings, a focused AXI descriptor/completion engine, and per-queue
tagged checkpoint slots — while keeping payload DMA as vendor IP outside the
custom RTL and keeping scheduling policy in software.

## 3. ABI-v3 contract

`driver/zsched_abi.h` is fixed-width and pointer-free. Discovery requires ABI 3
and hardware ID `0x5a530301`. ABI v3 is intentionally incompatible with the
retired v2 one-shot register contract; queues, rings, and monotonic pointers are
materially different semantics, so the version and hardware ID were both bumped
rather than reused. The control aperture is 4 KiB: global CSRs below `0x100`
(ID, ABI, caps, W1C IRQ status/enable, cycle and event counters) and four
0x40-byte per-queue windows at `0x100 + q*0x40` (SQ/CQ base, order, producer,
consumer, control, state, current-id, fault, occupancy high-water). Sum and CRC
remain opcodes 2 and 3.

Work crosses the boundary as 64-byte, cache-line-aligned, versioned descriptors
in a coherent submission ring, and results return as 64-byte completions in a
coherent completion ring. Both rings use power-of-two sizes and monotonic 32-bit
producer/consumer pointers; slot index is `pointer & (entries − 1)`, and every
completion carries its full expected sequence so a stale or torn slot is
rejected. The raw accelerator state (64-bit accumulator, 32-bit CRC, 32-bit
index) is captured into one per-queue local register checkpoint slot tagged with
{version, queue, command, accelerator}; a stale context can never restore to a
different command. The userspace backend additionally mirrors the tags in a
64-byte FNV-1a-checked envelope; the single-process design does not claim a
cryptographic trust boundary.

## 4. Data and control path

```text
libzsched -> driver-ring backend -> /dev/zsched (ABI v3)
                                        |  submit / wait / queue control
                                        v
                          coherent SQ/CQ rings in DDR
                                        |  doorbell (SQ_PROD CSR)
                                        v
              zs_queue_subsystem_axi: round robin + AXI descriptor fetch
                                        |  cmd boundary
                        zs_preempt_ctrl + zs_accel_scan (sum / CRC32)
                                        |  payload via vendor AXI DMA (AXI-stream)
                                        v
                          completion writeback + IRQ -> driver
```

The driver owns all hardware-visible memory. It allocates page-rounded coherent
buffers and per-queue coherent SQ/CQ rings, validates opaque handles and logical
extents, translates handles to DMA addresses, writes a descriptor, issues a
`dma_wmb()`, then rings the doorbell by advancing `SQ_PROD`. No physical address
supplied by userspace is trusted, and `BUF_ALLOC` never discloses one. Buffer
references are pinned at submit and released when the matching completion drains;
they survive abort, cancellation, timeout, mapping, and close correctly. The PL
memory master performs only descriptor reads and completion writes as aligned
single beats; bulk payload is moved by vendor AXI DMA on a separate AXI-stream
boundary and is deliberately outside this RTL.

The runtime backend validates the ABI at probe, exposes `zynq0/scan0`, creates
up to four hardware queues, and serializes worker/poller access. It implements
clean launch, completion wait, queue enable/disable, restart interrupt, quiesce,
checkpoint, restore, cancel, and reset. Software policy alone decides which
queues are eligible; the PL round robin is a resource-sharing mechanism.
Simulator registration and scheduling semantics are preserved.

## 5. Safe checkpoint sequence

PAUSE disables new chunks while the current chunk drains. At a 64-word boundary
the controller reports QUIESCED and stable context. The backend reads four words,
builds the envelope, then ABORTs; the driver waits until BUSY clears before the
slot can be restored. On resume the envelope is validated, raw state is written
while idle, command opcode/total are restored, and RESUME reinstates accumulator,
CRC, index, limit, active, and busy state.

The datapath now rejects START while issue permission is low. Formal analysis
found this interface-hardening requirement: without it an idle-but-quiesced
controller could coexist with a new externally asserted start and violate
context stability.

## 6. Runtime correctness fixes

Integration exposed runtime issues beyond the new backend:

- successful Lv3a interrupt counted a preemption but never transitioned the
  command back to pending, so restart could be vacuous;
- running event cancellation was not observed until normal completion or
  timeout;
- elapsed execution before each suspension was overwritten on relaunch;
- preemption and context-copy timing were conflated;
- the default launch threshold could exceed discovered physical depth;
- device probing flattened meaningful ABI/transport errors;
- first RUNNING timestamp was never populated.

The queue now performs legal suspend transitions for both Lv3 modes, retires
active cancellation through backend abort, accumulates execution segments, and
reports request-to-quiesce, export/abort, and restore independently.

## 7. Verification results actually run

- Eight native software suites pass with warnings as errors.
- A separate `ZS_WITH_MMIO=OFF` build passes all seven simulator software
  suites, proving the original backend remains independently buildable.
- The MMIO/mock suite performs 108 checks, including repeated open/close, ABI
  sizes/mismatch, clean versus three restores, one-deep back-to-back jobs,
  failed-export continuation, abort/completion-race recovery, timeout, device
  error, invalid opcode, and corrupt-context rejection.
- The fault suite covers pending and active cancellation and confirms hardware
  release/accounting.
- Legacy RTL reports 15 passing checks over repeated sum/CRC preemption and idle
  quiesce.
- Integrated AXI RTL reports 33 passing checks: independent write channels,
  clean and back-to-back sum, three directed plus five fixed-seed randomized
  live context cycles, stable capture, actual abort, restore, CRC, reset during
  active run and checkpoint drain, invalid command, and IRQ behavior.
- Verilator lint and cppcheck are clean.
- Controller properties prove by k-induction at depth 12. Combined
  controller/datapath context assertions pass BMC through ten cycles and reach
  quiesced, context-load, and done covers.

The final retained sweep passed ASan+UBSan with leak detection disabled because
LeakSanitizer cannot ptrace under this WSL host. TSan passed all eight suites
under `setarch -R`, required here for shadow-memory mapping; unsuppressed output
is retained. Matching target kernel headers are absent, so kernel-module
compilation is a recorded skip rather than a pass.

## 8. Test validity

Correct final output alone is insufficient: a job might finish before PAUSE or
the restore hook might do nothing. Tests therefore require nonzero, exact
preemption and restore counters. The fake device erases live accumulator/index
on ABORT, making restore necessary. The RTL test writes captured context back
after ABORT at eight different requested progress points. Both sum and
order-sensitive CRC catch repeated or skipped work.

Formal proof and directed simulation are complementary. The unbounded result is
limited to the controller. The CRC/datapath result is explicitly bounded and is
not described as a full proof.

## 9. Timing scope and current results

The project has no physical checkpoint latency number. `zs-hil` is prepared to
measure:

- backend entry through quiesced PAUSE return;
- stable CTX_READ plus synchronous ABORT;
- validated CTX_WRITE;
- their control-path sum;
- runtime suspended time, accumulated execution segments, and clean/resumed
  submit-to-terminal wall intervals.

Mock measurements merely assert these fields are nonzero. They are not reported
as hardware overhead. With continuously valid payload the 64-word safe-point
bound is 64 cycles (0.64 µs at 100 MHz); AXI/DataMover backpressure can extend
it. `SAFEPT` will supply actual board values.

## 10. Physical implementation status

Vivado 2025.2 initially rejected the input array because it was embedded in an
asynchronously reset process. Later routed DRC audits found asynchronous-reset
registers in inferred BRAM enable/address cones. The final design crosses both
RAM ports through reset-free or synchronously reset request stages while
retaining immediate asynchronous clear of externally visible validity state.
Both RTL suites, strict lint, and formal gates pass afterward.

**ABI-v3 queue manager (current).** The fresh OOC baseline reproduced WNS
−4.375 ns, TNS −3403.145 ns, and 1,910 failing endpoints. Its 14.086 ns worst
path ran from `rr_next` through queue selection and ring-address arithmetic into
descriptor capture (17 levels; 68.65% routing). The accepted RTL isolates
rotating-priority selection, queue inspection, ring-mask/offset calculation,
base addition, and CQ occupancy in registered stages. Final OOC route at the
same 100 MHz target passes with WNS +0.127 ns, TNS 0, WHS +0.098 ns, 5,726
Slice LUTs, 6,054 registers, zero BRAM tiles, and no DSPs. No multicycle/false
path or clock relaxation is used. The four shallow context slots deliberately
remain a local register file; forcing a few kilobits of wide, independently
updated state into BRAM would waste blocks and add restore latency. Full
iteration evidence is in `docs/implementation/TIMING_CLOSURE.md`.

**Integrated PS7/PL design (current signoff authority).** The complete design
routes at WNS +0.402 ns, TNS 0, WHS +0.020 ns, THS 0, with 6,167 Slice LUTs,
6,070 registers, 1.5 BRAM tiles, and no DSPs. The BRAM belongs to the vendor
DataMover FIFO. There are no failed routed nets, unclocked registers,
unconstrained internal endpoints, or error/critical-warning DRCs. The 17 DRC
warnings and 2 advisories are confined to generated DataMover/AXI-conversion IP and
are enumerated in `TIMING_CLOSURE.md`. BIT/HWH/XSA generation succeeded; none
has been loaded on a board.

**Historical ABI-v2 shell (superseded).** For reference, the retired v2
accelerator-only OOC shell routed at WNS +1.927 ns with 856 LUTs, and the v2
integrated PS7/GP0 overlay at WNS +1.167 ns with 1,264 LUTs and four BRAM tiles.
Those figures describe a different, smaller RTL and are not integration evidence
for v3.

## 11. PYNQ bring-up status

The user specifies an assumed PYNQ 3.0.1 image, but the board is unreachable.
The host has no ARM Linux compiler and no matching target kernel tree. Native
board scripts are provided for host tools and module, plus a compiled device
tree source binding `zsched,queue-shell-3.0` at SPI 61. Loading uses PYNQ's
Overlay API, configfs, and the driver; there is no `/dev/mem` fallback.

HIL order is deliberately strict: clean one-job smoke, one live checkpoint,
legal-point/repeated-use matrix, failure paths, then controlled benchmarking.

## 12. Simulator evaluation retained

Existing seeded simulator policy results remain useful for scheduler behavior,
including the reported foreground-latency/throughput trade. They are not ARM or
hardware measurements and their private 72-byte simulator context is distinct
from the 80-byte hardware envelope. See `docs/evaluation/EVALUATION_PLAN.md`.

## 13. Limitations

1. No target kernel compile, ARM host build, module load, IRQ, ioctl, or HIL
   transaction.
2. No board-measured checkpoint/preemption/restore or total scheduling overhead.
3. One command, one accelerator, PIO input; Lv2 is degenerate.
4. Safe points are 64-word boundaries, not arbitrary-cycle capture.
5. Only explicitly instrumented RTL can use this context.
6. Envelope integrity is accidental-corruption detection, not authentication.
7. No daemon, shared memory, descriptor queue, migration, or event log.
8. Broad kernel portability and target security/permission policy are untested.

## 14. Completion statement

The missing software/RTL contract and one-job checkpoint path are implemented
and verified without a board. The corrected full-shell and overlay flows close
timing, route fully, pass DRC, and emit deployable products. The honest project
status is therefore **physically implemented but not hardware validated**. A
real PYNQ transaction must still prove clean/preempt/resume equivalence through
the driver, exercise target failures/repeated use, and supply controlled
overhead samples.
