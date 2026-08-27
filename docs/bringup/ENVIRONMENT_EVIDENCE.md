# Stage 0 — Environment and Evidence Capture

**Captured:** 2026-07-28; ABI-v2 update 2026-08-03; ABI-v3 update 2026-08-26
**Host:** `GalenM`, Linux 6.18.33.2-microsoft-standard-WSL2, x86_64 (WSL2 on Windows)
**Status of this document:** `measured` — every row below was produced by a command run on this
machine on the capture date. Commands are given so the audit is reproducible.

This document exists because §12.4 of the project charter forbids claiming capabilities that have
not been demonstrated. It is the ground truth that `ZYNQ_CAPABILITY_AUDIT.md` and
`ARCHITECTURE_DECISION.md` are allowed to rely on.

---

## 1. Toolchain inventory

| Tool | Version | Status | Command |
| --- | --- | --- | --- |
| Vivado | **v2025.2** (SW Build 6299465, 2025-11-14) | present | `vivado -version` |
| Vitis | v2025.2 (SW Build 6295257) | present | `vitis -version` |
| Vivado install root | `/tools/AMD/2025.2/Vivado` | present | `command -v vivado` |
| gcc | 11.4.0 (Ubuntu 22.04) | present | `gcc --version` |
| clang | 14.0.0 | present | `clang --version` |
| cmake | 3.22.1 | present | |
| ninja | 1.11.1 | present | |
| GNU make | 4.3 | present | |
| Verilator | 5.051 devel (rev v5.050-15) | present | `verilator --version` |
| Icarus Verilog | present (oss-cad-suite) | present | `~/.local/opt/oss-cad-suite` |
| Yosys | 0.66+183 | present | `yosys --version` |
| GTKWave | 3.4.0 | present | |
| Valgrind | 3.18.1 | present | |
| cppcheck | 2.7 | present | |
| gcovr | 5.0 | present | |
| openFPGALoader | 1.1.1 | present | |
| **clang-tidy** | — | **MISSING** | `command -v clang-tidy` → not found |
| **meson** | — | absent (CMake used instead; not a blocker) | |
| **nextpnr-xilinx** | — | absent (not required; Vivado is the P&R path) | |

`clang-tidy` remains unavailable. `cppcheck 2.7` is the static analyzer actually
run for Ticket 6 and reports clean; this is recorded separately from an
unavailable clang-tidy run.

Sanitizers: gcc 11 and clang 14 both provide ASan/UBSan/TSan for **x86_64 host** builds. This
matters for the architecture decision — host-side simulation and policy code can be sanitized,
but code cross-compiled for armv7 and run on the board cannot be (see §4).

---

## 2. Target device support

Queried with `get_parts -quiet xc7z020*` under Vivado 2025.2:

```
COUNT 8
xc7z020clg400-1   <-- PYNQ-Z2 part
xc7z020clg400-2
xc7z020clg400-3
xc7z020clg484-1
xc7z020clg484-2
xc7z020clg484-3
xc7z020iclg484-1L
xc7z020iclg400-1L
```

**Finding E-1 (`measured`):** The PYNQ-Z2 device `xc7z020clg400-1` **is supported** by the
installed Vivado 2025.2. Zynq-7000 device data is installed (`data/parts/xilinx/zynq`, 284 MB).

**Finding E-2 (`measured`):** `get_board_parts *pynq*` returns **no matches**. The TUL PYNQ-Z2
*board files* are not installed. Vivado also emits `[Board 49-26]` warnings for several Xilinx
boards, indicating the board-store cache references parts not installed locally.

*Consequence:* the build flow must target the **raw part** (`xc7z020clg400-1`) and supply its own
XDC constraints and its own Zynq PS configuration (DDR/MIO/clocks) rather than relying on a
board-part preset. This is a known-good pattern — see Finding E-3.

**Finding E-3 (`measured`, strongest feasibility evidence available):** The sibling repository
`~/projects/zynq-streaming-accelerator` contains a **placed-and-routed PYNQ-Z2 bitstream produced
by this exact Vivado 2025.2 installation** for `xc7z020clg400-1`:

- `build/pynq_z2/zynq_streaming_accel.bit` (full bitstream)
- `build/pynq_z2/reports/timing_summary.rpt` — **WNS +0.499 ns, WHS +0.033 ns at 100 MHz**
- 0 route errors, 0 blocking DRC, 0 unconstrained internal endpoints
- Block design `zsa_bd` with Zynq PS + AXI interconnect + AXI4-Lite CSR + AXI4-Stream datapath
- HWH and XSA emitted for PYNQ overlay loading

This retires essentially all toolchain risk for the FPGA half of this project: PS+PL integration,
AXI-Lite control, AXI-Stream data, 100 MHz closure, and bitstream/HWH/XSA generation are all
demonstrated on this machine for this part. **This project reuses the flow, not the repository.**
The sibling repositories are read-only inputs and must not be modified (charter §5.3, §13).

Sibling repo commits originally pinned for provenance:

| Repo | Commit |
| --- | --- |
| `zynq-streaming-accelerator` | `50deb11` |
| `pynq-retro-video-processor` | `f59c07e` |
| `gemm-accel` | `4415d22` |
| `ccsds-ar4ja-ldpc-decoder` | `e900233` |

Reusable constraint reference: `ccsds-ar4ja-ldpc-decoder/constraints/pynq_z2.xdc`.

**2026-08-02 audit note:** `zynq-streaming-accelerator` currently has substantial
uncommitted user work. It was inspected read-only and was not modified. Its old
reports remain feasibility context, not evidence for ZSCHED's new shell.

---

## 3. Physical board reachability

| Check | Result |
| --- | --- |
| SSH alias `pynq` configured | **yes** — `~/.ssh/config`: `HostName 192.168.2.99`, `User xilinx` |
| `ping -c1 pynq` (192.168.2.99) | **FAIL — timeout** |
| `lsusb` | **empty** — no USB devices visible to WSL2 |
| Host interfaces | `172.27.111.7/20` (WSL NAT `eth0`), `172.17.0.1/16` (docker0) |

**Finding E-4 (`measured`, blocking for board claims):** The PYNQ-Z2 is **not reachable**. The
host is on WSL2 NAT `172.27.x.x` and has no route to `192.168.2.99`. The sibling repo
`zynq-streaming-accelerator` independently records its board test as *"Blocked by SSH
authentication"*, so the board has not been successfully driven from this host in the recent past.

**Finding E-5 (`measured`):** `lsusb` is empty. WSL2 has no USB passthrough configured, so **JTAG
programming and Vivado Hardware Manager from this host are unavailable**. Any board bring-up must
go over the network (SD-card PYNQ image + SSH/Jupyter), not JTAG.

**Ticket-6 user constraint (2026-08-02):** the board is currently unreachable;
assume the current image is PYNQ 3.0.1. This is an input assumption, not a
measured image/version result. No further SSH or HIL attempt is required until
the user restores access.

### Consequences that bind the whole project

1. Every deliverable in this project carries a status marker. Until Finding E-4 is resolved,
   **no result may be marked `board-tested` or `benchmarked`.** The reachable statuses are
   `researched`, `designed`, `implemented`, `simulated`, `synthesized`, `routed`, `verified`.
2. The architecture must be chosen so that the **maximum amount of work is verifiable without the
   board** — i.e. host-side C runtime, policies, and command model must be testable natively, and
   the RTL must be verifiable in Verilator/Icarus + Vivado synthesis. This is a real input to
   `ARCHITECTURE_DECISION.md`, not an afterthought.
3. A **simulated accelerator backend is a first-class deliverable**, not a stopgap — it is the
   only way to exercise the scheduler end-to-end today, and it remains valuable afterwards for
   deterministic CI.

**Action item (A-2):** resolve board access. Options, in order of expected cost:
(a) power/connect the board and confirm the 192.168.2.x route from Windows, using `usbipd` or a
bridged adapter; (b) re-flash a known PYNQ image to SD and reset credentials to fix the recorded
SSH auth failure; (c) proceed board-blind and treat board bring-up as a separate later phase.

---

## 4. Cross-compilation status

