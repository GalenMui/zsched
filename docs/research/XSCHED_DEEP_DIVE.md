# XSched Deep Dive

**Status:** `researched` — based on primary sources read directly, not on the abstract or README.

**Primary sources consulted**

| Source | What was read |
| --- | --- |
| Shen et al., *XSched: Preemptive Scheduling for Diverse XPUs*, **OSDI '25**, pp. 671–692 | Full 12-page PDF (`osdi25-shen-weihang.pdf`), read in full |
| `github.com/XpuOS/xsched` @ `main` | Cloned and inspected: `include/`, `preempt/`, `sched/`, `platforms/` |
| `platforms/README.md` | The authoritative XAL/XShim porting contract (HTML support matrix) |
| `preempt/include/xsched/preempt/hal/hw_queue.h` | The actual C++ HAL that a new backend must implement |
| `include/xsched/types.h`, `include/xsched/hint.h` | Preemption-level and queue-state enums, hint API |

Artifact badges on the paper: **Available, Functional, Reproduced**.

---

## 1. What XSched actually is

XSched is a **host-managed, software preemptive scheduling framework** for accelerators
("XPUs" — GPUs, NPUs, ASICs, FPGAs). Its thesis is that accelerator hardware schedulers are
non-preemptive (FCFS) or crudely round-robin, which causes priority inversion and unpredictable
tail latency under multi-tenancy; and that prior host-managed fixes (TimeGraph, EffiSha, FLEP,
REEF) are each welded to one vendor's stack. XSched's contribution is a **portable abstraction
plus a capability tiering** that lets one scheduler drive very different hardware.

Two ideas carry the whole design:

1. **XQueue** — a *preemptible command queue*, the accelerator analogue of a CPU thread.
2. **The multi-level hardware model** — three tiers of preemption capability, so a wimpy device
   can be supported with a tiny adapter while a capable device gets low preemption latency.

Reported headline results: fixed-priority policy cuts P99 latency of high-priority tasks by up to
**2.10×**; bandwidth-partition policy enforces a throughput split at **1.5 % average overhead**;
cooperative NPU+GPU scheduling cuts foreground NPU P99 by up to **2.63×**.

---

## 2. XQueue semantics (exact)

Table 1 of the paper defines exactly four interfaces:

| Interface | Semantics |
| --- | --- |
| `submit(xq, cmd)` | Submit a command to the XQueue. **Asynchronous.** The command enters a host-side pending buffer; it is *not* yet on the hardware. |
| `wait(xq, cmd)` | Block until `cmd` completes. |
| `suspend(xq)` | Pause execution of this XQueue, yielding the XPU to other XQueues. |
| `resume(xq)` | Continue execution. |

The critical distinction the paper draws is **XQueue vs hwQueue**:

- A **hwQueue** is the native device queue (`CUstream`, `cl_command_queue`, `ze_command_queue`,
  `aclrtStream`, `VPIStream`). It is **non-preemptible**: once a command is *launched* into it, it
  has "escaped host control".
- An **XQueue** interposes a host-side buffer in front of the hwQueue. Because the host decides
  *when* to move commands from the XQueue into the hwQueue, the host regains scheduling control.

`submit` ≠ `launch`. This is the single most important semantic point in the paper.
`submit` puts a command in the host-side pending buffer; `launch` is the internal act of pushing it
into the hwQueue, after which it is no longer host-controllable at Lv1.

### 2.1 Command states

The paper's Fig. 3 defines three states, and each preemption level targets one of them:

| State | Meaning | Preemptible at |
| --- | --- | --- |
| **pending** | submitted to XQueue, not yet launched to hwQueue | Lv1 |
| **in-flight** | launched to hwQueue, not yet executed | Lv2 |
| **running** | currently executing on the XPU | Lv3 |

`include/xsched/types.h` exposes a coarser *queue*-level state actually used by the daemon:
`kQueueStateUnknown/Idle/Ready`. The rich per-command state machine lives inside `XPreempt`'s
command buffer and in-flight log, not in the public ABI.

---

## 3. The multi-level hardware model

This is the part this project must adapt most carefully. Table 2 of the paper, corroborated by
`hw_queue.h`, defines the porting contract:

