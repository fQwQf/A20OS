#include "proc/resource_ns.h"
#include "syscall_impl.h"
#include "core/version.h"
#include "mm/frame.h"
#include "security/audit.h"

#define LINUX_GRND_NONBLOCK 0x0001U
#define LINUX_GRND_RANDOM   0x0002U
#define LINUX_GRND_INSECURE 0x0004U
#define LINUX_GRND_SUPPORTED \
    (LINUX_GRND_NONBLOCK | LINUX_GRND_RANDOM | LINUX_GRND_INSECURE)

int64_t sys_uname(void *buf) {
    struct uname { char s[65],n[65],r[65],v[65],m[65],d[65]; };
    if (!buf) return -EFAULT;
    struct uname u;
    memset(&u, 0, sizeof(u));
    snprintf(u.s, sizeof(u.s), "%s", A20OS_SYSNAME);
    resource_namespace_t *uts = resource_ns_current(PROCNS_UTS);
    uint64_t irq = spin_lock_irqsave(&uts->lock);
    memcpy(u.n, uts->hostname, sizeof(u.n));
    memcpy(u.d, uts->domainname, sizeof(u.d));
    spin_unlock_irqrestore(&uts->lock, irq);
    snprintf(u.r, sizeof(u.r), "%s", A20OS_RELEASE);
    snprintf(u.v, sizeof(u.v), "%s", A20OS_VERSION_FULL);
    snprintf(u.m, sizeof(u.m), "%s", ARCH_NAME);
    if (copy_to_user(buf, &u, sizeof(u)) < 0) return -EFAULT;
    return 0;
}

int64_t sys_sysinfo(void *info) {
    if (!info) return -EFAULT;
    /* Match musl struct sysinfo layout on 64-bit (total 112 bytes) */
    struct sysinfo_layout {
        uint64_t uptime;
        uint64_t loads[3];
        uint64_t totalram;
        uint64_t freeram;
        uint64_t sharedram;
        uint64_t bufferram;
        uint64_t totalswap;
        uint64_t freeswap;
        uint16_t procs;
        uint16_t pad[3];
        uint64_t totalhigh;
        uint64_t freehigh;
        uint32_t mem_unit;
        uint32_t _pad;
    } si;
    memset(&si, 0, sizeof(si));

    extern size_t frame_free_count(void);
    si.uptime = timer_get_ticks() / TICKS_PER_SEC;
    si.totalram = pfa.total_frames * PAGE_SIZE;
    si.freeram = frame_free_count() * PAGE_SIZE;
    si.bufferram = 0;
    si.sharedram = 0;
#ifdef CONFIG_SWAP
    si.totalswap = total_swap_pages * PAGE_SIZE;
    si.freeswap = nr_swap_pages * PAGE_SIZE;
#else
    si.totalswap = 0;
    si.freeswap = 0;
#endif
    si.procs = 1;
    si.mem_unit = 1;

    if (copy_to_user(info, &si, sizeof(si)) < 0) return -EFAULT;
    return 0;
}

int64_t sys_getgroups(int size, int *list) {
    task_t *t = proc_current();
    int n = t ? t->cred.ngroups : 0;
    if (size < 0) return -EINVAL;
    if (size == 0) return n;
    if (!list) return -EFAULT;
    if (size < n) return -EINVAL;
    if (n <= 0) return n;
    /* Supplementary gids are global ids and leave through the namespace map,
     * like every other id.  A group the namespace cannot represent is
     * reported as the overflow gid rather than as the host's numbering. */
    user_namespace_t *ns = userns_task_own(t);
    int out[MAX_GROUPS];
    for (int i = 0; i < n; i++)
        out[i] = userns_from_kgid(ns, t->cred.groups[i]);
    if (copy_to_user(list, out, (size_t)n * sizeof(int)) < 0)
        return -EFAULT;
    return n;
}

int64_t sys_setgroups(size_t size, const int *list) {
    task_t *t = proc_current();
    if (!t) return -EINVAL;
    user_namespace_t *ns = userns_task_own(t);
    uint64_t f = spin_lock_irqsave(&ns->lock);
    int setgroups_allowed = ns->setgroups_allowed;
    spin_unlock_irqrestore(&ns->lock, f);
    /* Linux's setgroups gate: a creator that wrote "deny" to
     * /proc/<pid>/setgroups has disowned group authority for good, and
     * setgroups(2) is refused from then on. */
    if (!setgroups_allowed) return -EPERM;
    if (!proc_has_cap(t, CAP_SETGID)) return -EPERM;
    if (size > MAX_GROUPS) return -EINVAL;
    if (size && !list) return -EFAULT;
    int tmp[MAX_GROUPS];
    if (size && copy_from_user(tmp, list, size * sizeof(int)) < 0)
        return -EFAULT;
    int kg[MAX_GROUPS];
    for (size_t i = 0; i < size; i++) {
        if (tmp[i] < 0) return -EINVAL;
        kg[i] = userns_to_kgid(ns, tmp[i]);
        if (kg[i] < 0) return -EINVAL;
    }
    for (size_t i = 0; i < size; i++)
        t->cred.groups[i] = kg[i];
    t->cred.ngroups = (int)size;
    sec_audit_log(SEC_AUDIT_SETGROUPS, 0, (uint64_t)size, 0);
    cred_snapshot_publish(t);
    return 0;
}

