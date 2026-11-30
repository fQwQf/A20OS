/*
 * auditd — minimal read-only security audit consumer.
 *
 * The service is spawned with exactly CAP_AUDIT_READ in its effective,
 * permitted and bounding sets.  It reads the kernel's bounded audit ring
 * through A20_SYS_security_audit_read and appends one text line per event to
 * /var/log/a20-audit.log (mode 0600, append-only by convention).  If the log
 * cannot be opened it falls back to the inherited stdout handle (the serial
 * console under svcmgr), so audit records are never silently discarded.
 *
 * It deliberately owns no other capability: uid 0 lets it create its own
 * 0600 log as the file owner, and no filesystem path beyond that log is
 * writable by this principal.
 */
#include "liba20rt/a20_sdk.h"
#include "liba20rt/crt0_a20.h"

#define AUDIT_LOG_PATH "/var/log/a20-audit.log"
#define AUDIT_BATCH    16u

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

static a20_handle_t g_out = A20_HANDLE_NULL;
static a20_handle_t g_log = A20_HANDLE_NULL;

static uint32_t slen(const char *s)
{
    uint32_t n = 0;
    while (s[n]) n++;
    return n;
}

static void put(a20_handle_t h, const char *s, uint32_t len)
{
    uint64_t wrote = 0;
    a20_hdl_write_buf(h, s, len, &wrote);
}

static void put_str(a20_handle_t h, const char *s)
{
    put(h, s, slen(s));
}

static char *append_str(char *p, const char *s)
{
    while (*s)
        *p++ = *s++;
    return p;
}

static char *append_u64(char *p, uint64_t v)
{
    char tmp[24];
    int i = 24;
    if (!v)
        tmp[--i] = '0';
    while (v) {
        tmp[--i] = (char)('0' + v % 10);
        v /= 10;
    }
    while (i < 24)
        *p++ = tmp[i++];
    return p;
}

static char *append_hex(char *p, uint64_t v)
{
    static const char digits[] = "0123456789abcdef";
    char tmp[18];
    int i = 18;
    if (!v)
        tmp[--i] = '0';
    while (v) {
        tmp[--i] = digits[v & 0xf];
        v >>= 4;
    }
    while (i < 18)
        *p++ = tmp[i++];
    return p;
}

static char *append_i32(char *p, int32_t v)
{
    if (v < 0) {
        *p++ = '-';
        return append_u64(p, (uint64_t)(-(int64_t)v));
    }
    return append_u64(p, (uint64_t)v);
}

static void ensure_dir(const char *path)
{
    a20_path_create_args_t a;
    a20_memset(&a, 0, sizeof(a));
    a.dir = A20_HANDLE_NULL;
    a.type = 1;
    a.mode = 0755;
    a.path = (uint64_t)(uintptr_t)path;
    a.path_len = slen(path);
    if (a20_path_create(&a) == A20_OK)
        a20_hdl_close(a.out_handle);
}

static a20_handle_t open_log(void)
{
    a20_path_open_args_t a;
    a20_memset(&a, 0, sizeof(a));
    a.dir = A20_HANDLE_NULL;
    a.flags = A20_PATH_OPEN_WRONLY | A20_PATH_OPEN_CREATE |
              A20_PATH_OPEN_APPEND;
    a.mode = 0600;
    a.rights = A20_RIGHT_WRITE | A20_RIGHT_STAT | A20_RIGHT_SEEK |
               A20_RIGHT_DUP;
    a.path = (uint64_t)(uintptr_t)AUDIT_LOG_PATH;
    a.path_len = slen(AUDIT_LOG_PATH);
    if (a20_path_open(&a) != A20_OK)
        return A20_HANDLE_NULL;
    /* Tighten a pre-existing file as well; the owning uid may chmod it
     * without CAP_FOWNER.  Failure is non-fatal: the path is still 0600 for
     * a newly created file. */
    (void)a20_hdl_set_meta(a.out_handle, A20_SET_META_MODE, 0600, 0);
    return a.out_handle;
}

