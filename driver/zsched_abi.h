/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/* zsched ABI v3: driver-owned coherent submission/completion rings. */
#ifndef ZSCHED_ABI_H
#define ZSCHED_ABI_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define ZSCHED_ABI_VERSION          3u
#define ZSCHED_DESCRIPTOR_VERSION   1u
#define ZSCHED_COMPLETION_VERSION   1u
#define ZSCHED_CONTEXT_VERSION      1u
#define ZSCHED_ACCEL_ID_SCAN        1u
#define ZSCHED_HW_ID                0x5A530301u
#define ZSCHED_CLOCK_HZ             100000000u
#define ZSCHED_MAX_HW_QUEUES        4u
#define ZSCHED_DEFAULT_RING_ORDER   6u
#define ZSCHED_MIN_RING_ORDER       2u
#define ZSCHED_MAX_RING_ORDER       8u
#define ZSCHED_MAX_BUFS             64u
/* AXI DataMover v5.1 exposes a 23-bit byte-transfer count.  Payloads are
 * 32-bit words, so a single queue descriptor is bounded to floor((2^23-1)/4).
 * Larger buffers remain allocatable but require multiple descriptors. */
#define ZSCHED_MAX_INPUT_WORDS      0x001fffffu
#define ZSCHED_CHUNK_WORDS          64u

/* Global CSR map. Queue windows begin at 0x100. */
#define ZS_REG_ID                   0x0000u
#define ZS_REG_ABI                  0x0004u
#define ZS_REG_CAPS                 0x0008u
#define ZS_REG_IRQ_STATUS           0x000cu
#define ZS_REG_IRQ_ENABLE           0x0010u
#define ZS_REG_CYCLES_LO            0x0014u
#define ZS_REG_CYCLES_HI            0x0018u
#define ZS_REG_CMD_SUBMITTED_LO     0x0020u
#define ZS_REG_CMD_COMPLETED_LO     0x0028u
#define ZS_REG_QUEUE_STALLS_LO      0x0030u
#define ZS_REG_PREEMPTS_LO          0x0038u
#define ZS_REG_RESTORES_LO          0x0040u
#define ZS_REG_QUIESCE_FAILS_LO     0x0048u

#define ZS_REG_Q_BASE(q)            (0x0100u + (q) * 0x0040u)
#define ZS_QREG_SQ_BASE_LO          0x00u
#define ZS_QREG_SQ_BASE_HI          0x04u
#define ZS_QREG_SQ_ORDER            0x08u
#define ZS_QREG_SQ_PROD             0x0cu
#define ZS_QREG_SQ_CONS             0x10u
#define ZS_QREG_CQ_BASE_LO          0x14u
#define ZS_QREG_CQ_BASE_HI          0x18u
#define ZS_QREG_CQ_ORDER            0x1cu
#define ZS_QREG_CQ_PROD             0x20u
#define ZS_QREG_CQ_CONS             0x24u
#define ZS_QREG_CONTROL             0x28u
#define ZS_QREG_STATE               0x2cu
#define ZS_QREG_CURRENT_ID_LO       0x30u
#define ZS_QREG_CURRENT_ID_HI       0x34u
#define ZS_QREG_FAULT               0x38u
#define ZS_QREG_OCC_HWM             0x3cu
#define ZS_REG_APERTURE_BYTES       0x1000u

#define ZS_QCTRL_ENABLE             (1u << 0)
#define ZS_QCTRL_PREEMPT            (1u << 1)
#define ZS_QCTRL_RESUME             (1u << 2)
#define ZS_QCTRL_RESET              (1u << 3)
#define ZS_QCTRL_ABORT              (1u << 4)
#define ZS_QSTATE_ENABLED           (1u << 0)
#define ZS_QSTATE_RUNNING           (1u << 1)
#define ZS_QSTATE_QUIESCED          (1u << 2)
#define ZS_QSTATE_CTX_VALID         (1u << 3)
#define ZS_QSTATE_FAULT             (1u << 4)

#define ZS_IRQ_COMPLETION           (1u << 0)
#define ZS_IRQ_PREEMPTED            (1u << 1)
#define ZS_IRQ_RESTORED             (1u << 2)
#define ZS_IRQ_QUEUE_ERROR          (1u << 3)
#define ZS_IRQ_ACCEL_FAULT          (1u << 4)
#define ZS_IRQ_VALID_MASK           0x1fu
#define ZS_DESC_F_PREEMPTIBLE       (1u << 0)
#define ZS_DESC_F_CANCELLED         (1u << 1) /* driver may set before fetch */
#define ZS_DESC_F_VALID_MASK        (ZS_DESC_F_PREEMPTIBLE | ZS_DESC_F_CANCELLED)

enum zsched_completion_status {
	ZSCHED_CPL_SUCCESS = 0, ZSCHED_CPL_ERROR = 1,
	ZSCHED_CPL_CANCELLED = 2,
};
enum zsched_hw_error {
	ZSCHED_HWERR_NONE = 0, ZSCHED_HWERR_BAD_DESCRIPTOR = 1,
	ZSCHED_HWERR_BAD_VERSION = 2, ZSCHED_HWERR_BAD_OPCODE = 3,
	ZSCHED_HWERR_BAD_LENGTH = 4, ZSCHED_HWERR_CONTEXT_TAG = 5,
	ZSCHED_HWERR_QUIESCE_TIMEOUT = 6,
	ZSCHED_HWERR_COMPLETION_FULL = 7, ZSCHED_HWERR_AXI_READ = 8,
	ZSCHED_HWERR_AXI_WRITE = 9, ZSCHED_HWERR_DISABLED = 10,
};
enum {
	ZSCHED_LEVEL_NONE = 0, ZSCHED_LEVEL_BLOCK = 1,
	ZSCHED_LEVEL_DEACTIVATE = 2, ZSCHED_LEVEL_RESTART = 3,
	ZSCHED_LEVEL_RESTORE = 4,
};
enum { ZSCHED_SYNC_TO_DEVICE = 0, ZSCHED_SYNC_FROM_DEVICE = 1 };
enum {
	ZSCHED_QUEUE_DISABLE = 0, ZSCHED_QUEUE_ENABLE = 1,
	ZSCHED_QUEUE_PREEMPT = 2, ZSCHED_QUEUE_RESUME = 3,
	ZSCHED_QUEUE_ABORT = 4, ZSCHED_QUEUE_RESET = 5,
};

