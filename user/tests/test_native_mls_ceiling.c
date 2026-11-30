/*
 * MLS clearance-ceiling conformance.
 *
 * The parent spawns this image through task_spawn v5 with a fixed ceiling
 * (level 2, no categories).  The child must be able to raise its clearance to
 * level 2 and must be refused at level 3, at extra categories, and at a lower
 * label.  The parent then raises its own clearance and verifies a spawn whose
 * requested ceiling would start below the inherited clearance is rejected.
 */
#include "liba20rt/a20_sdk.h"
#include "liba20rt/crt0_a20.h"

#define MLS_PACK(level, cats) ((uint32_t)(level) | ((uint32_t)(cats) << 8))
#define A20_INTEGRITY_SLOT (A20_NATIVE_FD_HANDLE_BASE + 46u)

static a20_handle_t g_out = A20_HANDLE_NULL;

static void put(const char *s, uint32_t len)
{
    a20_hdl_write_buf(g_out, s, len, (void *)0);
}

static void put_str(const char *s)
{
    uint32_t n = 0;
    while (s[n]) n++;
    put(s, n);
}

static void put_u64(uint64_t v)
{
    char buf[24];
    int i = 24;
    if (!v) buf[--i] = '0';
    while (v) { buf[--i] = (char)('0' + v % 10); v /= 10; }
    put(buf + i, (uint32_t)(24 - i));
}

static int fail(int code, const char *msg)
{
    put_str("MLS_CEILING: FAIL ");
    put_str(msg);
    put("\n", 1);
    return code;
}

