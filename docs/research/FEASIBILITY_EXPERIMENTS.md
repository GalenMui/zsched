# Feasibility Experiments

**Status:** `designed`. None executed yet.

Each experiment exists to **retire a specific uncertainty** that would otherwise force a guess.
They are ordered by *uncertainty reduced per unit cost*. Experiments marked **[board]** are blocked
by `ENVIRONMENT_EVIDENCE.md` E-4 and must not gate work that can proceed without them.

Every experiment states its **falsifiable outcome** and **what we do if it fails** — charter §12.3
requires an investigated alternative before any capability may be dropped.

---

## Tier 1 — run first, no board required, high impact

### F-1 · Safe-point protocol correctness in simulation
**Uncertainty:** does our pause/quiesce/export/restore handshake actually preserve results?
**Method:** Verilator + Icarus testbench. One accelerator; drive N random inputs; for each, run
(a) uninterrupted and (b) preempted at every legal safe point in turn. Compare outputs bit-exactly.
Sweep output backpressure and input stalling independently.
**Success:** 100 % bit-exact match across all safe points × all backpressure patterns.
**If it fails:** the failure *is* the result — it identifies a hazard class. Cross-check against
Attia & Betz's hazard taxonomy (deadlock, data loss) and add a wrapper rule.
**Cost:** low. **Blocks:** all Lv3b claims.

### F-2 · Context size and export latency, per accelerator class
**Uncertainty:** how big is "context" really, and how long does exporting it take?
**Method:** for each of the three accelerator classes (stateless/chunkable, stateful, deep-pipeline),
instrument the RTL to count context bytes and cycles from pause-request to context-stable.
**Success:** it is a measurement, not a pass/fail — but the *design target* is context < 4 KB and
export < 10 µs at 100 MHz, which would beat EPOCH's 62.2 µs/frame by an order of magnitude.
**If context is huge** (deep-pipeline case): that is a headline result — it quantifies the
"preemption is expensive for pipelined accelerators" claim, and motivates chunk-boundary Lv2 as the
right level for that class. Do not hide it.
**Cost:** low. **Blocks:** the preemption-granularity study (charter §8.4).

### F-3 · PL shell area and Fmax cost of preemption support
**Uncertainty:** does the preemption machinery fit on XC7Z020 alongside real accelerators?
**Method:** synthesise + implement in Vivado 2025.2 for `xc7z020clg400-1`, four variants: bare
accelerator; +Lv2 fetcher; +Lv3a interrupt; +Lv3b context export. Report LUT/FF/BRAM/DSP and WNS.
**Success:** total design ≤ 70 % LUT and ≤ 70 % BRAM, timing closed at 100 MHz.
**Comparison point:** Attia & Betz report **1.8 % area, no timing overhead** for safe-stopping
wrappers. If ours is far worse, our wrapper design is wrong, not the idea.
**If it fails:** reduce to one accelerator instance; move context storage from BRAM to DDR;
lower the clock to 50 MHz. Only after these, reconsider scope.
**Cost:** medium (Vivado runs). **Blocks:** Stage 8 multi-accelerator.
**Feasibility precedent:** E-3 — a comparable design already closed timing at 100 MHz on this host.

### F-8 · Scheduler overhead on an ARM-class budget
**Uncertainty:** XSched's 1.5 % overhead is measured on a fat x86 host. What does the policy +
IPC path cost on a 650 MHz Cortex-A9?
**Method:** build the host runtime natively, run the policy subsystem against the simulated backend,
and measure per-decision cost; then scale-model it by also running under `taskset` on a single
throttled core. Later re-measure on the board **[board]**.
**Success:** a per-scheduling-decision cost budget is established and the design fits it.
**If it fails:** move mechanism into PL (Architecture C's hardware queue manager becomes committed
rather than experimental), or coarsen the scheduling quantum.
**Cost:** low.

---

## Tier 2 — resolves the arbitrary-cycle checkpointing question

### F-4 · **[board]** PCAP partial readback on Zynq-7000
**Uncertainty:** audit §3 — can we read back a *specific frame range* through PCAP from Linux?
**Method:** load a known bitstream with a distinctive FF/BRAM pattern; issue a frame-addressed
readback via the DevC/PCAP path; verify the returned frames contain the expected pattern at the
expected offsets.
**Success:** byte-exact recovery of a known pattern from a targeted frame range.
**If it fails:** (i) try full-device readback and locate frames offline; (ii) instantiate AXI HWICAP
and do it from PL (requires releasing `PCAP_PR`); (iii) abandon readback capture and rely solely on
RTL-native export — which is the primary path anyway. Document per §12.3.
**Cost:** high (board + low-level config work). **Blocks:** nothing on the critical path.