| Level | Enum (`types.h`) | Required interfaces | Capability required of the hardware |
| --- | --- | --- | --- |
| **Lv1** | `kPreemptLevelBlock = 1` | `launch(hwq, cmd)`, `sync(hwq, cmd)` | None beyond a normal async queue. Every XPU has this. |
| **Lv2** | `kPreemptLevelDeactivate = 2` | `deactivate(hwq)`, `reactivate(hwq)` | Ability to stop the queue from *selecting* further commands. |
| **Lv3** | `kPreemptLevelInterrupt = 3` | `interrupt(hwq)`, `restore(hwq)` | Ability to stop the *currently running* command and later continue it. |

The levels are hierarchical: Lv3 requires a working Lv2, which requires a working Lv1. **Only Lv1
is mandatory** for a usable adapter (`platforms/README.md`: *"Only Level-1 is required for a usable
platform adapter."*).

### 3.1 Preemption latency per level — the reason levels matter

Let `T` be one command's execution time and `N` the in-flight threshold.

- **Lv1**: the host can only stop *launching*. It must passively wait for everything already
  launched. Preemption latency ≈ **N·T**. Measured: ≈ **8T** with threshold 8.
- **Lv2**: only the currently-running command must finish. Latency ≈ **1T**.
- **Lv3**: the running command is interrupted. Latency becomes **independent of T** — measured
  **32 µs** on a GV100.

Fig. 11(b) shows the Lv1/Lv2 curves rising linearly with command duration while Lv3 stays flat.
**This is the central quantitative argument for pursuing Lv3 on our accelerator**: for a long-running
FPGA kernel (a tiled GEMM tile, an LDPC codeword sweep), `T` is large, so Lv1 and Lv2 preemption
latency is unacceptable and only Lv3 bounds it.

### 3.2 How the levels are realised on real hardware

- **Lv2, stalling-based**: instruct an on-chip microcontroller (NVIDIA Falcon, AMD Command
  Processor, Intel GuC, Ascend Taishan) to stop dequeuing. Requires vendor firmware cooperation.
  XSched did this on Intel NPUs by modifying the driver.
- **Lv2, flushing-based**: no microcontroller needed. XSched injects a *guardian* code snippet at
  the head of every GPU kernel via **binary instrumentation**; the snippet reads a per-hwQueue
  "deactivated" flag from device global memory and, if set, records its command ID and exits
  immediately. `reactivate` clears the flag and relaunches the aborted commands. This is a
  **cooperative safe-point at kernel entry, implemented by rewriting the binary**.
- **Lv3, TSG-based**: set the timeslice of the target timeslice group to zero (inter-process only).
- **Lv3, queue-based**: an undocumented `ioctl` that triggers a fine-grained GPU interrupt,
  stalling running kernels and invoking the trap handler.

### 3.3 The limitation that defines this project's opportunity

Directly quoted from §6.3 of the paper:

> "Unfortunately, NVIDIA GPUs do not expose support for resuming an aborted kernel from its
> interruption point. Inspired by prior work, XSched only preempts **idempotent** kernels and
> **restarts them from the beginning**."

So **XSched's own Lv3 is restart-based, not context-save/restore**, and it is restricted to kernels
that a human has manually certified idempotent. XSched achieves a *bounded preemption latency* but
pays for it by **discarding work**, and it cannot do so at all for stateful kernels.

Charter §12.4 forbids us from calling restart "context restoration". By the same standard, XSched's
Lv3 is a restart mechanism. **An FPGA accelerator whose RTL we author can do strictly better**: we
control the datapath, so we can expose real architectural state and implement `interrupt`/`restore`
as genuine save-and-resume with no lost work and no idempotence requirement. That is the core
research opening (see `OPEN_RESEARCH_QUESTIONS.md`).

---

## 4. Architecture and process model

Four components (Fig. 4). XShim, XPreempt and XAL are **dynamically linked libraries preloaded into
the application process**; XScheduler is a **separate daemon process**.

```
  Application process                          XScheduler daemon
  ┌──────────────────────────────┐             ┌──────────────┐
  │ app  ──(1) intercept──▶ XShim│             │    Policy    │
  │            │                 │  (3) events │      ▲       │
  │            ▼                 │────────────▶│      │       │
  │   XQueue [cmd cmd cmd] ─────▶│             │ XQueue Status│
  │            │        Agent    │◀────────────│              │
  │            │(2) launch       │  (4) sched  └──────────────┘
  │            ▼                 │      ops           ▲
  │   XAL ──▶ hwQueue ──▶ driver │                    │ (6) hints
  └──────────────────────────────┘                  XCLI
```

- **XShim** — transparency. Exports the platform's symbols and intercepts driver API calls
  (`intercept.cpp` / `shim.cpp`), redirecting async work onto XQueues. Optional: an application can
  link XQueue interfaces directly instead. Reusable across all XPUs sharing a driver API.
- **XPreempt** — implements XQueue (`submit`/`wait`/`suspend`/`resume`). Contains a per-XQueue
  **worker thread**, a **pending command buffer**, an **in-flight command log**, and an **agent**
  that watches XQueue state and reports events to the daemon over shared-memory IPC.
- **XAL** — the hardware adapter layer implementing the Table-2 interfaces against the vendor driver.
- **XScheduler** — event-driven daemon holding global XQueue status (ready/idle, device ID, PID),
  invoking the policy on state change, and pushing `suspend`/`resume` decisions back to agents.

**Distributed design note:** the paper explicitly separates control and data planes — commands never
transit the daemon, only *events* and *decisions* do. This "minimizes command submission overhead
and isolates errors within the application process". Cross-VM / cross-network scheduling is possible by
replacing shared-memory IPC with message passing. This is a design pattern this project should copy.

### 4.1 Progressive command launching — the key performance mechanism

The naive way to keep commands under host control is to synchronize after every launch. Fig. 5(a)
measures this **strawman**: 8.2 % – 151.3 % overhead, and it *worsens* on faster hardware (3.04×
worse going GTX 1060 → RTX 3080) because synchronous execution destroys pipelining.

XSched's fix (Fig. 6): the worker thread launches **progressively**, maintaining at most `THRESHOLD`
in-flight commands. When the count exceeds the threshold it syncs on **half** of the in-flight
commands. Suspension then waits only for those few in-flight commands, not for the hundreds of
submitted ones.

```
worker_thread(xq):
  while TRUE:
    if get_inflight_cnt(xq) >= THRESHOLD:
      mid = get_inflight_middle(xq); sync(xq.hwq, mid); pop_completed_cmds(xq)
    cmd = pop_pending_cmd(xq)
    while xq.mode == SUSPENDED: pause()      # <-- suspension point
    launch(xq.hwq, cmd); push_inflight_cmd(cmd)
```

`THRESHOLD` is the **explicit knob trading preemption latency against throughput** — Fig. 11(c)
shows Lv1 runtime overhead falling steeply from threshold 1 → 4 then flattening. Tuned per device,
range 2–16. This directly motivates our own preemption-granularity study (charter §8.4).

### 4.2 suspend/resume dispatch by level

From Fig. 6, `suspend`/`resume` compose the levels rather than switching on them:

```
suspend(xq): xq.mode = SUSPENDED
             if LEVEL >= 2: deactivate(xq.hwq)
             if LEVEL == 3: interrupt(xq.hwq)
resume(xq):  xq.mode = RUNNING
             if LEVEL >= 2: reactivate(xq.hwq)
             if LEVEL == 3: restore(xq.hwq)
```

So a higher level is *additive*: the worker-thread block is always in effect, and Lv2/Lv3 mechanisms
accelerate it. A backend that implements Lv3 badly still degrades to correct-but-slow behaviour.
**This is a robustness property worth preserving in our design.**

---

## 5. The porting contract (what a new backend must supply)

From `hw_queue.h` — the real interface, abridged:

```cpp
class HwQueue {
  // Level-1 (mandatory)
  virtual void Launch(std::shared_ptr<HwCommand> hw_cmd) = 0;   // must NOT block
  virtual void Synchronize() = 0;                                // wait for ALL launched cmds
  // Level-2
  virtual void Deactivate() {}
  virtual void Reactivate(const CommandLog &log) {}              // log = in-flight, incomplete
  // Level-3
  virtual void Interrupt() {}
  virtual void Restore(const CommandLog &log) {}
  // Capability reporting
  virtual XDevice GetDevice() = 0;
  virtual HwQueueHandle GetHandle() = 0;
  virtual bool SupportDynamicLevel() = 0;
  virtual XPreemptLevel GetMaxSupportedLevel() = 0;
  // Hooks
  virtual void OnPreemptLevelChange(XPreemptLevel level) {}
  virtual void OnXQueueCreate() {}
  virtual void OnHwCommandSubmit(std::shared_ptr<HwCommand> hw_cmd) {}  // e.g. instrumentation
};
```

And `HwCommand`: `Enqueue()`, `Synchronize()`, `Synchronizable()`, `EnableSynchronization()`.

Design details worth stealing verbatim:

1. **`Launch` must not block** — it runs under the launch-worker lock. Our backend's `launch` must
   be a non-blocking MMIO write or descriptor push, never a completion wait.
2. **`Reactivate`/`Restore` receive the in-flight command log.** The framework, not the backend,
   remembers what was outstanding. A flushing backend can therefore relaunch from the log. This is
   the mechanism that makes flushing-based Lv2 possible without hardware queue state.
3. **`GetMaxSupportedLevel()` + `SupportDynamicLevel()`** — capability is *reported at runtime*, and
   the level can change dynamically. Our capability model should do the same, per accelerator
   instance, since different accelerators in our shell will have different checkpointability.
4. **`OnHwCommandSubmit`** is the instrumentation hook (used for CUDA binary rewriting). Our
   analogue is where a command gets its safe-point/chunking parameters attached.

**Effort data (Table 3):** Lv1 adapters are 214–841 LoC of C++; XShim 84–343 LoC. Lv2 on NVIDIA
costs +513 LoC (shared DBI), Lv3 90–308 LoC. So a *level* is a few hundred lines once the
abstraction exists — the cost is in the hardware mechanism, not the software.

---

## 6. Policy interface

Policies implement two callbacks (§5.3):

- `schedule(xq_status)` — called when XQueue status changes (a queue becomes *ready* on new
  commands, or *idle* when all complete), or on a timer.
- `recv_hint(hint)` — called when an application or XCLI supplies a hint.

Available to a policy: `get_ready_xqueues`, `get_running_xqueue`, `get_next_ready_xqueue`,
`get_priority`, `get_ratio`, `suspend`, `resume`, `add_timer`. Fig. 2 shows fixed-priority and
bandwidth-partition each implemented in a dozen lines; the paper reports **104 and 200 LoC**
respectively for the full implementations.

Policies shipped in the repo (`sched/src/policy/`): `hpf` (highest priority first), `chpf`, `hhpf`,
`kedf` (k-earliest-deadline-first), `lax` (laxity), `mlfq`, `cfs`, `awf` (active window first),
`up`, `pup`. This is a richer set than the paper describes and is a good target list for our own
policy suite.

Hint API (`include/xsched/hint.h`) — note these are the *actual* hints, a useful reality check
against the charter's speculative list:

```c
XHintSetScheduler(scheduler, policy);
XHintPriority(xq, prio);         XHintUtilization(xq, util);
XHintTimeslice(ts_us);           XHintLaxity(xq, lax_us, lax_prio, crit_prio);
XHintDeadline(xq, ddl_us);       XHintKDeadline(k);
```

---

## 7. FPGA support in XSched — the precise state of the art

This determines whether this project is redundant. It is not.

**From Table 3 of the paper** (`●` = supportable but *not yet implemented*; `○` = *cannot* be
supported on current hardware):

| Platform | XPU | XShim LoC | Lv1 LoC | Lv2 | Lv3 |
| --- | --- | --- | --- | --- | --- |
| OpenCL | **Xilinx FPGAs**, GPUs and CPUs | 204 | 350 | **●** | **○** |

Corroborated by the repository: `platforms/` contains `ascend, corex, cuda, cudla, example, hip,
levelzero, opencl, vpi` — **there is no Xilinx/XRT/Zynq platform directory.** FPGA support exists
solely as a side effect of the generic OpenCL adapter.

Established facts:

1. **XSched's FPGA support is Lv1 only.** The single FPGA evaluated is a **Xilinx VU9P** (a
   datacenter Alveo-class device) running **vector addition** — Fig. 9 labels it `VU9P/Lv1`.
