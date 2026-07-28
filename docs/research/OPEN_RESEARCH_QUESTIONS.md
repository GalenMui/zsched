# Open Research Questions

**Status:** `researched`. These are questions the surveyed literature does **not** answer, ordered
by potential contribution. Each states why it is open, what would answer it, and what a negative
result would look like — a question that cannot fail is not a research question.

---

## Q1 — Can an FPGA support *true* Lv3 preemption: bounded-latency interruption **with exact resumption**?

**Why it is open.** XSched defines Lv3 as "interrupt the running command / restore the interrupted
command", but its own implementation cannot restore: §6.3 of the paper states NVIDIA GPUs do not
expose resumption from an interruption point, so XSched **restarts idempotent kernels from the
beginning**. Table 3 marks Lv3-for-FPGA as `○` — *"cannot be supported based on current hardware
capabilities"* — a judgement made about the opaque OpenCL/XRT kernel model.

Meanwhile the FPGA-preemption literature has the opposite shape: EPOCH and Attia & Betz have
*mechanisms* for saving FPGA state, but no scheduler, no policy layer, and no multi-client runtime.

**Nobody has connected the two.** When we author the RTL, the accelerator's architectural state is
not opaque — it is a design parameter. So the `○` is an artifact of the software stack, not a law.

**What would answer it.** F-1 (bit-exact output equality across preemption at every safe point) plus
F-2 (context size and export latency) plus F-3 (area cost). Demonstrating Lv3b for three accelerator
classes with measured cost.

**Negative result.** That exact resumption costs so much area or latency that Lv2 chunk-boundary
preemption dominates it for every realistic job length. This would be a *useful* negative result: it
would justify XSched's restart-based choice on principled grounds rather than by GPU limitation.

**Contribution if positive:** the first FPGA backend to reach Lv3 in the XSched model, and an Lv3
that is strictly stronger than the reference implementation's.

---

## Q2 — What is the *shape* of the preemption cost function, and where is the crossover?

**Why it is open.** XSched measures preemption latency per level but never measures **context size**
— on a GPU it is unknowable. On our RTL it is a chosen quantity. Nobody has published the tradeoff
curve relating:

```
    context size  ×  save/restore latency  ×  safe-point frequency
                  ×  pipeline depth  ×  job length  →  achievable responsiveness
```

**What would answer it.** Sweep chunk size, safe-point frequency, context size, pipeline depth,
working-set size, and context destination (BRAM vs DDR) across the three accelerator classes.

**The interesting prediction to test:** there exists a job-length threshold below which preemption
overhead exceeds the benefit, and the scheduler should *suppress* preemption. XSched has no such
mechanism — it always honours a suspend. **Adaptive preemption suppression driven by a measured
cost model** would be a genuine addition to the XSched design.

**Negative result.** The crossover is so far to one side that a fixed policy is always right.

---

## Q3 — Where should the "hwQueue" live when the device has no queue?

**Why it is open.** Every XSched backend wraps an *existing* vendor queue (`CUstream`,
`cl_command_queue`, …). A bare AXI accelerator has none. The audit (§4) identifies three options —
host ring in DDR, single job-register set, hardware queue manager in PL — and they are **not
equivalent**: with a depth-1 register set, **Lv2 is vacuous** (nothing is ever in-flight-but-not-
running), so one third of XSched's model disappears.

This suggests a general principle nobody has stated: *the meaningfulness of a preemption level is a
property of the queue implementation, not only of the hardware.* Worth testing across our three
hwQueue variants.

**What would answer it.** Implement at least two variants and measure Lv2's benefit in each.

---

## Q4 — What does preemptive accelerator scheduling cost on a *resource-constrained* host?

**Why it is open.** XSched's daemon runs on datacenter x86; overhead is reported as 1.5 % average.
Our control plane runs on a **650 MHz dual-core Cortex-A9** with 512 MB DDR and no IOMMU. Accelerator
scheduling research is overwhelmingly datacenter-shaped; the edge case is under-studied, yet edge
SoCs are exactly where a single accelerator must be shared.

**What would answer it.** F-8, F-9, F-10 — per-decision cost, interrupt latency, and scheduler jitter
on the actual PS, plus the SMP/pinned/AMP comparison.

