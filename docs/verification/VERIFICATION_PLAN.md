# Verification plan and current evidence

**Status (2026-08-26):** the retained-log sweep covers every implemented
board-independent gate. The ABI-v3 queue manager now routes OOC at 100 MHz after
architectural pipelining. The integrated PS7/HP0/HP1/DataMover design is signed
off separately by `make overlay`; none of this evidence is board execution.
Unsuppressed logs are in `build/evidence/`. Target kernel compilation and HIL
remain pending and are never inferred from simulation or implementation.

## 1. Invariants

| ID | Invariant | Evidence |
| --- | --- | --- |
| V-1 | Context belongs to one command/accelerator/opcode/length and is intact. | 80-byte envelope validation; corrupted-accumulator test rejects before driver restore. |
| V-2 | Terminal command states are absorbing. | Exhaustive state-pair unit test. |
| V-3 | Every accepted command terminates. | timeout and active-cancel poller sweep; fault/concurrency accounting. |
| V-4 | Duplicate/stale completions do not retire another command. | in-flight ID match; duplicate completion fault; driver sequence reset on open. |
| V-5 | Queue terminal accounting balances submissions. | runtime, fault, and concurrency suites. |
| V-6 | Context is immutable while continuously quiesced. | legacy and AXI RTL tests; checkpoint BMC. |
| V-7 | Starvation-free policies eventually select waiting work when feasible. | aging/policy and multi-client concurrency tests. |
| V-8 | Buffers cannot be freed while runtime or driver owns them. | runtime pin tests; driver refs/maps audit. |
| V-9 | Host and physical queues remain bounded. | pool/backpressure tests and depth-1 backend test. |
| V-10 | Specific backend/driver errors reach the event caller. | launch, device fault, timeout, bad opcode, bad ABI, restore rejection. |
| V-11 | Lv3b resumes without repeated/skipped work. | sum and CRC directed RTL; mock abort erases live state before validated restore. |
| V-12 | A claimed preemption actually occurred. | preempt and restore counts are mandatory in mock/RTL/HIL tool. |

The mock is deliberately non-vacuous: checkpoint is followed by ABORT, which
erases the fake device's accumulator/index. The final answer can match only if
the saved context is written back.

## 2. Automated inventory

| Gate | Coverage | Current result |
| --- | --- | --- |
| native CTest | 8 software suites | pass |
| simulator-only build | `ZS_WITH_MMIO=OFF`, 7 software suites | pass |
| state/policy/container | lifecycle totality, 11 policies, bounded containers | pass |
| runtime/preemption | discovery, queue lifecycle, all levels, repeated/interleaved suspend | pass |
| concurrency | multi-client submit/wait/suspend/cancel/policy-swap races | pass |
| fault injection | launch/error/hang/quiesce/checkpoint/restore/duplicate/allocation/cancel faults | pass |
| MMIO mock | ABI/layout/open reset, clean vs 3× checkpoint, export/abort race recovery, depth one, timeout/error/invalid, corruption | 108 checks, pass |
| legacy RTL | sum + CRC at 14 preemption strides and idle quiesce | 15 checks, pass |
| integrated AXI RTL | protocol, clean/back-to-back, 3 directed + 5 fixed-seed randomized live restore points, CRC, run/drain reset, invalid/IRQ | 33 checks, pass |
| queue subsystem RTL | four queues, ring wrap/full, malformed descriptors, AXI stalls, tagged multi-context switch/restore, IRQ | 3,510 checks, pass |
| integrated queue/DataMover RTL | MM2S command/BTT, preempt-tail drain, queue switch, offset restore, exact result, DMA-error CQ/IRQ | 774 checks, pass |
| Verilator | controller, datapath, legacy shell, queue manager, integrated top | clean |
| formal controller | legality, quiesced issuing, safe-point and timeout progress | k-induction pass at depth 12 |
| formal checkpoint | stable context, restore observability, legal consumption | BMC pass through 10 cycles; quiesce/load/done covers reached |
| cppcheck 2.7 | runtime, policies, backends, tools, driver source | clean |
| DT/script preflight | bash syntax and `dtc -@` | pass |
| ABI-v3 queue OOC Vivado | XC7Z020 place/route at 100 MHz | pass: WNS +0.127 ns, TNS 0, WHS +0.098 ns, 5,726 LUT, 6,054 FF, 0 BRAM, 0 DSP |
| integrated PS/PL overlay | PS7 GP0 + HP0/HP1 + DataMover + IRQ, BIT/HWH/XSA, routed reports | pass: WNS +0.402 ns, TNS 0, WHS +0.020 ns, 6,167 LUT, 6,070 FF, 1.5 BRAM, 0 DSP; board validation not run |

