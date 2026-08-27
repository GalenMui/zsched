# zsched — queue-driven, checkpoint-preemptible accelerator scheduling for Zynq

ZSCHED is a hardware/software accelerator-scheduling subsystem in the shape of a
real queue-driven device. Applications submit work through `libzsched`; a
software policy layer decides which queues are eligible; a Linux character
driver owns coherent DDR **command and completion rings**; and a PL **queue
manager** fetches descriptors over AXI, runs them on a checkpointable
accelerator, and writes completions back with an interrupt. Its research focus
is preemptive scheduling with **exact, bit-identical checkpoint/resume** across
independent hardware queues.

The design deliberately keeps **policy in software and mechanism in hardware**.
The PL arbitrates among simultaneously-eligible queues with plain round robin;
it never implements EDF, priority, or fairness. Software chooses which queues
are enabled, suspended, resumed, or preferred.

## The problem

A single FPGA accelerator is a shared, non-preemptible resource. If a long
low-priority job holds it, latency-sensitive work waits for the whole job. GPUs
solve this with hardware queues, doorbells, and context switching; small SoC
accelerators usually cannot preempt at all. ZSCHED builds the smallest credible
version of the GPU-style control structure on Zynq-7000 — multiple command
queues, shared-memory descriptor rings, interrupt-driven completions — and adds
what commodity accelerators lack: **exact mid-command checkpoint and resume**,
so a job can be paused at a safe point, its architectural state saved in a
small tagged PL-local context file, another queue's job run, and the first
resumed to a bit-identical result.

## Architecture

```text
 applications
     │  libzsched public API (submit / wait / suspend / resume / cancel)
     ▼
 software scheduling policy  ── 11 deterministic policies, worker + poller
     │
     ├─────────────► sim backend (deterministic, board-independent)
     │
     ▼  driver-ring backend
 /dev/zsched  (Linux misc char driver, ABI v3)
     │  queue create · coherent buffer alloc · submit · wait · queue control
     ▼
 coherent DDR rings          ── per-queue SQ (descriptors) + CQ (completions)
     │  producer/consumer pointers via AXI-Lite CSR + monotonic sequences
     ▼
 PL queue manager + AXI descriptor fetcher   (zs_queue_subsystem_axi)
     │  round-robin over eligible queues; fetch 64 B descriptor over AXI4
     ▼
 preemption / checkpoint controller          (zs_preempt_ctrl)
     ├──── per-queue local checkpoint slot (queue+cmd+accel+version tagged)
     ▼
 checkpointable accelerator                  (zs_accel_scan: sum / CRC32)
     │  payload delivered on an AXI-stream boundary (vendor DMA/DataMover)
     ▼
 completion writer → CQ ring + IRQ → driver wakes waiters
```

Three RTL blocks compose into `zs_queue_scan_top`:

- **`zs_queue_subsystem_axi`** — AXI4-Lite control slave (global CSRs + four
  per-queue windows), a focused AXI4 memory master that reads descriptors and
  writes completions in aligned single beats, round-robin queue selection, four
  tagged checkpoint slots, the IRQ block, and hardware event counters.
- **`zs_preempt_ctrl`** — the safe-point quiesce/abort/restore handshake.
- **`zs_accel_scan`** — a stateful sum / order-sensitive CRC32 engine that
  exports and imports exact architectural state at 64-word safe points.

Payload movement is **out of scope for this custom RTL by design**. The queue
manager fetches only descriptors and writes only completions. The offline Zynq
block design connects a vendor AXI DataMover MM2S channel on PS HP1 to the
accelerator's stream input; the ring master uses HP0. A preemption interlock
drains and discards the abandoned MM2S tail through TLAST/status before another
queue may own the stream. In simulation, the DataMover is modelled independently
from descriptor memory.

## Command lifecycle

1. Userspace submits a logical job to a queue via `libzsched`.
2. The driver-ring backend calls `ZSCHED_IOC_SUBMIT`.
3. The driver validates opaque buffer handles and parameters, translates handles
   to DMA addresses, and writes a 64-byte descriptor into the coherent SQ ring.