**The sharper sub-question:** at what job duration does the *host* scheduler become the bottleneck,
forcing mechanism into PL? This is the quantitative case for or against Architecture C's hardware
queue manager, and for or against Apiary-style FPGA-resident scheduling on small devices.

---

## Q5 — Can checkpoint instrumentation be *generated* rather than hand-written?

**Why it is open.** SYNERGY does compiler-driven context extraction for HLS; EPOCH does automatic
capture via configuration readback; Attia & Betz hand-design task wrappers. Nobody has published an
RTL-level source-to-source transformation that takes an ordinary accelerator and emits a
checkpointable one with a machine-readable context descriptor.

**What would answer it.** A tool that consumes annotated RTL (or an accelerator description) and
emits: the safe-point FSM, the context serialiser, the versioned context layout, and the
scheduler-facing capability record. Validated by regenerating our three hand-written accelerators
and showing bit-exact equivalence with F-1.

**Negative result.** The state that matters is too design-specific to extract without semantic
annotations — in which case *what minimal annotation suffices* is itself the answer, and is
publishable.

**Status:** Stage 7, `experimental`. This is the highest-ceiling question here.

---

## Q6 — Is configuration readback ever the *right* mechanism, or only the general one?

**Why it is open.** Readback capture (EPOCH) is **general** — it works on accelerators we did not
instrument. RTL-native export is **fast** — a few hundred bytes over AXI instead of 62.2 µs/frame.
Nobody has directly compared them on the same device and the same accelerator.

**What would answer it.** F-4 + F-5 to establish readback works here, then run both mechanisms
against the same accelerator and compare latency, area, generality, and correctness.

**Predicted answer, to be tested:** a **hybrid** — RTL-native export for instrumented accelerators
(the fast path), readback for uninstrumented third-party IP (the general path), with the capability
model reporting which is available per accelerator. If so, the capability model needs a *mechanism*
axis in addition to a *level* axis, which is an extension to XSched's model.

---

## Q7 — Do scheduling hints survive contact with adversarial clients?

**Why it is open.** XSched exposes `XHintPriority`, `XHintDeadline`, `XHintLaxity`,
`XHintUtilization` and assumes cooperative clients. The charter (§4.7) explicitly asks what happens
with **inaccurate or adversarial** hints. No accelerator-scheduling paper we surveyed evaluates
hint-poisoning.

**What would answer it.** Workloads where a client systematically understates job length, overstates
priority, or declares infeasible deadlines. Measure the damage to honest clients under each policy,
then test defences: hint validation against observed execution, EMA-based runtime estimation
overriding declared estimates, and per-client quotas.

**Why it matters here specifically:** on a shared edge accelerator with no IOMMU and no hardware
isolation, *policy-level* defences are the only defences available. That constraint makes the
question sharper than it would be in a datacenter.

---

## Q8 — What is the right correctness argument for a preemptible accelerator?

**Why it is open.** Attia & Betz give hazard *design rules*. XSched gives no formal argument. There
is no published statement of the invariants an accelerator wrapper must satisfy for "preemption
preserves results" to hold, in a form that can be checked by assertion or model checking.

**What would answer it.** State the invariants explicitly (context stability under pause, no command
loss, no duplicate completion, restore-equivalence), encode them as SVA on the wrapper, and discharge
them with bounded model checking (SymbiYosys is already in use in a sibling repo). Then show the
same invariants as runtime assertions in the C runtime.

**Contribution:** a reusable *verification* contract for preemptible accelerators — arguably more
reusable than any single mechanism.

---

## Ranking

| # | Question | Ceiling | Cost | Board needed |
| --- | --- | --- | --- | --- |
| Q1 | True Lv3 with exact resumption | **highest** | medium | no |
| Q5 | Generated checkpoint instrumentation | **highest** | high | no |
| Q2 | Preemption cost function / adaptive suppression | high | medium | partly |
| Q8 | Verification contract for preemptible accelerators | high | low-medium | no |
| Q3 | Where the hwQueue lives | medium | medium | no |
| Q6 | Readback vs RTL-native export | medium | high | **yes** |
| Q4 | Cost on a constrained host | medium | low | **yes** |
| Q7 | Adversarial hints | medium | low | no |

**Q1, Q5, Q8 and Q2 are all reachable without the board.** That is not a coincidence — the
architecture was selected so the highest-value questions would not be hostage to E-4.
