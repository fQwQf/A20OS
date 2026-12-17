#include "liba20rt/a20_sdk.h"
#include "liba20rt/crt0_a20.h"

static a20_handle_t g_stdout = A20_HANDLE_NULL;

static int fail(const char *what)
{
    if (g_stdout != A20_HANDLE_NULL) {
        char buf[128];
        int n = 0;
        buf[n++] = 'F';
        buf[n++] = ':';
        const char *p = what;
        while (*p && n < (int)sizeof(buf) - 2)
            buf[n++] = *p++;
        buf[n++] = '\n';
        a20_hdl_write_buf(g_stdout, buf, (uint64_t)n, NULL);
    }
    return 1;
}

static a20_handle_t open_file(const char *path, uint32_t flags, a20_rights_t rights)
{
    a20_path_open_args_t args;
    a20_memset(&args, 0, sizeof(args));
    args.size = sizeof(args);
    args.version = 1;
    args.dir = A20_HANDLE_NULL;
    args.path = (uint64_t)path;
    args.path_len = (uint32_t)a20_strlen(path);
    args.rights = rights;
    args.flags = flags;
    args.mode = 0644;
    args.out_handle = A20_HANDLE_NULL;
    if (a20_status_is_err(a20_path_open(&args)))
        return A20_HANDLE_NULL;
    return args.out_handle;
}

/* A Native file open must not borrow a Linux descriptor.  Counting the
 * process's visible /proc/self/fd entries around a create/write/close is the
 * user-visible form of that invariant. */
static uint32_t open_fd_count(void)
{
    a20_handle_t d = open_file("/proc/self/fd", A20_PATH_OPEN_RDONLY,
                               A20_RIGHT_READ | A20_RIGHT_STAT);
    if (d == A20_HANDLE_NULL)
        return (uint32_t)-1;
    a20_dirent_t entries[64];
    int64_t n = a20_path_readdir(d, entries, 64);
    a20_hdl_close(d);
    if (n < 0)
        return (uint32_t)-1;
    return (uint32_t)(n / (int64_t)sizeof(a20_dirent_t));
}

static int native_open_does_not_allocate_linux_fds(void)
{
    uint32_t before = open_fd_count();
    if (before == (uint32_t)-1)
        return fail("fd-count");

    const char *path = "/tmp/native_fd_isolation.txt";
    a20_handle_t f = open_file(path,
                               A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR |
                                   A20_PATH_OPEN_TRUNC,
                               A20_RIGHT_READ | A20_RIGHT_WRITE |
                                   A20_RIGHT_STAT);
    if (f == A20_HANDLE_NULL)
        return fail("fd-open");
    if (a20_status_is_err(a20_hdl_write_buf(f, "x", 1, NULL))) {
        a20_hdl_close(f);
        return fail("fd-write");
    }
    a20_hdl_close(f);
    a20_path_unlink(A20_HANDLE_NULL, path, (uint32_t)a20_strlen(path));

    uint32_t after = open_fd_count();
    if (after != before)
        return fail("fd-leak");
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "fdiso ok\n", 9, NULL);
    return 0;
}

typedef struct native_un_addr {
    uint16_t sun_family;
    char sun_path[108];
} native_un_addr_t;

/* Native accept must publish the accepted socket as a handle, not as a
 * temporary Linux fd.  A listener/client pair on the same process exercises
 * the direct object-install path; the fd count must not move across accept. */
static int native_accept_publishes_handle(void)
{
    const char *path = "/tmp/native_accept.sock";
    native_un_addr_t addr;
    a20_memset(&addr, 0, sizeof(addr));
    addr.sun_family = 1; /* AF_UNIX */
    a20_strcpy(addr.sun_path, path);
    uint64_t alen = (uint64_t)(2 + a20_strlen(path) + 1);

    a20_handle_t listener = A20_HANDLE_NULL;
    a20_handle_t client = A20_HANDLE_NULL;
    a20_handle_t accepted = A20_HANDLE_NULL;
    int rc = 0;

    uint32_t before = open_fd_count();
    if (before == (uint32_t)-1)
        return fail("acc-count");

    if (a20_status_is_err(a20_net_socket(1, 1, 0, 0, &listener))) {
        rc = fail("acc-lsock");
        goto out;
    }
    if (a20_status_is_err(a20_net_bind(listener,
                                       (const a20_net_addr_t *)(const void *)&addr,
                                       alen))) {
        rc = fail("acc-bind");
        goto out;
    }
    if (a20_status_is_err(a20_net_listen(listener, 4))) {
        rc = fail("acc-listen");
        goto out;
    }
    if (a20_status_is_err(a20_net_socket(1, 1, 0, 0, &client))) {
        rc = fail("acc-csock");
        goto out;
    }
    if (a20_status_is_err(a20_net_connect(client,
                                          (const a20_net_addr_t *)(const void *)&addr,
                                          alen))) {
        rc = fail("acc-connect");
        goto out;
    }
    uint64_t out_len = 0;
    if (a20_status_is_err(a20_net_accept(listener, 0, &accepted, NULL, &out_len))) {
        rc = fail("acc-accept");
        goto out;
    }
    if (accepted == A20_HANDLE_NULL) {
        rc = fail("acc-handle");
        goto out;
    }
    if (open_fd_count() != before) {
        rc = fail("acc-fd");
        goto out;
    }
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "acc ok\n", 7, NULL);

out:
    if (accepted != A20_HANDLE_NULL)
        a20_hdl_close(accepted);
    if (client != A20_HANDLE_NULL)
        a20_hdl_close(client);
    if (listener != A20_HANDLE_NULL)
        a20_hdl_close(listener);
    a20_path_unlink(A20_HANDLE_NULL, path, (uint32_t)a20_strlen(path));
    return rc;
}

static int buffer_contains(const char *buf, const char *needle)
{
    size_t n = a20_strlen(needle);
    for (const char *p = buf; *p; p++)
        if (a20_strncmp(p, needle, n) == 0)
            return 1;
    return 0;
}

static int read_limits_nofile_is_zero(void)
{
    a20_handle_t lim = open_file("/proc/self/limits", A20_PATH_OPEN_RDONLY,
                                 A20_RIGHT_READ | A20_RIGHT_STAT);
    if (lim == A20_HANDLE_NULL)
        return 0;
    char buf[512];
    a20_iovec_t iov = { (uint64_t)buf, sizeof(buf) - 1 };
    uint64_t got = 0;
    a20_status_t r = a20_hdl_read(lim, &iov, 1, &got);
    a20_hdl_close(lim);
    if (a20_status_is_err(r) || got >= sizeof(buf))
        return 0;
    buf[got] = '\0';
    const char *p = buf;
    while (*p) {
        if (a20_strncmp(p, "Max open files", 14) == 0) {
            p += 14;
            while (*p == ' ' || *p == '\t')
                p++;
            return *p == '0';
        }
        while (*p && *p != '\n')
            p++;
        if (*p)
            p++;
    }
    return 0;
}

/* Child side of the fd-quota isolation case: spawn_apply_limits() has set
 * RLIMIT_NOFILE to zero, so every Linux fd allocation fails.  The Native
 * open must nevertheless succeed and its result must be reported through the
 * inherited stdout binding (a vfile handle, not an fd). */