4. `dma_wmb()`, then the driver advances the SQ producer pointer (AXI-Lite CSR
   write — the doorbell).
5. The PL queue manager, when this queue wins round robin, fetches the
   descriptor over AXI4 and dispatches it to the accelerator.
6. The accelerator streams payload and runs, checkpointing on a preempt request.
7. On completion the manager writes a 64-byte completion into the CQ ring,
   advances the CQ producer, and raises `ZS_IRQ_COMPLETION`.
8. The driver ISR W1C-acks the cause and wakes the waiter; `ZSCHED_IOC_WAIT`
   drains one completion, validates its monotonic sequence, and releases pinned
   buffers.

Descriptor and completion are each one 64-byte cache line. Stale-entry
protection is by **monotonic pointers plus a full expected sequence** in every
completion (slot = counter & (entries−1)); the driver rejects a completion whose
sequence does not match.

## Current status

Current status is **implemented, verified in simulation/formal, and routed as a
complete PS7/PL design; not hardware validated.** No claim on this page is
`board-tested`.

| Deliverable | Status |
| --- | --- |
| C11 runtime, deterministic simulator, 11 policies | implemented; native + ASan/UBSan/TSan clean |
| `libzsched` driver-ring backend (`zynq0` / `scan0`) | implemented; injected-driver tests pass |
| Linux char driver: queues, coherent rings, IRQ, mmap | implemented; **not target-compiled** (no PYNQ kernel tree here) |
| Fixed-width driver/PL ABI **v3** | implemented; layout, error, and race tests pass |
| PL queue manager + AXI descriptor/completion engine | implemented; 3510-check directed+randomized sim passes |
| Integrated queue/DataMover/preemption boundary | implemented; 774-check switch/drain/exact-restore/error sim passes |
| Exact save / switch / restore across queues (Lv3b) | verified in RTL sim and mock backend |
| Formal checkpoint/controller proofs | k-induction prove + BMC + cover pass |
| Verilator lint (5 top modules) | clean |
| OOC synthesis + P&R on `xc7z020` | routed; **100 MHz met** after queue pipeline (figures below) |
| Integrated PS7/PL implementation | **routed at 100 MHz**; BIT/HWH/XSA emitted; no board claim |
| PYNQ-Z2 hardware bring-up | **pending; board unavailable** |

### Synthesis (out-of-context, `zs_queue_subsystem_axi`, `xc7z020clg400-1`)

<!-- SYNTH_NUMBERS -->
Fresh OOC place-and-route of the pipelined ABI-v3 queue manager (Vivado 2025.2),
100 MHz (10 ns) target:

| Metric | Value |
| --- | --- |
| Slice LUTs | 5726 |
| Slice registers | 6054 |
| BRAM tiles | 0 |
| DSPs | 0 |
| WNS / TNS | **+0.127 ns** / 0.000 ns |
| WHS / THS | +0.098 ns / 0.000 ns |
| Timing at 100 MHz | **met** |

The reproduced baseline was WNS −4.375 ns/TNS −3403.145 ns with 1,910 failing
endpoints. Timing was closed architecturally by registering queue selection,
ring-mask/offset generation, base addition, and CQ occupancy, and by replacing
the dynamic queue search with a four-entry rotating priority encoder. No timing
exceptions or clock relaxation were used. Numbers cover the queue/scheduling
RTL only; vendor DataMover/interconnect utilization is reported by the full
overlay. See [TIMING_CLOSURE.md](docs/implementation/TIMING_CLOSURE.md) for the
baseline critical path and every implementation iteration.

### Integrated Zynq implementation (`zs_queue_scan_top` + PS7 + transport IP)

The complete Vivado block design was synthesized, optimized, placed, physically
optimized, and routed on the same part. These are **offline implementation
results**, not board measurements.