2. **Lv2 for FPGA is marked `●` — supportable but not implemented.** Nobody has done it.
3. **Lv3 for FPGA is marked `○` — "cannot be supported based on current hardware capabilities."**
   This judgement is made about the *OpenCL/XRT software stack*, where the FPGA kernel is an opaque
   compiled object. It is **not** a statement about FPGAs in general, and it is exactly the
   assumption this project can overturn by authoring the RTL.
4. **The path is via OpenCL/XRT.** This does **not** transfer to a PYNQ-Z2: XRT/OpenCL targets
   Alveo and Versal/MPSoC-class edge devices, not Zynq-7000 PYNQ overlays driven by raw AXI4-Lite.
   There is no `cl_command_queue` on our platform to intercept.

**Conclusion.** Adapting XSched to a Zynq-7000 AXI accelerator is not a port — there is no
applicable backend, no applicable shim, and no hwQueue abstraction on the device. The hwQueue and
its Lv2/Lv3 mechanisms must be **designed and built in RTL**. This is the substance of the project.

---

## 8. What we reuse, adapt, and reject

| XSched concept | Decision | Reasoning |
| --- | --- | --- |
| XQueue (`submit`/`wait`/`suspend`/`resume`) | **Reuse** — semantics preserved | Correct, minimal, proven. Our `zs_queue_t` mirrors it. |
| submit ≠ launch; host-side pending buffer | **Reuse** | The core insight that makes host control possible. |
| Three-level hardware model | **Adapt and extend** | Levels 1–3 map cleanly. But an FPGA can support *true* Lv3 (save/restore) whereas XSched's Lv3 is restart-only. We split Lv3 into **Lv3a = restart-based** (XSched-equivalent) and **Lv3b = context save/restore** (our contribution). See `PREEMPTION_MODEL.md`. |
| Progressive command launching + `THRESHOLD` | **Reuse** | Directly addresses the strawman overhead; the threshold is our granularity knob. |
| Backend receives in-flight `CommandLog` on reactivate/restore | **Reuse** | Elegant: framework owns outstanding-work memory, backend stays simple. |
| Runtime capability reporting (`GetMaxSupportedLevel`, `SupportDynamicLevel`) | **Reuse** | Essential — our accelerators will genuinely differ in checkpointability. |
| Separated control/data plane; daemon sees events not commands | **Reuse** | Keeps per-command overhead off the IPC path. Critical on a 650 MHz Cortex-A9. |
| Policy = `schedule(status)` + `recv_hint()` | **Reuse** | Small, sufficient, testable without hardware. |
| XShim binary interception of vendor APIs | **Reject for v1** | Nothing to intercept: there is no vendor async API on a bare AXI overlay. Applications link our API directly. Revisit only if we later wrap PYNQ's Python `DefaultIP`. |
| C++ implementation | **Reject** | Charter §4.1 mandates C11. The abstraction is expressible with opaque handles + vtable structs; no C++ feature is load-bearing. |
| Guardian-snippet binary instrumentation | **Adapt in spirit** | Our analogue is **RTL-level safe-point instrumentation** — a generated checkpoint FSM rather than rewritten instructions. Same idea (cooperative abort at a declared safe point), different substrate. |

