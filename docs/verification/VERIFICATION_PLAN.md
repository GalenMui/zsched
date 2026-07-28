# Verification Plan

**Status:** `implemented` for the host runtime and the RTL equivalence check;
`designed` for the formal properties.

Every invariant below has an ID that is cited from the code that enforces it and
the test that checks it, so a reader can trace a claim to its evidence.

---

## 1. Scheduler and runtime invariants

| ID | Invariant | Enforced by | Checked by | Status |
| --- | --- | --- | --- | --- |
| **V-1** | A command's context belongs to exactly one command on one accelerator; a foreign context is rejected, never silently accepted | `sim_restore()` magic/version/accel/cmd-id checks | `test_preemption.c: interleaved_queues_do_not_corrupt_each_other`, `test_faults.c: rejected_restore_fails_the_command_loudly` | **pass** |
| **V-2** | Terminal states are absorbing: no completed job returns to a runnable state | `zs_cmd_transition_valid()` | `test_state.c: terminal_states_are_absorbing` (exhaustive over all state pairs) | **pass** |
| **V-3** | Every accepted command reaches a terminal state — completed, cancelled, failed or timed out | `queue_retire()`, timeout sweep, `zs_queue_destroy()` | `test_state.c: every_live_state_can_reach_a_terminal` (reachability over the transition relation), `test_runtime.c: stats_are_populated_and_balanced`, `test_concurrency.c` (all policies) | **pass** |
| **V-4** | No duplicate completion is counted | poller matches completions against the in-flight list and drops strays | `test_faults.c: duplicate_completion_is_ignored` | **pass** |
| **V-5** | Queue accounting is balanced: `completed + cancelled + failed + timedout == submitted`, and `pending == inflight == 0` at idle | `queue_retire()` | asserted in every concurrency and fault case | **pass** |
| **V-6** | A paused accelerator cannot mutate exported context (**INV-CTX-STABLE**) | `issue_en` gating in `zs_accel_scan`, `S_QUIESCED` in `zs_preempt_ctrl` | `tb_preempt_equivalence.v` samples the context every cycle while `quiesced` | **pass** |
| **V-7** | Under a starvation-free policy, no queue waits forever unless the system is permanently overloaded | `aging` policy boosts effective priority with waiting time | `test_policy.c: aging_defeats_starvation`; `test_concurrency.c` asserts every client completes work under every policy | **pass** |
| **V-8** | Cancellation cannot free buffers still used by hardware | buffer refcounting; `zs_buffer_free()` returns `ZS_ERR_BUSY` while pinned | `test_runtime.c: bounded_queue_applies_backpressure` | **pass** |
| **V-9** | Bounded queues stay bounded: excess submissions are refused, not buffered | fixed-size `zs_cmd_pool_t` | `test_runtime.c: bounded_queue_applies_backpressure`, `test_container.c: pool_is_bounded_and_balanced` | **pass** |
| **V-10** | A backend's error is propagated to the caller, not flattened or swallowed | status passed through `queue_retire()` | `test_faults.c` (launch failure → `ZS_ERR_IO`, accelerator fault → `ZS_ERR_FAULT`) | **pass** |
| **V-11** | Preemption preserves results exactly at Lv3b | safe-point protocol + context export/import | `test_preemption.c` (host, stateful sum + CRC), `tb_preempt_equivalence.v` (RTL, 14 stride sweeps) | **pass** |
| **V-12** | A claimed preemption actually happened | tests assert `preemptions > 0` and `restores > 0`, not just correct output | `test_preemption.c`, `tb_preempt_equivalence.v` (`preempt_count == 0` is a failure) | **pass** |

