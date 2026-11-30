/*
 * Host-side unit tests for the kernel's universal DAC algebra.
 *
 * Build and run (from the repository root):
 *   cc -std=gnu11 -Wall -Wextra -Werror -I kernel/include \
 *      kernel/security/dac.c user/tests/test_dac_host.c -o /tmp/a20-dac-test
 *   /tmp/a20-dac-test
 *
 * The kernel's in-guest tests cover the same rules through real SysV IPC
 * objects; this test pins the pure helper so a future refactor cannot quietly
 * change owner/group/other precedence, supplementary-group handling, the
 * SysV cuid/cgid aliases, or the owner-only IPC_SET rule.
 */
#include <assert.h>
#include <stdio.h>

#include "security/dac.h"

int main(void)
{
    int groups[] = { 200, 300 };
    sec_dac_cred_t owner = {
        .uid = 1000, .gid = 100, .groups = groups, .ngroups = 2
    };
    sec_dac_cred_t member = {
        .uid = 1001, .gid = 100, .groups = groups, .ngroups = 2
    };

    /* The owner class wins over every group/other bit. */
    assert(sec_dac_may(&owner, 1000, 1000, 100, 100, 0600,
                       SEC_DAC_READ, 0));
    assert(sec_dac_may(&owner, 1000, 1000, 100, 100, 0600,
                       SEC_DAC_WRITE, 0));
    assert(!sec_dac_may(&owner, 1000, 1000, 100, 100, 0400,
                        SEC_DAC_WRITE, 0));

    /* Primary and supplementary groups both select the group class. */
    assert(sec_dac_may(&member, 1000, 1000, 100, 100, 0040,
                       SEC_DAC_READ, 0));
    assert(sec_dac_may(&member, 1000, 1000, 200, 200, 0040,
                       SEC_DAC_READ, 0));
    assert(sec_dac_may(&member, 1000, 1000, 300, 300, 0040,
                       SEC_DAC_READ, 0));

    /* A foreign gid falls through to the other class. */
    assert(sec_dac_may(&member, 1000, 1000, 400, 400, 0004,
                       SEC_DAC_READ, 0));
    assert(!sec_dac_may(&member, 1000, 1000, 400, 400, 0040,
                        SEC_DAC_READ, 0));

    /* SysV keeps both creator and current owner ids; either selects owner. */
    assert(sec_dac_may(&owner, 99, 1000, 99, 100, 0600,
                       SEC_DAC_WRITE, 0));
    assert(sec_dac_may(&member, 99, 99, 99, 200, 0040,
                       SEC_DAC_READ, 0));

    /* IPC_SET is owner-only: a group grant is not enough. */
    assert(!sec_dac_may(&member, 99, 99, 200, 200, 0060,
                        SEC_DAC_WRITE, 1));
    assert(sec_dac_may(&owner, 1000, 99, 200, 200, 0000,
                       SEC_DAC_WRITE, 1));

    /* Privileged callers pass an already-evaluated bypass. */
    member.bypass = 1;
    assert(sec_dac_may(&member, 7, 8, 9, 10, 0000,
                       SEC_DAC_WRITE, 1));

    /* No current task: uid/gid 0, no supplementary list. */
    assert(sec_dac_may(0, 0, 0, 0, 0, 0600, SEC_DAC_WRITE, 0));
    assert(!sec_dac_may(0, 0, 0, 0, 0, 0000, SEC_DAC_READ, 0));

    puts("A20_DAC_HOST_TEST: PASS");
    return 0;
}
