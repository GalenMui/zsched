# PYNQ-Z2 board bring-up — ABI-v3 queue subsystem

**The board is unavailable. Nothing in this document has been executed on
hardware.** It is the complete forward checklist for integrating and validating
the ABI-v3 queue-driven architecture on a TUL PYNQ-Z2 (PYNQ 3.0.1, part
`xc7z020clg400-1`). Each step names the evidence that would let a specific
README/report claim be upgraded to `board-tested`; do not upgrade any claim from
this document alone.

This supersedes the historical `PYNQ_Z2_BRINGUP.md`, which describes the retired
ABI-v2 one-shot PIO shell.

## 0. Host preflight (no board)

```sh
./scripts/run_tests.sh      # all pre-synthesis gates; logs under build/evidence
make synth                  # OOC place/route of zs_queue_subsystem_axi
make board-dtbo             # compile scripts/board/zsched.dts → .dtbo
make overlay                # full route/signoff, then BIT/HWH/XSA export
```

Do not proceed to a board until every gate here passes on the host.

## 1. Block design (Vivado)

`scripts/build_pynq_overlay.tcl` (`make overlay`) creates the complete offline
design. It provides:

- **PS7** with:
  - **GP0 master** (`M_AXI_GP0`) → AXI-Lite → `zs_queue_scan_top` control slave,
    based at `0x43c00000`, 4 KiB. This is the CSR/doorbell path.
  - **HP0 slave** (`S_AXI_HP0`) ← the queue manager's AXI4 memory master
    (`m_ax*`/`m_*`). This carries **descriptor reads and completion writes
    only** — aligned 64-bit single beats.
  - **IRQ_F2P[0]** ← `zs_queue_scan_top.irq`.
- **Clocks/reset:** `FCLK_CLK0` at **100 MHz** drives `clk`; a
  `proc_sys_reset` synchronizes `rst_n` to that clock and to `FCLK_RESET0_N`.
- **Payload transport (vendor IP):** AXI DataMover 5.1 MM2S reads through HP1
  and streams 32-bit payload words into the accelerator. Sum/CRC results return
  in CQ completion metadata; the driver copies the scalar into its coherent
  destination buffer. No custom payload DMA or S2MM channel is used.
- **Preemption transport interlock:** after checkpoint/abort, the wrapper drains
  and discards the abandoned MM2S tail through TLAST and status before a new
  queue can issue. Restore starts at `src + checkpoint_index*4`.

The repository targets the raw part because the local Vivado installation has
no PYNQ-Z2 board definition. For overlay loading, the PYNQ 3.0.1 boot image has
already initialized the board-specific PS DDR/MIO configuration; the BD enables
GP0, HP0, HP1, FCLK0, and IRQ_F2P without replacing the boot-time PS setup. If a
future workflow builds a standalone FSBL from the XSA, install/apply the official
PYNQ-Z2 PS7 preset first and regenerate the XSA.

Address map summary:

| Master | Slave | Base | Size |
| --- | --- | --- | --- |
| PS GP0 | `zs_queue_scan_top` control | `0x43C0_0000` | 4 KiB |
| queue-mgr `m_axi` | PS HP0 (DDR window) | ring buffers | driver-allocated |
| DataMover `M_AXI_MM2S` | PS HP1 (DDR window) | input payload | driver-allocated |

Run `make overlay`; it must close 100 MHz timing with no setup/hold violation,
no meaningful unconstrained path, and no error/critical-warning DRC. It emits
`zsched.bit`, `zsched.hwh`, `zsched.xsa`, a manifest, the Vivado project/block
design, address-map HWH, and routed reports. *(Upgrades: the
"routed / timing met" README row → `board-loaded` once this bitstream is
programmed and the ID register reads `0x5a530301`.)*

The 2026-08-26 offline run meets that gate at WNS +0.402 ns, TNS 0, WHS
+0.020 ns, THS 0, with zero failed nets and zero unclocked/unconstrained
internal endpoints. Utilization is 6,167 LUTs, 6,070 registers, 1.5 BRAM tiles
(vendor DataMover FIFO), and 0 DSPs. Its 17 DRC warnings and 2 advisories are
confined to generated DataMover/AXI converter FIFO reset/LUT/no-load checks;
there are no DRC errors or critical warnings, and bitgen's DRC passes. During board bring-up,
exercise reset during idle and active traffic specifically because generated-IP
asynchronous-reset warnings cannot be retired by offline functional simulation.

## 2. Device tree

`scripts/board/zsched.dts` is the platform-device node:

```dts
accelerator@43c00000 {
    compatible = "zsched,queue-shell-3.0";
    reg = <0x43c00000 0x00001000>;
    interrupt-parent = <&intc>;
    interrupts = <0 29 4>;   /* IRQ_F2P[0] = GIC SPI 61 */
    status = "okay";
};
```

The DataMover is controlled entirely by PL command/status streams, so Linux
does not need a separate DMA client node. Load `zsched.dtbo` via configfs only
*after* programming the bitstream so the platform device probes against live
hardware.

## 3. Driver build and load

```sh
scripts/board/build_host.sh . build-pynq
scripts/board/build_driver.sh     # cross- or native-build driver/ against the
                                  # exact PYNQ 3.0.1 kernel tree
make board-dtbo
sudo scripts/board/load_board.sh . build/overlay
dmesg | tail                      # expect: "ABI 3, 4 coherent queue pairs ready"
ls -l /dev/zsched
```

`load_board.sh` already performs the bitstream load, configfs DT overlay, module
insert, and `/dev/zsched` check; do not run the shown `insmod` a second time.

