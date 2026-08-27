# Arbitrary-Cycle Checkpointing: Investigation

**Status:** `researched`, partially `blocked`. This document exists because
charter §12.3 forbids reducing scope without documented, evidence-based reasons,
and §5.6 specifically requires a serious investigation of arbitrary-cycle state
capture rather than a dismissal.

**Summary of position:** arbitrary-cycle capture via configuration readback is
*plausible on our exact device* and is **retained as an experimental extension**.
It is **not** the primary mechanism because the named architectural payload is
only 16 bytes (80 bytes with its runtime envelope), whereas the published
readback figure is 62.2 µs **per frame**. The size comparison is concrete; a
physical ZSCHED transfer time is not yet measured.

---

## 1. What "arbitrary-cycle" would buy us

Our implemented Lv3b stops at **chunk boundaries**. Preemption latency is
therefore bounded by chunk length. With continuous input the RTL bound is 64
cycles; the measurement shell's feeder makes its conservative declared bound
4224 cycles (42.24 µs at 100 MHz).
Arbitrary-cycle capture would remove that bound entirely and, more importantly,
would let us checkpoint accelerators **we did not instrument** — third-party IP,
HLS output, or a design whose source we do not control.

That generality is the real prize, and it is why this stays on the roadmap.

---

## 2. Prior art

### EPOCH (Malik, Karabulut & Aysu, arXiv:2501.16205, Jan 2025 / rev. May 2025)

The most directly relevant work, because it targets **our exact device**.

| Claim | Value |
| --- | --- |
| Device | ZynQ **XC7Z020** SoC |
| Granularity | interruption at *any arbitrary clock cycle* |
| Elements captured | LUTs, flip-flops, block RAMs, DSP units |
| Context save | **62.2 µs per frame** |
| Context restore | **67.4 µs per frame** |
| Approach | out-of-the-box framework; synchronises logic into a common clock domain to avoid timing violations on interruption |

**Read status: abstract only.** The abstract does not name the capture
mechanism. Licence is CC BY-NC-ND 4.0, which covers the paper text and grants no
code rights.

### Artifact availability — searched, not found

No public source repository for EPOCH has been located. Consequences:

- **We cannot reproduce it.** Reproduction requires an artifact; there is none.
- **We can re-derive it**, because the underlying primitives are documented by
  the vendor (§3). That is what this document plans.
- Any figure we quote from EPOCH is a *target*, never a baseline we have run.

### Related mechanisms

| Work | Relevance |
| --- | --- |
| Attia & Betz, TRETS '20 | Safe-stopping design rules; 1.8 % area wrappers. **This is the theory our implemented mechanism actually follows.** |
| StateMover, ISFPGA '20 | Moves state between FPGA and simulator via readback — evidence frame-level extraction is tractable |
| *Context Save and Restore of PR Regions*, 2020 | Readback checkpointing of a partial-reconfiguration region |
| SYNERGY, ASPLOS '21 | Compiler-driven context extraction — the automatic path (our Q5) |
| High-speed PCAP scrubbing, FPL '16 | PCAP readback at speed demonstrated on Zynq-7000 |

---

## 3. Mechanism reconstruction on 7-series

From vendor documentation (UG470, UG953, UG585), the primitives that would be
required:

```
  1. gate / stop the accelerator clock          (glitch-free clock control)
  2. assert CAPTURE via the CAPTUREE2 primitive (loads GCAPTURE)
        -> flip-flop and latch state is written into configuration memory
  3. frame-addressed readback through PCAP      (WRITE_FAR / READ_FAR)
        -> FF + BRAM + LUTRAM frames stream to DDR
  4. [restore] write the frames back via PCAP, then GRESTORE
  5. release the clock
```

### 3.1 The documented gap

UG953, on `CAPTUREE2`, states verbatim:

> "Only register (flip-flop and latch) states can be captured; although LUT RAM,
> SRL, and block RAM states are readback, they cannot be captured."

For BRAM and LUTRAM this is not a problem — their contents *are* configuration
memory, so readback reads them directly and no capture step is needed.

**But DSP48E1 internal pipeline registers are neither CLB flip-flops nor
configuration memory.** UG953's wording does not obviously grant their capture,
while EPOCH's abstract claims DSP coverage. This is an unresolved contradiction
between a vendor document and a preprint, and it is exactly the kind of thing
that must be tested rather than assumed.

→ **Experiment F-5** resolves it: place a known value in a DSP48 pipeline
register and *only* there, assert CAPTURE, read back, and check whether it
appears.

### 3.2 Other unresolved items

