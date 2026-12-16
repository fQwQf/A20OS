/*
 * Dual-ABI wait acceptance: one pipe open instance observed by a Linux
 * eventpoll registration and a Native EventQ watch at the same time.
 *
 * The two subscriptions must report their own ready bits and must cancel
 * independently.  This runs from the boot path with polling waits only; it
 * never parks, so it is safe before the scheduler is fully populated.
 */
#if defined(CONFIG_DUAL_ABI_WAIT_TEST) && \
    (defined(CONFIG_ABI_NATIVE) || defined(CONFIG_ABI_BOTH))

#include "core/types.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/fcntl.h"
#include "core/errno.h"
#include "core/poll.h"
#include "core/timer.h"
#include "core/consts.h"
#include "core/lock.h"
#include "mm/slab.h"
#include "fs/file.h"
#include "fs/fdtable.h"
#include "fs/readiness.h"
#include "fs/eventpoll.h"
#include "fs/pipe.h"
#include "fs/vfs.h"
#include "ipc/handle_table.h"
#include "ipc/ipc.h"
#include "cg/cgroup_impl.h"
#include "mm/vmo.h"
#include "proc/proc.h"
#include "proc/exec.h"
#include "proc/signal.h"
#include "security/landlock.h"
#include "abi/native/errno.h"
#include "abi/native/rights.h"
#include "abi/native/types.h"

#define WAIT_TEST_LINUX_COOKIE_A UINT64_C(0x1111)
#define WAIT_TEST_LINUX_COOKIE_B UINT64_C(0x2222)
#define WAIT_TEST_NATIVE_HANDLE_A 0x3333u
#define WAIT_TEST_NATIVE_DATA_A   UINT64_C(0x3333)
#define WAIT_TEST_NATIVE_HANDLE_B 0x4444u
#define WAIT_TEST_NATIVE_DATA_B   UINT64_C(0x4444)
#define WAIT_TEST_NATIVE_MASK \
    A20_EVENT_MASK(A20_EVENT_READABLE)

static void wait_test_result(int ok, const char *stage)
{
    if (ok)
        printf("[DUAL-ABI-WAIT] PASS\n");
    else
        printf("[DUAL-ABI-WAIT] FAIL %s\n", stage ? stage : "?");
}

/* Timer ticks are the platform counter, not milliseconds: QEMU virt runs at
 * 10 MHz, so a bare `+ 1` is a sub-microsecond timeout.  Worker rendezvous
 * waits use real milliseconds so a 2-vCPU chunk boot cannot lose them to a
 * scheduling delay. */
static bool wait_test_counter_reaches(volatile int *counter, int target,
                                      uint32_t timeout_ms)
{
    uint64_t deadline = timer_get_ticks() + MS_TO_TICKS(timeout_ms);
    uint64_t step = MS_TO_TICKS(1) ? MS_TO_TICKS(1) : 1;
    for (;;) {
        if (__atomic_load_n(counter, __ATOMIC_ACQUIRE) >= target)
            return true;
        if (timer_get_ticks() >= deadline)
            return false;
        proc_sleep_until(timer_get_ticks() + step);
    }
}

void a20_dual_abi_wait_test_run(void)
{
    vfile_t *rd = NULL;
    vfile_t *wr = NULL;
    vfile_t *rd2 = NULL;
    vfile_t *wr2 = NULL;
    vfile_t *rd_watch = NULL;
    a20_eventq_t *eq = NULL;
    int fd = -1;
    int fd_alias = -1;
    int reused_fd = -1;
    int epfd = -1;
    int closed_fd = -1;
    int ok = 0;
    const char *stage = "pipe";

    if (pipe_create_vfiles(&rd, &wr, O_NONBLOCK) < 0)
        goto out;

    stage = "eventq";
    eq = a20_eventq_create(0);
    if (!eq)
        goto out;

    /* Two Native aliases of the same open instance update one normal watch;
     * delivery must use the last registered source handle and user data. */
    stage = "watch-a";
    if (a20_eventq_watch(eq, WAIT_TEST_NATIVE_HANDLE_A, rd,
                         A20_OBJ_PIPE_ENDPOINT, WAIT_TEST_NATIVE_MASK,
                         WAIT_TEST_NATIVE_DATA_A, 0) < 0)
        goto out;
    stage = "watch-update";
    if (a20_eventq_watch(eq, WAIT_TEST_NATIVE_HANDLE_B, rd,
                         A20_OBJ_PIPE_ENDPOINT, WAIT_TEST_NATIVE_MASK,
                         WAIT_TEST_NATIVE_DATA_B, 0) < 0)
        goto out;

    stage = "fd";
    fd = fdtable_install_current_vfile(rd, 0);
    if (fd < 0)
        goto out;
    rd = NULL; /* the descriptor slot owns the reference now */

    rd_watch = fdtable_get_current_file_ref(fd);
    if (!rd_watch)
        goto out;

    stage = "epoll";
    epfd = eventpoll_create(0);
    if (epfd < 0)
        goto out;
    if (eventpoll_ctl(epfd, EPOLL_CTL_ADD, fd, EPOLLIN,
                      WAIT_TEST_LINUX_COOKIE_A) < 0)
        goto out;

    /* A dup alias names the same open instance but is a distinct epoll
     * registration keyed by (fd, identity). */
    stage = "dup";
    fd_alias = fdtable_dup_current(fd, 0, 0);
    if (fd_alias < 0)
        goto out;
    if (eventpoll_ctl(epfd, EPOLL_CTL_ADD, fd_alias, EPOLLIN,
                      WAIT_TEST_LINUX_COOKIE_B) < 0)
        goto out;

    /* One write must make the same open instance readable for all three
     * registrations. */
    stage = "write";
    if (vfs_write_file(wr, "x", 1) != 1)
        goto out;

    stage = "linux-two-cookies";
    int seen_a = 0, seen_b = 0;
    for (int tries = 0; tries < 4 && (!seen_a || !seen_b); tries++) {
        struct eventpoll_event lev[2];
        memset(lev, 0, sizeof(lev));
        int n = eventpoll_wait(epfd, lev, 2, 0, NULL, 0);
        if (n <= 0)
            break;
        for (int i = 0; i < n; i++) {
            if (!(lev[i].events & EPOLLIN))
                continue;
            if (lev[i].data == WAIT_TEST_LINUX_COOKIE_A)
                seen_a = 1;
            else if (lev[i].data == WAIT_TEST_LINUX_COOKIE_B)
                seen_b = 1;
        }
    }
    if (!seen_a || !seen_b)
        goto out;

    stage = "native-updated";
    a20_pending_event_t nev;
    memset(&nev, 0, sizeof(nev));
    if (a20_eventq_wait(eq, &nev, 1, 0) != 1 ||
        nev.source != WAIT_TEST_NATIVE_HANDLE_B ||
        nev.user_data != WAIT_TEST_NATIVE_DATA_B ||
        (nev.events & WAIT_TEST_NATIVE_MASK) == 0)
        goto out;

    /* Cancel one Linux registration, then close that fd and reuse its
     * number for a different open instance.  The dup registration and the
     * Native watch must still deliver their own results. */
    stage = "linux-cancel-a";
    if (eventpoll_ctl(epfd, EPOLL_CTL_DEL, fd, 0, 0) < 0)
        goto out;
    closed_fd = fd;
    fdtable_close_current(fd);
    fd = -1;

    stage = "fd-reuse";
    if (pipe_create_vfiles(&rd2, &wr2, O_NONBLOCK) < 0)
        goto out;
    int rd2_fd = fdtable_install_current_vfile(rd2, 0);
    if (rd2_fd < 0)
        goto out;
    rd2 = NULL;
    if (rd2_fd != closed_fd) {
        /* Force the new open instance into the closed number even if a lower
         * hole was available; close the temporary name afterwards. */
        if (fdtable_dup_to(NULL, rd2_fd, closed_fd, 0) < 0) {
            fdtable_close_current(rd2_fd);
            stage = "fd-reuse-number";
            goto out;
        }
        fdtable_close_current(rd2_fd);
        reused_fd = closed_fd;
    } else {
        reused_fd = rd2_fd;
    }

    stage = "native-after-reuse";
    memset(&nev, 0, sizeof(nev));
    if (a20_eventq_wait(eq, &nev, 1, 0) != 1 ||
        nev.source != WAIT_TEST_NATIVE_HANDLE_B ||
        nev.user_data != WAIT_TEST_NATIVE_DATA_B)
        goto out;

    stage = "linux-alias-after-reuse";
    struct eventpoll_event lev;
    memset(&lev, 0, sizeof(lev));
    if (eventpoll_wait(epfd, &lev, 1, 0, NULL, 0) != 1 ||
        (lev.events & EPOLLIN) == 0 ||
        lev.data != WAIT_TEST_LINUX_COOKIE_B)
        goto out;

    stage = "native-cancel-b";
    if (a20_eventq_cancel(eq, WAIT_TEST_NATIVE_HANDLE_B) < 0)
        goto out;
    memset(&nev, 0, sizeof(nev));
    if (a20_eventq_wait(eq, &nev, 1, 0) != -A20_ERR_WOULD_BLOCK) {
        stage = "native-cancel-check";
        goto out;
    }

    stage = "linux-alias-still";
    memset(&lev, 0, sizeof(lev));
    if (eventpoll_wait(epfd, &lev, 1, 0, NULL, 0) != 1 ||
        (lev.events & EPOLLIN) == 0 ||
        lev.data != WAIT_TEST_LINUX_COOKIE_B)
        goto out;

    ok = 1;

out:
    if (eq)
        a20_eventq_release(eq);
    if (epfd >= 0)
        fdtable_close_current(epfd);
    if (fd_alias >= 0)
        fdtable_close_current(fd_alias);
    if (reused_fd >= 0)
        fdtable_close_current(reused_fd);
    if (fd >= 0)
        fdtable_close_current(fd);
    if (wr)
        vfs_put_file(wr);
    if (wr2)
        vfs_put_file(wr2);
    if (rd_watch)
        vfs_put_file(rd_watch);
    if (rd)
        vfs_put_file(rd);
    if (rd2)
        vfs_put_file(rd2);
    wait_test_result(ok, stage);
}

