/*
 * zsched — built-in backend registration.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "sim.h"
#include "zsched/backend.h"

#ifdef ZS_WITH_MMIO
const zs_backend_ops_t *zs_backend_mmio(void);
#endif

void zs_backend_register_builtin(void)
{
    /* Idempotent: a duplicate registration returns ZS_ERR_BUSY, ignored. */
    (void)zs_backend_register(zs_backend_sim());
#ifdef ZS_WITH_MMIO
    (void)zs_backend_register(zs_backend_mmio());
#endif
}
