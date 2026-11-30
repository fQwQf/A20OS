#ifndef _IPC_MLS_H
#define _IPC_MLS_H

/*
 * Multi-level security (Bell-LaPadula) labels for the Native handle table.
 *
 * A label is an 8-level classification plus a 16-bit category set.  The
 * original ABI exposed three levels (L/M/H); levels 0..2 keep their old
 * meaning and 3..7 extend the lattice without changing existing callers.
 *
 * Dominance: A dominates B when A's level is at least B's and A's category
 * set contains every category in B's.
 *   - read-class rights require the subject to dominate the object
 *     (no read up);
 *   - write-class rights require the object to dominate the subject
 *     (no write down);
 *   - requesting both directions requires equality, because no level except
 *     the same one can dominate in both directions.
 *
 * The packed form is what the legacy `label` field of the security syscalls
 * carries: low 3 bits level, bits 8..23 categories.
 */

#include "core/types.h"
#include "security/mls_ceiling.h"
#include "ipc/ipc.h"

/* Rights that observe object state.  CONTROL/ADMIN are management rights:
 * managing a lower object is read-like, managing a higher one is not. */
#define MLS_READ_RIGHTS  (A20_RIGHT_READ | A20_RIGHT_EXEC | A20_RIGHT_STAT | \
                          A20_RIGHT_SEEK | A20_RIGHT_MAP | A20_RIGHT_WAIT | \
                          A20_RIGHT_CONNECT | A20_RIGHT_ACCEPT | \
                          A20_RIGHT_CONTROL | A20_RIGHT_ADMIN)
/* Rights that change object state. */
#define MLS_WRITE_RIGHTS (A20_RIGHT_WRITE | A20_RIGHT_SIGNAL)

/* May a subject at (sl, sc) exercise `rights` on an object at (ol, oc)? */
static inline int mls_access_ok(uint8_t sl, uint16_t sc,
                                uint8_t ol, uint16_t oc, uint64_t rights)
{
    uint64_t read = rights & MLS_READ_RIGHTS;
    uint64_t write = rights & MLS_WRITE_RIGHTS;
    if (!read && !write)
        return 1;
    if (read && write)
        return sl == ol && sc == oc;
    if (read)
        return mls_dominates(sl, sc, ol, oc);
    return mls_dominates(ol, oc, sl, sc);
}

/* Same check when the subject side is a packed clearance word.  Taking one
 * packed value keeps level and categories from two different updates. */
static inline int mls_clearance_access_ok(uint32_t clearance,
                                          uint8_t ol, uint16_t oc,
                                          uint64_t rights)
{
    return mls_access_ok(mls_level(clearance), mls_categories(clearance),
                         ol, oc, rights);
}

#endif /* _IPC_MLS_H */