/*
 * Linux EMFILE must be reported before O_CREAT can leave a filesystem
 * side effect.  With RLIMIT_NOFILE=0 the open must fail and the probe path
 * must still be absent.
 */
void a20_emfile_sideeffect_test_run(void)
{
    task_t *cur = proc_current();
    const char *path = "/dual_abi_emfile_probe";
    int ok = 0;
    const char *stage = "task";

    if (!cur)
        goto out;
    vfs_unlink(path);

    stage = "open";
    uint32_t saved = cur->limits.nofile;
    cur->limits.nofile = 0;
    int fd = vfs_openat2(AT_FDCWD, path, O_CREAT | O_RDWR, 0644, 0);
    cur->limits.nofile = saved;
    if (fd >= 0) {
        vfs_close(fd);
        vfs_unlink(path);
        stage = "not-emfile";
        goto out;
    }
    if (fd != -EMFILE) {
        stage = "wrong-error";
        goto out;
    }

    stage = "side-effect";
    kstat_t st;
    if (vfs_stat(path, &st) == 0) {
        vfs_unlink(path);
        goto out;
    }
    ok = 1;

out:
    if (ok)
        printf("[EMFILE-SIDEEFFECT] PASS\n");
    else
        printf("[EMFILE-SIDEEFFECT] FAIL %s\n", stage);
}

/*
 * Opening side effects: O_EXCL/O_TRUNC, a held directory reference as the
 * path start, and O_PATH must all report the documented result without
 * leaving an unintended disk change.
 */
static int open_sideeffect_check_excl_trunc(const char *path,
                                            const char *payload,
                                            const char **stage)
{
    kstat_t st;
    int fd = -1;
    *stage = "create";
    fd = vfs_openat2(AT_FDCWD, path, O_CREAT | O_RDWR, 0644, 0);
    if (fd < 0 || vfs_write(fd, payload, 6) != 6)
        goto fail;
    if (vfs_close(fd) < 0) {
        fd = -1;
        goto fail;
    }
    fd = -1;
    if (vfs_stat(path, &st) < 0 || st.st_size != 6)
        goto fail;

    *stage = "excl";
    if (vfs_openat2(AT_FDCWD, path, O_CREAT | O_EXCL | O_RDWR, 0644, 0) !=
        -EEXIST)
        goto fail;
    if (vfs_stat(path, &st) < 0 || st.st_size != 6)
        goto fail;
    printf("[OPEN-EXCL] PASS\n");

    *stage = "trunc";
    fd = vfs_openat2(AT_FDCWD, path, O_RDWR | O_TRUNC, 0, 0);
    if (fd < 0)
        goto fail;
    if (vfs_close(fd) < 0) {
        fd = -1;
        goto fail;
    }
    fd = -1;
    if (vfs_stat(path, &st) < 0 || st.st_size != 0)
        goto fail;
    printf("[OPEN-TRUNC] PASS\n");

    *stage = "restore";
    fd = vfs_openat2(AT_FDCWD, path, O_RDWR, 0, 0);
    if (fd < 0 || vfs_write(fd, payload, 6) != 6)
        goto fail;
    if (vfs_close(fd) < 0) {
        fd = -1;
        goto fail;
    }
    fd = -1;
    return vfs_stat(path, &st) == 0 && st.st_size == 6;

fail:
    if (fd >= 0)
        vfs_close(fd);
    return 0;
}

static int open_sideeffect_check_reldir_opath(const char *path,
                                              const char **stage)
{
    vfile_t *dir = NULL, *vf = NULL, *bad_dir = NULL, *bad_tmp = NULL;
    int fd = -1, ok = 0;
    kstat_t st;

    *stage = "reldir";
    if (vfs_open_ref(NULL, "/", O_RDONLY | O_DIRECTORY, 0, 0, &dir) < 0)
        goto out;
    char resolved[MAX_PATH_LEN];
    if (vfs_path_at_ref(dir, "dual_abi_open_probe", resolved,
                        sizeof(resolved), true) < 0 ||
        vfs_stat(resolved, &st) < 0 || st.st_size != 6)
        goto out;
    if (vfs_open_ref(dir, "dual_abi_open_probe", O_RDONLY, 0, 0, &vf) < 0 ||
        vfs_vfile_stat(vf, &st) < 0 || st.st_size != 6)
        goto out;
    vfs_put_file(vf);
    vf = NULL;

    /* A file reference is not a directory start. */
    if (vfs_open_ref(NULL, path, O_RDONLY, 0, 0, &bad_dir) < 0)
        goto out;
    if (vfs_open_ref(bad_dir, "x", O_RDONLY, 0, 0, &bad_tmp) != -ENOTDIR) {
        *stage = "reldir-notdir";
        goto out;
    }
    printf("[OPEN-RELDIR] PASS\n");

    *stage = "opath";
    fd = vfs_openat2(AT_FDCWD, path, O_PATH, 0, 0);
    if (fd < 0 || vfs_fstat(fd, &st) < 0 || st.st_size != 6)
        goto out;
    char byte = 0;
    if (vfs_read(fd, &byte, 1) >= 0) {
        *stage = "opath-read";
        goto out;
    }
    if (vfs_write(fd, "x", 1) >= 0) {
        *stage = "opath-write";
        goto out;
    }
    if (vfs_close(fd) < 0) {
        fd = -1;
        goto out;
    }
    fd = -1;
    if (vfs_stat(path, &st) < 0 || st.st_size != 6)
        goto out;
    printf("[OPEN-PATH] PASS\n");
    ok = 1;

out:
    if (fd >= 0)
        vfs_close(fd);
    if (vf)
        vfs_put_file(vf);
    if (bad_tmp)
        vfs_put_file(bad_tmp);
    if (bad_dir)
        vfs_put_file(bad_dir);
    if (dir)
        vfs_put_file(dir);
    return ok;
}

