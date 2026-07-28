# Driver ABI

**Status:** `implemented`, **never loaded on hardware.** Blocked on A-2 (board)
and A-3 (cross-toolchain + target kernel headers).

Header shared verbatim by kernel and user space: `driver/zsched_abi.h`.
ABI version **1**. User space MUST call `ZSCHED_IOC_INFO` and check
`abi_version` before any other ioctl.

## 1. ioctls

| ioctl | Direction | Purpose |
| --- | --- | --- |
| `ZSCHED_IOC_INFO` | R | ABI version, hardware id, max preemption level, context size |
| `ZSCHED_IOC_BUF_ALLOC` | WR | coherent DMA buffer; returns handle + physical address |
| `ZSCHED_IOC_BUF_FREE` | — | release |
| `ZSCHED_IOC_BUF_SYNC` | W | **cache maintenance** — the privileged operation user space cannot do |
| `ZSCHED_IOC_SUBMIT` | W | write descriptor registers and start |
| `ZSCHED_IOC_WAIT` | WR | block on completion; returns an ISR-taken timestamp |
| `ZSCHED_IOC_PREEMPT` | WR | pause / resume / abort / reset; returns measured safe-point cycles |
| `ZSCHED_IOC_CTX_READ` | WR | export context — **refused unless quiesced** |
| `ZSCHED_IOC_CTX_WRITE` | W | import context |

`mmap()` maps a buffer, using the buffer handle as `pgoff`. `poll()` reports
`EPOLLIN` when the accelerator has completed work.

## 2. PL register map

| Offset | Name | Access |
| --- | --- | --- |
| `0x00` | `ID` | RO — magic + version |
| `0x04` | `CTRL` | WO — START/PAUSE/ABORT/RESUME/RESET |
| `0x08` | `STATUS` | RO — BUSY/QUIESCED/QFAIL/DONE |
| `0x0C` | `IRQ_STATUS` | W1C |
| `0x10` | `IRQ_ENABLE` | RW |
| `0x14` | `OPCODE` | RW |
| `0x18` | `TOTAL` | RW — element count |
| `0x1C` | `SRC_ADDR` | RW — physical |
| `0x20` | `DST_ADDR` | RW — physical |
| `0x40..0x7C` | `CTX[0..15]` | RW — context window |
| `0x80` | `CYCLES` | RO — free-running counter |
| `0x84` | `SAFEPT` | RO — measured pause→quiesced cycles |

## 3. Design rules the driver enforces

1. **Context transfer is refused unless `QUIESCED`.** Reading a moving context
   would violate INV-CTX-STABLE and restore to a wrong answer, so the driver
   returns `-EBUSY` rather than sampling it.
2. **Completion is timestamped inside the ISR**, not after a userspace thread is
   scheduled — otherwise scheduler latency is folded into every measurement.
3. **Descriptor writes are ordered before START** with `wmb()`.
4. **Quotas are enforced in the kernel.** Zynq-7000 has no IOMMU, so this is the
   only place per-client limits can be made unbypassable.

## 4. Why a driver at all

A user-space UIO runtime works and needs no kernel code (audit §5). The driver
buys exactly three things: privileged **cache maintenance**, **ISR-accurate
timestamps**, and **unbypassable quotas**. It is therefore a Stage-6 performance
and isolation decision, not a feasibility gate — which is why the project could
proceed without it while the board is unreachable.

## 5. Untested — explicitly

This code has never run. It has not been compiled against a real kernel tree,
because no armv7 cross-toolchain or target kernel headers are established (A-3),
and the target kernel version is unknown until the board is reachable (A-2).
Expect it to need work. It is published for review of the *architecture and ABI*,
which the user-space backend will target regardless.