static void write_record(const char *line, uint32_t len)
{
    uint64_t wrote = 0;
    if (g_log != A20_HANDLE_NULL &&
        a20_hdl_write_buf(g_log, line, len, &wrote) >= 0 &&
        wrote == len)
        return;
    if (g_log != A20_HANDLE_NULL && g_log != g_out) {
        a20_hdl_close(g_log);
        g_log = g_out;
        put_str(g_out, "auditd: log write failed, using stdout\n");
        put(g_out, line, len);
        return;
    }
    put(g_out, line, len);
}

static void emit_event(const a20_audit_event_t *e)
{
    char line[320];
    char *p = line;
    p = append_str(p, "audit seq=");
    p = append_u64(p, e->seq);
    p = append_str(p, " ts=");
    p = append_u64(p, e->timestamp);
    p = append_str(p, " type=");
    p = append_u64(p, e->type);
    p = append_str(p, " result=");
    p = append_i32(p, e->result);
    p = append_str(p, " pid=");
    p = append_i32(p, e->pid);
    p = append_str(p, " uid=");
    p = append_u64(p, e->uid);
    p = append_str(p, " euid=");
    p = append_u64(p, e->euid);
    p = append_str(p, " loginuid=");
    p = append_u64(p, e->loginuid);
    p = append_str(p, " caps=");
    p = append_hex(p, e->cap_effective);
    p = append_str(p, " a0=");
    p = append_hex(p, e->arg0);
    p = append_str(p, " a1=");
    p = append_hex(p, e->arg1);
    *p++ = '\n';
    write_record(line, (uint32_t)(p - line));
}

static void emit_lost(uint32_t lost)
{
    char line[64];
    char *p = line;
    p = append_str(p, "audit lost=");
    p = append_u64(p, lost);
    *p++ = '\n';
    write_record(line, (uint32_t)(p - line));
}

/* Returns the number of events read, or a negative Native status. */
static int64_t drain_once(uint64_t *after_seq)
{
    a20_audit_event_t events[AUDIT_BATCH];
    a20_audit_read_args_t a;
    a20_memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.version = 1;
    a.events = (uint64_t)(uintptr_t)events;
    a.max_events = AUDIT_BATCH;
    a.flags = 0;
    a.after_seq = *after_seq;

    int64_t st = a20_syscall6(A20_SYS_security_audit_read,
                              (uint64_t)(uintptr_t)&a, 0, 0, 0, 0, 0);
    if (st != A20_OK)
        return st;
    if (a.lost)
        emit_lost(a.lost);
    for (uint32_t i = 0; i < a.count && i < AUDIT_BATCH; i++) {
        emit_event(&events[i]);
        *after_seq = events[i].seq;
    }
    return a.count;
}

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    a20_start_info_t *si = a20_get_start_info();
    g_out = si ? si->stdout_handle : A20_HANDLE_NULL;
    if (g_out == A20_HANDLE_NULL)
        return 90;

    int drain = argc >= 2 && argv[1] && argv[1][0] == '-' &&
                argv[1][1] == '-' && argv[1][2] == 'd';

    ensure_dir("/var");
    ensure_dir("/var/log");
    g_log = open_log();
    if (g_log == A20_HANDLE_NULL) {
        g_log = g_out;
        put_str(g_out, "auditd: cannot open ");
        put_str(g_out, AUDIT_LOG_PATH);
        put_str(g_out, ", using stdout\n");
    }

    uint64_t after_seq = 0;
    if (drain) {
        /* One-shot mode for the QEMU gate: consume the current ring and exit. */
        for (uint32_t batch = 0; batch < 16; batch++) {
            int64_t n = drain_once(&after_seq);
            if (n < 0) {
                put_str(g_out, "auditd: audit_read failed\n");
                return 3;
            }
            if (n == 0)
                break;
        }
        put_str(g_out, "AUDITD: DRAIN PASS\n");
        return 0;
    }

    for (;;) {
        int64_t n = drain_once(&after_seq);
        if (n < 0) {
            put_str(g_out, "auditd: audit_read failed\n");
            return 3;
        }
        if (n == 0) {
            a20_time_t nap = { .secs = 0, .nsecs = 500 * 1000 * 1000 };
            a20_thread_sleep(nap);
        }
    }
}
