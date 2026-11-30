/*
 * nsproxy atomic switch conformance.
 *
 * The parent snapshots nothing: it creates one A20_NS_PROXY carrying a fresh
 * mount namespace, a fresh pid-for-children namespace and a fresh user
 * namespace, then installs all three with one ns_apply call.  All three
 * /proc/self/ns inos must change together.
 *
 * A caps=0 child receives the same proxy handle and must be refused with
 * A20_ERR_ACCESS before any namespace changes, proving the supervisor gate is
 * checked before the atomic installation starts.
 */
#include "liba20rt/a20_sdk.h"
#include "liba20rt/crt0_a20.h"

#define NS_SLOT (A20_NATIVE_FD_HANDLE_BASE + 60u)

static a20_handle_t g_out = A20_HANDLE_NULL;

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
    put_str("NSPROXY: FAIL ");
    put_str(msg);
    put("\n", 1);
    return code;
}

/* Parse the decimal inode out of "mnt:[4026531840]". */
static uint64_t ns_ino(const char *path)
{
    char buf[80];
    int64_t n = a20_path_readlink(path, slen(path), buf, sizeof(buf) - 1);
    if (n <= 0)
        return 0;
    buf[n] = '\0';
    const char *p = buf;
    while (*p && *p != '[') p++;
    if (*p == '[') p++;
    uint64_t v = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (uint64_t)(*p - '0');
        p++;
    }
    return v;
}

static int deny_child(void)
{
    uint64_t m0 = ns_ino("/proc/self/ns/mnt");
    uint64_t p0 = ns_ino("/proc/self/ns/pid_for_children");
    uint64_t u0 = ns_ino("/proc/self/ns/user");
    int64_t self = a20_task_self();
    if (self < 0)
        return 40;
    int64_t st = a20_syscall6(A20_SYS_ns_apply, NS_SLOT,
                              (uint64_t)self, 0, 0, 0, 0);
    if (st != -A20_ERR_ACCESS)
        return 41;
    if (ns_ino("/proc/self/ns/mnt") != m0 ||
        ns_ino("/proc/self/ns/pid_for_children") != p0 ||
        ns_ino("/proc/self/ns/user") != u0)
        return 42;
    return 0;
}

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    a20_start_info_t *si = a20_get_start_info();
    g_out = si ? si->stdout_handle : A20_HANDLE_NULL;
    if (g_out == A20_HANDLE_NULL)
        return 90;

    if (argc >= 2 && str_eq(argv[1], "--deny"))
        return deny_child();
    if (argc < 1 || !argv[0])
        return fail(1, "missing own image path");
    a20_handle_t root = si ? si->root_dir : A20_HANDLE_NULL;

    int64_t proxy = a20_syscall6(
        A20_SYS_ns_create, A20_NS_PROXY,
        A20_NS_PROXY_NEW_MNT | A20_NS_PROXY_NEW_PID | A20_NS_PROXY_NEW_USER,
        0, 0, 0, 0);
    if (proxy < 0)
        return fail(2, "ns_create proxy failed");

    /* Negative child: same handle, no CAP_SYS_ADMIN.  It must be rejected
     * before any of its three namespaces moves. */
    a20_path_open_args_t oa;
    a20_memset(&oa, 0, sizeof(oa));
    oa.dir = A20_HANDLE_NULL;
    oa.flags = 0;
    oa.rights = A20_RIGHT_READ | A20_RIGHT_EXEC;
    oa.path = (uint64_t)(uintptr_t)argv[0];
    oa.path_len = slen(argv[0]);
    if (a20_path_open(&oa) != A20_OK) {
        a20_hdl_close((a20_handle_t)proxy);
        return fail(3, "cannot open own image");
    }

    a20_spawn_handle_t sh;
    sh.handle = (a20_handle_t)proxy;
    sh.rights = A20_RIGHT_READ | A20_RIGHT_STAT | A20_RIGHT_DUP |
                A20_RIGHT_TRANSFER | A20_RIGHT_ADMIN;
    sh.target_slot = NS_SLOT;
    sh.flags = 0;

    char *child_argv[3] = { argv[0], (char *)"--deny", (void *)0 };
    a20_task_spawn_args_t ta;
    a20_memset(&ta, 0, sizeof(ta));
    ta.size = sizeof(ta);
    ta.version = 3;
    ta.image = oa.out_handle;
    ta.root_dir = root;
    ta.argv = (uint64_t)(uintptr_t)child_argv;
    ta.argc = 2;
    ta.handles = (uint64_t)(uintptr_t)&sh;
    ta.handle_count = 1;
    ta.stdout_handle = g_out;
    ta.stderr_handle = g_out;
    /* Root uid, no capabilities: the nsproxy syscall must check the
     * capability bit, not euid. */
    ta.uid = 0;
    ta.gid = 0;
    ta.credential_flags = A20_SPAWN_SET_CREDENTIALS;
    ta.cap_effective = 0;
    ta.cap_permitted = 0;
    ta.cap_bounding = 0;

    int64_t sr = a20_syscall6(A20_SYS_task_spawn,
                              (uint64_t)(uintptr_t)&ta, 0, 0, 0, 0, 0);
    a20_hdl_close(oa.out_handle);
    if (sr < 0) {
        a20_hdl_close((a20_handle_t)proxy);
        return fail(4, "deny child spawn failed");
    }
    a20_task_status_t ts;
    a20_memset(&ts, 0, sizeof(ts));
    ts.size = sizeof(ts);
    ts.version = 1;
    int64_t wr;
    do {
        wr = a20_task_wait(ta.out_task, 0, &ts);
    } while (wr == -A20_ERR_INTERRUPTED);
    a20_hdl_close(ta.out_task);
    if (wr != A20_OK || ts.exit_code != 0) {
        a20_hdl_close((a20_handle_t)proxy);
        return fail(5, "deny child was not rejected cleanly");
    }

    /* Atomic positive: one call must move all three members. */
    uint64_t m0 = ns_ino("/proc/self/ns/mnt");
    uint64_t p0 = ns_ino("/proc/self/ns/pid_for_children");
    uint64_t u0 = ns_ino("/proc/self/ns/user");
    if (!m0 || !p0 || !u0) {
        a20_hdl_close((a20_handle_t)proxy);
        return fail(6, "cannot read initial namespace inodes");
    }
    int64_t self = a20_task_self();
    if (self < 0) {
        a20_hdl_close((a20_handle_t)proxy);
        return fail(7, "task_self failed");
    }
    int64_t ar = a20_syscall6(A20_SYS_ns_apply, (uint64_t)proxy,
                              (uint64_t)self, 0, 0, 0, 0);
    a20_hdl_close((a20_handle_t)proxy);
    if (ar != A20_OK)
        return fail(8, "atomic nsproxy apply failed");

    uint64_t m1 = ns_ino("/proc/self/ns/mnt");
    uint64_t p1 = ns_ino("/proc/self/ns/pid_for_children");
    uint64_t u1 = ns_ino("/proc/self/ns/user");
    if (m1 == m0 || p1 == p0 || u1 == u0)
        return fail(9, "nsproxy did not switch every requested namespace");

    put_str("NSPROXY: PASS\n");
    return 0;
}