static int native_fd_quota_child(void)
{
    if (!read_limits_nofile_is_zero())
        return fail("q-limit");

    const char *path = "/tmp/native_fdquota_child.txt";
    a20_handle_t f = open_file(path,
                               A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR |
                                   A20_PATH_OPEN_TRUNC,
                               A20_RIGHT_READ | A20_RIGHT_WRITE |
                                   A20_RIGHT_STAT);
    if (f == A20_HANDLE_NULL)
        return fail("q-open");
    if (a20_status_is_err(a20_hdl_write_buf(f, "x", 1, NULL))) {
        a20_hdl_close(f);
        return fail("q-write");
    }
    a20_hdl_close(f);
    a20_path_unlink(A20_HANDLE_NULL, path, (uint32_t)a20_strlen(path));

    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "FDQUOTA_OK\n", 11, NULL);
    return 0;
}

/* Child side of the VMO physical-page quota case: the service group allows
 * two canonical pages; the third write must fail before "3" is printed. */
static int native_vmo_quota_child(void)
{
    a20_status_t vmo = a20_vm_create_object(3 * 4096, 0);
    if (vmo < 0)
        return fail("vq-vmo");
    uint64_t base = 0;
    if (a20_vm_map((a20_handle_t)vmo, 3 * 4096, 0, 3 /* RW */, &base) != A20_OK)
        return fail("vq-map");
    volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)base;
    p[0] = 1;
    p[4096] = 2;
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "12", 2, NULL);
    p[8192] = 3;
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "3", 1, NULL);
    return 0;
}

static void quota_write_u64(uint64_t value)
{
    char buf[24];
    int n = 0;
    if (value == 0)
        buf[n++] = '0';
    while (value && n < (int)sizeof(buf)) {
        buf[n++] = (char)('0' + value % 10);
        value /= 10;
    }
    for (int i = 0; i < n / 2; i++) {
        char t = buf[i];
        buf[i] = buf[n - 1 - i];
        buf[n - 1 - i] = t;
    }
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, buf, (uint64_t)n, NULL);
}

/* Child side of the CPU bandwidth test: busy-loop for a fixed wall interval
 * and report the number of loop iterations completed. */
static int native_cpu_quota_child(void)
{
    uint64_t start = 0, now = 0;
    if (a20_clock_get(A20_CLOCK_MONOTONIC, &start) != A20_OK)
        return fail("cq-clock");
    uint64_t deadline = start + 300000000ULL;
    uint64_t count = 0;
    for (;;) {
        for (uint32_t i = 0; i < 64; i++) {
            count++;
            __asm__ volatile("" : "+r"(count) :: "memory");
        }
        if (a20_clock_get(A20_CLOCK_MONOTONIC, &now) != A20_OK)
            break;
        if (now >= deadline)
            break;
    }
    quota_write_u64(count);
    return 0;
}

static uint64_t quota_parse_u64(const char *s)
{
    uint64_t v = 0;
    if (!s)
        return 0;
    while (*s && (*s < '0' || *s > '9'))
        s++;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (uint64_t)(*s - '0');
        s++;
    }
    return v;
}

/* Spawn the same test binary with optional v9 service-group quotas and return
 * its stdout file contents in @buf. */
static int native_quota_spawn(const a20_start_info_t *si,
                              const char *self_path, const char *arg,
                              uint32_t vmo_pages, uint32_t cpu_quota_us,
                              uint32_t cpu_period_us, const char *out_path,
                              char *buf, uint32_t cap, uint64_t *out_status_reason)
{
    char image[512];
    if (self_path && self_path[0] == '/') {
        a20_strcpy(image, self_path);
    } else {
        a20_strcpy(image, "/bin/");
        a20_strcpy(image + 5, self_path ? self_path : "native-handle-rv");
    }
    a20_handle_t img = open_file(image, A20_PATH_OPEN_RDONLY,
                                 A20_RIGHT_READ | A20_RIGHT_EXEC |
                                     A20_RIGHT_STAT | A20_RIGHT_DUP);
    if (img == A20_HANDLE_NULL)
        return -1;
    a20_handle_t out = open_file(out_path,
                                 A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR |
                                     A20_PATH_OPEN_TRUNC,
                                 A20_RIGHT_READ | A20_RIGHT_WRITE |
                                     A20_RIGHT_STAT | A20_RIGHT_SEEK |
                                     A20_RIGHT_DUP);
    if (out == A20_HANDLE_NULL) {
        a20_hdl_close(img);
        return -1;
    }
    char *cargv[2] = { image, (char *)arg };
    a20_task_spawn_args_t sa;
    a20_memset(&sa, 0, sizeof(sa));
    sa.size = sizeof(sa);
    sa.version = 9;
    sa.image = img;
    sa.root_dir = si ? si->root_dir : A20_HANDLE_NULL;
    sa.cwd_dir = si ? si->cwd_dir : A20_HANDLE_NULL;
    sa.argv = (uint64_t)cargv;
    sa.argc = 2;
    sa.stdout_handle = out;
    sa.vmo_page_quota = vmo_pages;
    sa.cpu_quota_us = cpu_quota_us;
    sa.cpu_period_us = cpu_period_us;
    a20_status_t r = a20_syscall6(A20_SYS_task_spawn,
                                  (uint64_t)(uintptr_t)&sa, 0, 0, 0, 0, 0);
    a20_hdl_close(img);
    if (a20_status_is_err(r)) {
        a20_hdl_close(out);
        return -2;
    }
    a20_task_status_t st;
    a20_memset(&st, 0, sizeof(st));
    for (int tries = 0; tries < 8; tries++) {
        r = a20_task_wait(sa.out_task, 0, &st);
        if (r != -A20_ERR_INTERRUPTED)
            break;
        (void)a20_signal_check();
    }
    a20_hdl_close(sa.out_task);
    if (a20_status_is_err(r)) {
        a20_hdl_close(out);
        return -3;
    }
    if (out_status_reason)
        *out_status_reason = st.exit_reason;
    a20_hdl_seek(out, 0, A20_SEEK_START, NULL);
    a20_iovec_t riov = { (uint64_t)buf, cap - 1 };
    uint64_t got = 0;
    a20_status_t rr = a20_hdl_read(out, &riov, 1, &got);
    a20_hdl_close(out);
    a20_path_unlink(A20_HANDLE_NULL, out_path, (uint32_t)a20_strlen(out_path));
    if (a20_status_is_err(rr) || got >= cap)
        return -4;
    buf[got] = '\0';
    return 0;
}

static int native_resource_group_quotas(const a20_start_info_t *si,
                                        const char *self_path)
{
    char buf[128];
    const char *out_path = "/tmp/native_quota.out";
    int rc = native_quota_spawn(si, self_path, "vmoquota-child", 2, 0, 0,
                                out_path, buf, sizeof(buf), NULL);
    if (rc != 0)
        return fail("vq-spawn");
    if (!buffer_contains(buf, "12") || buffer_contains(buf, "3"))
        return fail("vq-result");

    rc = native_quota_spawn(si, self_path, "cpuquota-child", 0, 0, 0,
                            out_path, buf, sizeof(buf), NULL);
    if (rc != 0)
        return fail("cq-ref");
    uint64_t ref = quota_parse_u64(buf);
    if (ref < 64)
        return fail("cq-ref-count");
    rc = native_quota_spawn(si, self_path, "cpuquota-child", 0, 10000, 100000,
                            out_path, buf, sizeof(buf), NULL);
    if (rc != 0)
        return fail("cq-throttled");
    uint64_t throttled = quota_parse_u64(buf);
    if (throttled == 0 || throttled * 3 >= ref)
        return fail("cq-ratio");
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "quotas ok\n", 10, NULL);
    return 0;
}

/* Parent side: spawn the same binary with RLIMIT_NOFILE=0, give it a file
 * handle as stdout, and require the child to open a regular file. */