| Metric | Result |
| --- | ---: |
| FPGA | `xc7z020clg400-1` |
| PL clock | 100 MHz |
| Slack-derived Fmax estimate | 104.19 MHz (no frequency sweep) |
| Routed WNS / TNS | **+0.402 ns** / 0.000 ns |
| Routed WHS / THS | **+0.020 ns** / 0.000 ns |
| Setup / hold failing endpoints | 0 / 0 |
| Unclocked / unconstrained internal endpoints | 0 / 0 |
| Slice LUTs | 6,167 |
| Slice registers | 6,070 |
| BRAM tiles | 1.5 (vendor DataMover FIFO; custom queue OOC remains 0) |
| DSPs | 0 |
| Routed nets with errors | 0 |
| DRC error / critical-warning violations | 0 / 0 |
| RTL simulation | 4,332 checks, 0 failures |
| Formal | controller prove/cover + checkpoint BMC/cover PASS |
| Driver target build | SKIP — matching PYNQ 3.0.1 kernel tree unavailable |
| Board validation | **NOT RUN — board unavailable** |

The routed worst setup path is now queue occupancy-high-water comparison into
sticky IRQ event generation (15 levels, 9.063 ns data delay, 61.6% routing),
not arbitration or descriptor address generation. The default Vivado DRC has
17 warnings and 2 advisories inside AMD DataMover/AXI conversion IP
(asynchronous-reset RAM controls, unused physical LUT inputs, and a no-load
net); it has no errors or critical warnings, bitgen passes its DRC, and the
warning audit is retained in
[TIMING_CLOSURE.md](docs/implementation/TIMING_CLOSURE.md).

## Quick start

Board-independent work:

```sh
make                 # strict C11 build: sim + driver-ring backend
make test            # native CTest (8 software suites + RTL aggregate)
make rtl             # four RTL benches, including integrated queue/DataMover exact restore
make lint            # Verilator lint (five controller/datapath/integrated tops)
make formal          # controller proof + checkpoint BMC/cover
make board-dtbo      # compile the PYNQ platform-device overlay
make check           # every pre-synthesis gate, logs retained under build/evidence
make synth           # OOC place/route on xc7z020 (Vivado)
make overlay         # routed PS7 + GP0/HP0/HP1/DataMover/IRQ design and BIT/HWH/XSA

./build/cmake/zsctl info sim0
./build/cmake/zsctl policies
```

`make check` runs: the native strict build + 8 software suites; a
`ZS_WITH_MMIO=OFF` simulator-only build (7 suites, proving the simulator stands
alone); ASan+UBSan; ThreadSanitizer (with WSL ASLR handling); the four RTL
testbenches; Verilator lint; the formal proofs; cppcheck; board-script syntax
and device-tree compilation; and a target kernel-module build that is
**explicitly skipped** when no matching kernel tree is present. Vivado flows are
separate because of their run time and memory footprint.

## Verification summary

- **Software:** state, policy, containers, runtime, preemption, concurrency,
  fault injection, and driver-ring/mock-driver integration. Covered: ABI version
  mismatch, invalid queue IDs, invalid buffer handles, ring-full, queue
  suspend/resume with exact result and context-tag check, timeout, error
  completion, repeated waits, and malformed-completion rejection.
- **RTL directed + randomized (`tb_queue_subsystem`, 3510 checks):** four
  queues, arbitrary ring wrap, randomized occupancy, queue activation/
  deactivation, completion interrupts, preemption in different accelerator
  phases, resume after another queue executes, multiple stored contexts, reset,
  AXI backpressure/latency, malformed descriptors, and completion-ring-full.
- **Exact equivalence:** `tb_axi_checkpoint_integration` (33 checks) and
  `tb_preempt_equivalence` (15 checks) confirm save → abort → restore → resume
  reproduces uninterrupted sum and CRC results at directed and randomized live
  points.
- **Integrated transport (`tb_queue_scan_top`, 774 checks):** MM2S command
  address/BTT generation, checkpoint-tail discard, status drain, queue switch,
  restore from the exact source offset, CQ metadata, DataMover error completion,
  and sticky IRQ causes.
- **Formal:** unbounded controller safety/progress by k-induction, plus
  checkpoint BMC and cover reachability.
- **Assertions** (bounded/formal + sim) cover queue-pointer bounds, no
  descriptor consumed twice, no completion generated twice, no consumer advance
  without a descriptor, context stability while quiesced (`INV-CTX-STABLE`),
  command-ID/context consistency, no execution of a disabled queue, aligned
  single-beat AXI bursts, and no lost IRQ event.