---

## 9. Open questions XSched leaves unanswered for us

1. XSched assumes a hwQueue **exists**. On a bare AXI accelerator it does not. Should the hwQueue
   be a host-side descriptor ring in DDR, or a real hardware queue in PL? (→ `ARCHITECTURE_DECISION.md`)
2. XSched's Lv3 discards work. **Can an FPGA Lv3 preserve it, and at what area/latency cost?**
   (→ `OPEN_RESEARCH_QUESTIONS.md` Q1)
3. XSched never measures **context size** — for a GPU it is unknowable, for our RTL it is a design
   parameter we choose. The preemption-latency-vs-context-size tradeoff is unstudied.
4. XSched runs its daemon on a fat x86 host. On a **650 MHz dual-core Cortex-A9** the scheduler's
   own CPU cost is a first-order concern, not a 1.5 % footnote.
5. XSched's threshold is tuned per *device*. With heterogeneous accelerators behind one scheduler,
   should it be per *accelerator*, per *queue*, or adaptive?

---

## 10. Citation

```bibtex
@inproceedings{shen2025xsched,
  title     = {{XSched}: Preemptive Scheduling for Diverse {XPU}s},
  author    = {Shen, Weihang and Han, Mingcong and Liu, Jialong and Chen, Rong and Chen, Haibo},
  booktitle = {19th USENIX Symposium on Operating Systems Design and Implementation (OSDI '25)},
  pages     = {671--692}, year = {2025}, address = {Boston, MA, USA},
  publisher = {USENIX Association}, isbn = {978-1-939133-47-2},
  url       = {https://www.usenix.org/conference/osdi25/presentation/shen-weihang}
}
```