static int open_sideeffect_check_copyout(task_t *cur, const char **stage)
{
    vfile_t *vf = NULL, *expect = NULL;
    int fd2 = -1, alt = -1, ok = 0;

    /* Copyout rollback uses the binding identity: a slot replaced after the
     * caller took its reference must not be closed by the stale token. */
    *stage = "copyout";
    if (vfs_open_ref(NULL, "/", O_RDONLY | O_DIRECTORY, 0, 0, &vf) < 0)
        goto out;
    fd2 = fdtable_install_current_vfile(vf, 0);
    if (fd2 < 0)
        goto out;
    vf = NULL;
    expect = fdtable_get_current_file_ref(fd2);
    alt = expect ? fdtable_dup_current(0, 0, 0) : -1;
    if (!expect || alt < 0 || fdtable_dup_to(cur, alt, fd2, 0) < 0)
        goto out;
    fdtable_close_current(alt);
    alt = -1;
    if (fdtable_close_current_if_file(fd2, expect) != -EBADF) {
        *stage = "copyout-mismatch";
        goto out;
    }
    if (fdtable_get_current(fd2) != fd2) {
        *stage = "copyout-lost";
        goto out;
    }
    vfs_put_file(expect);
    expect = NULL;
    fdtable_close_current(fd2);
    fd2 = -1;

    if (vfs_open_ref(NULL, "/", O_RDONLY | O_DIRECTORY, 0, 0, &vf) < 0)
        goto out;
    fd2 = fdtable_install_current_vfile(vf, 0);
    if (fd2 < 0)
        goto out;
    vf = NULL;
    expect = fdtable_get_current_file_ref(fd2);
    if (!expect)
        goto out;
    if (fdtable_close_current_if_file(fd2, expect) != 0) {
        *stage = "copyout-match";
        goto out;
    }
    fd2 = -1;
    printf("[OPEN-COPYOUT] PASS\n");
    ok = 1;

out:
    if (fd2 >= 0)
        fdtable_close_current(fd2);
    if (alt >= 0)
        fdtable_close_current(alt);
    if (expect)
        vfs_put_file(expect);
    if (vf)
        vfs_put_file(vf);
    return ok;
}

static int open_sideeffect_check_romount(const char **stage)
{
    kstat_t st;
    /* A read-only mount must reject O_CREAT without creating the name. */
    *stage = "romount";
    vfs_mkdir("/dual_abi_ro", 0755);
    if (vfs_mount("none", "/dual_abi_ro", "tmpfs", VFS_MOUNT_RDONLY,
                  "size=1m") < 0) {
        *stage = "romount-mount";
        return 0;
    }
    int ok = 0;
    int ro_fd = vfs_openat2(AT_FDCWD, "/dual_abi_ro/new",
                            O_CREAT | O_RDWR, 0644, 0);
    if (ro_fd != -EROFS) {
        if (ro_fd >= 0)
            vfs_close(ro_fd);
        *stage = "romount-open";
    } else if (vfs_stat("/dual_abi_ro/new", &st) == 0) {
        *stage = "romount-side";
    } else {
        printf("[OPEN-ROMOUNT] PASS\n");
        ok = 1;
    }
    vfs_umount("/dual_abi_ro");
    vfs_rmdir("/dual_abi_ro");
    return ok;
}

static int open_sideeffect_check_landlock(task_t *cur, const char **stage)
{
    int fd = -1, okfd = -1, deny = -1, installed = 0, ok = 0;

    /* Landlock: only the allowlisted directory is readable. */
    *stage = "landlock";
    vfs_unlink("/dual_abi_ll_deny");
    vfs_unlink("/dual_abi_ll_dir/ok");
    vfs_rmdir("/dual_abi_ll_dir");
    vfs_mkdir("/dual_abi_ll_dir", 0755);
    fd = vfs_openat2(AT_FDCWD, "/dual_abi_ll_dir/ok",
                     O_CREAT | O_RDWR, 0644, 0);
    if (fd < 0)
        goto out;
    vfs_close(fd);
    fd = vfs_openat2(AT_FDCWD, "/dual_abi_ll_deny",
                     O_CREAT | O_RDWR, 0644, 0);
    if (fd < 0)
        goto out;
    vfs_close(fd);
    fd = -1;

    landlock_spawn_rule_t rule;
    memset(&rule, 0, sizeof(rule));
    strncpy(rule.path, "/dual_abi_ll_dir", sizeof(rule.path) - 1);
    rule.access = LANDLOCK_ACCESS_FS_READ_FILE;
    if (landlock_install_task_rules(cur, LANDLOCK_ACCESS_FS_READ_FILE,
                                    &rule, 1) < 0) {
        *stage = "landlock-install";
        goto out;
    }
    installed = 1;
    okfd = vfs_openat2(AT_FDCWD, "/dual_abi_ll_dir/ok", O_RDONLY, 0, 0);
    if (okfd < 0) {
        *stage = "landlock-allow";
        goto out;
    }
    deny = vfs_openat2(AT_FDCWD, "/dual_abi_ll_deny", O_RDONLY, 0, 0);
    if (deny != -EACCES) {
        *stage = "landlock-deny";
        goto out;
    }
    deny = -1;
    landlock_release_task(cur);
    installed = 0;
    deny = vfs_openat2(AT_FDCWD, "/dual_abi_ll_deny", O_RDONLY, 0, 0);
    if (deny < 0) {
        *stage = "landlock-release";
        goto out;
    }
    printf("[OPEN-LANDLOCK] PASS\n");
    ok = 1;

out:
    if (fd >= 0)
        vfs_close(fd);
    if (okfd >= 0)
        vfs_close(okfd);
    if (deny >= 0)
        vfs_close(deny);
    if (installed)
        landlock_release_task(cur);
    vfs_unlink("/dual_abi_ll_deny");
    vfs_unlink("/dual_abi_ll_dir/ok");
    vfs_rmdir("/dual_abi_ll_dir");
    return ok;
}

void a20_open_sideeffect_test_run(void)
{
    const char *path = "/dual_abi_open_probe";
    static const char payload[] = "abcdef";
    task_t *cur = proc_current();
    const char *stage = "setup";

    vfs_unlink(path);
    int ok = open_sideeffect_check_excl_trunc(path, payload, &stage) &&
             open_sideeffect_check_reldir_opath(path, &stage) &&
             open_sideeffect_check_copyout(cur, &stage) &&
             open_sideeffect_check_romount(&stage) &&
             open_sideeffect_check_landlock(cur, &stage);
    vfs_unlink(path);
    if (ok)
        printf("[OPEN-SIDEEFFECT] PASS\n");
    else
        printf("[OPEN-SIDEEFFECT] FAIL %s\n", stage);
}

/*
 * Signal interruption of a blocking FIFO open.  The opener runs in its own
 * kthread; the signal must abort the rendezvous and return the endpoint
 * counts/preallocation to the pre-open state.
 */
static const char *const g_fifo_signal_path = "/dual_abi_fifo_probe";
static volatile int g_fifo_signal_started;
static volatile int g_fifo_signal_done;
static volatile int64_t g_fifo_signal_result;

static void fifo_signal_opener(void)
{
    __atomic_store_n(&g_fifo_signal_started, 1, __ATOMIC_RELEASE);
    vfile_t *vf = NULL;
    int64_t r = vfs_open_ref(NULL, g_fifo_signal_path, O_RDONLY, 0, 0, &vf);
    if (r == 0 && vf)
        vfs_put_file(vf);
    __atomic_store_n(&g_fifo_signal_result, r, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fifo_signal_done, 1, __ATOMIC_RELEASE);
}

static int fifo_open_fd_count(task_t *task)
{
    int count = 0;
    int start = 0;
    for (;;) {
        int fd = -1;
        vfile_t *vf = NULL;
        int found = fdtable_next_open(task, start, &fd, &vf);
        if (found <= 0)
            break;
        vfs_put_file(vf);
        count++;
        start = fd + 1;
    }
    return count;
}

