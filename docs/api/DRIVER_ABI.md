# Driver and PL ABI v3

**Status:** the ABI header, character driver, driver-ring runtime backend,
injected mock transport, PL queue manager, and device-tree source are
`implemented`; native software tests, RTL simulation, and formal checks pass.
The module is **not target-compiled or loaded**, and no PYNQ transaction has run
because the board is unreachable. No item here is `board-tested`.

The shared source of truth is `driver/zsched_abi.h`. It uses Linux fixed-width
types and contains no native pointers, so every structure has identical layout
on armv7 and 64-bit hosts. User space calls `ZSCHED_IOC_INFO` first and rejects
anything other than ABI version **3**, hardware ID `0x5a530301`, and restore
capability. ABI v3 is intentionally incompatible with the historical v2 one-shot
register contract; its semantics (queues, rings, monotonic pointers) are
materially different, so the version number and hardware ID were both bumped
rather than silently reused.

## 1. Descriptor and completion (64 bytes each)

Both are one cache line, naturally aligned, versioned, and explicitly padded.

`struct zsched_hw_descriptor` (SQ entry, written by driver, read by PL):

| Field | Type | Notes |
| --- | --- | --- |
| `version` | u32 | `ZSCHED_DESCRIPTOR_VERSION` (1); PL faults otherwise |
| `opcode` | u16 | 2 = sum, 3 = CRC32 |
| `flags` | u16 | bit0 preemptible, bit1 cancelled (driver may set pre-fetch) |
| `cmd_id` | u64 | software-chosen command identifier |
| `src_addr` | u64 | DMA address of payload source (driver-translated) |
| `dst_addr` | u64 | DMA address of result |
| `work_count` | u32 | element count; 1..`0x001fffff` (DataMover 23-bit BTT, four bytes/element) |
| `src_bytes` / `dst_bytes` | u32 | validated against buffer sizes |
| `params[4]` | u32 | accelerator-specific parameters |
| `reserved` | u32 | zero; forward compatibility |

`struct zsched_hw_completion` (CQ entry, written by PL, read by driver):

| Field | Type | Notes |
| --- | --- | --- |
| `version` | u32 | `ZSCHED_COMPLETION_VERSION` (1) |
| `queue_id` | u16 | producing queue |
| `status` | u16 | 0 success, 1 error, 2 cancelled |
| `cmd_id` | u64 | echoes the descriptor |
| `result_metadata` | u64 | sum / CRC result |
| `exec_cycles` | u64 | hardware cycle count |
| `work_done` | u64 | elements processed |
| `safe_point_cycles` | u32 | cycles spent reaching the last safe point |
| `preemptions` / `restores` | u32 | per-command counts |
| `error_code` | u32 | `enum zsched_hw_error` |
| `sequence` | u32 | full expected monotonic sequence (stale-entry guard) |
| `reserved` | u32 | zero |

**Ownership / ordering.** The SQ is a single-producer (driver) /
single-consumer (PL) ring; the CQ is the reverse. Producers write the entry,
issue a `dma_wmb()`, then publish the new producer pointer via an AXI-Lite CSR
write (the doorbell). Consumers read the pointer, issue a `dma_rmb()`, then read
the entry. Slot index is `pointer & (entries − 1)`; `entries` is a power of two
(`1 << ring_order`, order 2–8). Occupancy is `producer − consumer` in 32-bit
monotonic arithmetic, so wrap needs no separate full/empty flag. Every CQ entry
additionally carries its full `sequence`, and the driver rejects a completion
whose `sequence != cq_cons` — a torn or stale slot cannot be mistaken for fresh.

## 2. AXI4-Lite register map (4 KiB aperture)

Global CSRs live below `0x100`; each queue *q* has a 0x40-byte window at
`0x100 + q*0x40`.

| Offset | Name | Access |
| --- | --- | --- |
| `0x000` | `ID` = `0x5a530301` | RO |
| `0x004` | `ABI` = 3 | RO |
| `0x008` | `CAPS` (descriptor bytes, queue count) | RO |
| `0x00c` | `IRQ_STATUS` | W1C |
| `0x010` | `IRQ_ENABLE` | RW |
| `0x014/0x018` | `CYCLES` lo/hi | RO |
| `0x020…0x048` | event counters (submitted, completed, stalls, preempts, restores, quiesce-fails) lo/hi | RO |

