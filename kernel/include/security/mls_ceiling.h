/*
 * Pure packed-MLS policy helpers, shared by the handle-table implementation and
 * host tests.  No IPC/VFS dependency: only the lattice arithmetic.
 */
#ifndef _SECURITY_MLS_CEILING_H
#define _SECURITY_MLS_CEILING_H

#include "core/types.h"

#define MLS_LEVEL_MAX        7u
#define MLS_LEVEL_MASK       0x7u
#define MLS_CATEGORY_BITS    16u
#define MLS_CATEGORY_MASK    0xFFFFu
#define MLS_CATEGORY_SHIFT   8u

static inline uint32_t mls_pack(uint32_t level, uint32_t categories)
{
    return (level & MLS_LEVEL_MASK) |
           ((categories & MLS_CATEGORY_MASK) << MLS_CATEGORY_SHIFT);
}

static inline uint8_t mls_level(uint32_t packed)
{
    return (uint8_t)(packed & MLS_LEVEL_MASK);
}

static inline uint16_t mls_categories(uint32_t packed)
{
    return (uint16_t)((packed >> MLS_CATEGORY_SHIFT) & MLS_CATEGORY_MASK);
}

/* Does (sl, sc) dominate (ol, oc)? */
static inline int mls_dominates(uint8_t sl, uint16_t sc,
                                uint8_t ol, uint16_t oc)
{
    return sl >= ol && (sc & oc) == oc;
}

/*
 * A raise-only clearance transition is legal only when the requested label
 * dominates the current one and is itself dominated by the creator-fixed
 * ceiling.  Expressed on packed words so level and categories always come
 * from the same snapshot.
 */
static inline int mls_clearance_transition_ok(uint32_t old_clearance,
                                              uint32_t ceiling,
                                              uint32_t requested)
{
    return mls_dominates(mls_level(ceiling), mls_categories(ceiling),
                         mls_level(requested), mls_categories(requested)) &&
           mls_dominates(mls_level(requested), mls_categories(requested),
                         mls_level(old_clearance),
                         mls_categories(old_clearance));
}

#endif /* _SECURITY_MLS_CEILING_H */