void a20_fifo_signal_test_run(void)
{
    task_t *cur = proc_current();
    int ok = 0;
    const char *stage = "task";
    int fds_before = -1;
    int child_pid = -1;

    if (!cur)
        goto out;

    stage = "mknod";
    vfs_unlink(g_fifo_signal_path);
    if (vfs_mknod(g_fifo_signal_path, S_IFIFO | 0644, 0) < 0)
        goto out;

    /* No reader: the nonblocking writer must fail with ENXIO. */
    stage = "baseline";
    int fd = vfs_openat2(AT_FDCWD, g_fifo_signal_path,
                         O_WRONLY | O_NONBLOCK, 0, 0);
    if (fd >= 0) {
        vfs_close(fd);
        stage = "baseline-writer";
        goto out;
    }
    if (fd != -ENXIO) {
        stage = "baseline-error";
        goto out;
    }

    fds_before = fifo_open_fd_count(cur);
    __atomic_store_n(&g_fifo_signal_started, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fifo_signal_done, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fifo_signal_result, 0, __ATOMIC_RELEASE);

    stage = "spawn";
    child_pid = proc_alloc(fifo_signal_opener);
    if (child_pid < 0)
        goto out;

    stage = "started";
    if (!wait_test_counter_reaches(&g_fifo_signal_started, 1, 2000))
        goto out;

    /* Give the opener time to reach the rendezvous, then interrupt it.
     * Re-send while waiting: a signal that lands just before the park is
     * legitimate, but a one-shot delivery must not leave the test sleeping. */
    proc_sleep_until(timer_get_ticks() + MS_TO_TICKS(5));
    stage = "signal";
    task_t *child = proc_find_get(child_pid);
    if (!child)
        goto out;
    int sent = signal_send_task(child, SIGUSR1);
    proc_put(child);
    if (sent < 0)
        goto out;

    stage = "wait";
    uint64_t wait_deadline = timer_get_ticks() + MS_TO_TICKS(5000);
    uint64_t retry_at = timer_get_ticks() + MS_TO_TICKS(100);
    while (!__atomic_load_n(&g_fifo_signal_done, __ATOMIC_ACQUIRE) &&
           timer_get_ticks() < wait_deadline) {
        proc_sleep_until(timer_get_ticks() + MS_TO_TICKS(10));
        if (timer_get_ticks() >= retry_at) {
            task_t *again = proc_find_get(child_pid);
            if (again) {
                (void)signal_send_task(again, SIGUSR1);
                proc_put(again);
            }
            retry_at = timer_get_ticks() + MS_TO_TICKS(100);
        }
    }
    if (!__atomic_load_n(&g_fifo_signal_done, __ATOMIC_ACQUIRE))
        goto out;

    stage = "result";
    if (__atomic_load_n(&g_fifo_signal_result, __ATOMIC_ACQUIRE) !=
        -ERESTARTSYS)
        goto out;

    /* The interrupted read end must not remain in the endpoint count. */
    stage = "endpoint";
    fd = vfs_openat2(AT_FDCWD, g_fifo_signal_path,
                     O_WRONLY | O_NONBLOCK, 0, 0);
    if (fd >= 0) {
        vfs_close(fd);
        stage = "reader-leaked";
        goto out;
    }
    if (fd != -ENXIO) {
        stage = "endpoint-error";
        goto out;
    }

    /* The FIFO is still usable, and the caller's fd table did not move. */
    stage = "reuse";
    int rfd = vfs_openat2(AT_FDCWD, g_fifo_signal_path,
                          O_RDONLY | O_NONBLOCK, 0, 0);
    if (rfd < 0)
        goto out;
    int wfd = vfs_openat2(AT_FDCWD, g_fifo_signal_path,
                          O_WRONLY | O_NONBLOCK, 0, 0);
    if (wfd < 0) {
        vfs_close(rfd);
        goto out;
    }
    vfs_close(wfd);
    vfs_close(rfd);
    if (fifo_open_fd_count(cur) != fds_before) {
        stage = "fd-reservation";
        goto out;
    }

    ok = 1;

out:
    if (child_pid >= 0 &&
        !__atomic_load_n(&g_fifo_signal_done, __ATOMIC_ACQUIRE)) {
        task_t *child = proc_find_get(child_pid);
        if (child) {
            (void)signal_send_task(child, SIGKILL);
            proc_put(child);
        }
    }
    vfs_unlink(g_fifo_signal_path);
    if (ok)
        printf("[OPEN-FIFO-SIGNAL] PASS\n");
    else
        printf("[OPEN-FIFO-SIGNAL] FAIL %s\n", stage);
}

/*
 * Lowest-free FD, high fixed duplication, word-boundary slots and a lowered
 * soft limit.  Runs in a fresh kthread whose fd table holds only 0/1/2.
 */
void a20_fd_limit_test_run(void)
{
    task_t *cur = proc_current();
    int f_low = -1, f_100 = -1, f_63 = -1, f_64 = -1;
    int f_last = -1, f_200 = -1;
    uint32_t saved_nofile = 0;
    int limit_changed = 0;
    int ok = 0;
    const char *stage = "task";

    if (!cur)
        goto out;

    /* Baseline: the kthread table must contain exactly 0/1/2. */
    stage = "baseline";
    int expect_fd = 0;
    for (;;) {
        int fd = -1;
        vfile_t *vf = NULL;
        int found = fdtable_next_open(cur, expect_fd, &fd, &vf);
        if (found <= 0)
            break;
        vfs_put_file(vf);
        if (fd != expect_fd || expect_fd > 2) {
            stage = "baseline-extra";
            goto out;
        }
        expect_fd = fd + 1;
    }
    if (expect_fd != 3) {
        stage = "baseline-missing";
        goto out;
    }

    stage = "dupfd-high";
    f_100 = fdtable_dup_current(0, 100, 0);
    if (f_100 != 100)
        goto out;
    stage = "lowest-after-high";
    f_low = fdtable_dup_current(0, 0, 0);
    if (f_low != 3)
        goto out;
    fdtable_close_current(f_low);
    f_low = -1;
    fdtable_close_current(f_100);
    f_100 = -1;

    stage = "word-boundary";
    f_63 = fdtable_dup_current(0, 63, 0);
    f_64 = fdtable_dup_current(0, 64, 0);
    if (f_63 != 63 || f_64 != 64)
        goto out;
    stage = "lowest-cross-word";
    f_low = fdtable_dup_current(0, 0, 0);
    if (f_low != 3)
        goto out;
    fdtable_close_current(f_low);
    f_low = -1;
    fdtable_close_current(f_63);
    f_63 = -1;
    fdtable_close_current(f_64);
    f_64 = -1;

    stage = "last-valid";
#ifdef CONFIG_FDTABLE_CHUNKED
    uint32_t saved_high_nofile = cur->limits.nofile;
    cur->limits.nofile = MAX_FILES;
#endif
    int last = MAX_FILES - 1;
    f_last = fdtable_dup_current(0, last, 0);
    if (f_last != last)
        goto out;
    stage = "over-last";
    if (fdtable_dup_current(0, MAX_FILES, 0) != -EMFILE)
        goto out;
    fdtable_close_current(f_last);
    f_last = -1;
#ifdef CONFIG_FDTABLE_CHUNKED
    cur->limits.nofile = saved_high_nofile;
#endif
    printf("[FD-LOWEST] PASS\n");

    stage = "soft-high";
    f_200 = fdtable_dup_current(0, 200, 0);
    if (f_200 != 200)
        goto out;

    saved_nofile = cur->limits.nofile;
    limit_changed = 1;
    cur->limits.nofile = 100;

    stage = "soft-lookup";
    if (fdtable_get_current(200) != 200)
        goto out;
    stage = "soft-deny";
    if (fdtable_dup_current(0, 150, 0) != -EMFILE)
        goto out;
    stage = "soft-lowest";
    f_low = fdtable_dup_current(0, 0, 0);
    if (f_low != 3)
        goto out;
    fdtable_close_current(f_low);
    f_low = -1;
    stage = "soft-close";
    if (fdtable_close_current(200) < 0)
        goto out;
    f_200 = -1;
    cur->limits.nofile = saved_nofile;
    limit_changed = 0;
    printf("[FD-SOFTLIMIT] PASS\n");

    ok = 1;

out:
    if (f_low >= 0)
        fdtable_close_current(f_low);
    if (f_100 >= 0)
        fdtable_close_current(f_100);
    if (f_63 >= 0)
        fdtable_close_current(f_63);
    if (f_64 >= 0)
        fdtable_close_current(f_64);
    if (f_last >= 0)
        fdtable_close_current(f_last);
    if (f_200 >= 0)
        fdtable_close_current(f_200);
    if (limit_changed)
        cur->limits.nofile = saved_nofile;
    if (ok)
        printf("[FD-LIMIT] PASS\n");
    else
        printf("[FD-LIMIT] FAIL %s\n", stage);
}

/*
 * Fork/CLONE_FILES inheritance and exec-time CLOEXEC cleanup, exercised on
 * real fd-table adapters with two synthetic task owners.
 */
void a20_dual_abi_share_test_task_init(task_t *t, int pid)
{
    memset(t, 0, sizeof(*t));
    spin_init(&t->park_lock);
    t->pid = pid;
    t->tgid = pid;
    t->limits.nofile = MAX_FILES;
    t->limits.nofile_max = MAX_FILES;
}