`make check` runs the complete non-Vivado sequence and retains unsuppressed logs
in `build/evidence/`. Vivado is deliberately separate as `make synth` and
`make overlay`; their generated summaries/manifests are authoritative.
The final 2026-08-26 sweep executed 31 passing CTest cases across native,
simulator-only, ASan/UBSan, and TSan configurations, plus 4,332 passing RTL
checks (15 + 33 + 3,510 + 774), with zero failures.

## 3. Required-case map

| Required case | Board-independent evidence | Target/HIL status |
| --- | --- | --- |
| repeated device initialization | MMIO injected transport open/close balance; driver open resets stale state | HIL pending |
| submit/complete without preemption | mock clean reference + AXI clean sum/CRC | pending |
| multiple legal preemption points | legacy stride sweep; integrated directed 23/151/279 plus 5 fixed-seed randomized targets, all draining to 64-word boundaries; mock 3× | pending |
| reset idle/active | power-on idle reset plus integrated reset during active run and checkpoint drain | driver/board pending |
| invalid command / ABI | AXI error IRQ and mock ABI rejection | pending |
| timeout | hostile and MMIO stall paths | pending |
| pending/active cancellation | fault suite; backend abort | pending |
| queue exhaustion | bounded pool and physical-depth clamp | pending |
| device error | injected completion error | pending |
| back-to-back jobs | mock depth-one and AXI fresh-state test | pending |
| concurrent submit/cancel | direct 128-job submit/cancel race plus active/pending fault cases | target stress pending |
| exact resumed reference | stateful sum and CRC equivalence | `zs-hil` prepared, not run |
| cleanup on failures | sanitizer/fault accounting and balanced open/maps/refs | module/HIL pending |

## 4. Sanitizers and environment distinctions

- Project C is compiled with `-Wall -Wextra -Werror`, shadow, cast, prototype,
  VLA, redundant-declaration, and format checks.
- ASan+UBSan pass with `detect_leaks=0`. LeakSanitizer itself cannot run under
  this WSL ptrace restriction; enable it with `ZS_ENABLE_LSAN=1` on native Linux.
- Direct TSan fails on this WSL kernel with `unexpected memory mapping`.
  `setarch $(uname -m) -R` supplies a usable shadow mapping. Logs are no longer
  suppressed. A historical one-off queue backpressure assertion failure was
  followed by five direct passes and no TSan report; the final retained sweep
  is the authoritative result and any recurrence is a project failure to
  investigate, not an automatic environment waiver.
- clang-tidy is unavailable. cppcheck is the static-analysis run actually made.
- Matching PYNQ kernel headers are unavailable on the host, so kernel-module
  compilation is reported as a skip, not a pass.

## 5. Formal scope

`rtl/formal/zs_preempt_ctrl.sby` proves the controller properties by temporal
k-induction and reaches quiesce, timeout, restore, and abort covers.
`zs_checkpoint.sby` uses a bounded ten-cycle controller+CRC datapath model; it
checks continuous-quiesce stability, imported-context observability, stopped
consumption, and command mutual exclusion, and reaches live quiesce, context
load, and done covers. The bounded datapath result is not described as an
unbounded proof.

The formal clock is marked as a global formal clock; Yosys reports it as
undriven in the harness, which is expected for this SymbiYosys clock idiom.

## 6. Physical and hardware gates

Completed on this host:

1. full-shell OOC synthesis/place/route with raw utilization/timing parser —
   passed;
2. one PS/PL overlay build with setup/hold, route, HWH, and unlimited DRC review
   — passed; the script rejects error/critical-warning DRCs and records 17
   warnings plus 2 advisories from generated AMD DataMover/interconnect IP.

Still required after board access exists:

3. native PYNQ 3.0.1 host and exact-kernel module compilation;
4. ID/scratch/IRQ and one clean job;
5. `zs-hil` one live checkpoint with exact equivalence;
6. legal-point, repeated-use, error/reset/cancel target matrix;
7. controlled 100+ sample overhead benchmark.

Steps 1–2 establish **physically implemented but not hardware validated**.
Steps 3–6 are required for hardware validation. Mock timings are not overhead
results.