Per-queue window (`+off`):

| +off | Name | Access |
| --- | --- | --- |
| `0x00/0x04` | `SQ_BASE` lo/hi | RW |
| `0x08` | `SQ_ORDER` | RW |
| `0x0c` | `SQ_PROD` (doorbell) | RW |
| `0x10` | `SQ_CONS` | RO |
| `0x14/0x18` | `CQ_BASE` lo/hi | RW |
| `0x1c` | `CQ_ORDER` | RW |
| `0x20` | `CQ_PROD` | RO |
| `0x24` | `CQ_CONS` | RW |
| `0x28` | `CONTROL` (enable/preempt/resume/reset/abort) | RW |
| `0x2c` | `STATE` (enabled/running/quiesced/ctx-valid/fault) | RO |
| `0x30/0x34` | `CURRENT_ID` lo/hi | RO |
| `0x38` | `FAULT` (`enum zsched_hw_error`) | RO |
| `0x3c` | `OCC_HWM` (occupancy high-water mark) | RO |

IRQ causes (`ZS_IRQ_*`, W1C in `IRQ_STATUS`): completion, preempted, restored,
queue error, accel fault.

## 3. ioctl surface

| ioctl | Struct | Purpose |
| --- | --- | --- |
| `ZSCHED_IOC_INFO` | `zsched_info` | discovery: ABI, hw id, queue count, ring/desc sizes, clock |
| `ZSCHED_IOC_BUF_ALLOC` | `zsched_buf_req` | driver-owned coherent buffer; returns opaque handle (never a physical address) |
| `ZSCHED_IOC_BUF_FREE` | `zsched_buf_free_req` | free; refuses while pinned or mapped |
| `ZSCHED_IOC_BUF_SYNC` | `zsched_sync_req` | to/from-device barrier |
| `ZSCHED_IOC_QUEUE_CREATE` | `zsched_queue_create` | allocate SQ+CQ rings, program bases |
| `ZSCHED_IOC_QUEUE_DESTROY` | `zsched_queue_destroy` | free; refuses while draining/running |
| `ZSCHED_IOC_QUEUE_CONTROL` | `zsched_queue_control` | enable/disable/preempt/resume/abort/reset |
| `ZSCHED_IOC_SUBMIT` | `zsched_submit` | validate, write descriptor, ring doorbell |
| `ZSCHED_IOC_WAIT` | `zsched_wait_req` | block on IRQ, drain one completion |
| `ZSCHED_IOC_QUEUE_STATE` | `zsched_queue_state` | pointers, state, context tags |
| `ZSCHED_IOC_COUNTERS` | `zsched_counters` | global event/cycle counters |

The device is exclusive-open. `mmap` exposes a coherent buffer by handle
(`vm_pgoff` selects the handle); userspace never sees or supplies physical
addresses. `poll`/`EPOLLIN` reports any queue whose CQ producer has advanced.

## 4. Validation and safety rules

- The driver validates opaque handles → DMA addresses; it never trusts a
  userspace physical address, and `BUF_ALLOC` returns `phys = 0`.
- `SUBMIT` rejects bad queue/handle, zero or oversized `work_count`, unknown
  opcode, and result buffers too small for the opcode; it pins src/dst refs and
  drops them when the matching completion is drained.
- The payload channel is MM2S-only. On a successful completion the driver copies
  `result_metadata` into the coherent destination buffer (8 bytes for sum,
  4 bytes for CRC) before releasing its pin and waking userspace. Larger input
  buffers require multiple descriptors because one DataMover command has a
  23-bit byte-to-transfer field.
- `QUEUE_RESUME` and `QUEUE_ABORT` compare the hardware `CURRENT_ID` and
  `CTX_VALID` against the caller's `cmd_id`; a stale context returns `-ESTALE`
  and can never be restored to a different command.
- `WAIT` rechecks completion `version`, `queue_id`, and `sequence`; a mismatch
  returns `-EPROTO` and records the fault.

## 5. Compatibility

ABI v3 breaks v2 deliberately. Consumers must check `abi_version == 3`,
`struct_bytes`, and `hw_id` and refuse mismatches. All structures are
fixed-width and explicitly padded; `_Static_assert`s in the backend pin the
64-byte descriptor/completion/submit/wait/state layouts so drift fails the
build. Reserved fields are zero and must stay zero until a future minor bump
assigns them.