void a20_task_share_test_run(void)
{
    const char *path = "/dual_abi_share_probe";
    static const char payload[] = "abcdef";
    task_t *src = kcalloc(1, sizeof(*src));
    task_t *dst = kcalloc(1, sizeof(*dst));
    task_t *shared = kcalloc(1, sizeof(*shared));
    vfile_t *seed = NULL;
    vfile_t *svf = NULL;
    vfile_t *dvf = NULL;
    int efd = -1;
    int ok = 0;
    const char *stage = "alloc";

    if (!src || !dst || !shared)
        goto out;

    a20_dual_abi_share_test_task_init(src, 1001);
    a20_dual_abi_share_test_task_init(dst, 1002);
    a20_dual_abi_share_test_task_init(shared, 1003);
    fdtable_init(src);

    stage = "file";
    vfs_unlink(path);
    if (vfs_open_ref(NULL, path, O_CREAT | O_RDWR | O_TRUNC, 0644, 0,
                     &seed) < 0)
        goto out;
    if (vfs_write_file(seed, payload, 6) != 6)
        goto out;
    if (vfs_lseek_vfile(seed, 0, SEEK_SET) < 0)
        goto out;
    stage = "install";
    int sfd = fdtable_install_vfile(src, seed, 0);
    if (sfd != 3)
        goto out;
    seed = NULL; /* the slot owns the reference */

    svf = fdtable_get_file_ref(src, 3, NULL);
    if (!svf)
        goto out;
    /* Drive the shared open-instance offset to 6 through the source table. */
    if (vfs_write_file(svf, payload, 6) != 6 ||
        vfs_lseek_vfile(svf, 0, SEEK_CUR) != 6)
        goto out;

    /* Ordinary fork: private table, same open instance and offset. */
    stage = "fork-copy";
    if (fdtable_copy_checked(dst, src) < 0)
        goto out;
    dvf = fdtable_get_file_ref(dst, 3, NULL);
    if (!dvf || dvf != svf ||
        vfs_lseek_vfile(dvf, 0, SEEK_CUR) != 6)
        goto out;
    if (vfs_write_file(dvf, "x", 1) != 1 ||
        vfs_lseek_vfile(svf, 0, SEEK_CUR) != 7)
        goto out;
    printf("[SHARE-FORK] PASS\n");
    vfs_put_file(dvf);
    dvf = NULL;
    fdtable_release_files(dst);

    /* CLONE_FILES: the table is shared until exec-style unshare. */
    stage = "clone-files";
    fdtable_share(shared, src);
    if (shared->files != src->files)
        goto out;
    if (fdtable_unshare(shared) < 0)
        goto out;
    if (shared->files == src->files)
        goto out;
    dvf = fdtable_get_file_ref(shared, 3, NULL);
    if (!dvf || dvf != svf ||
        vfs_lseek_vfile(dvf, 0, SEEK_CUR) != 7)
        goto out;
    printf("[SHARE-CLONE-FILES] PASS\n");

    /* Exec cleanup: CLOEXEC dup disappears, the inherited fd stays. */
    stage = "cloexec";
    int cfd = fdtable_dup(shared, 3, 0, O_CLOEXEC);
    if (cfd < 0 || fdtable_get_cloexec(shared, cfd) != 1)
        goto out;
    fdtable_close_on_exec(shared);
    if (fdtable_get(shared, cfd) != -EBADF ||
        fdtable_get(shared, 3) != 3 ||
        fdtable_get(src, 3) != 3)
        goto out;
    printf("[SHARE-CLOEXEC] PASS\n");

    /* Failed exec: the table split fails before publication.  The original
     * shared table, its bindings and its CLOEXEC bits must remain intact. */
    stage = "exec-fail-share";
    fdtable_share(shared, src);
    if (shared->files != src->files)
        goto out;
    efd = fdtable_dup(shared, 3, 0, O_CLOEXEC);
    if (efd < 0 || fdtable_get_cloexec(shared, efd) != 1)
        goto out;
    stage = "exec-fail";
    fdtable_test_set_unshare_fail(1);
    if (fdtable_unshare(shared) != -ENOMEM) {
        fdtable_test_set_unshare_fail(0);
        goto out;
    }
    fdtable_test_set_unshare_fail(0);
    if (shared->files != src->files)
        goto out;
    dvf = fdtable_get_file_ref(shared, 3, NULL);
    if (!dvf || dvf != svf || vfs_lseek_vfile(dvf, 0, SEEK_CUR) != 7)
        goto out;
    vfs_put_file(dvf);
    dvf = NULL;
    if (fdtable_get(shared, efd) != efd ||
        fdtable_get(src, efd) != efd ||
        fdtable_get(src, 3) != 3 ||
        fdtable_get_cloexec(shared, efd) != 1 ||
        fdtable_get_cloexec(src, efd) != 1)
        goto out;
    printf("[SHARE-EXEC-FAIL] PASS\n");

    /* Successful exec: unshare publishes a private copy, then CLOEXEC
     * cleanup drops only the execing task's close-on-exec binding. */
    stage = "exec-split";
    if (fdtable_unshare(shared) < 0)
        goto out;
    if (shared->files == src->files)
        goto out;
    fdtable_close_on_exec(shared);
    if (fdtable_get(shared, efd) != -EBADF ||
        fdtable_get(shared, 3) != 3 ||
        fdtable_get(src, efd) != efd ||
        fdtable_get(src, 3) != 3)
        goto out;
    dvf = fdtable_get_file_ref(shared, 3, NULL);
    if (!dvf || dvf != svf || vfs_lseek_vfile(dvf, 0, SEEK_CUR) != 7)
        goto out;
    vfs_put_file(dvf);
    dvf = NULL;
    printf("[SHARE-EXEC-SPLIT] PASS\n");

    ok = 1;

out:
    fdtable_test_set_unshare_fail(0);
    if (efd >= 0) {
        fdtable_close(src, efd);
        efd = -1;
    }
    if (dvf)
        vfs_put_file(dvf);
    if (svf)
        vfs_put_file(svf);
    if (seed)
        vfs_put_file(seed);
    if (dst)
        fdtable_release_files(dst);
    if (shared)
        fdtable_release_files(shared);
    if (src)
        fdtable_release_files(src);
    kfree(dst);
    kfree(shared);
    kfree(src);
    vfs_unlink(path);
    if (ok)
        printf("[SHARE-COPY] PASS\n");
    else
        printf("[SHARE-COPY] FAIL %s\n", stage);
}

/*
 * Descriptor conversion at an ABI boundary: Linux fd N becomes Native handle
 * A20_NATIVE_FD_HANDLE_BASE + N, CLOEXEC descriptors are dropped, and the
 * reverse stdio adoption rebuilds fd 0/1/2 without retaining the old Linux
 * table.  This pins the one-active-namespace invariant without loading an ELF.
 */
