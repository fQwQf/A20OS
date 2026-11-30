/* Host tests for the packed MLS clearance-ceiling policy. */
#include <assert.h>
#include <stdio.h>

#include "security/mls_ceiling.h"

int main(void)
{
    const uint32_t top = mls_pack(MLS_LEVEL_MAX, MLS_CATEGORY_MASK);
    const uint32_t zero = mls_pack(0, 0);

    /* Default ceiling admits every legal raise. */
    assert(mls_clearance_transition_ok(zero, top, mls_pack(7, 0xFFFF)));
    assert(mls_clearance_transition_ok(mls_pack(1, 0x3), top,
                                       mls_pack(7, 0xFFFF)));

    /* A level ceiling stops an over-level raise even with no categories. */
    uint32_t ceiling = mls_pack(3, 0);
    assert(mls_clearance_transition_ok(zero, ceiling, mls_pack(3, 0)));
    assert(!mls_clearance_transition_ok(zero, ceiling, mls_pack(4, 0)));

    /* Category ceilings are dominance sets, not a bit-count limit. */
    ceiling = mls_pack(3, 0x5);
    assert(mls_clearance_transition_ok(zero, ceiling, mls_pack(2, 0x4)));
    assert(mls_clearance_transition_ok(zero, ceiling, mls_pack(2, 0x1)));
    assert(mls_clearance_transition_ok(zero, ceiling, mls_pack(3, 0x5)));
    assert(!mls_clearance_transition_ok(zero, ceiling, mls_pack(2, 0x2)));
    assert(!mls_clearance_transition_ok(zero, ceiling, mls_pack(4, 0x5)));

    /* The raise-only property is independent of the ceiling. */
    assert(!mls_clearance_transition_ok(mls_pack(3, 0x5), top,
                                        mls_pack(2, 0x5)));
    assert(!mls_clearance_transition_ok(mls_pack(3, 0x5), top,
                                        mls_pack(3, 0x1)));
    assert(mls_clearance_transition_ok(mls_pack(3, 0x5), top,
                                       mls_pack(3, 0x7)));

    /* Creation may narrow the supervisor's ceiling but never widen it. */
    assert(mls_dominates(3, 0x5, 2, 0x1));
    assert(!mls_dominates(2, 0, 3, 0));
    assert(!mls_dominates(2, 0, 2, 0x1));

    printf("MLS_CEILING_HOST: PASS\n");
    return 0;
}
