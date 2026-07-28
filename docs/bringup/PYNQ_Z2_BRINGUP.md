# PYNQ-Z2 Bring-Up

**Status: `blocked`.** The board is not reachable. Nothing in this document has
been executed. It is the plan to follow once action **A-2** is resolved, written
now so that bring-up is not improvised later.

## 0. Current blocker

| Finding | Detail |
| --- | --- |
| **E-4** | `ping 192.168.2.99` times out. Host is on WSL2 NAT `172.27.x.x` with no route to the board's subnet. |
| **E-5** | `lsusb` is empty — no USB passthrough under WSL2, so **JTAG and Vivado Hardware Manager are unavailable**. |
| Prior evidence | The sibling `zynq-streaming-accelerator` repo records its board test as blocked by SSH authentication, so the board has not been driven from this host recently. |

**Consequence: bring-up must go over the network** (SD-card PYNQ image +
SSH/Jupyter), not JTAG.

### Unblocking, in order of expected cost

1. Power and connect the board; give the Windows host a route to `192.168.2.x`
   (direct Ethernet with a static IP is simplest). WSL2 needs either mirrored
   networking or a port-forward. Verify with `ping` before anything else.
2. If SSH authentication still fails, re-flash a known PYNQ image to SD and reset
   credentials.
3. `usbipd-win` would give JTAG, but is not required for this plan.

## 1. Record the target environment first

Everything downstream depends on these, and all are currently unknown:

```sh
ssh pynq 'uname -a; cat /etc/os-release; python3 -c "import pynq; print(pynq.__version__)"'
ssh pynq 'ls /sys/class/uio; cat /proc/meminfo | grep -i cma; ls /dev/xdevcfg /dev/mem'
ssh pynq 'gcc --version; ls /lib/modules/$(uname -r)/build'
```

Record the kernel version verbatim — it determines driver API compatibility and
is the missing input for action A-3.

## 2. Build the overlay

Board files are **not installed** (finding E-2), so target the raw part:

```sh
make synth PART=xc7z020clg400-1
```

The full overlay additionally needs a Zynq PS block (DDR/MIO/clocks), an
AXI4-Lite CSR block implementing the register map in `docs/api/DRIVER_ABI.md` §2,
and an AXI-HP master for job data. Reference for the whole flow — a routed
PYNQ-Z2 design from this same Vivado 2025.2 install closing timing at 100 MHz —
is `~/projects/zynq-streaming-accelerator` @ `50deb11` (read-only).

Emit `.bit` + `.hwh` so PYNQ can load it as an overlay.

## 3. Smoke test, in strict order

Each step must pass before the next is attempted.

| # | Step | Pass criterion |
| --- | --- | --- |
| 1 | Load the overlay | `Overlay()` succeeds; `ID` register reads the expected magic |
| 2 | MMIO loopback | write/read a scratch register |
| 3 | Single command, polled | result matches `zs_sim_reference()` |
| 4 | Interrupt completion | IRQ observed; latency measured |
| 5 | Pause → quiesce | `QUIESCED` asserts; `SAFEPT` plausible (<= ~64 cycles) |
| 6 | Context read | 72 bytes, and `CTX_READ` is **refused** unless quiesced |
| 7 | **Preempt/restore equivalence** | output bit-identical to an uninterrupted run, on the *stateful* accelerator — the hardware version of the central claim |
| 8 | Multi-client | two queues alternating, both correct |

Step 7 is the one that would upgrade the project's headline result from
`simulated` to `board-tested`.

## 4. Then the experiments

In dependency order: **F-9** (UIO interrupt latency — decides whether the kernel
driver is needed earlier than planned), **F-6** (HP+flush vs ACP vs uncached),
**F-10** (scheduler jitter; decides whether the AMP stretch goal triggers),
**F-4/F-5** (PCAP readback and DSP48 capture coverage).

## 5. Driver deployment

Blocked on A-3 as well as A-2 — the driver must be compiled against the board's
actual kernel headers, whose version is unknown.

```sh
# device tree overlay fragment
zsched@43c00000 {
    compatible = "zsched,accel-shell-1.0";
    reg = <0x43c00000 0x1000>;
    interrupt-parent = <&intc>;
    interrupts = <0 29 4>;   /* IRQ_F2P[0] */
};
```

Expect the driver to need work: it has never been compiled against a real kernel
tree, let alone loaded.

## 6. Honesty rule

Until step 7 passes on hardware, **no result may be labelled `board-tested`**.
The permitted labels remain `simulated`, `synthesized`, `routed`, `verified`.