static int native_fd_quota_isolation(const a20_start_info_t *si,
                                     const char *self_path)
{
    char image[512];
    if (self_path && self_path[0] == '/') {
        a20_strcpy(image, self_path);
    } else {
        a20_strcpy(image, "/bin/");
        a20_strcpy(image + 5, self_path ? self_path : "native-handle-rv");
    }

    a20_handle_t img = open_file(image, A20_PATH_OPEN_RDONLY,
                                 A20_RIGHT_READ | A20_RIGHT_EXEC |
                                     A20_RIGHT_STAT | A20_RIGHT_DUP);
    if (img == A20_HANDLE_NULL)
        return fail("quota-img");

    const char *out_path = "/tmp/native_fdquota.out";
    a20_handle_t out = open_file(out_path,
                                 A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR |
                                     A20_PATH_OPEN_TRUNC,
                                 A20_RIGHT_READ | A20_RIGHT_WRITE |
                                     A20_RIGHT_STAT | A20_RIGHT_SEEK |
                                     A20_RIGHT_DUP);
    if (out == A20_HANDLE_NULL) {
        a20_hdl_close(img);
        return fail("quota-out");
    }

    char *cargv[2] = { image, (char *)"fdquota-child" };
    a20_task_spawn_args_t sa;
    a20_memset(&sa, 0, sizeof(sa));
    sa.size = sizeof(sa);
    sa.version = 4;
    sa.image = img;
    sa.root_dir = si ? si->root_dir : A20_HANDLE_NULL;
    sa.cwd_dir = si ? si->cwd_dir : A20_HANDLE_NULL;
    sa.argv = (uint64_t)cargv;
    sa.argc = 2;
    sa.stdout_handle = out;
    sa.rlimit_mask = 1u << 0; /* A20_SPAWN_RLIMIT_NOFILE */
    sa.rlimit_soft[0] = 0;
    sa.rlimit_hard[0] = 0;

    a20_status_t r = a20_syscall6(A20_SYS_task_spawn,
                                  (uint64_t)(uintptr_t)&sa, 0, 0, 0, 0, 0);
    a20_hdl_close(img);
    if (a20_status_is_err(r)) {
        a20_hdl_close(out);
        return fail("quota-spawn");
    }

    a20_task_status_t st;
    a20_memset(&st, 0, sizeof(st));
    for (int tries = 0; tries < 8; tries++) {
        r = a20_task_wait(sa.out_task, 0, &st);
        if (r != -A20_ERR_INTERRUPTED)
            break;
        (void)a20_signal_check();
    }
    a20_hdl_close(sa.out_task);
    if (a20_status_is_err(r)) {
        a20_hdl_close(out);
        return fail("quota-wait");
    }

    a20_hdl_seek(out, 0, A20_SEEK_START, NULL);
    char buf[128];
    a20_iovec_t iov = { (uint64_t)buf, sizeof(buf) - 1 };
    uint64_t got = 0;
    r = a20_hdl_read(out, &iov, 1, &got);
    a20_hdl_close(out);
    a20_path_unlink(A20_HANDLE_NULL, out_path, (uint32_t)a20_strlen(out_path));
    if (a20_status_is_err(r) || got >= sizeof(buf))
        return fail("quota-read");
    buf[got] = '\0';
    if (!buffer_contains(buf, "FDQUOTA_OK"))
        return fail("quota-result");

    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "quota ok\n", 9, NULL);
    return 0;
}

static int handle_dup_rights_downgrade(void)
{
    const char *path = "/tmp/native_dup_src.txt";
    a20_handle_t h = open_file(path,
                               A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR | A20_PATH_OPEN_TRUNC,
                               A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_DUP |
                               A20_RIGHT_STAT);
    if (h == A20_HANDLE_NULL)
        return fail("dup-open");

    a20_handle_info_t info;
    a20_memset(&info, 0, sizeof(info));
    if (a20_status_is_err(a20_hdl_query(h, &info)))
        return fail("dup-query-src");
    if (info.rights != (A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_DUP | A20_RIGHT_STAT))
        return fail("dup-src-rights");

    a20_handle_dup_args_t dup_args;
    a20_memset(&dup_args, 0, sizeof(dup_args));
    dup_args.size = sizeof(dup_args);
    dup_args.version = 1;
    dup_args.source = h;
    dup_args.rights_mask = A20_RIGHT_READ | A20_RIGHT_STAT;
    dup_args.out_handle = A20_HANDLE_NULL;
    if (a20_status_is_err(a20_hdl_dup(&dup_args)))
        return fail("dup");
    a20_handle_t h2 = dup_args.out_handle;

    a20_memset(&info, 0, sizeof(info));
    if (a20_status_is_err(a20_hdl_query(h2, &info)))
        return fail("dup-query-dst");
    if (info.rights != (A20_RIGHT_READ | A20_RIGHT_STAT))
        return fail("dup-dst-rights");

    a20_iovec_t iov = { (uint64_t)"x", 1 };
    if (a20_status_is_ok(a20_hdl_write(h2, &iov, 1, NULL)))
        return fail("dup-write-denied");

    a20_hdl_close(h);
    a20_hdl_close(h2);
    a20_path_unlink(A20_HANDLE_NULL, path, (uint32_t)a20_strlen(path));
    return 0;
}

static int handle_transfer_byte_move(void)
{
    const char *src_path = "/tmp/native_xfer_src.txt";
    const char *dst_path = "/tmp/native_xfer_dst.txt";
    a20_rights_t rights = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_SEEK |
                          A20_RIGHT_TRANSFER;
    a20_handle_t src = open_file(src_path,
                                 A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR | A20_PATH_OPEN_TRUNC,
                                 rights);
    a20_handle_t dst = open_file(dst_path,
                                 A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR | A20_PATH_OPEN_TRUNC,
                                 rights);
    if (src == A20_HANDLE_NULL || dst == A20_HANDLE_NULL)
        return fail("xfer-open");

    const char *msg = "native transfer";
    a20_iovec_t wiov = { (uint64_t)msg, a20_strlen(msg) };
    uint64_t written = 0;
    if (a20_status_is_err(a20_hdl_write(src, &wiov, 1, &written)) || written != a20_strlen(msg))
        return fail("xfer-write-src");

    a20_hdl_seek(src, 0, A20_SEEK_START, NULL);

    a20_transfer_args_t targs;
    a20_memset(&targs, 0, sizeof(targs));
    targs.size = sizeof(targs);
    targs.version = 1;
    targs.source = src;
    targs.dest = dst;
    targs.length = a20_strlen(msg);
    targs.flags = 0;
    if (a20_status_is_err(a20_hdl_transfer(&targs)))
        return fail("xfer");
    if (targs.out_transferred != a20_strlen(msg))
        return fail("xfer-count");

    a20_hdl_seek(dst, 0, A20_SEEK_START, NULL);
    char buf[32] = {0};
    a20_iovec_t riov = { (uint64_t)buf, sizeof(buf) - 1 };
    uint64_t got = 0;
    if (a20_status_is_err(a20_hdl_read(dst, &riov, 1, &got)))
        return fail("xfer-read-dst");
    if (got != a20_strlen(msg) || a20_strcmp(buf, msg) != 0)
        return fail("xfer-compare");

    a20_hdl_close(src);
    a20_hdl_close(dst);
    a20_path_unlink(A20_HANDLE_NULL, src_path, (uint32_t)a20_strlen(src_path));
    a20_path_unlink(A20_HANDLE_NULL, dst_path, (uint32_t)a20_strlen(dst_path));
    return 0;
}

