# ABI-v3 timing closure and implementation record

**Target:** `xc7z020clg400-1`, 100 MHz (`10.000 ns`)  
**Tool:** Vivado 2025.2  
**Board execution:** not run; this document records offline implementation only.

## Baseline reproduced before optimization

The ticket began with a complete board-independent regression, followed by a
fresh OOC place-and-route of `zs_queue_subsystem_axi`. The historical report was
accurate: the unpipelined queue manager missed setup badly.

| Metric | Fresh baseline |
| --- | ---: |
| WNS | -4.375 ns |
| TNS | -3403.145 ns |
| failing setup endpoints | 1,910 |
| WHS / THS | +0.098 ns / 0.000 ns |
| LUT / FF | 6,064 / 5,756 |
| BRAM / DSP | 0 / 0 |
| worst path | `rr_next` to descriptor capture clock-enable |
| delay / logic levels | 14.086 ns / 17 |
| logic / route contribution | 4.416 ns (31.35%) / 9.670 ns (68.65%) |

The cone combined rotating-priority selection, dynamic queue-array reads,
ring-valid tests, variable mask generation, pointer masking, descriptor offset,
base-address addition, and AXI request control.

## RTL pipeline

The accepted architecture uses explicit single-purpose stages:

```text
IDLE: rotating-priority encode runnable queue
  -> SELECT: register queue and inspect restore-vs-fresh state
  -> SQ_OFFSET: registered consumer mask and byte offset
  -> SQ_ADDR: registered base addition and AXI AR request
  -> AR/R: descriptor beats and capture

CQ_WAIT: register occupancy and capacity
  -> CQ_OFFSET: full test, pointer mask and byte offset
  -> CQ_ADDR: registered base addition and AXI AW/W request
  -> AW_W/B: completion beats and response
```

Ring masks and capacities are cached when software writes `RING_ORDER`; no
variable shift remains in the dispatch path. The generic dynamic-array search
was replaced by an explicit four-entry rotating priority encoder. It implements
the same round-robin order and remains parameterized for one through four
queues. This is resource arbitration only; scheduling policy remains software.

No clock relaxation, multicycle path, false path, or timing-exception workaround
was introduced.

## Iteration evidence

| Iteration | Architectural change | WNS | TNS | failing endpoints | LUT | FF |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| baseline | unpipelined cone | -4.375 ns | -3403.145 ns | 1,910 | 6,064 | 5,756 |
| pipeline 1 | select/offset/address stages | -0.260 ns | -2.106 ns | 18 | 5,590 | 5,999 |
| pipeline 2 | explicit rotating priority encoder | -0.041 ns | -0.531 ns | 16 | 5,696 | 5,983 |
| pipeline 3 | register CQ occupancy/capacity | **+0.652 ns** | **0.000 ns** | **0** | 5,618 | 6,053 |
| final | terminal-safe-point retirement and transport integration | **+0.127 ns** | **0.000 ns** | **0** | 5,726 | 6,054 |

Pipeline-3 evidence is retained under `build/timing-pipeline3/synth/`. The final
canonical OOC run is recorded in `build/final/synth/` after the integrated
transport and terminal-safe-point changes.
Its worst routed OOC setup path is SQ-consumer → occupancy-high-water/fault
comparison → IRQ-status enable: 9.584 ns data delay, 13 levels, 3.206 ns logic
(33.45%) and 6.378 ns routing (66.55%). Thus the accepted OOC and integrated
designs share the same residual profiling/event cone, while the original
selection/address cone is absent from both critical-path reports.

## Memory inference review

- SQ and CQ storage is coherent DDR allocated by the Linux driver; ring depth
  does not create an RTL memory array.
- Queue metadata is four entries and must be read in parallel with control
  updates. Registers are the appropriate implementation.
- Each checkpoint slot contains a 128-bit architectural state plus command and
  validation tags. Four slots total only a few kilobits and are selected across
  many independently updated fields. Mapping them to BRAM would consume blocks
  inefficiently and add synchronous-read latency to restore. They intentionally
  remain a local register file.
