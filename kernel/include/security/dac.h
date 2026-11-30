#ifndef A20_INCLUDE_SECURITY_DAC_H
#define A20_INCLUDE_SECURITY_DAC_H

#include "core/types.h"

/*
 * The single discretionary-access-control algebra for kernel objects.
 *
 * VFS, SysV IPC and POSIX message queues all store the same three facts --
 * owner uid, owner gid and a POSIX permission mask -- but used to each spell
 * out the owner/group/other shift and the supplementary-group test by hand.
 * Every copy that forgot in_group_p() was a silent DAC hole.  Callers now
 * supply their object's identity plus the subject's *already selected*
 * credential view (fsuid/fsgid for filesystem checks, euid/egid for SysV IPC)
 * and this file owns the class selection, group matching and bit test.
 *
 * Capability policy stays with the caller: SEC_DAC bypass is an input, not a
 * capability lookup, because the bypass capability differs by object class
 * (CAP_DAC_OVERRIDE for inodes, CAP_IPC_OWNER/CAP_SYS_ADMIN for IPC).  The
 * caller computes it and this function only decides whether the DAC bits
 * would otherwise grant the request.
 */
#define SEC_DAC_EXEC  0x1u
#define SEC_DAC_WRITE 0x2u
#define SEC_DAC_READ  0x4u

typedef struct sec_dac_cred {
    uint32_t    uid;      /* owner-class subject id (fsuid or euid) */
    uint32_t    gid;      /* group-class primary id (fsgid or egid) */
    const int  *groups;   /* supplementary groups, may be NULL */
    uint32_t    ngroups;
    uint8_t     bypass;   /* caller-evaluated capability bypass */
} sec_dac_cred_t;

/* True when @gid is the primary gid or one of the supplementary groups.
 * The helper exists separately so keyrings and other non-POSIX-bit objects
 * can share the same group set semantics without copying the loop. */
int sec_dac_cred_in_group(const sec_dac_cred_t *cred, uint32_t gid);

/*
 * Return non-zero when @cred may perform @need (SEC_DAC_READ/WRITE/EXEC) on
 * the object identified by the two owner pairs.
 *
 * SysV IPC has both uid/cuid and gid/cgid, and either owner id selects the
 * owner class; filesystems and POSIX mqueues pass the same id twice.  With
 * @owner_only set, only an owner match (or @cred->bypass) is accepted, which
 * is the IPC_SET rule.  A null @cred means kernel context and is treated as
 * uid/gid 0 with no supplementary groups.
 */
int sec_dac_may(const sec_dac_cred_t *cred,
                uint32_t obj_uid, uint32_t obj_cuid,
                uint32_t obj_gid, uint32_t obj_cgid,
                uint32_t mode, uint32_t need, int owner_only);

#endif /* A20_INCLUDE_SECURITY_DAC_H */
