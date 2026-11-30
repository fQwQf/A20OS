/*
 * Landlock vnode-anchor conformance.
 *
 * The parent creates /tmp/ll-vnode-anchor/file, a decoy-free outside
 * directory with a hardlink to that file, then spawns this image through
 * task_spawn v6 with one Landlock rule anchored at /tmp/ll-vnode-anchor.
 *
 * After the child is runnable but before it proceeds, the parent renames the
 * anchor directory to /tmp/ll-vnode-moved and recreates /tmp/ll-vnode-anchor
 * with a different inode ("decoy").  The confined child must still read the
 * file through the renamed path (rules follow the vnode), must be denied at
 * the old spelling (a path-prefix rule would wrongly allow it), and must be
 * denied through the hardlink whose parent directory is not covered.
 */
#include "liba20rt/a20_sdk.h"
#include "liba20rt/crt0_a20.h"

#define LL_READ_FILE  (1u << 2)
#define LL_WRITE_FILE (1u << 1)
#define LL_HANDLED    (LL_READ_FILE | LL_WRITE_FILE)
#define LL_SLOT       (A20_NATIVE_FD_HANDLE_BASE + 48u)

#define LL_ANCHOR "/tmp/ll-vnode-anchor"
#define LL_MOVED  "/tmp/ll-vnode-moved"
#define LL_OUTSIDE "/tmp/ll-vnode-outside"

static const char LL_ANCHOR_FILE[] = LL_ANCHOR "/file";
static const char LL_MOVED_FILE[]  = LL_MOVED "/file";
static const char LL_DECOY_FILE[]  = LL_ANCHOR "/decoy";
static const char LL_ALIAS_FILE[]  = LL_OUTSIDE "/alias";

static a20_handle_t g_out = A20_HANDLE_NULL;
static a20_handle_t g_root = A20_HANDLE_NULL;

static uint32_t slen(const char *s)
{
    uint32_t n = 0;
    while (s[n]) n++;
    return n;
}

static void put(const char *s, uint32_t len)
{
    a20_hdl_write_buf(g_out, s, len, (void *)0);
}

static void put_str(const char *s)
{
    put(s, slen(s));
}

static void put_u64(uint64_t v)
{
    char buf[24];
    int i = 24;
    if (!v) buf[--i] = '0';
    while (v) { buf[--i] = (char)('0' + v % 10); v /= 10; }
    put(buf + i, (uint32_t)(24 - i));
}

static int fail_status(int code, const char *msg, a20_status_t st)
{
    put_str("LANDLOCK_VNODE: FAIL ");
    put_str(msg);
    put_str(" status=");
    put_u64((uint64_t)(st < 0 ? -(int64_t)st : st));
    put("\n", 1);
    return code;
}

static int fail(int code, const char *msg)
{
    put_str("LANDLOCK_VNODE: FAIL ");
    put_str(msg);
    put("\n", 1);
    return code;
}