The driver refuses to probe unless the ID register reads `0x5a530301`, so a
successful probe already proves the AXI-Lite control path decodes.
*(Upgrades: "target kernel compile" and "/dev/zsched validation" rows →
`board-tested` on a clean probe.)*

## 4. `/dev/zsched` smoke sequence

Use `zsctl`/`zs-hil` (built natively on the board) or a short C program:

1. `ZSCHED_IOC_INFO` → assert ABI 3, hw id `0x5a530301`, `queue_count == 4`,
   `descriptor_bytes == 64`, `completion_bytes == 64`.
2. `ZSCHED_IOC_BUF_ALLOC` two coherent buffers; `mmap` them; fill the source.
3. `ZSCHED_IOC_QUEUE_CREATE` (auto-id), then `QUEUE_CONTROL: ENABLE`.
4. `ZSCHED_IOC_SUBMIT` a sum job (`opcode 2`), then `ZSCHED_IOC_WAIT`.
5. Assert `status == SUCCESS`, `sequence == 0`, and both completion metadata and
   the coherent destination scalar equal the host reference sum.

*(Upgrades: "first descriptor submission", "interrupt verification" rows.)*

## 5. Interrupt verification

- After a submit, confirm the waiter wakes via IRQ, not timeout: check
  `/proc/interrupts` for the `zsched` line incrementing.
- Read `ZSCHED_IOC_COUNTERS`; `submitted` and `completed` must both advance by
  one, and `cycles` must be non-zero.

## 6. Exact checkpoint/resume smoke test

Mirror `zs-hil`'s two-run comparison:

1. **Clean run:** submit a large sum/CRC job, wait, record result R0.
2. **Preempted run:** submit the same job; after a few ms issue
   `QUEUE_CONTROL: PREEMPT`, poll `STATE` for `QUIESCED|CTX_VALID`, then
   `QUEUE_CONTROL: RESUME` with the same `cmd_id`; wait for completion.
3. Assert the preempted result **equals R0 bit-for-bit**, and the completion's
   `preemptions >= 1`, `restores >= 1`.
4. Negative check: a `RESUME` with a wrong `cmd_id` must return `-ESTALE`.

*(Upgrades: "exact checkpoint/resume smoke test" — the project's headline
invariant `INV-CTX-STABLE` on real silicon.)*

## 7. Multi-queue test

Create all four queues, enable them, submit interleaved jobs, and confirm:

- round-robin progress (no queue starves) via per-queue `OCC_HWM` and the global
  `stalls` counter;
- a context stored for queue *a* is never restored into queue *b* (submit
  distinct jobs, preempt two queues, resume both, compare results);
- completion `queue_id`/`sequence` are correct per queue.

## 8. Stress test

- Fill each ring to `1 << ring_order` and confirm `SUBMIT` returns `EAGAIN` at
  full, never corrupts pointers.
- Sustained mixed sum/CRC traffic across four queues for minutes; watch for lost
  IRQs (waiter timeouts) and `queue error` faults.
- Random preempt/resume storms; assert every completion still matches a host
  reference.

## 9. Measurements to collect (board)

Record separately from simulation, labelled `board-measured`:

- descriptor-fetch latency (doorbell → dispatch), from `cycles`/counters;
- queue-switch latency and preemption/restore latency;
- foreground tail latency under background contention;
- throughput cost of preemption vs. clean runs;
- effect of chunk size and ring depth.

## Debugging

| Symptom | First checks |
| --- | --- |
| **No interrupts** | `/proc/interrupts` has the `zsched` line; DT `interrupts = <0 29 4>` matches IRQ_F2P[0]=SPI61; `IRQ_ENABLE` written (`ZS_IRQ_VALID_MASK`); IRQ_F2P actually connected in the BD. |
| **AXI decode error** (`SLVERR` / probe fails) | GP0 base `0x43c00000` and 4 KiB size; ID reads `0x5a530301`; address-editor ranges; `s_bresp/s_rresp` in a captured ILA. |
| **Stale ring pointers** | driver `SQ_PROD` write reaches CSR; `SQ_CONS`/`CQ_PROD` read back; completion `sequence == cq_cons`; power-of-two `ring_order` programmed on both SQ and CQ. |
| **Cache/coherency** | rings and payload are `dma_alloc_coherent`; HP port coherency (or ACP) as designed; `BUF_SYNC` around non-coherent access; check for reads of stale DDR. |
| **DMA payload stalls** | DataMover MM2S is on HP1; `s_axis_ready` asserts; BTT is `work_count*4` and never zero; after preemption verify the discard path reaches TLAST and receives status before the next command. |
| **Accelerator never reaches safe point** | `QUIESCE_TIMEOUT`/`quiesce_failures` counter; job actually preemptible (`ZS_DESC_F_PREEMPTIBLE`); safe-point granularity (64 words) vs. `work_count`. |
| **Incorrect restore** | context tags {version, queue, cmd, accel} match; `CTX_VALID` set before `RESUME`; no `RESET` between preempt and resume; compare `ctx_index` progress. |

## Claim-upgrade ledger

| README / report claim | Board evidence required |
| --- | --- |
| overlay routed / timing met | §1 bitstream programs; ID reads `0x5a530301` |
| target kernel compile, `/dev/zsched` | §3 clean `insmod` + probe |
| first submission, interrupts | §4–§5 |
| exact checkpoint/resume | §6 bit-exact preempted result + counters |
| multi-queue, no cross-queue context | §7 |
| stress / no lost IRQ | §8 |
| any latency/throughput number | §9, labelled `board-measured` |
