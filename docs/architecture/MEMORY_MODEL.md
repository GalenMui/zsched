# Memory Model

**Status:** `designed` for hardware; `implemented` for the simulated backend.
Nothing here is board-measured (E-4).

## 1. The constraint that shapes everything

On Zynq-7000:

1. AXI **HP** ports are **not coherent** with the Cortex-A9 L1/L2 caches.
2. So host buffers must be cleaned before PL reads and invalidated after PL writes.
3. ARMv7 cache-maintenance instructions are **PL1-privileged**.
4. **Therefore a pure user-space runtime cannot do cache maintenance.**

This is why the kernel driver exists. It is *not* why the project needs one to
function — two escape routes exist:

| Strategy | Coherence | Cost | When |
| --- | --- | --- | --- |
| **(i) uncached coherent buffer** | by construction | slow CPU access to the buffer | v1 default; fine when the CPU fills once and reads once |
| **(ii) ACP port** | hardware, via the SCU | L2 bandwidth contention | small transfers, e.g. context save/restore |
| **(iii) kernel `BUF_SYNC` ioctl** | explicit | needs the driver | Stage 6; best for bulk data |

Predicted split, to be tested by experiment **F-6**: ACP for context (small,
latency-sensitive), HP + explicit sync for job data (bulk, bandwidth-sensitive).

## 2. Buffer lifetime

Buffers are **refcounted against live commands**. `zs_submit()` pins both input
and output; `queue_retire()` unpins. `zs_buffer_free()` returns `ZS_ERR_BUSY`
while any reference remains.

This implements the charter §7.1 invariant *"cancellation cannot free buffers
still used by hardware"*. It matters more here than on a typical platform because
**Zynq-7000 has no IOMMU on the PS–PL path**: a stale DMA address is not caught
by hardware, so it must be prevented in software.

## 3. Ordering

| Requirement | Mechanism |
| --- | --- |
| Descriptor fields visible before START | `wmb()` in the driver between register writes and the control write |
| Completion visible before IRQ observed | PL asserts IRQ after the last write commits |
| MMIO ordering | `readl`/`writel` (which imply the necessary barriers on ARM) |
| Host queue indices | mutex-protected today; a lock-free SQ/CQ ring is the Stage-6 option |

## 4. Alignment and false sharing

- DMA buffers: page-aligned by `dma_alloc_coherent`.
- Cache line on Cortex-A9 is **32 bytes**; per-queue statistics that are updated
  by the worker and read by the scheduler should be padded to avoid false
  sharing. *Not yet done* — it is a measurable optimisation, deferred until
  F-8 shows whether it matters.

## 5. Context storage

Context is **72 bytes** measured. Options, in the order they should be preferred:

| Location | Latency | Capacity | Verdict |
| --- | --- | --- | --- |
| AXI4-Lite registers | lowest | tens of bytes | **chosen** — our context fits |
| Dedicated BRAM | low | up to 630 KB total | for larger contexts |
| Shared DDR via HP | higher | large | for a pipeline-class accelerator |
| Configuration readback | **62.2 µs/frame** | whole region | extension only |

The context is small enough for the register path, which is why save/restore is
sub-microsecond rather than tens of microseconds. See
`docs/preemption/CONTEXT_FORMAT.md`.
