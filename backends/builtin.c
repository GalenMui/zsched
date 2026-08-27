/*
 * zsched — built-in backend registration.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "sim.h"
#if ZS_WITH_MMIO
#include "mmio.h"
#endif
#include "zsched/backend.h"

void zs_backend_register_builtin(void)
{
    /* Idempotent: a duplicate registration returns ZS_ERR_BUSY, ignored. */
    (void)zs_backend_register(zs_backend_sim());
#if ZS_WITH_MMIO
    (void)zs_backend_register(zs_backend_mmio());
#endif
}