/* Monotonic counters provide stale-entry protection. Slot index is counter &
 * (entries - 1); each CQ entry also carries its full expected sequence. */
struct zsched_hw_descriptor {
	__u32 version; __u16 opcode; __u16 flags; __u64 cmd_id;
	__u64 src_addr; __u64 dst_addr; __u32 work_count;
	__u32 src_bytes; __u32 dst_bytes; __u32 params[4]; __u32 reserved;
};
struct zsched_hw_completion {
	__u32 version; __u16 queue_id; __u16 status; __u64 cmd_id;
	__u64 result_metadata; __u64 exec_cycles; __u64 work_done;
	__u32 safe_point_cycles; __u32 preemptions; __u32 restores;
	__u32 error_code; __u32 sequence; __u32 reserved;
};

struct zsched_info {
	__u32 abi_version; __u32 struct_bytes; __u32 hw_id; __u32 max_level;
	__u32 queue_count; __u32 default_ring_order; __u32 max_ring_order;
	__u32 max_bufs; __u32 descriptor_bytes; __u32 completion_bytes;
	__u32 clock_hz; __u32 reserved;
};
struct zsched_buf_req { __u64 size; __u64 phys; __u32 handle; __u32 flags; };
struct zsched_buf_free_req { __u32 handle; __u32 reserved; };
struct zsched_sync_req {
	__u32 handle; __u32 direction; __u64 offset; __u64 length;
};
struct zsched_queue_create {
	__u32 queue_id; __u32 ring_order; __u32 flags; __u32 reserved0;
	__u32 ring_entries; __u32 descriptor_bytes; __u32 completion_bytes;
	__u32 reserved1;
};
struct zsched_queue_destroy { __u32 queue_id; __u32 flags; };
struct zsched_queue_control {
	__u32 queue_id; __u32 op; __u32 timeout_ms; __u32 flags;
	__u64 cmd_id; __u32 state; __u32 safe_point_cycles;
};
struct zsched_submit {
	__u32 queue_id; __u32 flags; __u64 cmd_id;
	__u32 opcode; __u32 work_count; __u32 src_handle; __u32 dst_handle;
	__u32 src_bytes; __u32 dst_bytes; __u32 params[4]; __u32 reserved[2];
};
struct zsched_wait_req {
	__u32 queue_id; __u32 timeout_ms; __u32 status; __u32 error_code;
	__u64 cmd_id; __u64 result_metadata; __u64 exec_cycles; __u64 work_done;
	__u32 safe_point_cycles; __u32 preemptions; __u32 restores; __u32 sequence;
};
struct zsched_queue_state {
	__u32 queue_id; __u32 state; __u32 ring_entries; __u32 fault_code;
	__u32 sq_prod; __u32 sq_cons; __u32 cq_prod; __u32 cq_cons;
	__u64 current_cmd_id; __u32 occupancy_hwm; __u32 context_version;
	__u64 context_cmd_id; __u32 context_accel_id; __u32 reserved;
};
struct zsched_counters {
	__u64 cycles; __u64 submitted; __u64 completed; __u64 queue_stalls;
	__u64 preemptions; __u64 restores; __u64 quiesce_failures; __u64 reserved;
};

#define ZSCHED_IOC_MAGIC 'Z'
#define ZSCHED_IOC_INFO          _IOR(ZSCHED_IOC_MAGIC, 0x01, struct zsched_info)
#define ZSCHED_IOC_BUF_ALLOC     _IOWR(ZSCHED_IOC_MAGIC, 0x02, struct zsched_buf_req)
#define ZSCHED_IOC_BUF_FREE      _IOW(ZSCHED_IOC_MAGIC, 0x03, struct zsched_buf_free_req)
#define ZSCHED_IOC_BUF_SYNC      _IOW(ZSCHED_IOC_MAGIC, 0x04, struct zsched_sync_req)
#define ZSCHED_IOC_QUEUE_CREATE  _IOWR(ZSCHED_IOC_MAGIC, 0x05, struct zsched_queue_create)
#define ZSCHED_IOC_QUEUE_DESTROY _IOW(ZSCHED_IOC_MAGIC, 0x06, struct zsched_queue_destroy)
#define ZSCHED_IOC_QUEUE_CONTROL _IOWR(ZSCHED_IOC_MAGIC, 0x07, struct zsched_queue_control)
#define ZSCHED_IOC_SUBMIT        _IOW(ZSCHED_IOC_MAGIC, 0x08, struct zsched_submit)
#define ZSCHED_IOC_WAIT          _IOWR(ZSCHED_IOC_MAGIC, 0x09, struct zsched_wait_req)
#define ZSCHED_IOC_QUEUE_STATE   _IOWR(ZSCHED_IOC_MAGIC, 0x0a, struct zsched_queue_state)
#define ZSCHED_IOC_COUNTERS      _IOR(ZSCHED_IOC_MAGIC, 0x0b, struct zsched_counters)

#endif
