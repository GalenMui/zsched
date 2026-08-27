# PYNQ-Z2 ABI-v2 bring-up (historical)

> **Superseded.** This document describes the retired ABI-v2 one-shot PIO shell.
> The current queue-driven ABI-v3 procedure lives in
> [BOARD_BRINGUP.md](BOARD_BRINGUP.md). This file is kept as historical record
> of the earlier milestone only.

**Target assumption:** TUL PYNQ-Z2, PYNQ Linux image 3.0.1, raw part
`xc7z020clg400-1`. The board is currently unreachable, so its kernel, compiler,
permissions, and image identity have not been observed. Do not mark a step pass
from this document alone.

## 1. Host preflight (no synthesis)

```sh
git status --short
./scripts/run_tests.sh
make board-dtbo
```

Expected board-independent gates: eight native software suites including the
mocked real backend, a seven-suite simulator-only build, two directed RTL suites
(15 legacy checks and 33 integrated AXI checks), Verilator lint, controller
k-induction proof, ten-cycle checkpoint
BMC, cover reachability, cppcheck, shell syntax, and warning-free DT compilation.
The kernel-module gate skips on this WSL host because
`/lib/modules/$(uname -r)/build` is absent.

## 2. Physical build

```sh
make synth       # OOC full AXI shell; raw reports + summary
make overlay     # one PS/PL implementation; BIT/HWH/XSA + manifest
sha256sum build/overlay/zsched.bit build/overlay/zsched.hwh \
          build/overlay/zsched.xsa
```

The overlay script uses FCLK0 at 100 MHz, PS M_AXI_GP0, address
`0x43c00000/0x8000`, `IRQ_F2P[0]`, and `FEED_GAP_CYCLES=64`. The gap creates a
roughly millisecond-scale 4096-word workload so Linux can request live
preemption; it does not lower the clock or alter the 64-word safe-point rule.
The script removes stale deployable products before building and publishes new
ones only after nonnegative routed setup/hold slack and **zero routed DRC
violations**. It records Vivado version, Git commit/dirty state, address, clock,
gap, WNS, and WHS in `build/overlay/manifest.txt`.

Both commands passed with Vivado 2025.2 on 2026-08-03. OOC shell: WNS +1.927
ns, WHS +0.072 ns, 856 LUTs, 778 registers, four BRAM tiles, zero DSPs. Full
overlay: WNS +1.167 ns, WHS +0.037 ns, 1,264 LUTs, 1,291 registers, four BRAM
tiles, zero DSPs, zero failed nets, and zero DRC checks. The OOC flow reports
the expected missing `HD.CLK_SRC`/`HD.PARTPIN_LOCS` boundary warnings; use the
full overlay for sign-off timing.

## 3. Copy and identify the board

Use the configured SSH path only after connectivity is restored:

```sh
./scripts/board/deploy_pynq.sh build/overlay
ssh pynq
cat /etc/os-release
uname -a
python3 -c 'import pynq; print(pynq.__version__)'
gcc --version
test -r /lib/modules/$(uname -r)/build/Makefile
```

Stop if the image is not 3.0.1 or if kernel headers do not exactly match the
running kernel. Record all output. The host has no ARM Linux cross-compiler, so
native board compilation is the supported baseline:

```sh
cd /home/xilinx/zsched
./scripts/board/build_host.sh . build-pynq
./scripts/board/build_driver.sh .
make board-dtbo
```

## 4. Program and bind safely

`scripts/board/load_board.sh` uses PYNQ's `Overlay`, configfs DT overlay, and the
kernel module. It does not use `/dev/mem`.

```sh
cd /home/xilinx/zsched
./scripts/board/load_board.sh . build/overlay
dmesg | tail -50
ls -l /dev/zsched
./build-pynq/zsctl info zynq0
```

Expected discovery is ABI 2, ID `0x5a530201`, backend `mmio`, accelerator
`scan0`, queue depth one, maximum level `restore`, and context size 80 bytes.
The DT node is `zsched,accel-shell-2.0` at `0x43c00000`, interrupt SPI 61.

If configfs, the `intc` symbol, interrupt mapping, module signature policy, or
device permission differs on the actual image, stop and record it. Do not bypass
the driver with `/dev/mem`. `load_board.sh` refuses to overwrite an existing DT
overlay so teardown/reload remains an explicit operator action.