static int str_eq(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static int64_t set_label(uint32_t label)
{
    a20_security_context_t ctx;
    a20_memset(&ctx, 0, sizeof(ctx));
    ctx.size = sizeof(ctx);
    ctx.version = 1;
    int64_t st = a20_syscall6(A20_SYS_security_get_context,
                              (uint64_t)(uintptr_t)&ctx, 0, 0, 0, 0, 0);
    if (st != A20_OK)
        return st;
    ctx.label = label;
    return a20_syscall6(A20_SYS_security_set_context,
                        (uint64_t)(uintptr_t)&ctx, 0, 0, 0, 0, 0);
}

static int child_main(void)
{
    if (set_label(MLS_PACK(3, 0)) != -A20_ERR_ACCESS)
        return fail(10, "raise above ceiling was accepted");
    if (set_label(MLS_PACK(2, 0)) != A20_OK)
        return fail(11, "raise to ceiling was refused");
    if (set_label(MLS_PACK(2, 1)) != -A20_ERR_ACCESS)
        return fail(12, "category above ceiling was accepted");
    if (set_label(MLS_PACK(1, 0)) != -A20_ERR_ACCESS)
        return fail(13, "clearance lowering was accepted");
    if (set_label(MLS_PACK(2, 0)) != A20_OK)
        return fail(14, "equal clearance was refused");

    /* A child at ceiling 2 must not be able to widen its own bound to 3.
     * The validation happens before the image handle is consulted, so a NULL
     * image is enough to observe the ceiling decision. */
    a20_task_spawn_args_t ta;
    a20_memset(&ta, 0, sizeof(ta));
    ta.size = sizeof(ta);
    ta.version = 7;
    ta.image = A20_HANDLE_NULL;
    ta.clearance_ceiling = MLS_PACK(3, 0);
    ta.clearance_flags = A20_SPAWN_SET_CLEARANCE_CEILING;
    if (a20_syscall6(A20_SYS_task_spawn, (uint64_t)(uintptr_t)&ta,
                     0, 0, 0, 0, 0) != -A20_ERR_ACCESS)
        return fail(15, "child widened its own ceiling");

    put_str("MLS_CEILING: child PASS\n");
    return 0;
}

/* High-integrity child side: the endpoint at A20_INTEGRITY_SLOT is installed
 * by task_spawn v7's handle manifest and the parent's low-integrity send must
 * already have been rejected.  Stay alive briefly so the endpoint is owned. */
static int integrity_child(void)
{
    a20_handle_info_t info;
    a20_memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    info.version = 1;
    if (a20_hdl_query(A20_INTEGRITY_SLOT, &info) != A20_OK)
        return 30;
    a20_time_t nap = { .secs = 0, .nsecs = 300 * 1000 * 1000 };
    a20_thread_sleep(nap);
    return 0;
}

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    a20_start_info_t *si = a20_get_start_info();
    g_out = si ? si->stdout_handle : A20_HANDLE_NULL;
    if (g_out == A20_HANDLE_NULL)
        return 90;

    if (argc >= 2 && str_eq(argv[1], "--child"))
        return child_main();
    if (argc >= 2 && str_eq(argv[1], "--integrity-child"))
        return integrity_child();

    if (argc < 1 || !argv[0])
        return fail(1, "missing own image path");
    a20_handle_t root = si ? si->root_dir : A20_HANDLE_NULL;

    a20_path_open_args_t oa;
    a20_memset(&oa, 0, sizeof(oa));
    oa.size = sizeof(oa);
    oa.version = 1;
    oa.dir = A20_HANDLE_NULL;
    oa.flags = 0;
    oa.rights = A20_RIGHT_READ | A20_RIGHT_EXEC;
    oa.path = (uint64_t)(uintptr_t)argv[0];
    oa.path_len = (uint32_t)a20_strlen(argv[0]);
    oa.out_handle = A20_HANDLE_NULL;
    if (a20_path_open(&oa) != A20_OK)
        return fail(2, "cannot open own image");

    char *child_argv[3] = { argv[0], (char *)"--child", (void *)0 };
    a20_task_spawn_args_t ta;
    a20_memset(&ta, 0, sizeof(ta));
    ta.size = sizeof(ta);
    ta.version = 5;
    ta.image = oa.out_handle;
    ta.root_dir = root;
    ta.cwd_dir = A20_HANDLE_NULL;
    ta.event_queue = A20_HANDLE_NULL;
    ta.argv = (uint64_t)(uintptr_t)child_argv;
    ta.argc = 2;
    ta.envp = 0;
    ta.envc = 0;
    ta.handles = 0;
    ta.handle_count = 0;
    ta.flags = 0;
    ta.out_task = A20_HANDLE_NULL;
    ta.stdin_handle = A20_HANDLE_NULL;
    ta.stdout_handle = g_out;
    ta.stderr_handle = g_out;
    ta.clearance_ceiling = MLS_PACK(2, 0);
    ta.clearance_flags = A20_SPAWN_SET_CLEARANCE_CEILING;

    int64_t st = a20_syscall6(A20_SYS_task_spawn,
                              (uint64_t)(uintptr_t)&ta, 0, 0, 0, 0, 0);
    if (st < 0) {
        a20_hdl_close(oa.out_handle);
        return fail(3, "ceiling spawn failed");
    }
    a20_handle_t task = ta.out_task;
    a20_task_status_t ts;
    a20_memset(&ts, 0, sizeof(ts));
    ts.size = sizeof(ts);
    ts.version = 1;
    if (a20_task_wait(task, 0, &ts) != A20_OK || ts.exit_code != 0) {
        a20_hdl_close(task);
        a20_hdl_close(oa.out_handle);
        return fail(4, "ceiling child failed");
    }
    a20_hdl_close(task);
    put_str("MLS_CEILING: child checked\n");

    /* Biba negative: a low-integrity parent may not inject into a channel
     * whose peer endpoint belongs to a high-integrity child. */
    a20_channel_pair_t pair;
    if (a20_channel_create(&pair) != A20_OK) {
        a20_hdl_close(oa.out_handle);
        return fail(20, "integrity channel create failed");
    }
    a20_spawn_handle_t ish;
    ish.handle = pair.endpoints[1];
    ish.rights = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_STAT;
    ish.target_slot = A20_INTEGRITY_SLOT;
    ish.flags = 0;
    char *integrity_argv[3] = {
        argv[0], (char *)"--integrity-child", (void *)0
    };
    a20_memset(&ta, 0, sizeof(ta));
    ta.size = sizeof(ta);
    ta.version = 7;
    ta.image = oa.out_handle;
    ta.root_dir = root;
    ta.argv = (uint64_t)(uintptr_t)integrity_argv;
    ta.argc = 2;
    ta.handles = (uint64_t)(uintptr_t)&ish;
    ta.handle_count = 1;
    ta.stdout_handle = g_out;
    ta.stderr_handle = g_out;
    ta.integrity = 2;
    ta.integrity_flags = A20_SPAWN_SET_INTEGRITY;
    st = a20_syscall6(A20_SYS_task_spawn, (uint64_t)(uintptr_t)&ta,
                      0, 0, 0, 0, 0);
    a20_hdl_close(pair.endpoints[1]);
    if (st < 0) {
        a20_hdl_close(pair.endpoints[0]);
        a20_hdl_close(oa.out_handle);
        return fail(21, "integrity spawn failed");
    }
    uint8_t byte = 0x42;
    if (a20_channel_send(pair.endpoints[0], &byte, 1, 0, 0) !=
        -A20_ERR_ACCESS) {
        a20_hdl_close(pair.endpoints[0]);
        a20_hdl_close(ta.out_task);
        a20_hdl_close(oa.out_handle);
        return fail(22, "low integrity write-up was accepted");
    }
    a20_hdl_close(pair.endpoints[0]);
    a20_task_status_t its;
    a20_memset(&its, 0, sizeof(its));
    its.size = sizeof(its);
    its.version = 1;
    int64_t iwr;
    do {
        iwr = a20_task_wait(ta.out_task, 0, &its);
    } while (iwr == -A20_ERR_INTERRUPTED);
    if (iwr != A20_OK || its.exit_code != 0) {
        put_str("MLS_CEILING: integrity wait=");
        put_u64((uint64_t)(iwr < 0 ? -iwr : iwr));
        put_str(" exit=");
        put_u64((uint64_t)its.exit_code);
        put("\n", 1);
        a20_hdl_close(ta.out_task);
        a20_hdl_close(oa.out_handle);
        return fail(23, "integrity child failed");
    }
    a20_hdl_close(ta.out_task);
    put_str("MLS_INTEGRITY: PASS\n");

    /* A supervisor cannot create a child whose ceiling starts below the
     * classification the child would inherit. */
    if (set_label(MLS_PACK(4, 0)) != A20_OK) {
        a20_hdl_close(oa.out_handle);
        return fail(5, "parent self-raise failed");
    }
    a20_memset(&ta, 0, sizeof(ta));
    ta.size = sizeof(ta);
    ta.version = 5;
    ta.image = oa.out_handle;
    ta.root_dir = root;
    ta.argv = (uint64_t)(uintptr_t)child_argv;
    ta.argc = 2;
    ta.stdout_handle = g_out;
    ta.stderr_handle = g_out;
    ta.clearance_ceiling = MLS_PACK(2, 0);
    ta.clearance_flags = A20_SPAWN_SET_CLEARANCE_CEILING;
    st = a20_syscall6(A20_SYS_task_spawn, (uint64_t)(uintptr_t)&ta,
                      0, 0, 0, 0, 0);
    a20_hdl_close(oa.out_handle);
    if (st != -A20_ERR_INVALID_ARGUMENT)
        return fail(6, "spawn below inherited clearance was accepted");

    /* The console handle remains level 0; after this task raised its own
     * clearance, BLP no-write-down correctly rejects further console writes.
     * The exit status is the result of this final negative check. */
    return 0;
}
