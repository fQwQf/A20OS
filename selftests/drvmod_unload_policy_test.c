/* Host test for the user-initiated drvmod unload contract.
 *
 * Internal-ABI packages are permanently resident; only packages that opt
 * into the managed SDK unload contract may be removed from user space.
 */
#include "drvmod/unload_policy.h"

#include <assert.h>
#include <stdio.h>

int main(void)
{
    assert(drvmod_user_unload_policy(true) == 0);
    assert(drvmod_user_unload_policy(false) == -EBUSY);
    printf("DRVMOD_UNLOAD_POLICY_TEST: PASS\n");
    return 0;
}
