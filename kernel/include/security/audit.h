#ifndef A20_INCLUDE_SECURITY_AUDIT_H
#define A20_INCLUDE_SECURITY_AUDIT_H

#include "core/types.h"
#include "proc/proc.h"

/*
 * Bounded, read-only security audit queue.
 *
 * The kernel records credential transitions, exec, capability changes and
 * mandatory-access denials here.  The queue is a fixed ring: a slow reader
 * loses old records but can observe the loss through the read cursor, and no
 * allocation happens on the security path.  The Native
 * a20_security_audit_read syscall is the consumer interface; reads require
 * CAP_AUDIT_READ (or CAP_SYS_ADMIN), so the log does not become an
 * unprivileged credential oracle and an euid-0 task that dropped its
 * capabilities cannot keep reading it.
 */
#define SEC_AUDIT_RING_SIZE 256

/* Event classes.  The numeric values are ABI: a consumer may match them. */
#define SEC_AUDIT_CRED_SETUID    1
#define SEC_AUDIT_CRED_SETGID    2
#define SEC_AUDIT_CRED_SETREUID  3
#define SEC_AUDIT_CRED_SETREGID  4
#define SEC_AUDIT_CRED_SETRESUID 5
#define SEC_AUDIT_CRED_SETRESGID 6
#define SEC_AUDIT_CRED_SETFSUID  7
#define SEC_AUDIT_CRED_SETFSGID  8
#define SEC_AUDIT_CAPSET         9
#define SEC_AUDIT_SETGROUPS      10
#define SEC_AUDIT_EXEC           11
#define SEC_AUDIT_LANDLOCK_DENY  12
#define SEC_AUDIT_MOUNT          13
#define SEC_AUDIT_UMOUNT         14
#define SEC_AUDIT_MODULE_LOAD    15
#define SEC_AUDIT_MODULE_UNLOAD  16
#define SEC_AUDIT_KEXEC          17
#define SEC_AUDIT_PTRACE         18
#define SEC_AUDIT_USERNS_MAP     19
#define SEC_AUDIT_NETFILTER      20

/* SEC_AUDIT_NETFILTER arg0 operation codes (ABI-stable). */
#define SEC_AUDIT_NETFILTER_DENIED       0u
#define SEC_AUDIT_NETFILTER_FILTER_RESET 1u
#define SEC_AUDIT_NETFILTER_FILTER_ADD   2u
#define SEC_AUDIT_NETFILTER_FILTER_DEL   3u
#define SEC_AUDIT_NETFILTER_NAT_RESET    4u
#define SEC_AUDIT_NETFILTER_NAT_ADD      5u
#define SEC_AUDIT_NETFILTER_NAT_DEL      6u
#define SEC_AUDIT_NETFILTER_CT_FLUSH     7u
#define SEC_AUDIT_NETFILTER_CT_ENABLE    8u
#define SEC_AUDIT_NETFILTER_CT_TIMEOUT   9u
#define SEC_AUDIT_NETFILTER_CT_INJECT    10u

/* Event argument conventions (ABI for consumers):
 * - MOUNT:          arg0 = target path hash, arg1 = filesystem-type hash.
 * - UMOUNT:         arg0 = target path hash, arg1 = umount flags.
 * - MODULE_LOAD:    arg0 = image length (init_module) or path hash
 *                   (finit_module), arg1 = module flags.
 * - MODULE_UNLOAD:  arg0 = module-name hash, arg1 = flags.
 * - KEXEC:          arg0 = 0 load_segments / 1 load_file / 2 execute,
 *                   arg1 = flags or reboot command.
 * - PTRACE:         arg0 = request, arg1 = target pid.
 * - USERNS_MAP:     arg0 = target pid, arg1 = flags in bits 16/32 plus the
 *                   extent count (or the setgroups decision in bit 0).
 * - NETFILTER:      arg0 = operation code above, arg1 = index/parameter.
 */

typedef struct sec_audit_event {
    uint64_t seq;
    uint64_t timestamp;
    uint32_t type;
    int32_t  result;
    int32_t  pid;
    uint32_t uid;
    uint32_t euid;
    uint32_t loginuid;
    uint32_t _pad;
    uint64_t cap_effective;
    uint64_t arg0;
    uint64_t arg1;
} sec_audit_event_t;

/* Record one event.  Safe from any syscall context; never sleeps. */
void sec_audit_log(uint32_t type, int32_t result, uint64_t arg0,
                   uint64_t arg1);

/* Stable non-reversible correlator for user-supplied names/paths.  The ring
 * stores hashes, not strings, so it cannot become a filesystem oracle. */
uint64_t sec_audit_hash(const char *s);

/* As above, but hashes a path into arg0 instead of retaining the string. */
void sec_audit_log_path(uint32_t type, int32_t result, const char *path,
                        uint64_t arg1);

/*
 * Copy up to @max events newer than @after_seq into @out in sequence order.
 * @out_lost receives the number of older records the ring dropped before the
 * returned range.  Returns the event count.
 */
uint32_t sec_audit_snapshot(sec_audit_event_t *out, uint32_t max,
                            uint64_t after_seq, uint32_t *out_lost);

/* May @t read the ring?  Evaluated against the immutable credential snapshot
 * in the initial user namespace, so dropped capabilities and ambient grants
 * are both observed. */
int sec_audit_read_allowed(const task_t *t);

#endif /* A20_INCLUDE_SECURITY_AUDIT_H */
