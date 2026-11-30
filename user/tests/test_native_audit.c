/*
 * Audit-trail conformance.
 *
 * The parent triggers a failed mount and a netfilter reset, then spawns the
 * auditd consumer with exactly CAP_AUDIT_READ and asks it to drain the ring
 * into /var/log/a20-audit.log.  The log must contain the mount (type=13) and
 * netfilter (type=20) events.  Two further children prove the consumer
 * boundary: caps=0 is denied audit_read, caps=CAP_AUDIT_READ is allowed.
 */
#include "liba20rt/a20_sdk.h"
#include "liba20rt/crt0_a20.h"

#define AUDIT_LOG_PATH "/var/log/a20-audit.log"
#define AUDITD_PATH    "/bin/auditd-rv"
#define AUDIT_CAP      (1ULL << 37)
#define AUDIT_LOG_MAX  8192u

static a20_handle_t g_out = A20_HANDLE_NULL;
static a20_handle_t g_root = A20_HANDLE_NULL;

static uint32_t slen(const char *s)
{
    uint32_t n = 0;
    while (s[n]) n++;
    return n;
}

static int str_eq(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void put(const char *s, uint32_t len)
{
    a20_hdl_write_buf(g_out, s, len, (void *)0);
}

static void put_str(const char *s)
{
    put(s, slen(s));
}

static int fail(int code, const char *msg)
{
    put_str("AUDIT_TRAIL: FAIL ");
    put_str(msg);
    put("\n", 1);
    return code;
}

static a20_status_t make_dir(const char *path)
{
    a20_path_create_args_t a;
    a20_memset(&a, 0, sizeof(a));
    a.dir = A20_HANDLE_NULL;
    a.type = 1;
    a.mode = 0755;
    a.path = (uint64_t)(uintptr_t)path;
    a.path_len = slen(path);
    return a20_path_create(&a);
}

static a20_status_t read_file(const char *path, char *buf, uint64_t cap,
                              uint64_t *out_len)
{
    a20_path_open_args_t a;
    a20_memset(&a, 0, sizeof(a));
    a.dir = A20_HANDLE_NULL;
    a.flags = 0;
    a.rights = A20_RIGHT_READ | A20_RIGHT_STAT | A20_RIGHT_SEEK;
    a.path = (uint64_t)(uintptr_t)path;
    a.path_len = slen(path);
    a20_status_t st = a20_path_open(&a);
    if (st != A20_OK)
        return st;
    uint64_t n = 0;
    st = a20_hdl_read_buf(a.out_handle, buf, cap - 1, &n);
    a20_hdl_close(a.out_handle);
    if (st < 0)
        return st;
    buf[n < cap ? n : cap - 1] = '\0';
    if (out_len)
        *out_len = n;
    return A20_OK;
}

static int contains(const char *hay, uint64_t len, const char *needle)
{
    uint32_t nlen = slen(needle);
    if (nlen == 0 || len < nlen)
        return 0;
    for (uint64_t i = 0; i + nlen <= len; i++) {
        uint32_t j = 0;
        while (j < nlen && hay[i + j] == needle[j]) j++;
        if (j == nlen)
            return 1;
    }
    return 0;
}

static a20_status_t write_netfilter_flush(void)
{
    static const char cmd[] = "flush";
    a20_path_open_args_t a;
    a20_memset(&a, 0, sizeof(a));
    a.dir = A20_HANDLE_NULL;
    a.flags = A20_PATH_OPEN_WRONLY;
    a.rights = A20_RIGHT_WRITE;
    a.path = (uint64_t)(uintptr_t)"/proc/a20/netfilter";
    a.path_len = slen("/proc/a20/netfilter");
    a20_status_t st = a20_path_open(&a);
    if (st != A20_OK)
        return st;
    uint64_t wrote = 0;
    st = a20_hdl_write_buf(a.out_handle, cmd, sizeof(cmd) - 1, &wrote);
    a20_hdl_close(a.out_handle);
    if (st < 0)
        return st;
    return wrote == sizeof(cmd) - 1 ? A20_OK : -A20_ERR_IO;
}

static int probe_audit_read(int expect_ok)
{
    a20_audit_event_t events[4];
    a20_audit_read_args_t a;
    a20_memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.version = 1;
    a.events = (uint64_t)(uintptr_t)events;
    a.max_events = 4;
    a.after_seq = 0;
    int64_t st = a20_syscall6(A20_SYS_security_audit_read,
                              (uint64_t)(uintptr_t)&a, 0, 0, 0, 0, 0);
    if (expect_ok)
        return st == A20_OK ? 0 : 11;
    return st == -A20_ERR_PERM ? 0 : 12;
}

static a20_status_t spawn_wait(const char *path, char **argv, uint32_t argc,
                               uint64_t caps, int *exit_code)
{
    a20_path_open_args_t oa;
    a20_memset(&oa, 0, sizeof(oa));
    oa.dir = A20_HANDLE_NULL;
    oa.flags = 0;
    oa.rights = A20_RIGHT_READ | A20_RIGHT_EXEC;
    oa.path = (uint64_t)(uintptr_t)path;
    oa.path_len = slen(path);
    a20_status_t st = a20_path_open(&oa);
    if (st != A20_OK)
        return st;

    a20_task_spawn_args_t ta;
    a20_memset(&ta, 0, sizeof(ta));
    ta.size = sizeof(ta);
    ta.version = 7;
    ta.image = oa.out_handle;
    ta.root_dir = g_root;
    ta.argv = (uint64_t)(uintptr_t)argv;
    ta.argc = argc;
    ta.stdout_handle = g_out;
    ta.stderr_handle = g_out;
    ta.uid = 0;
    ta.gid = 0;
    ta.credential_flags = A20_SPAWN_SET_CREDENTIALS;
    ta.cap_effective = caps;
    ta.cap_permitted = caps;
    ta.cap_bounding = caps;

    int64_t sr = a20_syscall6(A20_SYS_task_spawn,
                              (uint64_t)(uintptr_t)&ta, 0, 0, 0, 0, 0);
    a20_hdl_close(oa.out_handle);
    if (sr < 0)
        return (a20_status_t)sr;

    a20_task_status_t ts;
    a20_memset(&ts, 0, sizeof(ts));
    ts.size = sizeof(ts);
    ts.version = 1;
    int64_t wr;
    do {
        wr = a20_task_wait(ta.out_task, 0, &ts);
    } while (wr == -A20_ERR_INTERRUPTED);
    a20_hdl_close(ta.out_task);
    if (wr != A20_OK)
        return (a20_status_t)wr;
    if (exit_code)
        *exit_code = ts.exit_code;
    return A20_OK;
}

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    a20_start_info_t *si = a20_get_start_info();
    g_out = si ? si->stdout_handle : A20_HANDLE_NULL;
    g_root = si ? si->root_dir : A20_HANDLE_NULL;
    if (g_out == A20_HANDLE_NULL || g_root == A20_HANDLE_NULL)
        return 90;

    if (argc >= 2 && str_eq(argv[1], "--deny-probe"))
        return probe_audit_read(0);
    if (argc >= 2 && str_eq(argv[1], "--allow-probe"))
        return probe_audit_read(1);
    if (argc < 1 || !argv[0])
        return fail(1, "missing own image path");

    make_dir("/var");
    make_dir("/var/log");
    make_dir("/tmp/audit-mnt");

    /* Trigger a sensitive mount attempt.  The filesystem type is unknown, so
     * vfs_mount fails after the audit event is recorded. */
    static const char src[] = "none";
    static const char tgt[] = "/tmp/audit-mnt";
    static const char fst[] = "no_such_audit_fs";
    a20_fs_mount_args_t ma;
    a20_memset(&ma, 0, sizeof(ma));
    ma.source = (uint64_t)(uintptr_t)src;
    ma.source_len = sizeof(src) - 1;
    ma.target = (uint64_t)(uintptr_t)tgt;
    ma.target_len = sizeof(tgt) - 1;
    ma.fs_type = (uint64_t)(uintptr_t)fst;
    ma.fs_type_len = sizeof(fst) - 1;
    (void)a20_fs_mount(&ma);

    if (write_netfilter_flush() != A20_OK)
        return fail(2, "netfilter flush write failed");

    char *auditd_argv[3] = { (char *)AUDITD_PATH, (char *)"--drain", (void *)0 };
    int code = -1;
    if (spawn_wait(AUDITD_PATH, auditd_argv, 2, AUDIT_CAP, &code) != A20_OK ||
        code != 0)
        return fail(3, "auditd drain failed");

    static char logbuf[AUDIT_LOG_MAX];
    uint64_t loglen = 0;
    if (read_file(AUDIT_LOG_PATH, logbuf, sizeof(logbuf), &loglen) != A20_OK)
        return fail(4, "cannot read audit log");
    if (!contains(logbuf, loglen, "type=13"))
        return fail(5, "mount event missing from audit log");
    if (!contains(logbuf, loglen, "type=20"))
        return fail(6, "netfilter event missing from audit log");
    if (!contains(logbuf, loglen, "type=15"))
        return fail(12, "module load event missing from audit log");
    if (!contains(logbuf, loglen, "type=16"))
        return fail(13, "module unload event missing from audit log");
    if (!contains(logbuf, loglen, "type=17"))
        return fail(14, "kexec event missing from audit log");
    if (!contains(logbuf, loglen, "type=18"))
        return fail(10, "ptrace event missing from audit log");
    if (!contains(logbuf, loglen, "type=19"))
        return fail(11, "userns map event missing from audit log");
    if (!contains(logbuf, loglen, "a20-auth "))
        return fail(15, "authd/login event missing from unified audit log");
    if (!contains(logbuf, loglen, "audit seq="))
        return fail(7, "audit log has no records");

    char *self_deny[3] = { argv[0], (char *)"--deny-probe", (void *)0 };
    if (spawn_wait(argv[0], self_deny, 2, 0, &code) != A20_OK || code != 0)
        return fail(8, "caps=0 child was not denied audit_read");

    char *self_allow[3] = { argv[0], (char *)"--allow-probe", (void *)0 };
    if (spawn_wait(argv[0], self_allow, 2, AUDIT_CAP, &code) != A20_OK ||
        code != 0)
        return fail(9, "CAP_AUDIT_READ child could not read audit ring");

    put_str("AUDIT_TRAIL: PASS\n");
    return 0;
}