void a20_exec_fd_handoff_test_run(void)
{
    const char *path = "/dual_abi_exec_fd_probe";
    task_t *t = NULL;
    struct a20_ht_internal *ht = NULL;
    vfile_t *vf = NULL;
    vfile_t *cloexec_vf = NULL;
    vfile_t *file_obj = NULL;
    vfile_t *restored = NULL;
    a20_handle_entry_t entry;
    uint32_t limit = 0;
    int ok = 0;
    const char *stage = "setup";

    t = kcalloc(1, sizeof(*t));
    if (!t)
        goto out;
    a20_dual_abi_share_test_task_init(t, 3405);
    fdtable_init(t);
    stage = "file";
    vfs_unlink(path);
    if (vfs_open_ref(NULL, path, O_CREAT | O_RDWR | O_TRUNC, 0644, 0,
                     &vf) < 0)
        goto out;
    if (fdtable_install_at(t, 7, vf, 0) < 0)
        goto out;
    vf = NULL; /* fd 7 owns the reference */
    if (vfs_open_ref(NULL, "/", O_RDONLY, 0, 0, &cloexec_vf) < 0)
        goto out;
    if (fdtable_install_at(t, 9, cloexec_vf, O_CLOEXEC) < 0)
        goto out;
    cloexec_vf = NULL;
    file_obj = fdtable_get_file_ref(t, 7, NULL);
    if (!file_obj)
        goto out;

    stage = "handoff";
    ht = a20_ht_create();
    if (!ht)
        goto out;
    if (a20_exec_native_fd_handoff_test(t, ht, &limit) < 0)
        goto out;
    if (limit != 8) {
        stage = "limit";
        goto out;
    }
    stage = "handle";
    if (a20_handle_lookup_ref_internal(
            ht, A20_NATIVE_FD_HANDLE_BASE + 7, A20_OBJ_FILE,
            A20_RIGHT_READ, &entry) < 0 ||
        entry.object != file_obj) {
        stage = "handle-object";
        goto out;
    }
    a20_object_release(entry.object, entry.type);
    stage = "cloexec";
    if (a20_handle_lookup_ref_internal(
            ht, A20_NATIVE_FD_HANDLE_BASE + 9, A20_OBJ_FILE,
            A20_RIGHT_READ, &entry) >= 0) {
        a20_object_release(entry.object, entry.type);
        stage = "cloexec-live";
        goto out;
    }
    printf("[EXEC-FD-HANDOFF] PASS fd=7 handle=%u cloexec_fd=9 dropped\n",
           (unsigned)(A20_NATIVE_FD_HANDLE_BASE + 7));

    stage = "stdio";
    t->a20_ht = ht;
    t->a20_stdin_h = (a20_handle_t)(A20_NATIVE_FD_HANDLE_BASE + 7);
    (void)fdtable_close(t, 0);
    a20_exec_native_stdio_restore_test(t);
    restored = fdtable_get_file_ref(t, 0, NULL);
    if (!restored || restored != file_obj) {
        stage = "stdio-object";
        goto out;
    }
    printf("[EXEC-STDIO-RESTORE] PASS fd=0 handle=%u\n",
           (unsigned)t->a20_stdin_h);
    fdtable_close_all_fds(t);
    if (fdtable_get(t, 0) >= 0 || fdtable_get(t, 7) >= 0) {
        stage = "one-abi";
        goto out;
    }
    printf("[ONE-ABI-STATE] PASS\n");
    ok = 1;

out:
    if (restored)
        vfs_put_file(restored);
    if (file_obj)
        vfs_put_file(file_obj);
    if (ht) {
        (void)a20_handle_remove(ht, A20_NATIVE_FD_HANDLE_BASE + 7);
        a20_ht_put_ref(ht);
    }
    if (t) {
        t->a20_ht = NULL;
        fdtable_close_all(t);
        fdtable_release_files(t);
        kfree(t);
    }
    if (vf)
        vfs_put_file(vf);
    if (cloexec_vf)
        vfs_put_file(cloexec_vf);
    vfs_unlink(path);
    if (!ok)
        printf("[EXEC-FD-HANDOFF] FAIL %s\n", stage);
}

/*
 * Linux->Native exec handoff: the same table/stage/commit-or-rollback
 * sequence used for stdio, root and the service endpoint.  A failed exec
 * must return every staged reference; a successful exec must publish the
 * handles into the task's table and keep one reference per binding.
 */
void a20_exec_handoff_test_run(void)
{
    const char *path = "/dual_abi_exec_handoff_probe";
    task_t probe;
    vfile_t *file_vf = NULL;
    vfile_t *dir_vf = NULL;
    uint32_t fh = 0, dh = 0;
    int file_holds = 0, dir_holds = 0;
    int ok = 0;
    const char *stage = "setup";

    memset(&probe, 0, sizeof(probe));
    vfs_unlink(path);
    if (vfs_open_ref(NULL, path, O_CREAT | O_RDWR | O_TRUNC, 0644, 0,
                     &file_vf) < 0)
        goto out;
    if (vfs_open_ref(NULL, "/", O_RDONLY, 0, 0, &dir_vf) < 0)
        goto out;

    /* Keep one held reference per object while the transaction owns another;
     * a rollback must drop only the staged reference. */
    vfile_get(file_vf);
    vfile_get(dir_vf);
    file_holds = vfile_ref_read(file_vf);
    dir_holds = vfile_ref_read(dir_vf);

    stage = "rollback";
    if (a20_exec_native_handoff_test(&probe, 0, file_vf, dir_vf,
                                     &fh, &dh) < 0)
        goto out;
    if (probe.a20_ht != NULL) {
        stage = "rollback-table";
        goto out;
    }
    if (vfile_ref_read(file_vf) != file_holds - 1 ||
        vfile_ref_read(dir_vf) != dir_holds - 1) {
        stage = "rollback-refs";
        goto out;
    }
    printf("[EXEC-HANDOFF-ROLLBACK] PASS\n");

    /* Commit: the table owns the staged references and exposes the mapped
     * handles; removing each binding drops exactly that reference. */
    vfile_get(file_vf);
    vfile_get(dir_vf);
    stage = "commit";
    if (a20_exec_native_handoff_test(&probe, 1, file_vf, dir_vf,
                                     &fh, &dh) < 0)
        goto out;
    if (!probe.a20_ht) {
        stage = "commit-table";
        goto out;
    }
    struct a20_ht_internal *ht = (struct a20_ht_internal *)probe.a20_ht;
    a20_handle_entry_t entry;
    stage = "commit-file";
    if (a20_handle_lookup_ref_internal(ht, (a20_handle_t)fh, A20_OBJ_FILE,
                                       A20_RIGHT_READ, &entry) < 0 ||
        entry.object != file_vf)
        goto out;
    a20_object_release(entry.object, entry.type);
    stage = "commit-dir";
    if (a20_handle_lookup_ref_internal(ht, (a20_handle_t)dh,
                                       A20_OBJ_DIRECTORY,
                                       A20_RIGHT_READ | A20_RIGHT_STAT,
                                       &entry) < 0 ||
        entry.object != dir_vf)
        goto out;
    a20_object_release(entry.object, entry.type);
    if (vfile_ref_read(file_vf) != file_holds ||
        vfile_ref_read(dir_vf) != dir_holds) {
        stage = "commit-refs";
        goto out;
    }
    stage = "commit-remove";
    if (a20_handle_remove(ht, (a20_handle_t)fh) < 0 ||
        a20_handle_remove(ht, (a20_handle_t)dh) < 0)
        goto out;
    if (vfile_ref_read(file_vf) != file_holds - 1 ||
        vfile_ref_read(dir_vf) != dir_holds - 1) {
        stage = "commit-drop";
        goto out;
    }
    a20_ht_put_ref(ht);
    probe.a20_ht = NULL;
    printf("[EXEC-HANDOFF-COMMIT] PASS\n");
    ok = 1;

out:
    if (probe.a20_ht) {
        a20_ht_put_ref((struct a20_ht_internal *)probe.a20_ht);
        probe.a20_ht = NULL;
    }
    if (file_vf)
        vfs_put_file(file_vf);
    if (dir_vf)
        vfs_put_file(dir_vf);
    vfs_unlink(path);
    if (!ok)
        printf("[EXEC-HANDOFF] FAIL %s\n", stage);
}

/*
 * Lost-wakeup barriers: a peer changes the endpoint at each of the three
 * readiness windows.  The engine must observe the change on its own recheck
 * or through the attached wait queue, never sleep until the deadline.
 */
static int g_wait_race_phase = -1;
static int g_wait_race_fired;
static vfile_t *g_wait_race_wr;
static task_t *g_wait_race_task;

static void wait_race_hook(int phase)
{
    if (proc_current() != g_wait_race_task ||
        phase != g_wait_race_phase || g_wait_race_fired || !g_wait_race_wr)
        return;
    g_wait_race_fired = 1;
    (void)vfs_write_file(g_wait_race_wr, "x", 1);
}

static int wait_race_once(int phase, const char *marker)
{
    vfile_t *rd = NULL;
    vfile_t *wr = NULL;
    int ok = 0;
    int result = -9999;
    const char *stage = "pipe";

    if (pipe_create_vfiles(&rd, &wr, O_NONBLOCK) < 0)
        goto out;

    g_wait_race_phase = phase;
    g_wait_race_fired = 0;
    g_wait_race_wr = wr;

    readiness_interest_t interest;
    memset(&interest, 0, sizeof(interest));
    interest.fd = -1;
    interest.vfile = rd;
    interest.events = POLLIN;
    interest.flags = READINESS_F_GLOBAL_FD;
    interest.expected_identity = rd->identity;

    uint64_t deadline = timer_get_ticks() +
                        (TICKS_PER_SEC > 0 ? TICKS_PER_SEC : 1);
    stage = "wait";
    result = readiness_wait_once(&interest, 1, NULL, 0, 1,
                                 deadline, true);
    if (phase == READINESS_TEST_AFTER_SAMPLE && result == READINESS_RETRY) {
        /* The first pass detects the source-generation change and asks the
         * adapter to retry; the retry must now observe the byte. */
        result = readiness_wait_once(&interest, 1, NULL, 0, 1,
                                     deadline, true);
    }
    if (result != 1) {
        stage = "result";
        goto out;
    }
    ok = 1;

out:
    g_wait_race_phase = -1;
    g_wait_race_wr = NULL;
    if (rd)
        vfs_put_file(rd);
    if (wr)
        vfs_put_file(wr);
    if (ok)
        printf("%s PASS\n", marker);
    else
        printf("[WAIT-RACE] FAIL %s/%s r=%d fired=%d\n",
               marker, stage, result, g_wait_race_fired);
    return ok;
}