static int handle_transfer_peek(void)
{
    const char *src_path = "/tmp/native_peek_src.txt";
    const char *dst_path = "/tmp/native_peek_dst.txt";
    a20_rights_t rights = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_SEEK |
                          A20_RIGHT_TRANSFER;
    a20_handle_t src = open_file(src_path,
                                 A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR | A20_PATH_OPEN_TRUNC,
                                 rights);
    a20_handle_t dst = open_file(dst_path,
                                 A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR | A20_PATH_OPEN_TRUNC,
                                 rights);
    if (src == A20_HANDLE_NULL || dst == A20_HANDLE_NULL)
        return fail("peek-open");

    const char *msg = "peekdata";
    a20_iovec_t wiov = { (uint64_t)msg, a20_strlen(msg) };
    uint64_t written = 0;
    if (a20_status_is_err(a20_hdl_write(src, &wiov, 1, &written)) ||
        written != a20_strlen(msg))
        return fail("peek-write-src");

    a20_hdl_seek(src, 0, A20_SEEK_START, NULL);

    a20_transfer_args_t targs;
    a20_memset(&targs, 0, sizeof(targs));
    targs.size = sizeof(targs);
    targs.version = 1;
    targs.source = src;
    targs.dest = dst;
    targs.length = a20_strlen(msg);
    targs.flags = A20_TRANSFER_PEEK;
    if (a20_status_is_err(a20_hdl_transfer(&targs)))
        return fail("peek");
    if (targs.out_transferred != a20_strlen(msg))
        return fail("peek-count");

    a20_off_t pos = 0;
    if (a20_status_is_err(a20_hdl_seek(src, 0, A20_SEEK_CURRENT, &pos)))
        return fail("peek-seek-cur");
    if (pos != 0)
        return fail("peek-position-changed");

    a20_hdl_close(src);
    a20_hdl_close(dst);
    a20_path_unlink(A20_HANDLE_NULL, src_path, (uint32_t)a20_strlen(src_path));
    a20_path_unlink(A20_HANDLE_NULL, dst_path, (uint32_t)a20_strlen(dst_path));
    return 0;
}

static int handle_transfer_offsets(void)
{
    const char *src_path = "/tmp/native_off_src.txt";
    const char *dst_path = "/tmp/native_off_dst.txt";
    a20_rights_t rights = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_SEEK |
                          A20_RIGHT_TRANSFER;
    a20_handle_t src = open_file(src_path,
                                 A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR | A20_PATH_OPEN_TRUNC,
                                 rights);
    a20_handle_t dst = open_file(dst_path,
                                 A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR | A20_PATH_OPEN_TRUNC,
                                 rights);
    if (src == A20_HANDLE_NULL || dst == A20_HANDLE_NULL)
        return fail("off-open");

    const char *msg = "abcdefghij";
    a20_iovec_t wiov = { (uint64_t)msg, a20_strlen(msg) };
    uint64_t written = 0;
    if (a20_status_is_err(a20_hdl_write(src, &wiov, 1, &written)) ||
        written != a20_strlen(msg))
        return fail("off-write-src");

    a20_hdl_seek(src, 0, A20_SEEK_START, NULL);

    a20_transfer_args_t targs;
    a20_memset(&targs, 0, sizeof(targs));
    targs.size = sizeof(targs);
    targs.version = 1;
    targs.source = src;
    targs.dest = dst;
    targs.source_offset = 2;
    targs.dest_offset = 4;
    targs.length = 4;
    targs.flags = 0;
    if (a20_status_is_err(a20_hdl_transfer(&targs)))
        return fail("off");
    if (targs.out_transferred != 4)
        return fail("off-count");

    a20_hdl_seek(dst, 0, A20_SEEK_START, NULL);
    char buf[32] = {0};
    a20_iovec_t riov = { (uint64_t)buf, sizeof(buf) - 1 };
    uint64_t got = 0;
    if (a20_status_is_err(a20_hdl_read(dst, &riov, 1, &got)))
        return fail("off-read-dst");
    if (got != 8)
        return fail("off-read-len");

    char expected[32] = {0};
    a20_memset(expected, 0, sizeof(expected));
    a20_memcpy(expected + 4, "cdef", 4);
    if (a20_memcmp(buf, expected, 8) != 0)
        return fail("off-compare");

    a20_hdl_close(src);
    a20_hdl_close(dst);
    a20_path_unlink(A20_HANDLE_NULL, src_path, (uint32_t)a20_strlen(src_path));
    a20_path_unlink(A20_HANDLE_NULL, dst_path, (uint32_t)a20_strlen(dst_path));
    return 0;
}

static int handle_transfer_missing_right(void)
{
    const char *src_path = "/tmp/native_miss_src.txt";
    const char *dst_path = "/tmp/native_miss_dst.txt";
    a20_handle_t src = open_file(src_path,
                                 A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR | A20_PATH_OPEN_TRUNC,
                                 A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_SEEK);
    a20_handle_t dst = open_file(dst_path,
                                 A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR | A20_PATH_OPEN_TRUNC,
                                 A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_SEEK);
    if (src == A20_HANDLE_NULL || dst == A20_HANDLE_NULL)
        return fail("miss-open");

    a20_transfer_args_t targs;
    a20_memset(&targs, 0, sizeof(targs));
    targs.size = sizeof(targs);
    targs.version = 1;
    targs.source = src;
    targs.dest = dst;
    targs.length = 1;
    targs.flags = 0;
    if (a20_status_is_ok(a20_hdl_transfer(&targs)))
        return fail("miss-allowed");

    a20_hdl_close(src);
    a20_hdl_close(dst);
    a20_path_unlink(A20_HANDLE_NULL, src_path, (uint32_t)a20_strlen(src_path));
    a20_path_unlink(A20_HANDLE_NULL, dst_path, (uint32_t)a20_strlen(dst_path));
    return 0;
}

static int handle_transfer_bad_handle(void)
{
    const char *dst_path = "/tmp/native_bad_dst.txt";
    a20_handle_t dst = open_file(dst_path,
                                 A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR | A20_PATH_OPEN_TRUNC,
                                 A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_SEEK |
                                 A20_RIGHT_TRANSFER);
    if (dst == A20_HANDLE_NULL)
        return fail("bad-open");

    a20_transfer_args_t targs;
    a20_memset(&targs, 0, sizeof(targs));
    targs.size = sizeof(targs);
    targs.version = 1;
    targs.source = 0xDEADBEEF;
    targs.dest = dst;
    targs.length = 1;
    targs.flags = 0;
    if (a20_status_is_ok(a20_hdl_transfer(&targs)))
        return fail("bad-allowed");

    a20_hdl_close(dst);
    a20_path_unlink(A20_HANDLE_NULL, dst_path, (uint32_t)a20_strlen(dst_path));
    return 0;
}

static int handle_transfer_partial(void)
{
    const char *src_path = "/tmp/native_part_src.txt";
    const char *dst_path = "/tmp/native_part_dst.txt";
    a20_rights_t rights = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_SEEK |
                          A20_RIGHT_TRANSFER;
    a20_handle_t src = open_file(src_path,
                                 A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR | A20_PATH_OPEN_TRUNC,
                                 rights);
    a20_handle_t dst = open_file(dst_path,
                                 A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR | A20_PATH_OPEN_TRUNC,
                                 rights);
    if (src == A20_HANDLE_NULL || dst == A20_HANDLE_NULL)
        return fail("part-open");

    const char *msg = "abc";
    a20_iovec_t wiov = { (uint64_t)msg, a20_strlen(msg) };
    uint64_t written = 0;
    if (a20_status_is_err(a20_hdl_write(src, &wiov, 1, &written)) ||
        written != a20_strlen(msg))
        return fail("part-write-src");

    a20_hdl_seek(src, 0, A20_SEEK_START, NULL);

    a20_transfer_args_t targs;
    a20_memset(&targs, 0, sizeof(targs));
    targs.size = sizeof(targs);
    targs.version = 1;
    targs.source = src;
    targs.dest = dst;
    targs.length = 4096;
    targs.flags = 0;
    if (a20_status_is_err(a20_hdl_transfer(&targs)))
        return fail("part");
    if (targs.out_transferred != a20_strlen(msg))
        return fail("part-count");

    a20_hdl_close(src);
    a20_hdl_close(dst);
    a20_path_unlink(A20_HANDLE_NULL, src_path, (uint32_t)a20_strlen(src_path));
    a20_path_unlink(A20_HANDLE_NULL, dst_path, (uint32_t)a20_strlen(dst_path));
    return 0;
}

