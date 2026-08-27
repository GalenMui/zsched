# Memory and ordering model

**Status:** implemented for simulation and for the ABI-v3 coherent
ring/descriptor driver source; mock-tested, not target-compiled or board-tested.

## 1. Data path

Under ABI v3 the driver owns all hardware-visible memory. It allocates
`dma_alloc_coherent` payload buffers and, per queue, coherent submission (SQ) and
completion (CQ) rings. On SUBMIT it validates opaque handles, translates them to
DMA addresses, writes a 64-byte descriptor into the SQ ring, issues `dma_wmb()`,
and advances `SQ_PROD` (the doorbell). The PL queue manager fetches the
descriptor over a focused AXI4 master and later writes a 64-byte completion into
the CQ ring, advancing `CQ_PROD` and raising an interrupt; the driver reads the
completion after `dma_rmb()`. Bulk input payload is read by a vendor AXI
DataMover MM2S channel across an AXI-stream boundary and is deliberately outside
this RTL. The custom engine touches descriptors and completions only. Sum/CRC
scalar results travel in completion metadata; the driver copies 8/4 bytes
respectively to the pinned destination buffer before releasing it.

When Lv3b aborts at a safe point, the already-issued DataMover request cannot be
retracted. `zs_queue_scan_top` accepts and discards the old stream through TLAST
and consumes its status before admitting a command from another queue. Restore
issues a new MM2S request at `src_addr + checkpoint_index * 4` for exactly the
remaining words. This prevents cross-command stream contamination without a
custom DMA engine.

Logical buffer sizes are retained for bounds checking while allocations are
page-rounded for `mmap`. Handles, not physical addresses, cross the submit ABI.
The diagnostic DMA address returned by allocation is never accepted as an
untrusted device address.

## 2. Lifetime

There are two matching pin layers:

- `libzsched` increments input/output refs when a command is accepted and
  decrements only at terminal retirement;
- the driver increments src/dst buffer refs when the descriptor is written and
  decrements when the matching completion drains, or on synchronous
  abort/reset, close, or teardown.

`zs_buffer_free` and `BUF_FREE` both refuse live ownership. Mappings also count
against driver free. This makes timeout, cancellation, suspended commands, and
repeated open/close safe even though Zynq-7000 has no IOMMU on the PS-PL path.

## 3. Ordering

| Boundary | Mechanism |
| --- | --- |
| userspace buffer API | `BUF_SYNC` validates range and provides an explicit future-compatible boundary |
| coherent buffer before device use | coherent mapping plus `BUF_SYNC`/syscall boundary |
| descriptor write before doorbell | descriptor store, `dma_wmb()`, then `SQ_PROD` CSR write |
| completion read after IRQ | `CQ_PROD` read, `dma_rmb()`, then completion load; sequence checked |
| PL result before IRQ | datapath latches result and DONE before IRQ status |
| ISR output before waiter | coherent store plus `dma_wmb`, then sequence update and wakeup |
| runtime command reuse | backend `cancel`/completion handshake before pool return |

`readl`/`writel` supply architecture-correct MMIO ordering on ARM. Plain
volatile pointers and `/dev/mem` are not used.

## 4. Context path

The raw architectural context is 16 bytes in four registers. The runtime wraps
it in an 80-byte, checksummed, command/opcode/length-bound envelope. Capture is
legal only after QUIESCED and restore only while idle. The small register path is
chosen over a BRAM/DMA context engine because each accelerator has only 16 bytes
of true architectural state.

The queue manager has four tagged context slots. They intentionally infer a
small register file, not BRAM: the complete structure is only a few kilobits,
has parallel metadata updates, and is selected combinationally during restore.
Forcing it into block RAM would waste blocks and add synchronous-read latency.
SQ/CQ storage remains in DDR, so ring depth does not scale PL memory.

Larger accelerators may justify BRAM or bulk DMA later. Configuration readback
remains an extension for uninstrumented IP and is neither implemented nor
measured here.

## 5. Cache-coherency scope

`dma_alloc_coherent` backs both payload buffers and the SQ/CQ rings, so the
descriptor/completion path is coherent by construction. On the board the queue
manager's AXI master and the vendor payload DataMover reach DDR through separate
PS HP ports;
`BUF_SYNC` remains in the versioned ABI so a non-coherent payload path can add
`dma_sync_*` without changing callers.
Claims about ACP-vs-HP performance remain hypotheses until a physical board
experiment.
