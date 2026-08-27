# Pre-migration architecture audit

**Audit date:** 2026-08-25. **Baseline:** the uncommitted working tree present
when the queue-integration ticket began. This document records that baseline;
it is intentionally not the target architecture.

## Implemented baseline

The C11 runtime already has a useful policy/mechanism separation: applications
submit into bounded per-queue software pools, a runtime scheduler chooses which
software queues are active, and backend vtables implement launch, completion,
deactivate, restart, quiesce, checkpoint, and restore. Eleven deterministic
software policies and the simulator share that interface. Worker and poller
threads are separate, events are reference counted, buffers are pinned while a
command can use them, and the simulator exercises Lv1/Lv2/Lv3a/Lv3b.

The Linux path is ABI v2 and uses `/dev/zsched`, not `/dev/mem`. It is exclusive
open and owns coherent user buffers, but has one physical command slot. A
submission ioctl validates opaque buffer handles, copies up to 4096 words by
CPU PIO into an AXI4-Lite BRAM window, programs one command register set, and
starts the accelerator. The ISR copies one result back and overwrites one
global completion record. WAIT observes a sequence number rather than draining
a completion ring. The userspace `mmio` backend consequently permits only one
runtime hardware queue and advertises depth one.

The RTL consists of a stateful sum/CRC scan accelerator, a safe-point
controller, and an ABI-v2 AXI4-Lite wrapper. It supports exact four-word context
export/import at 64-word boundaries and maintains `INV-CTX-STABLE` while
quiesced. Directed simulation and bounded/formal controller checks exist. It
has no AXI memory master, no descriptor fetcher, no completion writer, no
multi-queue arbitration, and no queue-tagged context store. Payload is delivered
from the AXI4-Lite input BRAM.

## Gaps relative to the integrated subsystem milestone

- ABI v2 encodes one-shot submission and cannot represent queue creation,
  monotonic SQ/CQ pointers, queue activation, or per-queue faults.
- Rings are neither allocated nor owned by the driver; descriptor addresses do
  not exist in the PL contract.
- There is one overwritable completion and two IRQ causes, so burst completion,
  per-command debugging, and robust stale-entry handling are impossible.
- Lv2 is degenerate because hardware has no queued-but-not-running work.
- Checkpoint identity is protected in the userspace envelope but not stored in
  a parameterized PL slot tagged with queue, command, accelerator, and version.
- The routed ABI-v2 overlay is historical evidence only. Any RTL/Tcl change
  invalidates its resource/timing figures for the new architecture.
- Existing benchmark data measures the deterministic host simulator; it does
  not measure descriptor fetch, queue switching, completion writes, or a board.

## Migration constraints

The public runtime API, simulator, command lifecycle, policy interface, error
propagation, cancellation, and exact-resume invariant are working behavior to
preserve. ABI v3 may be incompatible because its semantics are materially
different. The driver must continue to translate opaque buffer handles into
validated DMA addresses. Software policy continues to decide which queues are
enabled; hardware round robin is only the deterministic mechanism used when
more than one software-enabled queue can use the single accelerator.

## Baseline verification

Before functional edits, a fresh Debug/Ninja build passed all nine registered
CTest tests (eight software suites plus the two-test RTL aggregate): 9/9, no
failures, 2.67 seconds. The repository contained user-owned uncommitted changes
before this audit; they are preserved rather than reset.