/* ---- Typed channel: signature enforcement (docs/zh/native-abi/05-ipc.md §2.3) ---- */

static int typed_channel_enforced(void)
{
    a20_channel_type_t ct;
    a20_memset(&ct, 0, sizeof(ct));
    ct.version = 1;
    ct.send_handle_types = A20_CHAN_TYPE_FILE;
    ct.recv_handle_types = A20_CHAN_TYPE_FILE;

    a20_channel_pair_t pair;
    if (a20_status_is_err(a20_channel_create_typed(&pair, &ct)))
        return fail("tchan-create");

    /* A TIMER handle violates the signature and must be rejected. */
    a20_timer_create_args_t tc;
    a20_memset(&tc, 0, sizeof(tc));
    tc.size = sizeof(tc);
    tc.version = 1;
    tc.event_queue = A20_HANDLE_NULL;
    if (a20_status_is_err(a20_syscall6(A20_SYS_timer_create,
                                       (uint64_t)&tc, 0, 0, 0, 0, 0)))
        return fail("tchan-timer");
    a20_handle_t th = tc.out_timer;

    const char *m = "z";
    a20_status_t r = a20_channel_send(pair.endpoints[0], m, 1, &th, 1);
    if (r != -A20_ERR_TYPE_MISMATCH)
        return fail("tchan-mismatch");

    /* A FILE handle passes the signature and round-trips with rights. */
    const char *path = "/tmp/native_tchan.txt";
    a20_handle_t f = open_file(path,
                               A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR | A20_PATH_OPEN_TRUNC,
                               A20_RIGHT_READ | A20_RIGHT_STAT | A20_RIGHT_TRANSFER);
    if (f == A20_HANDLE_NULL)
        return fail("tchan-open");

    r = a20_channel_send(pair.endpoints[0], m, 1, &f, 1);
    if (a20_status_is_err(r))
        return fail("tchan-send-file");

    char buf[8] = {0};
    uint32_t blen = sizeof(buf);
    a20_handle_t got[1] = { A20_HANDLE_NULL };
    uint32_t gcount = 1;
    r = a20_channel_recv(pair.endpoints[1], buf, &blen, got, &gcount);
    if (a20_status_is_err(r))
        return fail("tchan-recv");
    if (gcount != 1 || got[0] == A20_HANDLE_NULL)
        return fail("tchan-count");

    a20_handle_info_t info;
    a20_memset(&info, 0, sizeof(info));
    if (a20_status_is_err(a20_hdl_query(got[0], &info)))
        return fail("tchan-query");
    if ((info.rights & A20_RIGHT_READ) == 0)
        return fail("tchan-rights");

    a20_hdl_close(got[0]);
    a20_hdl_close(f);
    a20_hdl_close(th);
    a20_hdl_close(pair.endpoints[0]);
    a20_hdl_close(pair.endpoints[1]);
    a20_path_unlink(A20_HANDLE_NULL, path, (uint32_t)a20_strlen(path));
    return 0;
}

/* ---- Channel blocking semantics (docs/zh/native-abi/05-ipc.md §2.4-2.5) ---- */

static a20_handle_t g_bch;

static void bch_worker(uint64_t arg)
{
    (void)arg;
    a20_time_t d = { .secs = 0, .nsecs = 30 * 1000 * 1000 };
    a20_thread_sleep(d);
    a20_channel_send(g_bch, "ping", 4, 0, 0);
    a20_thread_exit(0);
}

static int channel_blocking_recv(void)
{
    a20_channel_pair_t pair;
    if (a20_status_is_err(a20_channel_create(&pair)))
        return fail("bch-create");

    /* Empty queue + NONBLOCK must fail immediately. */
    char tmp[4];
    uint32_t tlen = sizeof(tmp);
    a20_handle_t nh[1];
    uint32_t nc = 0;
    if (a20_channel_recv_flags(pair.endpoints[1], tmp, &tlen, nh, &nc,
                               A20_MSG_NONBLOCK) != -A20_ERR_WOULD_BLOCK)
        return fail("bch-nonblock");

    g_bch = pair.endpoints[0];

    uint64_t stack;
    if (a20_vm_alloc_pages(16, 3 /* RW */, &stack) != A20_OK)
        return fail("bch-alloc");

    a20_thread_create_args_t tc = {0};
    tc.entry = (uint64_t)bch_worker;
    tc.arg = 0;
    tc.stack_base = (stack + 16 * 4096) & ~15ULL;
    tc.stack_size = 16 * 4096;
    tc.tls_base = 0;
    if (a20_thread_create(&tc) < 0)
        return fail("bch-thread");

    /* Blocking recv must sleep ~30ms until the worker sends. */
    char buf[8] = {0};
    uint32_t blen = sizeof(buf);
    a20_handle_t hs[1];
    uint32_t hc = 0;
    a20_status_t r = a20_channel_recv(pair.endpoints[1], buf, &blen, hs, &hc);
    if (a20_status_is_err(r))
        return fail("bch-recv");
    if (blen != 4 || a20_memcmp(buf, "ping", 4) != 0)
        return fail("bch-data");

    a20_hdl_close(pair.endpoints[0]);
    a20_hdl_close(pair.endpoints[1]);
    return 0;
}

/* ---- Event queue blocking wait + timer events (05-ipc.md §3) ---- */

static int event_wait_blocks(void)
{
    a20_handle_t eq;
    if (a20_status_is_err(a20_event_queue_create(&eq)))
        return fail("evq-create");

    a20_timer_create_args_t tc;
    a20_memset(&tc, 0, sizeof(tc));
    tc.size = sizeof(tc);
    tc.version = 1;
    tc.event_queue = eq;
    tc.user_data = 0xABCD;
    if (a20_status_is_err(a20_syscall6(A20_SYS_timer_create,
                                       (uint64_t)&tc, 0, 0, 0, 0, 0)))
        return fail("evq-timer");
    a20_handle_t th = tc.out_timer;

    if (a20_status_is_err(a20_event_watch(eq, th,
                                          A20_EVENT_MASK(A20_EVENT_EXPIRED), 0xABCD)))
        return fail("evq-watch");

    /* Poll on the empty queue: WOULD_BLOCK. */
    a20_event_t ev;
    a20_time_t poll = { .secs = 0, .nsecs = 0 };
    if (a20_event_wait(eq, poll, &ev) != -A20_ERR_WOULD_BLOCK)
        return fail("evq-poll");

    /* Arm the timer for now + 100ms, then block up to 2s for the event. */
    uint64_t now = 0;
    if (a20_status_is_err(a20_clock_get(A20_CLOCK_MONOTONIC, &now)))
        return fail("evq-clock");
    if (a20_syscall6(A20_SYS_timer_set, th,
                     now + 100ULL * 1000 * 1000, 0, 0, 0, 0) < 0)
        return fail("evq-arm");

    a20_time_t to = { .secs = 2, .nsecs = 0 };
    a20_status_t r = a20_event_wait(eq, to, &ev);
    if (r < 0)
        return fail("evq-wait");
    if (ev.type != A20_EVENT_EXPIRED || ev.user_data != 0xABCD)
        return fail("evq-event");

    a20_hdl_close(th);
    a20_hdl_close(eq);
    return 0;
}

