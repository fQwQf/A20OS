/*
 * Universal POSIX DAC algebra.  See include/security/dac.h for the contract.
 *
 * This file is deliberately free of task, VFS and IPC types: it is pure
 * decision logic over caller-supplied credential and object snapshots, so the
 * same function is used from the Linux VFS, both SysV IPC families and POSIX
 * message queues without any of them reimplementing the mode shifts.
 */
#include "security/dac.h"

int sec_dac_cred_in_group(const sec_dac_cred_t *cred, uint32_t gid)
{
    if (!cred)
        return gid == 0;
    if (cred->gid == gid)
        return 1;
    if (!cred->groups)
        return 0;
    for (uint32_t i = 0; i < cred->ngroups; i++) {
        if ((uint32_t)cred->groups[i] == gid)
            return 1;
    }
    return 0;
}

int sec_dac_may(const sec_dac_cred_t *cred,
                uint32_t obj_uid, uint32_t obj_cuid,
                uint32_t obj_gid, uint32_t obj_cgid,
                uint32_t mode, uint32_t need, int owner_only)
{
    /* No current task means kernel context: the historic convention is
     * uid/gid 0 with no supplementary groups. */
    uint32_t subject_uid = cred ? cred->uid : 0;

    if (need == 0)
        return 1;
    if (cred && cred->bypass)
        return 1;
    if (owner_only)
        return subject_uid == obj_uid || subject_uid == obj_cuid;

    uint32_t shift;
    if (subject_uid == obj_uid || subject_uid == obj_cuid)
        shift = 6;
    else if (sec_dac_cred_in_group(cred, obj_gid) ||
             sec_dac_cred_in_group(cred, obj_cgid))
        shift = 3;
    else
        shift = 0;

    return ((mode >> shift) & need) == need;
}