- Warnings-as-errors, ASan/UBSan, TSan, Verilator, cppcheck all clean.

`scripts/run_tests.sh` retains unsuppressed logs under `build/evidence`. On this
WSL host LeakSanitizer cannot ptrace and is disabled by default; set
`ZS_ENABLE_LSAN=1` on native Linux.

## Hardware contract at a glance

| Item | Value |
| --- | --- |
| board assumption | TUL PYNQ-Z2, PYNQ 3.0.1 |
| FPGA | `xc7z020clg400-1`, 100 MHz PL |
| control | AXI4-Lite, 4 KiB aperture: global CSRs `0x000`+, queue windows `0x100`+ (0x40 each) |
| descriptor / completion | 64 B each, versioned, cache-line aligned |
| queues | 4 (parameterized `QUEUE_COUNT`), ring order 2–8 |
| IRQ causes | completion, preempted, restored, queue error, accel fault (W1C) |
| context | one small PL-local register slot per queue, tagged {version, queue, cmd, accel} |
| hardware ID / ABI | `0x5a530301` / 3 |
| accelerator | `scan0`: sum (op 2), order-sensitive CRC32 (op 3) |
| safe-point granularity | 64 input words |
| payload movement | vendor AXI DMA/DataMover on an AXI-stream boundary |

See [DRIVER_ABI.md](docs/api/DRIVER_ABI.md),
[CONTEXT_FORMAT.md](docs/preemption/CONTEXT_FORMAT.md), and
[BOARD_BRINGUP.md](docs/bringup/BOARD_BRINGUP.md) for the exact contract and the
future board procedure.

## Documentation map

- **Start here:** [ARCHITECTURE.md](ARCHITECTURE.md) — frozen, first-principles
  system description with traceable numbers
- Baseline audit: [current-state audit](docs/architecture/CURRENT_STATE_AUDIT.md)
- Architecture: [system](docs/architecture/SYSTEM_ARCHITECTURE.md),
  [decision](docs/architecture/ARCHITECTURE_DECISION.md),
  [concurrency](docs/architecture/CONCURRENCY_MODEL.md),
  [memory](docs/architecture/MEMORY_MODEL.md),
  [command lifecycle](docs/architecture/COMMAND_LIFECYCLE.md)
- Preemption: [model](docs/preemption/PREEMPTION_MODEL.md),
  [context](docs/preemption/CONTEXT_FORMAT.md),
  [readback investigation](docs/preemption/ARBITRARY_CHECKPOINTING_INVESTIGATION.md)
- API: [runtime](docs/api/RUNTIME_API.md), [driver ABI](docs/api/DRIVER_ABI.md)
- Evidence: [verification](docs/verification/VERIFICATION_PLAN.md),
  [evaluation](docs/evaluation/EVALUATION_PLAN.md),
  [environment](docs/bringup/ENVIRONMENT_EVIDENCE.md),
  [board bring-up](docs/bringup/BOARD_BRINGUP.md)
- Research/report: [XSched analysis](docs/research/XSCHED_DEEP_DIVE.md),
  [related systems](docs/research/RELATED_SYSTEMS.md),
  [technical report](docs/report/TECHNICAL_REPORT.md)

## Boundaries and non-goals

- Simulation results are simulation results, never PYNQ latency numbers. A
  routed netlist is not hardware-in-the-loop.
- Hardware round robin is a resource-sharing **mechanism**, not scheduling
  policy; all high-level policy stays in software.
- The custom RTL moves descriptors and completions only. Bulk payload DMA is
  vendor IP and outside this project.
- Checkpointing targets explicitly instrumented RTL at 64-word safe points, not
  arbitrary-cycle capture of third-party IP.
- Context lives in a small PL-local register file for this milestone; there is
  no spilling to DDR. For four shallow slots, forcing BRAM would waste blocks
  and add synchronous-read latency.
- No daemon, multi-process isolation, general DMA engine, migration, or web UI
  is claimed.

Apache-2.0; see [LICENSE](LICENSE).