/* ---- Temporal capabilities: operation budget (03-handle.md §2.6) ---- */

static int temporal_op_count(void)
{
    const char *path = "/tmp/native_opcount.txt";
    a20_handle_t f = open_file(path,
                               A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR | A20_PATH_OPEN_TRUNC,
                               A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_SEEK |
                               A20_RIGHT_CONTROL | A20_RIGHT_DUP);
    if (f == A20_HANDLE_NULL)
        return fail("opc-open");

    const char *msg = "0123456789";
    a20_iovec_t wiov = { (uint64_t)msg, a20_strlen(msg) };
    uint64_t written = 0;
    if (a20_status_is_err(a20_hdl_write(f, &wiov, 1, &written)))
        return fail("opc-write");
    a20_hdl_seek(f, 0, A20_SEEK_START, NULL);

    /* Budget of 2 operations after this call. */
    if (a20_status_is_err(a20_hdl_set_temporal(f, 0, 2, A20_TEMPORAL_OP_COUNT)))
        return fail("opc-set");

    char b[2];
    uint64_t got = 0;
    a20_iovec_t riov = { (uint64_t)b, 1 };
    if (a20_status_is_err(a20_hdl_read(f, &riov, 1, &got)))
        return fail("opc-read1");
    if (a20_status_is_err(a20_hdl_read(f, &riov, 1, &got)))
        return fail("opc-read2");
    a20_status_t r = a20_hdl_read(f, &riov, 1, &got);
    if (r != -A20_ERR_ACCESS && r != -A20_ERR_EXPIRED)
        return fail("opc-read3");

    a20_path_unlink(A20_HANDLE_NULL, path, (uint32_t)a20_strlen(path));
    return 0;
}

/* ---- Temporal capabilities: expiry + sweeper auto-close (03-handle.md §2.6.4) ---- */

static int temporal_auto_close(void)
{
    const char *path = "/tmp/native_autoclose.txt";
    a20_handle_t f = open_file(path,
                               A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR | A20_PATH_OPEN_TRUNC,
                               A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_CONTROL |
                               A20_RIGHT_DUP);
    if (f == A20_HANDLE_NULL)
        return fail("ac-open");

    uint64_t now = 0;
    if (a20_status_is_err(a20_clock_get(A20_CLOCK_MONOTONIC, &now)))
        return fail("ac-clock");
    if (a20_status_is_err(a20_hdl_set_temporal(f, now + 200ULL * 1000 * 1000, 0,
                                               A20_TEMPORAL_EXPIRY_ABSOLUTE |
                                               A20_TEMPORAL_AUTO_CLOSE)))
        return fail("ac-set");

    /* The sweeper runs every ~100ms; 1s is comfortably past the deadline. */
    a20_time_t d = { .secs = 1, .nsecs = 0 };
    a20_thread_sleep(d);

    a20_handle_info_t info;
    a20_memset(&info, 0, sizeof(info));
    if (a20_hdl_query(f, &info) != -A20_ERR_BAD_HANDLE)
        return fail("ac-query");

    a20_path_unlink(A20_HANDLE_NULL, path, (uint32_t)a20_strlen(path));
    return 0;
}

/* ---- handle_set_meta / handle_xattr (03-handle.md §6, 0x0107-0x010B) ---- */

static int set_meta_fields(void)
{
    const char *path = "/tmp/native_meta.txt";
    a20_handle_t f = open_file(path,
                               A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR | A20_PATH_OPEN_TRUNC,
                               A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_STAT);
    if (f == A20_HANDLE_NULL)
        return fail("meta-open");

    a20_iovec_t w = { (uint64_t)"metadata", 8 };
    if (a20_status_is_err(a20_hdl_write(f, &w, 1, NULL)))
        return fail("meta-write");

    if (a20_hdl_set_meta(f, 0, 0, 0) != -A20_ERR_INVALID_ARGUMENT)
        return fail("meta-empty-flags");
    if (a20_hdl_set_meta(f, 1u << 20, 0, 0) != -A20_ERR_INVALID_ARGUMENT)
        return fail("meta-reserved-bit");
    if (a20_hdl_set_meta(f, A20_SET_META_CTIME, 0, 0) != -A20_ERR_NOT_SUPPORTED)
        return fail("meta-ctime");

    if (a20_status_is_err(a20_hdl_set_meta(f, A20_SET_META_MODE, 0640, 0)))
        return fail("meta-chmod");
    a20_stat_t st;
    a20_memset(&st, 0, sizeof(st));
    if (a20_status_is_err(a20_hdl_stat(f, &st)))
        return fail("meta-stat-mode");
    if ((st.mode & 07777) != 0640)
        return fail("meta-mode-value");

    /* TRUNCATE and MTIME are the one legal pair: val0 carries the length,
     * val1 the mtime.  Both must land, and the explicit mtime has to survive
     * the truncate that refreshes it from the clock. */
    const uint64_t mt = 1500000000ull;
    if (a20_status_is_err(a20_hdl_set_meta(f, A20_SET_META_TRUNCATE | A20_SET_META_MTIME,
                                           3, mt)))
        return fail("meta-trunc-mtime");
    a20_memset(&st, 0, sizeof(st));
    if (a20_status_is_err(a20_hdl_stat(f, &st)))
        return fail("meta-stat-trunc");
    if (st.size_bytes != 3 || st.mtime_ns != mt)
        return fail("meta-trunc-value");

    const uint64_t at = 1400000000ull;
    if (a20_status_is_err(a20_hdl_set_meta(f, A20_SET_META_ATIME, at, 0)))
        return fail("meta-atime");
    a20_memset(&st, 0, sizeof(st));
    if (a20_status_is_err(a20_hdl_stat(f, &st)))
        return fail("meta-stat-atime");
    if (st.atime_ns != at)
        return fail("meta-atime-value");

    a20_hdl_close(f);
    a20_path_unlink(A20_HANDLE_NULL, path, (uint32_t)a20_strlen(path));
    return 0;
}