void a20_wait_race_test_run(void)
{
    int ok = 1;
    g_wait_race_task = proc_current();
    readiness_test_set_hook(wait_race_hook);
    ok &= wait_race_once(READINESS_TEST_AFTER_SAMPLE,
                         "[WAIT-RACE-SAMPLE]");
    ok &= wait_race_once(READINESS_TEST_AFTER_ATTACH,
                         "[WAIT-RACE-ATTACH]");
    ok &= wait_race_once(READINESS_TEST_BEFORE_PARK,
                         "[WAIT-RACE-PARK]");
    readiness_test_set_hook(NULL);
    g_wait_race_task = NULL;
    if (ok)
        printf("[WAIT-RACE] PASS\n");
    else
        printf("[WAIT-RACE] FAIL\n");
}

/*
 * Wait clock expiry and weak-watch cleanup on target destruction: a timeout
 * returns TIMED_OUT, and dropping the last target reference removes the watch
 * so later cancel/wait calls no longer observe it.
 */
void a20_wait_lifetime_test_run(void)
{
    a20_eventq_t *eq = NULL;
    vfile_t *rd = NULL;
    vfile_t *wr = NULL;
    a20_pending_event_t ev;
    int ok = 0;
    const char *stage = "eventq";

    eq = a20_eventq_create(0);
    if (!eq)
        goto out;

    stage = "timeout";
    memset(&ev, 0, sizeof(ev));
    int64_t wait_rc = a20_eventq_wait(eq, &ev, 1, 20ULL * 1000 * 1000);
    if (wait_rc != -A20_ERR_TIMED_OUT) {
        stage = "timeout-result";
        goto out;
    }
    printf("[WAIT-TIMEOUT] PASS\n");

    stage = "target";
    if (pipe_create_vfiles(&rd, &wr, O_NONBLOCK) < 0)
        goto out;
    stage = "watch";
    if (a20_eventq_watch(eq, WAIT_TEST_NATIVE_HANDLE_A, rd,
                         A20_OBJ_PIPE_ENDPOINT, WAIT_TEST_NATIVE_MASK,
                         WAIT_TEST_NATIVE_DATA_A, 0) < 0)
        goto out;

    /* The watch is weak: this is the final reference, so the destroy hook
     * must remove the registration before the vfile is freed. */
    vfs_put_file(rd);
    rd = NULL;

    stage = "cancel-after-destroy";
    if (a20_eventq_cancel(eq, WAIT_TEST_NATIVE_HANDLE_A) !=
        -A20_ERR_NOT_FOUND)
        goto out;

    stage = "wait-after-destroy";
    memset(&ev, 0, sizeof(ev));
    if (a20_eventq_wait(eq, &ev, 1, 0) != -A20_ERR_WOULD_BLOCK)
        goto out;
    printf("[WAIT-DESTROY] PASS\n");

    ok = 1;

out:
    if (rd)
        vfs_put_file(rd);
    if (wr)
        vfs_put_file(wr);
    if (eq)
        a20_eventq_release(eq);
    if (ok)
        printf("[WAIT-LIFETIME] PASS\n");
    else
        printf("[WAIT-LIFETIME] FAIL %s\n", stage);
}

/*
 * Cancellation/destruction racing a notification callback.  The worker holds
 * a live target object but no queue reference, so the queue can be cancelled
 * or retired while its delivery walk is in flight.  The mismatched event type
 * deliberately avoids ring records: the test is about locking and lifetime,
 * not queue contents.
 */
static volatile int g_notify_race_started;
static volatile int g_notify_race_go;
static volatile int g_notify_race_done;
static volatile int g_notify_race_progress;
static void *g_notify_race_target;

static void notify_race_worker(void)
{
    __atomic_store_n(&g_notify_race_started, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&g_notify_race_go, __ATOMIC_ACQUIRE))
        proc_yield();
    for (int i = 0; i < 2000; i++) {
        __atomic_store_n(&g_notify_race_progress, i + 1, __ATOMIC_RELEASE);
        a20_event_notify(g_notify_race_target, A20_OBJ_PIPE_ENDPOINT,
                         A20_EVENT_SIGNALED, (uint64_t)i, 0);
        if ((i & 15) == 0)
            proc_yield();
    }
    __atomic_store_n(&g_notify_race_done, 1, __ATOMIC_RELEASE);
}

static int notify_race_wait_done(uint32_t timeout_ms)
{
    return wait_test_counter_reaches(&g_notify_race_done, 1, timeout_ms);
}

void a20_wait_concurrency_test_run(void)
{
    a20_eventq_t *eq = NULL;
    vfile_t *rd = NULL;
    vfile_t *wr = NULL;
    a20_pending_event_t ev;
    int worker_pid = -1;
    int ok = 0;
    const char *stage = "setup";

    if (pipe_create_vfiles(&rd, &wr, O_NONBLOCK) < 0)
        goto out;
    eq = a20_eventq_create(0);
    if (!eq)
        goto out;
    if (a20_eventq_watch(eq, WAIT_TEST_NATIVE_HANDLE_A, rd,
                         A20_OBJ_PIPE_ENDPOINT, WAIT_TEST_NATIVE_MASK,
                         WAIT_TEST_NATIVE_DATA_A, 0) < 0)
        goto out;

    g_notify_race_target = rd;
    __atomic_store_n(&g_notify_race_started, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_notify_race_go, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_notify_race_done, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_notify_race_progress, 0, __ATOMIC_RELEASE);
    stage = "cancel-spawn";
    worker_pid = proc_alloc(notify_race_worker);
    if (worker_pid < 0)
        goto out;
    if (!wait_test_counter_reaches(&g_notify_race_started, 1, 2000)) {
        stage = "cancel-start";
        goto out;
    }
    stage = "cancel-callback";
    __atomic_store_n(&g_notify_race_go, 1, __ATOMIC_RELEASE);
    if (!wait_test_counter_reaches(&g_notify_race_progress, 1, 2000)) {
        stage = "cancel-progress";
        goto out;
    }
    if (a20_eventq_cancel(eq, WAIT_TEST_NATIVE_HANDLE_A) < 0)
        goto out;
    if (!notify_race_wait_done(5000)) {
        stage = "cancel-worker";
        goto out;
    }
    worker_pid = -1;
    memset(&ev, 0, sizeof(ev));
    if (a20_eventq_wait(eq, &ev, 1, 0) != -A20_ERR_WOULD_BLOCK) {
        stage = "cancel-residue";
        goto out;
    }
    printf("[WAIT-CANCEL-RACE] PASS\n");

    /* Re-register, then retire the queue while the same callback loop is
     * active.  The weak watch and reverse index must not survive the queue. */
    stage = "destroy-watch";
    if (a20_eventq_watch(eq, WAIT_TEST_NATIVE_HANDLE_A, rd,
                         A20_OBJ_PIPE_ENDPOINT, WAIT_TEST_NATIVE_MASK,
                         WAIT_TEST_NATIVE_DATA_A, 0) < 0)
        goto out;
    __atomic_store_n(&g_notify_race_started, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_notify_race_go, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_notify_race_done, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_notify_race_progress, 0, __ATOMIC_RELEASE);
    worker_pid = proc_alloc(notify_race_worker);
    if (worker_pid < 0)
        goto out;
    if (!wait_test_counter_reaches(&g_notify_race_started, 1, 2000)) {
        stage = "destroy-start";
        goto out;
    }
    __atomic_store_n(&g_notify_race_go, 1, __ATOMIC_RELEASE);
    if (!wait_test_counter_reaches(&g_notify_race_progress, 1, 2000)) {
        stage = "destroy-progress";
        goto out;
    }
    stage = "destroy-release";
    a20_eventq_release(eq);
    eq = NULL;
    if (!notify_race_wait_done(5000)) {
        stage = "destroy-worker";
        goto out;
    }
    worker_pid = -1;
    printf("[WAIT-DESTROY-RACE] PASS\n");

    ok = 1;

out:
    if (worker_pid >= 0) {
        task_t *t = proc_find_get(worker_pid);
        if (t) {
            (void)signal_send_task(t, SIGKILL);
            proc_put(t);
        }
    }
    if (eq)
        a20_eventq_release(eq);
    if (rd)
        vfs_put_file(rd);
    if (wr)
        vfs_put_file(wr);
    g_notify_race_target = NULL;
    if (!ok)
        printf("[WAIT-CANCEL-RACE] FAIL %s progress=%d\n", stage,
               __atomic_load_n(&g_notify_race_progress, __ATOMIC_ACQUIRE));
}

