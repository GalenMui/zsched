# Checkpoint context format

**Status:** hardware-backend envelope v1 is `implemented` and mock-tested;
four-word raw PL format is RTL-tested. No context has crossed a physical PYNQ
driver boundary.

The scheduler treats context as opaque memory owned by a command. Two layouts
exist at deliberately different boundaries.

## 1. Raw PL context

`CTX[0..3]` is 16 bytes in this order:

| Word | Meaning |
| ---: | --- |
| 0 | running sum bits 31:0 |
| 1 | running sum bits 63:32 |
| 2 | non-final-inverted CRC32 state |
| 3 | index of the next input word |

The host command retains opcode and total. Before RESUME the driver restores
those command registers and the four raw words. The datapath then restores its
accumulator, CRC, index, limit, opcode, active flag, and busy flag as one
operation. Thus work before the index is neither repeated nor skipped.

## 2. Runtime envelope v1

`zs_mmio_context_v1_t` is exactly 80 bytes on armv7 and 64-bit hosts:

```c
struct zs_mmio_context_v1 {
    uint32_t magic;       /* 0x5a534331, "ZSC1" */
    uint32_t version;     /* 1 */
    char     accel[32];   /* "scan0", NUL terminated */
    uint64_t cmd_id;
    uint64_t units_done;
    uint64_t accum;
    uint32_t crc;
    uint32_t opcode;      /* 2=sum, 3=CRC32 */
    uint32_t total;
    uint32_t checksum;    /* FNV-1a over bytes 0..75 */
};
```

There is no implicit padding before the checksum; compile-time assertions fix
its offset at 76 and total size at 80. The checksum detects accidental damage,
not adversarial tampering. There is no secret key or trust boundary in this
single-process baseline.

## 3. Mandatory restore validation

Restore rejects the blob with `ZS_ERR_UNSUPPORTED` unless all of these match:

- magic, envelope version, exact accelerator name, and command ID;
- opcode and total work count retained by the command;
- resume index no greater than total;
- FNV-1a checksum.

The backend performs this validation before issuing `CTX_WRITE`, so a corrupt
context never reaches hardware. `corrupt_context_is_rejected_before_driver_restore`
flips saved accumulator state and verifies rejection. A driver or accelerator
rejection is propagated and fails the command loudly; continuing from uncertain
state is forbidden.

## 4. Capture and restore sequence

1. PAUSE stops new chunks and drains the current chunk.
2. STATUS must report QUIESCED and CTX_VALID.
3. `CTX_READ` copies the stable four words.
4. The backend builds and checksums the 80-byte envelope.
5. ABORT releases the physical slot; the driver waits until BUSY clears.
6. On scheduling resume, the backend validates the envelope and writes four
   words while idle.
7. SUBMIT with `ZSCHED_JOB_F_RESTORE` restores command registers, pulses RESUME,
   and continues at `units_done`.

The envelope is short-lived, heap-owned by the command, freed on replacement or
retirement, and never persisted. Format translation is intentionally absent.

## 5. Why explicit state, not configuration readback

The architectural payload is 16 bytes and the guarded runtime envelope 80
bytes. It is suitable for AXI-Lite register transfer. This trades generality for
small, deterministic state: uninstrumented IP still requires configuration
readback or design-specific extraction and is outside this baseline. Published
readback numbers remain comparison context, not measurements of this system.

The simulator retains its older 72-byte private context. That format is a
backend implementation detail and must not be confused with the v2 hardware
contract above.
