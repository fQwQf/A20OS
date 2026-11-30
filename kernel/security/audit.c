/*
 * Security audit ring.  See include/security/audit.h for the contract.
 *
 * The security paths that call sec_audit_log() hold no sleeping locks: the
 * ring is IRQ-safe and allocation-free, so a credential transition can never
 * fail because the audit consumer is slow or has not drained the queue.
 */
#include "security/audit.h"

#include "core/lock.h"
#include "core/string.h"
#include "core/timer.h"
#include "proc/proc.h"

static sec_audit_event_t g_audit_ring[SEC_AUDIT_RING_SIZE];
static spinlock_t g_audit_lock = SPINLOCK_INIT;
static uint64_t g_audit_seq;

uint64_t sec_audit_hash(const char *s)
{
    /* FNV-1a: the audit consumer only needs a stable correlator, and storing
     * the full path would turn the ring into a filesystem-information leak. */
    uint64_t h = 1469598103934665603ULL;
    if (!s)
        return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    return h;
}

void sec_audit_log(uint32_t type, int32_t result, uint64_t arg0,
                   uint64_t arg1)
{
    sec_audit_event_t e;
    memset(&e, 0, sizeof(e));
    task_t *t = proc_current();
    e.timestamp = timer_get_ticks();
    e.type = type;
    e.result = result;
    if (t) {
        /* Audit attribution must use the same immutable snapshot as every
         * authorization decision.  A fail-closed task has no trustworthy
         * identity; mark the ids invalid instead of reporting stale or
         * half-updated live fields as root. */
        sec_cred_t *sc = task_cred_snapshot(t);
        e.pid = t->pid;
        if (sc) {
            e.uid = (uint32_t)sc->v.uid;
            e.euid = (uint32_t)sc->v.euid;
            e.cap_effective = sc->v.cap_effective;
        } else {
            e.uid = (uint32_t)-1;
            e.euid = (uint32_t)-1;
        }
        e.loginuid = __atomic_load_n(&t->loginuid, __ATOMIC_RELAXED);
    } else {
        e.loginuid = A20_LOGINUID_UNSET;
    }
    e.arg0 = arg0;
    e.arg1 = arg1;

    uint64_t flags = spin_lock_irqsave(&g_audit_lock);
    e.seq = ++g_audit_seq;
    g_audit_ring[e.seq % SEC_AUDIT_RING_SIZE] = e;
    spin_unlock_irqrestore(&g_audit_lock, flags);
}

void sec_audit_log_path(uint32_t type, int32_t result, const char *path,
                        uint64_t arg1)
{
    sec_audit_log(type, result, sec_audit_hash(path), arg1);
}

uint32_t sec_audit_snapshot(sec_audit_event_t *out, uint32_t max,
                            uint64_t after_seq, uint32_t *out_lost)
{
    uint32_t count = 0;
    uint32_t lost = 0;
    if (out_lost)
        *out_lost = 0;
    if (!out || max == 0)
        return 0;

    uint64_t flags = spin_lock_irqsave(&g_audit_lock);
    uint64_t last = g_audit_seq;
    uint64_t first = last >= SEC_AUDIT_RING_SIZE
                         ? last - SEC_AUDIT_RING_SIZE + 1 : 1;
    if (after_seq >= last)
        goto out;
    uint64_t want = after_seq + 1;
    if (want < first) {
        lost = (uint32_t)(first - want);
        want = first;
    }
    while (want <= last && count < max) {
        out[count++] = g_audit_ring[want % SEC_AUDIT_RING_SIZE];
        want++;
    }
out:
    spin_unlock_irqrestore(&g_audit_lock, flags);
    if (out_lost)
        *out_lost = lost;
    return count;
}

int sec_audit_read_allowed(const task_t *t)
{
    if (!t)
        return 0;
    /* CAP_AUDIT_READ is the least-privilege grant.  CAP_SYS_ADMIN keeps the
     * administrator path usable for a task that narrowed its capability set
     * but still administers the machine; both are checked in the initial
     * user namespace, because the ring is global. */
    return proc_has_cap(t, CAP_AUDIT_READ) ||
           proc_has_cap(t, CAP_SYS_ADMIN);
}
