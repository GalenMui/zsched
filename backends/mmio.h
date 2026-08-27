/*
 * zsched -- Linux driver/MMIO backend and injectable transport.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZSCHED_BACKENDS_MMIO_H
#define ZSCHED_BACKENDS_MMIO_H

#include <stddef.h>
#include <sys/types.h>

#include "zsched/backend.h"

#define ZS_MMIO_DEVICE_ENV "ZSCHED_DEVICE"
#define ZS_MMIO_DEFAULT_DEVICE "/dev/zsched"
#define ZS_MMIO_ACCEL "scan0"
#define ZS_MMIO_CONTEXT_MAGIC 0x5A534333u
#define ZS_MMIO_CONTEXT_VERSION 1u

enum {
    ZS_MMIO_OP_SUM = 2,
    ZS_MMIO_OP_CRC = 3,
};

typedef struct zs_mmio_context_v1 {
    uint32_t magic;
    uint32_t version;
    uint32_t accel_id;
    uint32_t queue_id;
    uint64_t cmd_id;
    uint32_t opcode;
    uint32_t work_count;
    uint64_t progress;
    uint32_t checksum;
    uint32_t reserved[5];
} zs_mmio_context_v1_t;

/* Injectable only so the real backend can be tested without /dev/zsched. */
typedef struct zs_mmio_transport {
    int (*open_fn)(const char *path, int flags);
    int (*close_fn)(int fd);
    int (*ioctl_fn)(int fd, unsigned long request, void *arg);
    void *(*mmap_fn)(void *addr, size_t length, int prot, int flags, int fd,
                    off_t offset);
    int (*munmap_fn)(void *addr, size_t length);
} zs_mmio_transport_t;

const zs_backend_ops_t *zs_backend_mmio(void);

/** MT-unsafe; call before creating a runtime. NULL restores real syscalls. */
void zs_mmio_set_transport_for_test(const zs_mmio_transport_t *transport);

#endif /* ZSCHED_BACKENDS_MMIO_H */
