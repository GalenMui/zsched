/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * zsched -- kernel/user ABI.
 *
 * This header is shared verbatim between the kernel module and the user-space
 * backend, so the two can never drift. Documented in docs/api/DRIVER_ABI.md.
 *
 * Stability rule: `abi_version` is returned by ZSCHED_IOC_INFO and MUST be
 * checked by user space before any other ioctl. Structures are fixed-width and
 * explicitly padded so 32-bit user space on a 64-bit kernel needs no
 * translation layer.
 */

#ifndef ZSCHED_ABI_H
#define ZSCHED_ABI_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define ZSCHED_ABI_VERSION 1
#define ZSCHED_CTX_WORDS   16	/* context window size, in 32-bit words */

/* Mirrors zs_preempt_level_t in include/zsched/zsched.h. */
enum {
	ZSCHED_LEVEL_NONE       = 0,
	ZSCHED_LEVEL_BLOCK      = 1,
	ZSCHED_LEVEL_DEACTIVATE = 2,
	ZSCHED_LEVEL_RESTART    = 3,
	ZSCHED_LEVEL_RESTORE    = 4,
};

enum {
	ZSCHED_SYNC_TO_DEVICE   = 0,
	ZSCHED_SYNC_FROM_DEVICE = 1,
};

enum {
	ZSCHED_PREEMPT_PAUSE  = 0,
	ZSCHED_PREEMPT_RESUME = 1,
	ZSCHED_PREEMPT_ABORT  = 2,
	ZSCHED_PREEMPT_RESET  = 3,
};

struct zsched_info {
	__u32 abi_version;
	__u32 hw_id;
	__u32 max_level;
	__u32 ctx_words;
	__u32 max_bufs;
	__u32 _pad;
};

struct zsched_buf_req {
	__u64 size;	/* in */
	__u64 phys;	/* out: device address */
	__u32 handle;	/* out: also the mmap pgoff */
	__u32 _pad;
};

struct zsched_sync_req {
	__u32 handle;
	__u32 direction;	/* ZSCHED_SYNC_* */
	__u64 offset;
	__u64 length;
};

struct zsched_job {
	__u32 opcode;
	__u32 total;		/* element count */
	__u32 src_handle;
	__u32 dst_handle;
	__u32 params[8];
};

struct zsched_wait_req {
	__u32 seq;		/* in: last seen; out: current */
	__u32 timeout_ms;	/* in */
	__u32 status;		/* out: ZS_STATUS_* snapshot */
	__u32 _pad;
	__u64 complete_ns;	/* out: timestamp taken IN the ISR */
};

struct zsched_preempt_req {
	__u32 op;			/* ZSCHED_PREEMPT_* */
	__u32 timeout_ms;
	__u32 safe_point_cycles;	/* out: measured pause -> quiesced */
	__u32 _pad;
};

struct zsched_ctx_req {
	__u32 words;
	__u32 _pad;
	__u32 __user *data;
};

#define ZSCHED_IOC_MAGIC 'Z'

#define ZSCHED_IOC_INFO      _IOR(ZSCHED_IOC_MAGIC, 0x01, struct zsched_info)
#define ZSCHED_IOC_BUF_ALLOC _IOWR(ZSCHED_IOC_MAGIC, 0x02, struct zsched_buf_req)
#define ZSCHED_IOC_BUF_FREE  _IO(ZSCHED_IOC_MAGIC, 0x03)
#define ZSCHED_IOC_BUF_SYNC  _IOW(ZSCHED_IOC_MAGIC, 0x04, struct zsched_sync_req)
#define ZSCHED_IOC_SUBMIT    _IOW(ZSCHED_IOC_MAGIC, 0x05, struct zsched_job)
#define ZSCHED_IOC_WAIT      _IOWR(ZSCHED_IOC_MAGIC, 0x06, struct zsched_wait_req)
#define ZSCHED_IOC_PREEMPT   _IOWR(ZSCHED_IOC_MAGIC, 0x07, struct zsched_preempt_req)
#define ZSCHED_IOC_CTX_READ  _IOWR(ZSCHED_IOC_MAGIC, 0x08, struct zsched_ctx_req)
#define ZSCHED_IOC_CTX_WRITE _IOW(ZSCHED_IOC_MAGIC, 0x09, struct zsched_ctx_req)

#endif /* ZSCHED_ABI_H */