static int str_eq(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static a20_status_t make_dir(const char *path)
{
    a20_path_create_args_t a;
    a20_memset(&a, 0, sizeof(a));
    a.dir = A20_HANDLE_NULL;
    a.type = 1;
    a.mode = 0777;
    a.path = (uint64_t)(uintptr_t)path;
    a.path_len = slen(path);
    return a20_path_create(&a);
}

static a20_status_t make_file(const char *path, const char *data)
{
    a20_path_create_args_t a;
    a20_memset(&a, 0, sizeof(a));
    a.dir = A20_HANDLE_NULL;
    a.type = 0;
    a.mode = 0644;
    a.path = (uint64_t)(uintptr_t)path;
    a.path_len = slen(path);
    a20_status_t st = a20_path_create(&a);
    if (st != A20_OK)
        return st;
    uint64_t wrote = 0;
    st = a20_hdl_write_buf(a.out_handle, data, slen(data), &wrote);
    a20_hdl_close(a.out_handle);
    /* Handle writes report the byte count, not zero, on success. */
    if (st < 0)
        return st;
    return wrote == slen(data) ? A20_OK : -A20_ERR_IO;
}

static a20_status_t open_read(const char *path)
{
    a20_path_open_args_t a;
    a20_memset(&a, 0, sizeof(a));
    a.dir = A20_HANDLE_NULL;
    a.flags = 0;
    a.rights = A20_RIGHT_READ;
    a.path = (uint64_t)(uintptr_t)path;
    a.path_len = slen(path);
    a20_status_t st = a20_path_open(&a);
    if (st == A20_OK)
        a20_hdl_close(a.out_handle);
    return st;
}

static void remove_path(const char *path)
{
    a20_path_unlink(A20_HANDLE_NULL, path, slen(path));
}

/* Child side: wait until the parent has renamed the anchor and installed the
 * decoy, then probe the three cases. */
static int child_main(void)
{
    uint8_t byte = 0;
    uint32_t nbytes = 1;
    a20_handle_t handles[1];
    uint32_t nhandles = 1;
    a20_status_t rs =
        a20_channel_recv(LL_SLOT, &byte, &nbytes, handles, &nhandles);
    /* The receive syscall returns the byte count on success. */
    if (rs < 0 || nbytes != 1)
        return fail(10, "child sync recv failed");

    a20_status_t st = open_read(LL_MOVED_FILE);
    if (st != A20_OK)
        return fail_status(11, "renamed anchor subtree was denied", st);
    /* Native path_open folds the VFS EACCES into A20_ERR_NOT_FOUND; the
     * unconfined parent has just proven both objects exist, so a negative
     * result here is the Landlock denial. */
    st = open_read(LL_DECOY_FILE);
    if (st >= 0)
        return fail_status(12, "decoy at the old path was not denied", st);
    st = open_read(LL_ALIAS_FILE);
    if (st >= 0)
        return fail_status(13, "hardlink through an uncovered parent was allowed",
                           st);

    put_str("LANDLOCK_VNODE: child PASS\n");
    return 0;
}

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    a20_start_info_t *si = a20_get_start_info();
    g_out = si ? si->stdout_handle : A20_HANDLE_NULL;
    g_root = si ? si->root_dir : A20_HANDLE_NULL;
    if (g_out == A20_HANDLE_NULL || g_root == A20_HANDLE_NULL)
        return 90;

    if (argc >= 2 && str_eq(argv[1], "--child"))
        return child_main();
    if (argc < 1 || !argv[0])
        return fail(1, "missing own image path");
    a20_handle_t root = si ? si->root_dir : A20_HANDLE_NULL;

    /* Start from a clean slate: the image may persist within one boot. */
    remove_path(LL_DECOY_FILE);
    remove_path(LL_ANCHOR_FILE);
    remove_path(LL_ANCHOR);
    remove_path(LL_MOVED_FILE);
    remove_path(LL_MOVED);
    remove_path(LL_ALIAS_FILE);
    remove_path(LL_OUTSIDE);

    a20_status_t md = make_dir(LL_ANCHOR);
    if (md != A20_OK)
        return fail_status(2, "cannot create anchor directory", md);
    a20_status_t mf = make_file(LL_ANCHOR_FILE, "anchor-data");
    if (mf != A20_OK)
        return fail_status(3, "cannot create anchor file", mf);
    if (make_dir(LL_OUTSIDE) != A20_OK)
        return fail(4, "cannot create outside directory");
    if (a20_path_link(LL_ANCHOR_FILE, slen(LL_ANCHOR_FILE),
                      LL_ALIAS_FILE, slen(LL_ALIAS_FILE)) != A20_OK)
        return fail(5, "cannot create hardlink alias");

    a20_path_open_args_t oa;
    a20_memset(&oa, 0, sizeof(oa));
    oa.dir = A20_HANDLE_NULL;
    oa.flags = 0;
    oa.rights = A20_RIGHT_READ | A20_RIGHT_EXEC;
    oa.path = (uint64_t)(uintptr_t)argv[0];
    oa.path_len = slen(argv[0]);
    if (a20_path_open(&oa) != A20_OK)
        return fail(6, "cannot open own image");

    a20_channel_pair_t pair;
    if (a20_channel_create(&pair) != A20_OK) {
        a20_hdl_close(oa.out_handle);
        return fail(7, "cannot create sync channel");
    }

    a20_spawn_handle_t sh;
    sh.handle = pair.endpoints[1];
    sh.rights = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_STAT;
    sh.target_slot = LL_SLOT;
    sh.flags = 0;

    char *child_argv[3] = { argv[0], (char *)"--child", (void *)0 };
    a20_spawn_landlock_rule_t rule;
    a20_memset(&rule, 0, sizeof(rule));
    rule.path = (uint64_t)(uintptr_t)LL_ANCHOR;
    rule.path_len = slen(LL_ANCHOR);
    rule.allowed_access = LL_HANDLED;

    a20_task_spawn_args_t ta;
    a20_memset(&ta, 0, sizeof(ta));
    ta.size = sizeof(ta);
    ta.version = 7;
    ta.image = oa.out_handle;
    ta.root_dir = root;
    ta.argv = (uint64_t)(uintptr_t)child_argv;
    ta.argc = 2;
    ta.handles = (uint64_t)(uintptr_t)&sh;
    ta.handle_count = 1;
    ta.stdout_handle = g_out;
    ta.stderr_handle = g_out;
    ta.landlock_rules = (uint64_t)(uintptr_t)&rule;
    ta.landlock_rule_count = 1;
    ta.landlock_handled_access = LL_HANDLED;

    int64_t st = a20_syscall6(A20_SYS_task_spawn,
                              (uint64_t)(uintptr_t)&ta, 0, 0, 0, 0, 0);
    a20_hdl_close(pair.endpoints[1]);
    if (st < 0) {
        a20_hdl_close(pair.endpoints[0]);
        a20_hdl_close(oa.out_handle);
        return fail(8, "Landlock spawn failed");
    }

    /* The child is now blocking on the channel.  Move the anchor and put a
     * fresh inode at the old spelling before letting it run the probes. */
    if (a20_path_rename(LL_ANCHOR, slen(LL_ANCHOR),
                        LL_MOVED, slen(LL_MOVED)) != A20_OK) {
        a20_hdl_close(pair.endpoints[0]);
        a20_hdl_close(ta.out_task);
        a20_hdl_close(oa.out_handle);
        return fail(14, "anchor rename failed");
    }
    if (make_dir(LL_ANCHOR) != A20_OK ||
        make_file(LL_DECOY_FILE, "decoy-data") != A20_OK) {
        a20_hdl_close(pair.endpoints[0]);
        a20_hdl_close(ta.out_task);
        a20_hdl_close(oa.out_handle);
        return fail(15, "decoy setup failed");
    }

    /* The child's Native path_open folds every open failure into
     * A20_ERR_NOT_FOUND; prove all three fixture objects exist in the
     * unconfined parent before treating a negative child result as denial. */
    if (open_read(LL_MOVED_FILE) != A20_OK ||
        open_read(LL_DECOY_FILE) != A20_OK ||
        open_read(LL_ALIAS_FILE) != A20_OK) {
        a20_hdl_close(pair.endpoints[0]);
        a20_hdl_close(ta.out_task);
        a20_hdl_close(oa.out_handle);
        return fail(18, "fixture objects missing before child probe");
    }

    uint8_t byte = 0x5a;
    if (a20_channel_send(pair.endpoints[0], &byte, 1, 0, 0) != A20_OK) {
        a20_hdl_close(pair.endpoints[0]);
        a20_hdl_close(ta.out_task);
        a20_hdl_close(oa.out_handle);
        return fail(16, "sync send failed");
    }
    a20_hdl_close(pair.endpoints[0]);

    a20_task_status_t ts;
    a20_memset(&ts, 0, sizeof(ts));
    ts.size = sizeof(ts);
    ts.version = 1;
    int64_t wr;
    do {
        wr = a20_task_wait(ta.out_task, 0, &ts);
    } while (wr == -A20_ERR_INTERRUPTED);
    if (wr != A20_OK || ts.exit_code != 0) {
        a20_hdl_close(ta.out_task);
        a20_hdl_close(oa.out_handle);
        return fail(17, "vnode-anchor child failed");
    }
    a20_hdl_close(ta.out_task);
    a20_hdl_close(oa.out_handle);
    put_str("LANDLOCK_VNODE: PASS\n");
    return 0;
}
