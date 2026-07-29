# System Architecture

**Status:** host runtime and simulation backend `implemented`; RTL `simulated`
and `routed` out of context. A standalone driver and ABI exist, but no runtime
backend uses them and the driver has never been loaded on hardware.

## 1. Overview

```
 application threads
        │ public C API
        ▼
 libzsched
   queue rings ─ worker thread ─ policy registry
                    │
                 poller thread ─ events/completions
                    │ zs_backend_ops_t
                    ▼
              simulation backend
       sim_vector | sim_scan | sim_pipeline
```

This is the implemented execution path. The RTL pair is exercised by a separate
Icarus equivalence testbench and a separate Vivado OOC flow; it is not connected
to `libzsched`. The kernel driver is likewise a standalone artifact rather than
a registered backend.

## 2. Layer responsibilities

| Layer | Owns | Deliberately does **not** own |
| --- | --- | --- |
| `libzsched` | public API, command buffer, progressive launching, buffer pinning | scheduling policy, hardware specifics |
| scheduler | *which queue runs*, policy, hints | *which command runs* |
| backend | transport, descriptor format, preemption mechanism | command state, outstanding-work memory |
| RTL pair (separate today) | safe points and explicit scan-accelerator context | descriptor fetch, AXI control, DMA, policy |

The division follows XSched's: the scheduler sees **events and queue status**,
never individual commands. On a 650 MHz Cortex-A9 that separation matters far
more than it does on the x86 hosts XSched was measured on — per-command IPC would
dominate.

## 3. Why the framework owns outstanding work

`reactivate()` and `restart()` receive the in-flight `zs_cmd_log_t`. The backend
never has to remember what was outstanding, which keeps backends small (XSched
reports Lv1 adapters at 214–841 LoC for exactly this reason) and makes
flushing-style Lv2 implementable without hardware queue state.

## 4. Degradation, by design

Preemption levels are additive, so:

- an Lv1-only backend still works, just with `threshold × T` preemption latency;
- a failed `quiesce()` degrades to waiting, and the command still completes;
- a failed `checkpoint()` leaves the command in flight to finish normally;
- a rejected `restore()` **fails the command loudly** rather than continuing with
  state the accelerator did not accept.

Each of these paths is exercised by `tests/fault_injection/`.

## 5. What is not built

| Component | Status |
| --- | --- |
| PL descriptor fetcher (the real hwQueue) | **designed** — without it Lv2 is degenerate (audit §4, Q3) |
| AXI4-Lite CSR block | designed; register map fixed in `driver/zsched_abi.h` |
| Multi-process daemon + shared-memory IPC | designed; today the scheduler is a thread, so "multi-client" means multi-threaded |
| PL event log / cycle counter | designed; needed before any preemption metric can be board-measured |
| MMIO/UIO backend | designed |

`CMakeLists.txt` exposes `ZS_WITH_MMIO`, but enabling it currently appends the
missing file `backends/mmio.c`. The option is a placeholder, not partial MMIO
support.