/* Multiple independent waiters on one EventQ: a single readiness transition
 * must wake every parked waiter, each reporting its own source/cookie. */
#define WAIT_MULTI_COUNT 3
static a20_eventq_t *g_multi_eq;
static volatile int g_multi_started;
static volatile int g_multi_done;
static volatile int g_multi_next;
static volatile int64_t g_multi_rc[WAIT_MULTI_COUNT];
static volatile uint64_t g_multi_events[WAIT_MULTI_COUNT];
static volatile uint32_t g_multi_source[WAIT_MULTI_COUNT];

static void multi_wait_worker(void)
{
    int idx = __atomic_fetch_add(&g_multi_next, 1, __ATOMIC_RELAXED);
    if (idx < 0 || idx >= WAIT_MULTI_COUNT)
        return;
    __atomic_add_fetch(&g_multi_started, 1, __ATOMIC_RELEASE);
    a20_pending_event_t ev;
    memset(&ev, 0, sizeof(ev));
    int64_t rc = a20_eventq_wait(g_multi_eq, &ev, 1, 2000ULL * 1000 * 1000);
    __atomic_store_n(&g_multi_rc[idx], rc, __ATOMIC_RELEASE);
    __atomic_store_n(&g_multi_events[idx], ev.events, __ATOMIC_RELEASE);
    __atomic_store_n(&g_multi_source[idx], ev.source, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_multi_done, 1, __ATOMIC_RELEASE);
}

void a20_wait_multi_test_run(void)
{
    a20_eventq_t *eq = NULL;
    vfile_t *rd = NULL;
    vfile_t *wr = NULL;
    int pids[WAIT_MULTI_COUNT];
    int ok = 0;
    const char *stage = "setup";

    for (int i = 0; i < WAIT_MULTI_COUNT; i++)
        pids[i] = -1;
    if (pipe_create_vfiles(&rd, &wr, O_NONBLOCK) < 0)
        goto out;
    eq = a20_eventq_create(0);
    if (!eq)
        goto out;
    if (a20_eventq_watch(eq, WAIT_TEST_NATIVE_HANDLE_A, rd,
                         A20_OBJ_PIPE_ENDPOINT, WAIT_TEST_NATIVE_MASK,
                         WAIT_TEST_NATIVE_DATA_A, 0) < 0)
        goto out;

    g_multi_eq = eq;
    __atomic_store_n(&g_multi_started, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_multi_done, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_multi_next, 0, __ATOMIC_RELEASE);
    stage = "spawn";
    for (int i = 0; i < WAIT_MULTI_COUNT; i++) {
        pids[i] = proc_alloc(multi_wait_worker);
        if (pids[i] < 0)
            goto out;
    }
    if (!wait_test_counter_reaches(&g_multi_started, WAIT_MULTI_COUNT, 2000)) {
        stage = "started";
        goto out;
    }
    proc_sleep_until(timer_get_ticks() + MS_TO_TICKS(20));
    stage = "wake";
    if (vfs_write_file(wr, "x", 1) != 1)
        goto out;
    if (!wait_test_counter_reaches(&g_multi_done, WAIT_MULTI_COUNT, 5000)) {
        stage = "done";
        goto out;
    }
    for (int i = 0; i < WAIT_MULTI_COUNT; i++) {
        if (__atomic_load_n(&g_multi_rc[i], __ATOMIC_ACQUIRE) != 1 ||
            (__atomic_load_n(&g_multi_events[i], __ATOMIC_ACQUIRE) &
             WAIT_TEST_NATIVE_MASK) == 0 ||
            __atomic_load_n(&g_multi_source[i], __ATOMIC_ACQUIRE) !=
                WAIT_TEST_NATIVE_HANDLE_A) {
            stage = "result";
            goto out;
        }
    }
    printf("[WAIT-MULTI] PASS\n");
    ok = 1;

out:
    for (int i = 0; i < WAIT_MULTI_COUNT; i++) {
        if (pids[i] < 0 || __atomic_load_n(&g_multi_done, __ATOMIC_ACQUIRE) ==
                           WAIT_MULTI_COUNT)
            continue;
        task_t *t = proc_find_get(pids[i]);
        if (t) {
            (void)signal_send_task(t, SIGKILL);
            proc_put(t);
        }
    }
    g_multi_eq = NULL;
    if (eq)
        a20_eventq_release(eq);
    if (rd)
        vfs_put_file(rd);
    if (wr)
        vfs_put_file(wr);
    if (!ok)
        printf("[WAIT-MULTI] FAIL %s started=%d done=%d next=%d\n", stage,
               __atomic_load_n(&g_multi_started, __ATOMIC_ACQUIRE),
               __atomic_load_n(&g_multi_done, __ATOMIC_ACQUIRE),
               __atomic_load_n(&g_multi_next, __ATOMIC_ACQUIRE));
}

/* Nested epoll delivery: the inner instance observes a pipe and the outer
 * instance observes the inner epoll fd.  A pipe write must surface through
 * both levels, and adding the outer instance into the inner one must be
 * rejected as a cycle. */
void a20_wait_nested_test_run(void)
{
    vfile_t *rd = NULL;
    vfile_t *wr = NULL;
    int inner = -1;
    int outer = -1;
    int rfd = -1;
    int ok = 0;
    const char *stage = "setup";

    if (pipe_create_vfiles(&rd, &wr, O_NONBLOCK) < 0)
        goto out;
    inner = eventpoll_create(0);
    if (inner < 0)
        goto out;
    outer = eventpoll_create(0);
    if (outer < 0)
        goto out;
    stage = "inner-add";
    rfd = fdtable_install_current_vfile(rd, 0);
    if (rfd < 0)
        goto out;
    rd = NULL; /* the installed fd owns this reference */
    if (eventpoll_ctl(inner, EPOLL_CTL_ADD, rfd, EPOLLIN, 0) < 0)
        goto out;
    stage = "outer-add";
    if (eventpoll_ctl(outer, EPOLL_CTL_ADD, inner, EPOLLIN, 0) < 0)
        goto out;

    stage = "cycle";
    if (eventpoll_ctl(inner, EPOLL_CTL_ADD, outer, EPOLLIN, 0) != -ELOOP)
        goto out;
    stage = "write";
    if (vfs_write_file(wr, "z", 1) != 1)
        goto out;
    struct eventpoll_event lev;
    memset(&lev, 0, sizeof(lev));
    stage = "outer-wait";
    if (eventpoll_wait(outer, &lev, 1, 0, NULL, 0) != 1 ||
        !(lev.events & EPOLLIN))
        goto out;
    memset(&lev, 0, sizeof(lev));
    stage = "inner-wait";
    if (eventpoll_wait(inner, &lev, 1, 0, NULL, 0) != 1 ||
        !(lev.events & EPOLLIN))
        goto out;
    printf("[WAIT-NESTED] PASS\n");
    ok = 1;

out:
    if (outer >= 0)
        fdtable_close_current(outer);
    if (inner >= 0)
        fdtable_close_current(inner);
    if (rfd >= 0)
        fdtable_close_current(rfd);
    if (rd)
        vfs_put_file(rd);
    if (wr)
        vfs_put_file(wr);
    if (!ok)
        printf("[WAIT-NESTED] FAIL %s\n", stage);
}

#else

void a20_dual_abi_wait_test_run(void) {}
void a20_emfile_sideeffect_test_run(void) {}
void a20_open_sideeffect_test_run(void) {}
void a20_wait_race_test_run(void) {}
void a20_fd_limit_test_run(void) {}
void a20_task_share_test_run(void) {}
void a20_exec_handoff_test_run(void) {}
void a20_wait_lifetime_test_run(void) {}
void a20_wait_concurrency_test_run(void) {}
void a20_wait_multi_test_run(void) {}
void a20_wait_nested_test_run(void) {}
void a20_fifo_signal_test_run(void) {}

#endif
