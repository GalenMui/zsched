# System architecture

**Status (2026-08-26, ABI v3):** the simulator and the Linux driver-ring
backend coexist in the default build. The ABI-v3 backend, mock driver transport,
PL queue manager, directed + randomized RTL integration, and formal properties
pass all board-independent tests. The pipelined queue manager and the complete
PS7/PL/DataMover design are placed and routed at 100 MHz on `xc7z020` with
positive setup/hold slack. HIL is blocked because the PYNQ-Z2 is unavailable.

## 1. Implemented paths

```text
application
  zs_submit / event / queue suspend-resume
             |
             v
libzsched: bounded host queue + policy + worker/poller
             |
             +-- sim backend --> deterministic simulated accelerators
             |
             +-- driver-ring backend --> /dev/zsched (ABI v3)
                                      |
                               exclusive kernel driver
                               coherent SQ/CQ rings + coherent buffers
                               descriptor write + doorbell (SQ_PROD)
                                      |
                              zs_queue_scan_top (AXI4-Lite + AXI/AXIS)
                       queue mgr (round robin) + preempt ctrl + scan datapath
                                      ^
                        AXI DataMover MM2S on PS HP1 (payload only)
                                      |
                        completion writeback -> CQ ring -> IRQ
```

`sim0` preserves existing scheduling and replay behavior. `zynq0` is discovered
only when `/dev/zsched` opens and returns the exact v3 contract (ABI 3, hardware
ID `0x5a530301`); absence or mismatch is an explicit error. The device advertises
four hardware queues; software policy decides which are eligible.

## 2. Boundary ownership

| Layer | Owns | Does not own |
| --- | --- | --- |
| runtime | command state, host queue, events, timeouts, cancellation, policy | register layout, buffer handles |
| backend | Linux transport, buffer mappings, per-queue state, context envelope | scheduler policy, kernel resource allocation |
| driver | exclusive hardware ownership, coherent buffers **and SQ/CQ rings**, descriptor writes + doorbell, scalar-result publication, IRQ completion, MMIO/DMA ordering | command scheduling, payload transport RTL |
| queue manager (PL) | AXI-Lite CSRs, AXI descriptor fetch / completion write, round-robin selection, per-queue tagged checkpoint slots, IRQ + event counters | host memory, scheduling policy, bulk payload movement |
| scan datapath | sum/CRC state, exact index, safe points | ABI/descriptor format and scheduling |

The scheduler sees queues and events, not device descriptors. Payload movement
is a vendor AXI DataMover MM2S channel on an AXI-stream boundary and is
deliberately outside the custom queue RTL. Sum/CRC scalar results return in the
completion metadata; the driver copies them to the validated destination buffer.

## 3. Command lifecycle

```text
host buffer -> SUBMIT -> driver validates handles -> descriptor into SQ ring
                                         |  dma_wmb, advance SQ_PROD (doorbell)
                                         v
        queue mgr wins round robin -> AXI fetch 64 B descriptor -> DISPATCH
                                         |
                      PREEMPT -> drain to safe point -> QUIESCED
                                         |
                     capture context into per-queue local slot -> ABORT
                                         | drain/discard old MM2S tail + status
                                         |
                     RESUME (cmd-id checked) -> restore -> RUNNING
                                         |
                     completion into CQ ring -> IRQ -> WAIT drains it
```

The driver pins both buffers from submission through the matching completion or
synchronous abort. The runtime pins its buffer objects through the command's
terminal transition. Cancellation and timeout call backend cancel before
recycling the command; active cancellation is covered by the hostile-backend
suite. Every completion carries a monotonic sequence; the driver rejects a stale
or mismatched entry.

## 4. Preemption behavior

- Lv1 always withholds pending launch.
- Lv2 deactivation prevents a queue from being selected. With four real hardware
  queues this is now a meaningful mechanism, not degenerate.
- Lv3a abort transitions RUNNING through SUSPENDING/SUSPENDED back to PENDING,
  records elapsed work, and truly relaunches.
- Lv3b separates request-to-quiesce, stable export/abort, and restore timings.
  A successful checkpoint captures architectural state into the queue's tagged
  local register slot; a different queue may then run, and RESUME (validated against
  `CURRENT_ID`/`CTX_VALID`) restores the exact state. A stale context can never
  restore to a different command.

A failed quiesce leaves the command in flight. If export fails after quiesce, the
backend issues the in-place continue form to release the pause and lets the
intact command finish; it does not claim a preemption. A failed restore
terminates the command. These are correctness choices, not retry heuristics.

## 5. Concurrency and repeated use

Runtime lock order remains `runtime mutex -> queue mutex -> event mutex`. Backend
hooks for a hardware queue may run concurrently because the poller and worker are
separate threads; `backends/mmio.c` serializes per-queue state. The kernel side
uses a per-queue mutex plus a buffer mutex, with the ISR limited to W1C-acking
IRQ causes and waking waiters. Open is exclusive and clears IRQ state, preventing
stale results across repeated initialization.

## 6. Physical integration

The PYNQ 3.0.1 flow targets raw part `xc7z020clg400-1`, 100 MHz FCLK0, GP0
address `0x43c00000/4K`, and `IRQ_F2P[0]` (GIC SPI 61). `scripts/board/zsched.dts`
creates the `zsched,queue-shell-3.0` platform device. The queue manager reaches
DDR through HP0; a vendor AXI DataMover MM2S channel reaches DDR through HP1
and streams payload to the scan engine. Separate AXI interconnects perform the
AXI4-to-PS-AXI3 adaptation. See `docs/bringup/BOARD_BRINGUP.md`.

Vivado 2025.2 places and routes `zs_queue_subsystem_axi` OOC at 100 MHz: 5,726
LUTs, 6,054 registers, zero BRAM, no DSPs, WNS +0.127 ns and TNS 0. The fresh
baseline was WNS −4.375 ns/TNS −3403.145 ns; selection, offset, address, and CQ
occupancy pipeline stages removed the critical cone without timing exceptions.
The shallow four-slot context file intentionally remains registers; see the
memory review in `docs/implementation/TIMING_CLOSURE.md`. No target binary,
kernel module, device node, or runtime transaction is claimed until the board
is available.

The integrated PS7/PL design routes at WNS +0.402 ns, TNS 0, WHS +0.020 ns,
THS 0 with 6,167 Slice LUTs, 6,070 registers, 1.5 BRAM tiles (DataMover FIFO),
and no DSPs. It has zero failed nets, zero unclocked/unconstrained internal
endpoints, and no error/critical-warning DRCs. Vivado emitted BIT, HWH, XSA,
regenerated block-design Tcl, and the address map. These are offline products,
not evidence of PS boot, real DDR traffic, interrupts, or accelerator execution.

## 7. Deliberate non-goals

- no daemon, shared-memory protocol, or multi-process arbitration;
- no general payload DMA engine in this RTL (vendor IP owns payload);
- no `/dev/mem` fallback;
- no scheduling policy in hardware (round robin is mechanism only);
- no migration, DDR context spilling, or arbitrary-cycle checkpointing;
- no assertion that RTL simulation or a routed netlist constitutes HIL.