- Descriptor and completion staging are one 64-byte record each. Registers are
  appropriate; there is no deep FIFO to infer.
- Vendor AXI interconnect/DataMover IP may use its own internal memories. Those
  resources are reported separately in the integrated utilization report.

Therefore an OOC BRAM count of zero is expected and is not a missing feature.
The milestone requires context to remain local to PL, not that tiny state be
artificially forced into a BRAM primitive.

## Integrated signoff

The canonical offline flow is:

```sh
make BUILD=build/final synth
make BUILD=build/final overlay
```

`make overlay` builds the PS7/PL block design, runs synthesis, `opt_design`,
placement, physical optimization where selected by Vivado's implementation
strategy, routing, timing, route-status, DRC, and methodology checks. It emits
BIT/HWH/XSA only after nonnegative setup and hold slack, zero failing timing
paths, zero meaningful unconstrained paths, and no error/critical-warning DRC.
Set `ZS_VIVADO_JOBS` only on a host with enough memory; the reproducible default
is one worker because each Vivado OOC worker used about 2.9 GiB here.

The one-worker implementation was resumed after an initial host-memory
interruption. `ZS_VIVADO_RESUME=1` reuses completed synthesis runs and restarts
only an incomplete implementation run; the clean-build path remains the
default. Final integrated results are:

| Metric | Routed PS7/PL design |
| --- | ---: |
| WNS / TNS | **+0.402 ns** / 0.000 ns |
| WHS / THS | **+0.020 ns** / 0.000 ns |
| slack-derived Fmax estimate | 104.19 MHz (no frequency sweep) |
| setup / hold failing endpoints | 0 / 0 |
| unclocked registers / unconstrained internal endpoints | 0 / 0 |
| Slice LUT / register | 6,167 / 6,070 |
| BRAM tile / DSP | 1.5 / 0 |
| failed routed nets | 0 |
| DRC error / critical warning | 0 / 0 |

The 1.5 BRAM tiles are inferred inside the AMD AXI DataMover's stream FIFO;
the custom queue/checkpoint RTL still uses no BRAM for the reasons above. The
worst setup path runs from queue 2's SQ consumer pointer through its 32-bit
occupancy-high-water comparison and sticky IRQ-event enable, with 15 logic
levels and 9.063 ns data delay (3.484 ns logic, 5.579 ns route). It meets setup
by 0.402 ns. This confirms that the original arbitration/ring-address cone was
removed; it is no longer the routed critical path.

The unlimited default DRC rule deck reports 17 warnings and 2 advisories, all
in generated AMD IP/interconnect:

- 4 `PDCN-1569` unused physical LUT-input warnings in AXI4-to-AXI3 converter
  FIFOs;
- 12 `REQP-1839/1840` asynchronous-control warnings on DataMover FIFO BRAM
  controls driven through generated interconnect FIFO logic;
- 1 `RTSTAT-10` no-routable-load warning and 2 write-first advisories.

The separate methodology deck reports four `LUTAR-1` warnings on the same
generated AXI converter FIFO reset structures.

There are no error or critical-warning DRCs, route errors, timing violations,
or bitgen DRC errors. These generated-IP warnings are accepted for offline
bring-up but remain a board-reset stress-test risk; the bring-up plan requires
reset and repeated-use testing before any hardware-valid claim.

Offline products under `build/final/overlay/`:

| Product | SHA-256 |
| --- | --- |
| `zsched.bit` | `d09e0987d8dc706b9ae8f63cf4127ba7cd763fc44133183393e32be31b066d84` |
| `zsched.hwh` | `72791cbf8559f40817e4843037c8643732fab735d7631f157f3b5ac64ebdabd5` |
| `zsched.xsa` | `1496e03615244c9c4aab698b662c7305d0f02ac947ab1153e820248c1fa46aa3` |

The generated manifest, block-design Tcl, address map, routed timing,
utilization, route-status, DRC, methodology, and critical-path reports accompany
them. None of these products is board-execution evidence.
