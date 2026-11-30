/* Host tests for the four-level Biba no-write-up rule. */
#include <assert.h>
#include <stdio.h>

#include "security/biba.h"

int main(void)
{
    for (uint32_t sender = 0; sender <= A20_INTEGRITY_MAX; sender++) {
        for (uint32_t receiver = 0; receiver <= A20_INTEGRITY_MAX;
             receiver++) {
            int expected = sender >= receiver;
            assert(biba_may_write(sender, receiver) == expected);
        }
    }
    /* Explicit boundary cases: untrusted cannot inject into trusted or
     * critical channels, but trusted may write down. */
    assert(!biba_may_write(0, 1));
    assert(!biba_may_write(0, 3));
    assert(biba_may_write(2, 1));
    assert(biba_may_write(3, 0));
    assert(biba_may_write(2, 2));
    printf("BIBA_INTEGRITY_HOST: PASS\n");
    return 0;
}