| Item | Status | Resolved by |
| --- | --- | --- |
| Partial (frame-range) readback through PCAP from Linux | **UNC** — community reports of difficulty; the `xdevcfg` driver does expose readback | **F-4** |
| DSP48E1 register coverage | **UNC** — vendor docs and EPOCH disagree | **F-5** |
| Glitch-free clock stop/restart on our clocking topology | **UNC** | part of F-4 |
| GRESTORE semantics and correctness of writing FF state back | **UNC** | follow-on to F-4 |
| ICAP as an alternative to PCAP | **RTL** — available, but mutually exclusive with PCAP (`PCAP_PR` must be cleared) and costs PL area | design choice, not a blocker |

---

## 4. Reproduction attempts and blockers

**Attempted:** literature and artifact search; primitive-level mechanism
reconstruction from vendor documentation; cost comparison against the implemented
mechanism.

**Not attempted:** any hardware experiment.

**Blocker, precisely stated:** every experiment in §3.2 requires reading back
configuration memory from a running device. That requires the board. The board
is **not reachable** — `ENVIRONMENT_EVIDENCE.md` E-4 (no route to 192.168.2.99)
and E-5 (no USB passthrough under WSL2, so no JTAG either). This is a *logistics*
blocker, not a technical refutation, and it is tracked as action **A-2**.

---

## 5. Why this is an extension rather than the primary mechanism

This is the substantive engineering judgement, separating implemented facts
from published comparison data:

| | RTL-native export (implemented) | Configuration readback (extension) |
| --- | --- | --- |
| Context size | **16 B raw / 80 B envelope**, layout-tested | ≥ 404 B **per frame**, many frames per accelerator |
| Transfer cost | pending PYNQ measurement | **62.2 µs / frame** (EPOCH, same device) |
| Area cost | queue-manager OOC: 5,726 LUT / 6,054 FF / 0 BRAM; vendor transport reported separately | ICAP controller + clock gating, or PS-side PCAP |
| Granularity | 64-word boundary; 64-cycle no-backpressure bound | arbitrary cycle |
| Generality | **requires instrumented RTL** | works on **uninstrumented** IP |
| Verifiable today | mock + directed RTL + formal; no HIL | no — needs the board |
| Toolchain risk | none | depends on undocumented/uncertain behaviour |

The two mechanisms are **complementary, not competing**: one is fast and
specific, the other is slow and general. That observation is itself a research
result (`OPEN_RESEARCH_QUESTIONS.md` Q6), and it suggests the capability model
needs a *mechanism* axis alongside its *level* axis — something XSched's model
does not have, because on a GPU there is only ever one mechanism available.

---

## 6. What would make this feasible

Per charter §12.3, stating what is needed rather than declaring defeat:

1. **Board access (A-2)** — the only hard blocker. Everything else is work.
2. Confirmation of frame-addressed PCAP readback from Linux (**F-4**).
3. Resolution of DSP48 capture coverage (**F-5**). If DSP registers are *not*
   capturable, the fallback is already in place: our safe-point design drains
   pipelines rather than capturing them, so the consequence is bounded.
4. A frame-address map for the accelerator's region — obtainable from Vivado's
   placement database, or by bounding the accelerator inside a
   `pblock`/reconfigurable partition so its frames are contiguous.
5. For the *general* case (uninstrumented IP), a partial-reconfiguration region
   so the frame range is well-defined — which makes **F-7** (the DFX licence
   check) a prerequisite too.

**Estimated effort once unblocked:** F-4 and F-5 are each on the order of a day
of low-level work given a working board; a usable readback-based backend is
substantially more, because restore correctness (GRESTORE, clock restart) is the
hard half and is the part EPOCH's abstract says least about.

---

## 7. Honest status

- **Implemented and demonstrated board-independently:** chunk-boundary Lv3b with
  exact resumption, 16-byte raw/80-byte envelope context, verified bit-exact in
  mock runtime and RTL simulation with formal controller properties.
- **Physically implemented, not board-tested:** corrected full-shell and PS/PL
  overlay route at 100 MHz with zero DRC violations; the PYNQ transaction is
  pending because the board is unreachable.
- **Not implemented:** arbitrary-cycle capture, in any form.
- **Not reproduced:** EPOCH — no artifact exists to reproduce.
- **Not refuted:** arbitrary-cycle capture on this device. The evidence points
  toward it being achievable; we simply cannot run the experiment yet.

This project does **not** claim arbitrary-cycle preemption, and the preemption
model documents that its safe points are chunk boundaries.