### F-5 · **[board]** GCAPTURE coverage of DSP48E1 pipeline registers
**Uncertainty:** UG953 grants capture of *flip-flop and latch* state only. DSP48E1 internal
registers are neither. Are they captured?
**Method:** build a design with a known value resident in a DSP48 pipeline register (and *only*
there); assert CAPTURE; read back; check whether the value appears.
**Success:** value recovered → EPOCH-style capture covers DSP state on this device.
**If it fails:** checkpointable accelerators must **drain DSP pipelines at safe points** rather than
capture them — which our safe-point design already does, so this is a bounded consequence, not a
blocker. Record it as a finding: it would contradict a claim in EPOCH's abstract and is worth
reporting.
**Cost:** medium-high. **Blocks:** nothing; informs the extension.

### F-7 · Partial Reconfiguration licence and flow check on XC7Z020
**Uncertainty:** does this Vivado 2025.2 install permit DFX for 7-series?
**Method:** create a minimal DFX project for `xc7z020clg400-1` with one reconfigurable partition;
attempt `opt_design`/`place_design` and partial bitstream generation. Record the exact error if
licensing blocks it.
**Success:** partial bitstream produced; record its size and estimated load time via PCAP throughput
(UG585).
**If it fails:** PR is an *extension* per charter §5.7, not a substitute for execution preemption.
Document the licence error verbatim and move on.
**Cost:** medium. **No board required** for the build half.

---

## Tier 3 — platform mechanics, needed before Stage 6

### F-6 · **[board]** Cache-maintenance and coherency cost: HP+flush vs ACP vs uncached
**Uncertainty:** audit §5 — which host-buffer strategy is actually fastest for our access pattern?
**Method:** three variants of the same transfer benchmark: (a) cacheable buffer over AXI-HP with
explicit clean/invalidate; (b) coherent uncached buffer over AXI-HP; (c) cacheable buffer over ACP.
Sweep transfer size 1 KB – 4 MB. Measure end-to-end latency and CPU cost.
**Success:** a documented rule for which to use at which size.
**If ACP thrashes L2:** use it only for small control/context transfers, HP for bulk data — which is
the expected answer and is exactly the right split for context save/restore (small) vs job data (bulk).
**Cost:** medium.

### F-9 · **[board]** UIO interrupt latency and jitter
**Uncertainty:** is user-space interrupt delivery via UIO `read()` fast and predictable enough to
be the completion path, or is a kernel driver required earlier than Stage 6?
**Method:** PL raises IRQ with a PL-side timestamp latched; host records arrival time. 10⁶ samples;
report mean/p50/p95/p99/max. Repeat under CPU load and with the handler pinned to CPU1.
**Success:** p99 within the interrupt-latency budget set in `EVALUATION_PLAN.md`.
**If it fails:** promote the kernel driver from Stage 6 to Stage 3, and/or add a polling-completion
mode (which we want as an evaluation baseline regardless — charter §8.1).
**Cost:** medium.

### F-10 · **[board]** Scheduler jitter, SMP vs pinned vs (later) AMP
**Uncertainty:** does stock PYNQ Linux give adequate timing determinism, or is Architecture E's AMP
split needed?
**Method:** run the scheduler at a fixed period; measure period error distribution under three
configurations: default SMP, thread pinned to CPU1 with other work on CPU0, and `isolcpus=1`.
**Success:** determines whether the AMP stretch goal is triggered. This is the **explicit,
measurement-driven trigger** recorded in `ARCHITECTURE_DECISION.md` §4.
**Cost:** low once the board is up.

---

## Tier 0 — environment unblocking (prerequisites, not experiments)

| ID | Action | Blocks |
| --- | --- | --- |
| **A-1** | Install `clang-tidy` | static-analysis gate (charter §4.2) |
| **A-2** | Restore board access (route to 192.168.2.99, or re-flash SD + reset credentials) | all **[board]** experiments, all `board-tested` claims |
| **A-3** | Stand up an armv7hf cross-toolchain; pin the board's kernel version and glibc | Stage 6 kernel driver |

---

## Dependency graph

```
A-1 ──▶ static analysis gate
A-3 ──▶ Stage 6 driver
A-2 ──▶ F-4, F-5, F-6, F-9, F-10  ──▶ board-tested claims

F-1 ──▶ Lv3b correctness ──┐
F-2 ──▶ context cost ──────┼──▶ preemption-granularity study ──▶ EVALUATION
F-3 ──▶ area/Fmax ─────────┘                                        ▲
F-8 ──▶ scheduler cost budget ──────────────────────────────────────┘

F-7 ──▶ PR extension (off critical path)
F-4, F-5 ──▶ readback-capture extension (off critical path)
```

**Critical path today: F-1 → F-2 → F-3.** All three are board-free. This is the direct consequence
of the architecture decision and is what makes progress possible while E-4 stands.