Not established. The Zynq-7000 PS is a **dual-core ARM Cortex-A9 (armv7-a,
NEON, VFPv3)**. No `arm-linux-gnueabihf-gcc` is in PATH. A focused 2026-08-02
search of `/tools/AMD/2025.2/gnu` found only MicroBlaze and RISC-V compilers,
not an ARM Linux toolchain. The running WSL kernel also has no matching build
tree at `/lib/modules/6.18.33.2-microsoft-standard-WSL2/build`.

**Action item (A-3):** use the provided native board scripts to pin the actual
PYNQ 3.0.1 GCC, glibc, kernel, and headers before compiling the driver. A target
kernel module cannot be validated against WSL headers.

---

## 5. Summary of Stage 0 gates

| Gate | Status | Evidence |
| --- | --- | --- |
| Vivado can target the PYNQ-Z2 part | **pass** | E-1 |
| Full PS+PL bitstream flow works on this host | **pass** | E-3 |
| Board files present | **fail (worked around)** | E-2 — use raw part + own XDC |
| Board reachable | **fail** | E-4 |
| JTAG available | **fail** | E-5 — network bring-up only |
| Host C toolchain + sanitizers | **pass** | §1 |
| Static analysis (cppcheck) | **pass** | Ticket-6 run; clang-tidy separately unavailable |
| ARM cross-toolchain | **not established** | A-3 |
| RTL simulation + synthesis tools | **pass** | §1 |

## 6. ABI-v3 implementation-ready update

Vivado 2025.2 completed the current queue-driven PS7/PL design entirely offline
on 2026-08-26. This supersedes the v2 figures in §7:

- ABI-v3 queue-manager OOC: WNS +0.127 ns, TNS 0, WHS +0.098 ns at 100 MHz;
  5,726 Slice LUTs, 6,054 registers, 0 BRAM, 0 DSP;
- integrated PS7/GP0/HP0/HP1/DataMover/IRQ route: WNS +0.402 ns, TNS 0, WHS
  +0.020 ns, THS 0; 6,167 Slice LUTs, 6,070 registers, 1.5 BRAM tiles, 0 DSP;
- zero failed nets, setup/hold failing endpoints, unclocked registers, or
  unconstrained internal endpoints;
- zero error/critical-warning DRCs; 17 warnings plus 2 advisories in generated
  AMD DataMover/AXI conversion IP, enumerated in `TIMING_CLOSURE.md`;
- `zsched.bit`, `zsched.hwh`, and `zsched.xsa` emitted with SHA-256 provenance,
  plus reproducible block-design Tcl, address map, and routed reports.

The first one-worker implementation attempt was interrupted by host memory
pressure after placement. The flow now has an explicit
`ZS_VIVADO_RESUME=1` path; the resumed run reused completed synthesis and
successfully reran placement through bitgen. This is offline physical
implementation evidence only. No generated product was loaded on a PYNQ-Z2.

## 7. Historical ABI-v2 physical-build status

After synthesis was resumed, Vivado 2025.2 completed both corrected flows on
2026-08-03:

- full-shell OOC place/route: WNS +1.927 ns, WHS +0.072 ns at 100 MHz; 856
  Slice LUTs, 778 Slice Registers, four BRAM tiles, zero DSPs, zero failed nets;
- integrated PS7/GP0/IRQ overlay: WNS +1.167 ns, WHS +0.037 ns at 100 MHz;
  1,264 Slice LUTs, 1,291 Slice Registers, four BRAM tiles, zero DSPs, zero
  failed nets;
- routed overlay DRC: `Checks found: 0` with the unlimited default rule deck;
- HWH: FCLK0 and GP0 at 100 MHz, direct level-high `IRQ_F2P[0]`, and scan0 at
  `0x43c00000..0x43c07fff`;
- BIT, HWH, and XSA products were emitted. Exact hashes are recorded in
  `PYNQ_Z2_BRINGUP.md`.

The DRC audit initially exposed asynchronous-reset registers in the inferred
BRAM enable/address cones. Reset-free/synchronously reset request stages now
isolate both RAM ports; RTL simulation, strict lint, formal checks, and the
final routed DRC all pass. OOC `HD.CLK_SRC`/`HD.PARTPIN_LOCS` warnings limit its
boundary timing accuracy, so the integrated overlay is the timing authority.
This is physical implementation evidence, not board execution evidence.
