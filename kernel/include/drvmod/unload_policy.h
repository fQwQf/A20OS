/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _DRVMOD_UNLOAD_POLICY_H
#define _DRVMOD_UNLOAD_POLICY_H

#include "core/errno.h"
#include "core/types.h"

/* Internal-ABI packages have no managed-unload contract and may register
 * arbitrary kernel callbacks.  Their image is therefore permanent for the
 * boot.  Only packages that explicitly declare A20_DRIVER_FLAG_UNLOADABLE
 * (SDK v1/v2 managed imports) may be removed from user space.
 *
 * Loader-internal rollback after a failed entry is not a user unload and does
 * not use this policy. */
static inline int drvmod_user_unload_policy(bool unloadable)
{
    return unloadable ? 0 : -EBUSY;
}

#endif /* _DRVMOD_UNLOAD_POLICY_H */
