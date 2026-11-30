/*
 * Lightweight Biba/LOMAC integrity lattice for Native channels.
 *
 * Four levels (0..3): 0 = untrusted, 1 = ordinary, 2 = trusted service,
 * 3 = critical.  The only enforced rule is Biba "no write up": a task may
 * inject data into an endpoint only when its integrity is at least the
 * endpoint peer's integrity.  Confidentiality remains the separate BLP
 * clearance lattice.
 */
#ifndef _SECURITY_BIBA_H
#define _SECURITY_BIBA_H

#include "core/types.h"

#define A20_INTEGRITY_MAX 3u

static inline int biba_may_write(uint32_t sender_integrity,
                                 uint32_t receiver_integrity)
{
    return sender_integrity >= receiver_integrity;
}

#endif /* _SECURITY_BIBA_H */