**V-12 deserves emphasis.** A preemption test that only checks the output can
pass vacuously if nothing was ever preempted — which is exactly the failure mode
charter §12.4 warns about ("do not claim preemption when the mechanism merely
waits for normal completion"). Every preemption test therefore asserts the
mechanism fired, and the RTL testbench fails a stride whose `preempt_count` is
zero even when the checksum is right.

---

## 2. Test inventory

| Suite | Cases | What it covers |
| --- | --- | --- |
| `tests/unit/test_state.c` | 9 | Command state machine, exhaustively; enum totality; config defaults |
| `tests/unit/test_policy.c` | 18 | All 11 policies, deterministically, without hardware; overflow and adversarial-hint edges |
| `tests/unit/test_container.c` | 9 | Bounded pool accounting, intrusive list, overflow helpers |
| `tests/integration/test_runtime.c` | 11 | Discovery, submission, stats, lifecycle ordering, capability clamping, event refcounting |
| `tests/integration/test_preemption.c` | 8 | All four levels; stateful and stateless; repeated and interleaved preemption |
| `tests/concurrency/test_concurrency.c` | 8 | 6 clients × 5 policies; submit/suspend races; concurrent waiters; live policy swap |
| `tests/fault_injection/test_faults.c` | 10 | 8 injected fault classes against a hostile backend |
| `rtl/sim/tb_preempt_equivalence.v` | 15 | RTL preemption equivalence at 14 preemption strides + idle quiesce |

**Total: ~900 host checks + 15 RTL checks, all passing.**

---

## 3. Sanitizers and static analysis

| Tool | Configuration | Status |
| --- | --- | --- |
| AddressSanitizer + UBSan | `-DZS_SANITIZE_ADDRESS=ON` | **clean, all 7 suites** |
| ThreadSanitizer | `-DZS_SANITIZE_THREAD=ON` | **clean, all 7 suites** (requires `setarch -R`; see §3.1) |
| Warnings-as-errors | `-Wall -Wextra -Werror -Wshadow -Wcast-qual -Wstrict-prototypes -Wmissing-prototypes -Wredundant-decls -Wvla -Wformat=2` | **clean** |
| Verilator lint | `make lint` | pending |
| cppcheck | 2.7 available | pending |
| clang-tidy | **not installed** | **blocked** — action A-1 |
| gcov / gcovr | `-DZS_COVERAGE=ON` | available, not yet reported |

### 3.1 A note on ThreadSanitizer

TSan aborts with `unexpected memory mapping` under this host's WSL2 kernel 6.18
because of its ASLR entropy. This is a known TSan/kernel interaction, **not a
defect in this code**; running under `setarch -R` (ASLR disabled) works. The
`scripts/run_tests.sh` wrapper does this automatically.

### 3.2 Defects the sanitizers actually found

Recorded because they justify the cost of running them:

1. **ASan:** `zs_runtime_set_policy()` freed a policy object while the scheduler
   thread was still inside its `schedule()` call. Fixed by holding `rt->mtx`
   across the policy call, which is sound because the policy contract forbids
   blocking or calling back.
2. **TSan:** a recycled command could still be referenced by the backend, since
   the completion and cancellation paths did not both guarantee the backend had
   dropped its pointer. Fixed by issuing `cancel()` for any launched command
   before returning it to the pool.
3. **TSan:** `backend.h` documented that hooks are never called concurrently for
   one hwQueue. That was simply false — `poll()` runs on the completion thread
   while `launch()` runs on the worker thread. The *documentation* was wrong,
   not the design; it now states the real contract.

---

## 4. Formal properties (designed, not yet discharged)

`rtl/assertions/` is to hold SVA for the properties that bounded model checking
can settle more convincingly than simulation. SymbiYosys is available in the
environment; the sibling `zynq-streaming-accelerator` repo demonstrates the flow
on this host.

| Property | Statement |
| --- | --- |
| **P-1** | `quiesced |-> $stable(ctx_accum) && $stable(ctx_crc) && $stable(ctx_index)` — INV-CTX-STABLE, proven rather than sampled |
| **P-2** | `pause_req && at_safe_point |-> ##[1:QUIESCE_TIMEOUT] (quiesced \|\| quiesce_fail)` — the protocol always terminates |
| **P-3** | `ctx_load |=> (accum == $past(ctx_accum_i))` — restore actually reinstates |
| **P-4** | `!issue_en && chunk_cnt == 0 |=> $stable(accum)` — no state change while stopped |
| **P-5** | `s_ready |-> active` — no consumption outside a command |

**Status: `designed`.** These are not yet written or discharged, and no claim in
this repository depends on them; they would strengthen V-6 from "checked every
cycle across 14 stride sweeps" to "proven for all reachable states".

---

## 5. Reference model

`zs_sim_reference()` in `backends/sim.c` is the single definition of a correct
result, shared by the software backend and the tests. The RTL implements the
same CRC32 (reflected, poly `0xEDB88320`) so hardware and software agree bit for
bit — which is what allows the RTL testbench's golden values to be cross-checked
against the C model rather than against themselves.

---

## 6. Gaps

Stated plainly, per charter §12.4:

- **No hardware-in-the-loop testing.** Everything RTL is simulation and
  post-route analysis. Blocked on E-4.
- **Formal properties are designed, not discharged.**
- **clang-tidy is not installed**, so the static-analysis gate is not green.
- **No fuzzing yet** of the public API or context parsing, which charter §4.2
  asks for. The context-rejection path (V-1) is the natural first fuzz target
  since it parses attacker-influenced bytes.
- **Coverage is not yet measured**, though the instrumentation is wired up.
