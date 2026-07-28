/*
 * zsched — simulated backend interface.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZSCHED_BACKENDS_SIM_H
#define ZSCHED_BACKENDS_SIM_H

#include <stdint.h>

#include "zsched/backend.h"

/** Opcodes understood by the simulated accelerators. */
enum {
    ZS_SIM_OP_COPY = 0,  /**< out[i] = in[i] + params[0] (stateless) */
    ZS_SIM_OP_SCALE = 1, /**< out[i] = in[i] * params[0] (stateless) */
    ZS_SIM_OP_SUM = 2,   /**< 64-bit running sum -> out[0..1] (stateful) */
    ZS_SIM_OP_CRC = 3,   /**< running CRC32 -> out[0] (stateful) */
};

const zs_backend_ops_t *zs_backend_sim(void);

/**
 * Golden reference. Tests compare accelerator output against this, so
 * "correct" is defined in exactly one place for both preempted and
 * uninterrupted runs.
 */
void zs_sim_reference(uint32_t opcode, const uint32_t *in, uint32_t *out,
                      uint64_t units, uint32_t param);

#endif /* ZSCHED_BACKENDS_SIM_H */
