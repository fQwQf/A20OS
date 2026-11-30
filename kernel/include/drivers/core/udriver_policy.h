/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _DRIVERS_CORE_UDRIVER_POLICY_H
#define _DRIVERS_CORE_UDRIVER_POLICY_H

#include "core/types.h"

/* One boot-policy window that authorizes a user-space driver MMIO range.
 * The table is populated by board configuration and a20.driver.window=
 * bootargs; it is append-only after boot. */
struct udriver_policy_window {
    uint64_t base;
    uint64_t size;
    uint8_t user_owned;
    uint8_t probe_virtio;
};

int udriver_policy_add_window(uint64_t base, uint64_t size,
                              uint8_t user_owned, uint8_t probe_virtio);
/* Return 1 and copy the first window containing [phys, phys+size). */
int udriver_policy_find(uint64_t phys, uint64_t size,
                        struct udriver_policy_window *out);
/* Copy every window into a newly allocated array.  Returns the count (0 for
 * an empty table), or a negative errno.  The caller frees @out with kfree(). */
int udriver_policy_snapshot(struct udriver_policy_window **out);

#endif /* _DRIVERS_CORE_UDRIVER_POLICY_H */