static int xattr_rights_split(void)
{
    const char *key = "user.native";
    const char *val = "v";
    const char *path = "/tmp/native_xattr.txt";
    a20_handle_t f = open_file(path,
                               A20_PATH_OPEN_CREATE | A20_PATH_OPEN_RDWR,
                               A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_STAT |
                               A20_RIGHT_DUP);
    if (f == A20_HANDLE_NULL)
        return fail("xattr-open");

    if (a20_status_is_err(a20_hdl_xattr_set(f, key, val, 1)))
        return fail("xattr-set");
    char got[8];
    a20_memset(got, 0, sizeof(got));
    uint64_t out_len = 0;
    if (a20_status_is_err(a20_hdl_xattr_get(f, key, got, sizeof(got), &out_len)))
        return fail("xattr-get");
    if (out_len != 1 || got[0] != 'v')
        return fail("xattr-get-value");
    if (a20_status_is_err(a20_hdl_xattr_remove(f, key)))
        return fail("xattr-remove");
    if (a20_status_is_ok(a20_hdl_xattr_get(f, key, NULL, 0, NULL)))
        return fail("xattr-after-remove");

    /* A directory capability has no WRITE in its rights ceiling, so setting
     * an attribute through one is refused however it was opened. */
    a20_path_open_args_t dargs;
    a20_memset(&dargs, 0, sizeof(dargs));
    dargs.size = sizeof(dargs);
    dargs.version = 1;
    dargs.dir = A20_HANDLE_NULL;
    dargs.path = (uint64_t)"/tmp";
    dargs.path_len = 4;
    dargs.rights = A20_RIGHT_READ | A20_RIGHT_STAT | A20_RIGHT_DUP;
    if (a20_status_is_err(a20_path_open(&dargs)))
        return fail("xattr-dopen");
    if (a20_hdl_xattr_set(dargs.out_handle, key, val, 1) != -A20_ERR_ACCESS)
        return fail("xattr-dir-set");
    /* get is not rights-blocked on a directory handle; the attribute simply is
     * not there, since nothing could have set it. */
    if (a20_hdl_xattr_get(dargs.out_handle, key, NULL, 0, NULL) == -A20_ERR_ACCESS)
        return fail("xattr-dir-get");
    a20_hdl_close(dargs.out_handle);

    /* set needs WRITE; a STAT-only dup must be refused. */
    a20_handle_dup_args_t dup_args;
    a20_memset(&dup_args, 0, sizeof(dup_args));
    dup_args.size = sizeof(dup_args);
    dup_args.version = 1;
    dup_args.source = f;
    dup_args.rights_mask = A20_RIGHT_STAT;
    dup_args.out_handle = A20_HANDLE_NULL;
    if (a20_status_is_err(a20_hdl_dup(&dup_args)))
        return fail("xattr-dup");
    if (a20_hdl_xattr_set(dup_args.out_handle, key, val, 1) != -A20_ERR_ACCESS)
        return fail("xattr-stat-only-set");
    a20_hdl_close(dup_args.out_handle);

    a20_hdl_close(f);
    a20_path_unlink(A20_HANDLE_NULL, path, (uint32_t)a20_strlen(path));
    return 0;
}


/* A revocation group survives dup and channel transfer; revoking from the
 * original handle invalidates every descendant while unrelated handles stay
 * valid, and the internal group id is not exposed by GET_TEMPORAL. */
static int capability_revocation(void)
{
    a20_channel_pair_t pair;
    if (a20_status_is_err(a20_channel_create(&pair)))
        return fail("rev-create");
    a20_handle_t owner = pair.endpoints[0];
    a20_handle_t peer = pair.endpoints[1];

    if (a20_hdl_make_revocable(owner) != A20_OK)
        return fail("rev-make");
    /* SET_TEMPORAL must preserve the internal revocation-group id. */
    if (a20_hdl_set_temporal(owner, 0, 100, A20_TEMPORAL_OP_COUNT) != A20_OK)
        return fail("rev-temporal-set");

    a20_handle_dup_args_t dup;
    a20_memset(&dup, 0, sizeof(dup));
    dup.size = sizeof(dup);
    dup.version = 1;
    dup.source = owner;
    dup.rights_mask = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_STAT |
                      A20_RIGHT_DUP | A20_RIGHT_TRANSFER;
    dup.out_handle = A20_HANDLE_NULL;
    if (a20_status_is_err(a20_hdl_dup(&dup)))
        return fail("rev-dup");
    a20_handle_t duplicated = dup.out_handle;

    a20_handle_temporal_args_t ta;
    a20_memset(&ta, 0, sizeof(ta));
    if (a20_hdl_get_temporal(owner, &ta) != A20_OK)
        return fail("rev-temp-get");
    if (ta.temporal_flags != A20_TEMPORAL_OP_COUNT)
        return fail("rev-temp-leak");

    if (a20_channel_send_rights(owner, "r", 1, duplicated,
                                A20_RIGHT_READ | A20_RIGHT_STAT) != A20_OK)
        return fail("rev-send");
    char byte = 0;
    uint32_t blen = sizeof(byte);
    a20_handle_t received = A20_HANDLE_NULL;
    uint32_t hcount = 1;
    a20_status_t rr = a20_channel_recv(peer, &byte, &blen, &received, &hcount);
    if (a20_status_is_err(rr) || hcount != 1 || received == A20_HANDLE_NULL)
        return fail("rev-recv");

    a20_handle_info_t info;
    a20_memset(&info, 0, sizeof(info));
    if (a20_hdl_query(duplicated, &info) != A20_OK ||
        a20_hdl_query(received, &info) != A20_OK)
        return fail("rev-live");

    if (a20_hdl_revoke(owner) != A20_OK)
        return fail("rev-revoke");

    if (a20_hdl_query(owner, &info) != -A20_ERR_ACCESS ||
        a20_hdl_query(duplicated, &info) != -A20_ERR_ACCESS ||
        a20_hdl_query(received, &info) != -A20_ERR_ACCESS)
        return fail("rev-still-live");
    if (a20_hdl_query(peer, &info) != A20_OK)
        return fail("rev-unrelated");

    if (a20_hdl_close(received) != A20_OK ||
        a20_hdl_close(duplicated) != A20_OK ||
        a20_hdl_close(owner) != A20_OK ||
        a20_hdl_close(peer) != A20_OK)
        return fail("rev-close");

    /* A queued revocable handle must survive the sender closing its last
     * local copy before the receiver commits the transfer. */
    a20_channel_pair_t qpair;
    if (a20_status_is_err(a20_channel_create(&qpair)))
        return fail("rev-qcreate");
    a20_status_t mem = a20_vm_create_object(4096, 0);
    if (mem < 0) {
        a20_hdl_close(qpair.endpoints[0]);
        a20_hdl_close(qpair.endpoints[1]);
        return fail("rev-qmem");
    }
    a20_handle_t memh = (a20_handle_t)mem;
    if (a20_hdl_make_revocable(memh) != A20_OK ||
        a20_channel_send_rights(qpair.endpoints[0], "s", 1, memh,
                                A20_RIGHT_READ | A20_RIGHT_STAT) != A20_OK ||
        a20_hdl_close(memh) != A20_OK) {
        a20_hdl_close(qpair.endpoints[0]);
        a20_hdl_close(qpair.endpoints[1]);
        return fail("rev-qsend");
    }
    a20_handle_t qrecv = A20_HANDLE_NULL;
    blen = sizeof(byte);
    hcount = 1;
    rr = a20_channel_recv(qpair.endpoints[1], &byte, &blen, &qrecv, &hcount);
    if (a20_status_is_err(rr) || qrecv == A20_HANDLE_NULL ||
        a20_hdl_query(qrecv, &info) != A20_OK) {
        a20_hdl_close(qpair.endpoints[0]);
        a20_hdl_close(qpair.endpoints[1]);
        return fail("rev-qrecv");
    }
    a20_hdl_close(qrecv);

    /* A revoked group in flight must fail closed when the sender closes its
     * last local handle before the receiver commits the transfer. */
    a20_status_t mem2 = a20_vm_create_object(4096, 0);
    if (mem2 < 0) {
        a20_hdl_close(qpair.endpoints[0]);
        a20_hdl_close(qpair.endpoints[1]);
        return fail("rev-rmem");
    }
    a20_handle_t mem2h = (a20_handle_t)mem2;
    if (a20_hdl_make_revocable(mem2h) != A20_OK ||
        a20_channel_send_rights(qpair.endpoints[0], "t", 1, mem2h,
                                A20_RIGHT_READ | A20_RIGHT_STAT) != A20_OK ||
        a20_hdl_revoke(mem2h) != A20_OK ||
        a20_hdl_close(mem2h) != A20_OK) {
        a20_hdl_close(qpair.endpoints[0]);
        a20_hdl_close(qpair.endpoints[1]);
        return fail("rev-rsend");
    }
    qrecv = A20_HANDLE_NULL;
    blen = sizeof(byte);
    hcount = 1;
    rr = a20_channel_recv(qpair.endpoints[1], &byte, &blen, &qrecv, &hcount);
    if (rr != -A20_ERR_ACCESS || qrecv != A20_HANDLE_NULL) {
        a20_hdl_close(qpair.endpoints[0]);
        a20_hdl_close(qpair.endpoints[1]);
        return fail("rev-rrecv");
    }
    a20_hdl_close(qpair.endpoints[0]);
    a20_hdl_close(qpair.endpoints[1]);

    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "revoke ok\n", 10, NULL);
    return 0;
}