## 5. Ordered smoke matrix

Run a one-job clean smoke before any checkpoint or benchmark:

```sh
sudo ./build-pynq/zs-hil --units 4096 --pause-us 50 --preemptions 1
```

`zs-hil` itself performs both clean and checkpointed runs. `RESULT=PASS` is
printed only if:

- clean result equals the host 64-bit reference;
- checkpointed result equals both clean and reference;
- negotiated level is Lv3b;
- exactly the requested number of preemptions and restores occurred;
- the command completed normally.

After the one-preemption smoke, run legal-point and reuse coverage:

```sh
for delay in 0 20 50 100 250; do
  sudo ./build-pynq/zs-hil --units 4096 --pause-us "$delay" --preemptions 1
done
sudo ./build-pynq/zs-hil --units 4096 --pause-us 20 --preemptions 3
for run in 1 2 3 4 5; do
  sudo ./build-pynq/zs-hil --units 4096 --pause-us 50 --preemptions 1
done
```

Timeout, active cancellation, ABI mismatch, invalid command, queue exhaustion,
back-to-back jobs, active/idle reset, and context corruption already have
mock/RTL tests. They must still be repeated through the target driver before the
hardware gate is green; add target-specific commands only after the first smoke
works.

## 6. Timing boundaries

The HIL output labels non-overlapping intent, though host scheduling can add
jitter:

| Metric | Boundary |
| --- | --- |
| `preempt_request_to_quiesced_ns` | entry to backend quiesce through successful PAUSE ioctl |
| `checkpoint_export_and_abort_ns` | stable CTX_READ, envelope construction, and synchronous ABORT |
| `context_restore_write_ns` | validated envelope through successful CTX_WRITE |
| `control_path_overhead_ns` | sum of the preceding three |
| `suspended_ns` | runtime time between removal from running and relaunch |
| `clean/resumed_wall_ns` | immediately before submit through terminal event wait |
| `exec_ns` | runtime accounting: host running intervals before suspension plus backend completion time for the final segment; diagnostic, not a hardware-overhead scope |

Use at least 100 post-warm-up samples with fixed units/gap, pin the process if
the image permits, save raw output, and report median/p95/p99—not only the best
run. A mock timing number is never a hardware-overhead result.

## 7. Current provenance

The physical build is based on Git
`4360409e7fc9d5b9faa533d68de321ce8ec6b160` plus an uncommitted Ticket-6
worktree; the generated manifest records `git_dirty yes`. Key SHA-256 values
captured 2026-08-03:

```text
driver/zsched_abi.h              b8a3d209196a0b7ba8cab3277ccd8200791998cdcdf998eb5fb17f485d974391
rtl/shell/zs_accel_shell_axi.v   ec3d5a9ef334f9d630c492fcd902a04fea79439fd481a582d43afea2d8adb2e6
rtl/shell/zs_preempt_ctrl.v      c1724e71e4898e5fea331f42171db4f9d136b4fddf08b0fe70c30a304200e66c
rtl/accelerators/zs_accel_scan.v 028cd3c84121cfd83a4ed2816917151d777291f11ee5e49f8f8ed8a8ff3ed12f
backends/mmio.c                  833d230ad2b0f319a7cdc6d2a2dd97166e00048681bb367c71b2aad54d8c85de
scripts/board/zsched.dts         8d5052f7f1a8386615c8a4e9c117b0fd42ee10b9c853b84f4679450a0205c22d
scripts/build_pynq_overlay.tcl   f8ccdf3ea341c2d62cbe48f70fd22daf1550b7ee7a278924910268681716c994
build/overlay/zsched.bit         1a65dac86654d6d1edb643e93324220dc91d87a98864bf89039f3f2b99c3c418
build/overlay/zsched.hwh         b0b1f7da23cede4ca12a6585542f6fcdb4d63ec74ab35357a6e349d2d0342704
build/overlay/zsched.xsa         89ab76197b401246a176cf104424c4644af9aa0756d78464a18900cf81e98e20
build/overlay/manifest.txt       c2d594fd67a6b7563a5eef606eb30b8a37c9ed4c353a3edfece0bda29065ac6f
```

The generated source/artifact hashes are valid for this uncommitted build.
Recompute them after any RTL/Tcl edit and prefer a clean commit for release
evidence.