int64_t sys_umask(int newmask) {
    task_t *t = proc_current();
    if (!t) return 022;
    int old = t->fs.umask;
    t->fs.umask = newmask & 0777;
    return old;
}

/* Linux syslog(2) action numbers. In particular READ_ALL is 3, never CLEAR.
 * Streaming READ/SIZE_UNREAD need a distinct global reader cursor and are
 * explicitly unsupported rather than returning a fake byte count. */
#define LINUX_SYSLOG_ACTION_READ          2
#define LINUX_SYSLOG_ACTION_READ_ALL      3
#define LINUX_SYSLOG_ACTION_READ_CLEAR    4
#define LINUX_SYSLOG_ACTION_CLEAR         5
#define LINUX_SYSLOG_ACTION_CONSOLE_OFF   6
#define LINUX_SYSLOG_ACTION_CONSOLE_ON    7
#define LINUX_SYSLOG_ACTION_CONSOLE_LEVEL 8
#define LINUX_SYSLOG_ACTION_SIZE_UNREAD   9
#define LINUX_SYSLOG_ACTION_SIZE_BUFFER  10

static int syslog_saved_console_level = KLOG_INFO;

/* READ_ALL copies the retained ring without consuming it. A20OS still uses
 * one global severity threshold for console and ring writers. */
static int64_t syslog_read_ring(char *buf, int len, int clear_after)
{
    /* klog_read() fills a kernel buffer, so the payload is staged and handed
     * over in bounded chunks through copy_to_user(). */
    char tmp[256];
    size_t pos = 0;
    int64_t total = 0;
    while ((size_t)total < (size_t)len) {
        size_t want = (size_t)len - (size_t)total;
        if (want > sizeof(tmp)) want = sizeof(tmp);
        size_t cur = pos;
        int n = klog_read(tmp, want, &cur);
        if (n <= 0)
            break;
        if (copy_to_user(buf + total, tmp, (size_t)n) < 0)
            return -EFAULT;
        pos = cur;
        total += n;
    }
    if (clear_after)
        klog_clear();
    return total;
}

int64_t sys_syslog(int type, char *buf, int len) {
    /* OPEN/CLOSE are bookkeeping; every other operation reads the kernel log,
     * clears it, or changes console verbosity.  Linux gates those on CAP_SYSLOG
     * (CAP_SYS_ADMIN also suffices for compatibility).  The old handler let any
     * process dump the ring buffer and silence the console. */
    if (type != 0 && type != 1) {
        task_t *t = proc_current();
        if (!t || (!proc_has_cap(t, CAP_SYSLOG) && !proc_has_cap(t, CAP_SYS_ADMIN)))
            return -EPERM;
    }
    switch (type) {
    case 0: /* CLOSE */
    case 1: /* OPEN */
        return 0;
    case LINUX_SYSLOG_ACTION_READ:
    case LINUX_SYSLOG_ACTION_SIZE_UNREAD:
        return -EOPNOTSUPP;
    case LINUX_SYSLOG_ACTION_SIZE_BUFFER:
        /* Linux returns the buffer capacity, not the bytes currently held. */
        return (int64_t)KLOG_BUF_SIZE;
    case LINUX_SYSLOG_ACTION_CLEAR:
        klog_clear();
        return 0;
    case LINUX_SYSLOG_ACTION_READ_ALL:
    case LINUX_SYSLOG_ACTION_READ_CLEAR:
        if (len < 0) return -EINVAL;
        if (len == 0) return 0;
        if (!buf) return -EFAULT;
        return syslog_read_ring(buf, len,
                                type == LINUX_SYSLOG_ACTION_READ_CLEAR);
    case LINUX_SYSLOG_ACTION_CONSOLE_OFF:
        /* klog_level is a lower bound: nothing is emitted at all once it
         * sits above KLOG_ERR. */
        if (klog_level <= KLOG_ERR)
            syslog_saved_console_level = klog_level;
        klog_level = KLOG_ERR + 1;
        return 0;
    case LINUX_SYSLOG_ACTION_CONSOLE_ON:
        klog_level = syslog_saved_console_level;
        return 0;
    case LINUX_SYSLOG_ACTION_CONSOLE_LEVEL: {
        if (len < 0 || len > 8) return -EINVAL;
        klog_level = len == 0 ? KLOG_ERR + 1 :
                     len <= 4 ? KLOG_ERR : len <= 6 ? KLOG_WARN :
                     len == 7 ? KLOG_INFO : KLOG_DEBUG;
        return 0;
    }
    default:
        return -EINVAL;
    }
}

/* ============================================================
 * Random / Misc
 * ============================================================ */

int64_t sys_getrandom(void *buf, size_t len, unsigned int flags) {
    if (flags & ~LINUX_GRND_SUPPORTED)
        return -EINVAL;
    if ((flags & (LINUX_GRND_RANDOM | LINUX_GRND_INSECURE)) ==
        (LINUX_GRND_RANDOM | LINUX_GRND_INSECURE))
        return -EINVAL;
    if (!len) return 0;
    if (!buf) return -EFAULT;
    uint8_t tmp[128];
    size_t done = 0;
    while (done < len) {
        size_t chunk = len - done > sizeof(tmp) ? sizeof(tmp) : len - done;
        random_fill(tmp, chunk);
        /* A later fault must not hide the bytes already returned to userland. */
        if (copy_to_user((char*)buf + done, tmp, chunk) < 0)
            return done ? (int64_t)done : -EFAULT;
        done += chunk;
    }
    return (int64_t)len;
}