static void limit_worker(uint64_t arg)
{
    (void)arg;
    a20_thread_exit(0);
}

/* task_get_limits/task_set_limits expose and enforce three real Native
 * budgets: the handle-table quota, the address-space/VMO budget, and a
 * per-process thread cap independent of uid-wide RLIMIT_NPROC. */
static int task_limits_budget(void)
{
    a20_handle_t self = (a20_handle_t)a20_task_self();
    if (self == A20_HANDLE_NULL)
        return fail("lim-self");

    a20_resource_limits_t original;
    a20_memset(&original, 0, sizeof(original));
    if (a20_task_get_limit(self, &original) != A20_OK) {
        a20_hdl_close(self);
        return fail("lim-get");
    }

    uint64_t stack = 0;
    if (a20_vm_alloc_pages(16, 3 /* RW */, &stack) != A20_OK) {
        a20_hdl_close(self);
        return fail("lim-stack");
    }

    a20_resource_limits_t next = original;
    next.max_memory_bytes = 64ULL << 20;
    if (a20_task_set_limit(self, &next) != A20_OK) {
        a20_hdl_close(self);
        return fail("lim-set-mem");
    }
    a20_resource_limits_t queried;
    a20_memset(&queried, 0, sizeof(queried));
    if (a20_task_get_limit(self, &queried) != A20_OK ||
        queried.max_memory_bytes != (64ULL << 20)) {
        a20_hdl_close(self);
        return fail("lim-get-mem");
    }

    a20_status_t vmo = a20_vm_create_object(65ULL << 20, 0);
    if (vmo >= 0) {
        a20_hdl_close((a20_handle_t)vmo);
        a20_hdl_close(self);
        return fail("lim-vmo-over");
    }
    if (vmo != -A20_ERR_NO_MEMORY) {
        a20_hdl_close(self);
        return fail("lim-vmo-err");
    }
    a20_status_t small = a20_vm_create_object(1ULL << 20, 0);
    if (small < 0) {
        a20_hdl_close(self);
        return fail("lim-vmo-small");
    }
    a20_hdl_close((a20_handle_t)small);

    next.max_threads = 1;
    if (a20_task_set_limit(self, &next) != A20_OK) {
        a20_hdl_close(self);
        return fail("lim-set-thread");
    }
    a20_memset(&queried, 0, sizeof(queried));
    if (a20_task_get_limit(self, &queried) != A20_OK ||
        queried.max_threads != 1) {
        a20_hdl_close(self);
        return fail("lim-get-thread");
    }

    a20_thread_create_args_t tc;
    a20_memset(&tc, 0, sizeof(tc));
    tc.entry = (uint64_t)limit_worker;
    tc.arg = 0;
    tc.stack_base = (stack + 16 * 4096) & ~15ULL;
    tc.stack_size = 16 * 4096;
    tc.tls_base = 0;
    if (a20_thread_create(&tc) != -A20_ERR_NO_SPACE) {
        a20_hdl_close(self);
        return fail("lim-thread-deny");
    }

    next.max_threads = 0; /* clear to unlimited */
    if (a20_task_set_limit(self, &next) != A20_OK) {
        a20_hdl_close(self);
        return fail("lim-clear-thread");
    }
    a20_memset(&tc, 0, sizeof(tc));
    tc.entry = (uint64_t)limit_worker;
    tc.stack_base = (stack + 16 * 4096) & ~15ULL;
    tc.stack_size = 16 * 4096;
    a20_status_t th = a20_thread_create(&tc);
    if (th < 0) {
        a20_hdl_close(self);
        return fail("lim-thread-allow");
    }
    a20_hdl_close((a20_handle_t)th);

    next.max_memory_bytes = original.max_memory_bytes;
    next.max_threads = original.max_threads;
    if (a20_task_set_limit(self, &next) != A20_OK) {
        a20_hdl_close(self);
        return fail("lim-restore");
    }
    a20_hdl_close(self);
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "limits ok\n", 10, NULL);
    return 0;
}

int main(int argc, char **argv, char **envp)
{
    (void)argc;
    (void)argv;
    (void)envp;

    a20_start_info_t *si = a20_get_start_info();
    if (si)
        g_stdout = si->stdout_handle;

    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "start\n", 6, NULL);

    if (argc > 1 && argv && argv[1] &&
        a20_strcmp(argv[1], "fdquota-child") == 0)
        return native_fd_quota_child();
    if (argc > 1 && argv && argv[1] &&
        a20_strcmp(argv[1], "vmoquota-child") == 0)
        return native_vmo_quota_child();
    if (argc > 1 && argv && argv[1] &&
        a20_strcmp(argv[1], "cpuquota-child") == 0)
        return native_cpu_quota_child();

    if (native_open_does_not_allocate_linux_fds() != 0)
        return 1;

    if (native_accept_publishes_handle() != 0)
        return 1;

    if (handle_dup_rights_downgrade() != 0)
        return 1;
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "dup ok\n", 7, NULL);

    if (handle_transfer_byte_move() != 0)
        return 1;
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "xfer ok\n", 8, NULL);

    if (handle_transfer_peek() != 0)
        return 1;
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "peek ok\n", 8, NULL);

    if (handle_transfer_offsets() != 0)
        return 1;
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "offset ok\n", 10, NULL);

    if (handle_transfer_missing_right() != 0)
        return 1;
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "miss ok\n", 8, NULL);

    if (handle_transfer_bad_handle() != 0)
        return 1;
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "bad ok\n", 7, NULL);

    if (handle_transfer_partial() != 0)
        return 1;
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "part ok\n", 8, NULL);

    if (typed_channel_enforced() != 0)
        return 1;
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "tchan ok\n", 9, NULL);

    if (channel_blocking_recv() != 0)
        return 1;
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "bch ok\n", 7, NULL);

    if (event_wait_blocks() != 0)
        return 1;
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "evq ok\n", 7, NULL);

    if (temporal_op_count() != 0)
        return 1;
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "opc ok\n", 7, NULL);

    if (temporal_auto_close() != 0)
        return 1;
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "ac ok\n", 6, NULL);

    if (set_meta_fields() != 0)
        return 1;
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "meta ok\n", 9, NULL);

    if (xattr_rights_split() != 0)
        return 1;
    if (g_stdout != A20_HANDLE_NULL)
        a20_hdl_write_buf(g_stdout, "xattr ok\n", 10, NULL);

    if (capability_revocation() != 0)
        return 1;

    if (task_limits_budget() != 0)
        return 1;

    if (native_resource_group_quotas(si, (argc > 0 && argv) ? argv[0] : NULL) != 0)
        return 1;

    /* Run last: reaping the child may leave a pending child-exit signal that
     * would interrupt later blocking waits in this process. */
    if (native_fd_quota_isolation(si, (argc > 0 && argv) ? argv[0] : NULL) != 0)
        return 1;

    return 0;
}
