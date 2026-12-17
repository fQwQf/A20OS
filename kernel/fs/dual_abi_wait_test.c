/*
 * Dual-ABI wait acceptance: one pipe open instance observed by a Linux
 * eventpoll registration and a Native EventQ watch at the same time.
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
#define WAIT_TEST_NATIVE_MASK A20_EVENT_MASK(A20_EVENT_READABLE)

#define WAIT_REQ(st, cond)   do { stage = (st); if (!(cond)) goto out; } while (0)
#define WAIT_REQP(st, cond)  do { *stage = (st); if (!(cond)) goto out; } while (0)

static void wait_test_close_fd(int *fd)
{
    if (*fd >= 0) {
        fdtable_close_current(*fd);
        *fd = -1;
    }
}

static void wait_test_put_vf(vfile_t **vf)
{
    if (*vf) {
        vfs_put_file(*vf);
        *vf = NULL;
    }
}

static void wait_test_signal_pid(int pid, int sig)
{
    task_t *t = proc_find_get(pid);
    if (t) {
        (void)signal_send_task(t, sig);
        proc_put(t);
    }
}

static int wait_test_epoll_expect(int epfd, uint64_t cookie)
{
    struct eventpoll_event lev = {0};
    return eventpoll_wait(epfd, &lev, 1, 0, NULL, 0) == 1 &&
           (lev.events & EPOLLIN) != 0 &&
           (!cookie || lev.data == cookie);
}

static int wait_test_eventq_expect(a20_eventq_t *eq, uint32_t src,
                                   uint64_t data, uint64_t mask)
{
    a20_pending_event_t nev = {0};
    return a20_eventq_wait(eq, &nev, 1, 0) == 1 &&
           nev.source == src && nev.user_data == data &&
           (!mask || (nev.events & mask) != 0);
}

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

static int wait_test_verify_two_cookies(int epfd)
{
    int seen_a = 0, seen_b = 0;
    for (int tries = 0; tries < 4 && (!seen_a || !seen_b); tries++) {
        struct eventpoll_event lev[2] = {{0}};
        int n = eventpoll_wait(epfd, lev, 2, 0, NULL, 0);
        if (n <= 0)
            break;
        for (int i = 0; i < n; i++) {
            if (!(lev[i].events & EPOLLIN))
                continue;
            if (lev[i].data == WAIT_TEST_LINUX_COOKIE_A) seen_a = 1;
            else if (lev[i].data == WAIT_TEST_LINUX_COOKIE_B) seen_b = 1;
        }
    }
    return seen_a && seen_b;
}

static int wait_test_reuse_closed_fd(int closed_fd, vfile_t **rd2,
                                     vfile_t **wr2, int *reused_fd,
                                     const char **stage)
{
    WAIT_REQP("fd-reuse", pipe_create_vfiles(rd2, wr2, O_NONBLOCK) == 0);
    int rd2_fd = fdtable_install_current_vfile(*rd2, 0);
    WAIT_REQP("fd-reuse", rd2_fd >= 0);
    *rd2 = NULL;
    if (rd2_fd != closed_fd) {
        if (fdtable_dup_to(NULL, rd2_fd, closed_fd, 0) < 0) {
            fdtable_close_current(rd2_fd);
            *stage = "fd-reuse-number";
            return 0;
        }
        fdtable_close_current(rd2_fd);
        *reused_fd = closed_fd;
    } else {
        *reused_fd = rd2_fd;
    }
    return 1;
out:
    return 0;
}

void a20_dual_abi_wait_test_run(void)
{
    vfile_t *rd = NULL, *wr = NULL, *rd2 = NULL, *wr2 = NULL, *rd_watch = NULL;
    a20_eventq_t *eq = NULL;
    a20_pending_event_t nev = {0};
    int fd = -1, fd_alias = -1, reused_fd = -1, epfd = -1, ok = 0;
    const char *stage = "pipe";

    WAIT_REQ("pipe", pipe_create_vfiles(&rd, &wr, O_NONBLOCK) == 0);
    WAIT_REQ("eventq", (eq = a20_eventq_create(0)) != NULL);
    WAIT_REQ("watch-a", a20_eventq_watch(eq, WAIT_TEST_NATIVE_HANDLE_A, rd,
                                         A20_OBJ_PIPE_ENDPOINT, WAIT_TEST_NATIVE_MASK,
                                         WAIT_TEST_NATIVE_DATA_A, 0) == 0);
    WAIT_REQ("watch-update", a20_eventq_watch(eq, WAIT_TEST_NATIVE_HANDLE_B, rd,
                                              A20_OBJ_PIPE_ENDPOINT, WAIT_TEST_NATIVE_MASK,
                                              WAIT_TEST_NATIVE_DATA_B, 0) == 0);
    WAIT_REQ("fd", (fd = fdtable_install_current_vfile(rd, 0)) >= 0);
    rd = NULL;
    WAIT_REQ("fd", (rd_watch = fdtable_get_current_file_ref(fd)) != NULL);
    WAIT_REQ("epoll", (epfd = eventpoll_create(0)) >= 0 &&
                      eventpoll_ctl(epfd, EPOLL_CTL_ADD, fd, EPOLLIN,
                                    WAIT_TEST_LINUX_COOKIE_A) == 0);
    WAIT_REQ("dup", (fd_alias = fdtable_dup_current(fd, 0, 0)) >= 0 &&
                    eventpoll_ctl(epfd, EPOLL_CTL_ADD, fd_alias, EPOLLIN,
                                  WAIT_TEST_LINUX_COOKIE_B) == 0);
    WAIT_REQ("write", vfs_write_file(wr, "x", 1) == 1);
    WAIT_REQ("linux-two-cookies", wait_test_verify_two_cookies(epfd));
    WAIT_REQ("native-updated", wait_test_eventq_expect(eq, WAIT_TEST_NATIVE_HANDLE_B,
                                                       WAIT_TEST_NATIVE_DATA_B,
                                                       WAIT_TEST_NATIVE_MASK));
    WAIT_REQ("linux-cancel-a", eventpoll_ctl(epfd, EPOLL_CTL_DEL, fd, 0, 0) == 0);
    int closed_fd = fd;
    wait_test_close_fd(&fd);
    if (!wait_test_reuse_closed_fd(closed_fd, &rd2, &wr2, &reused_fd, &stage))
        goto out;
    WAIT_REQ("native-after-reuse", wait_test_eventq_expect(eq, WAIT_TEST_NATIVE_HANDLE_B,
                                                           WAIT_TEST_NATIVE_DATA_B, 0));
    WAIT_REQ("linux-alias-after-reuse",
             wait_test_epoll_expect(epfd, WAIT_TEST_LINUX_COOKIE_B));
    WAIT_REQ("native-cancel-b", a20_eventq_cancel(eq, WAIT_TEST_NATIVE_HANDLE_B) == 0);
    WAIT_REQ("native-cancel-check",
             a20_eventq_wait(eq, &nev, 1, 0) == -A20_ERR_WOULD_BLOCK);
    WAIT_REQ("linux-alias-still",
             wait_test_epoll_expect(epfd, WAIT_TEST_LINUX_COOKIE_B));
    ok = 1;

out:
    if (eq) a20_eventq_release(eq);
    wait_test_close_fd(&epfd);
    wait_test_close_fd(&fd_alias);
    wait_test_close_fd(&reused_fd);
    wait_test_close_fd(&fd);
    wait_test_put_vf(&wr);
    wait_test_put_vf(&wr2);
    wait_test_put_vf(&rd_watch);
    wait_test_put_vf(&rd);
    wait_test_put_vf(&rd2);
    printf(ok ? "[DUAL-ABI-WAIT] PASS\n" : "[DUAL-ABI-WAIT] FAIL %s\n", stage);
}

void a20_emfile_sideeffect_test_run(void)
{
    task_t *cur = proc_current();
    const char *path = "/dual_abi_emfile_probe", *stage = "task";
    int ok = 0;

    WAIT_REQ("task", cur != NULL);
    vfs_unlink(path);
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
    WAIT_REQ("wrong-error", fd == -EMFILE);
    kstat_t st;
    if (vfs_stat(path, &st) == 0) {
        vfs_unlink(path);
        stage = "side-effect";
        goto out;
    }
    ok = 1;

out:
    printf(ok ? "[EMFILE-SIDEEFFECT] PASS\n" : "[EMFILE-SIDEEFFECT] FAIL %s\n", stage);
}

static int open_sideeffect_check_excl_trunc(const char *path,
                                            const char *payload,
                                            const char **stage)
{
    kstat_t st;
    int fd = -1;
    WAIT_REQP("create", (fd = vfs_openat2(AT_FDCWD, path, O_CREAT | O_RDWR, 0644, 0)) >= 0 &&
                        vfs_write(fd, payload, 6) == 6);
    int cr = vfs_close(fd);
    fd = -1;
    WAIT_REQP("create", cr == 0 && vfs_stat(path, &st) == 0 && st.st_size == 6);

    WAIT_REQP("excl", vfs_openat2(AT_FDCWD, path, O_CREAT | O_EXCL | O_RDWR, 0644, 0) == -EEXIST &&
                      vfs_stat(path, &st) == 0 && st.st_size == 6);
    printf("[OPEN-EXCL] PASS\n");

    WAIT_REQP("trunc", (fd = vfs_openat2(AT_FDCWD, path, O_RDWR | O_TRUNC, 0, 0)) >= 0);
    cr = vfs_close(fd);
    fd = -1;
    WAIT_REQP("trunc", cr == 0 && vfs_stat(path, &st) == 0 && st.st_size == 0);
    printf("[OPEN-TRUNC] PASS\n");

    WAIT_REQP("restore", (fd = vfs_openat2(AT_FDCWD, path, O_RDWR, 0, 0)) >= 0 &&
                         vfs_write(fd, payload, 6) == 6);
    cr = vfs_close(fd);
    fd = -1;
    return cr == 0 && vfs_stat(path, &st) == 0 && st.st_size == 6;

out:
    if (fd >= 0) vfs_close(fd);
    return 0;
}

static int open_sideeffect_check_reldir_opath(const char *path,
                                              const char **stage)
{
    vfile_t *dir = NULL, *vf = NULL, *bad_dir = NULL, *bad_tmp = NULL;
    int fd = -1, ok = 0;
    kstat_t st;
    char resolved[MAX_PATH_LEN], byte = 0;

    WAIT_REQP("reldir", vfs_open_ref(NULL, "/", O_RDONLY | O_DIRECTORY, 0, 0, &dir) == 0 &&
                        vfs_path_at_ref(dir, "dual_abi_open_probe", resolved,
                                        sizeof(resolved), true) == 0 &&
                        vfs_stat(resolved, &st) == 0 && st.st_size == 6 &&
                        vfs_open_ref(dir, "dual_abi_open_probe", O_RDONLY, 0, 0, &vf) == 0 &&
                        vfs_vfile_stat(vf, &st) == 0 && st.st_size == 6);
    wait_test_put_vf(&vf);
    WAIT_REQP("reldir", vfs_open_ref(NULL, path, O_RDONLY, 0, 0, &bad_dir) == 0);
    WAIT_REQP("reldir-notdir",
              vfs_open_ref(bad_dir, "x", O_RDONLY, 0, 0, &bad_tmp) == -ENOTDIR);
    printf("[OPEN-RELDIR] PASS\n");

    WAIT_REQP("opath", (fd = vfs_openat2(AT_FDCWD, path, O_PATH, 0, 0)) >= 0 &&
                       vfs_fstat(fd, &st) == 0 && st.st_size == 6);
    WAIT_REQP("opath-read", vfs_read(fd, &byte, 1) < 0);
    WAIT_REQP("opath-write", vfs_write(fd, "x", 1) < 0);
    int cr = vfs_close(fd);
    fd = -1;
    WAIT_REQP("opath", cr == 0 && vfs_stat(path, &st) == 0 && st.st_size == 6);
    printf("[OPEN-PATH] PASS\n");
    ok = 1;

out:
    if (fd >= 0) vfs_close(fd);
    wait_test_put_vf(&vf);
    wait_test_put_vf(&bad_tmp);
    wait_test_put_vf(&bad_dir);
    wait_test_put_vf(&dir);
    return ok;
}

static int open_sideeffect_check_copyout(task_t *cur, const char **stage)
{
    vfile_t *vf = NULL, *expect = NULL;
    int fd2 = -1, alt = -1, ok = 0;

    WAIT_REQP("copyout", vfs_open_ref(NULL, "/", O_RDONLY | O_DIRECTORY, 0, 0, &vf) == 0 &&
                         (fd2 = fdtable_install_current_vfile(vf, 0)) >= 0);
    vf = NULL;
    expect = fdtable_get_current_file_ref(fd2);
    alt = expect ? fdtable_dup_current(0, 0, 0) : -1;
    WAIT_REQP("copyout", expect && alt >= 0 && fdtable_dup_to(cur, alt, fd2, 0) == 0);
    wait_test_close_fd(&alt);
    WAIT_REQP("copyout-mismatch", fdtable_close_current_if_file(fd2, expect) == -EBADF);
    WAIT_REQP("copyout-lost", fdtable_get_current(fd2) == fd2);
    wait_test_put_vf(&expect);
    wait_test_close_fd(&fd2);

    WAIT_REQP("copyout", vfs_open_ref(NULL, "/", O_RDONLY | O_DIRECTORY, 0, 0, &vf) == 0 &&
                         (fd2 = fdtable_install_current_vfile(vf, 0)) >= 0);
    vf = NULL;
    WAIT_REQP("copyout", (expect = fdtable_get_current_file_ref(fd2)) != NULL);
    WAIT_REQP("copyout-match", fdtable_close_current_if_file(fd2, expect) == 0);
    fd2 = -1;
    printf("[OPEN-COPYOUT] PASS\n");
    ok = 1;

out:
    wait_test_close_fd(&fd2);
    wait_test_close_fd(&alt);
    wait_test_put_vf(&expect);
    wait_test_put_vf(&vf);
    return ok;
}

static int open_sideeffect_check_romount(const char **stage)
{
    kstat_t st;
    vfs_mkdir("/dual_abi_ro", 0755);
    if (vfs_mount("none", "/dual_abi_ro", "tmpfs", VFS_MOUNT_RDONLY, "size=1m") < 0) {
        *stage = "romount-mount";
        return 0;
    }
    int ok = 0;
    int ro_fd = vfs_openat2(AT_FDCWD, "/dual_abi_ro/new", O_CREAT | O_RDWR, 0644, 0);
    if (ro_fd != -EROFS) {
        if (ro_fd >= 0) vfs_close(ro_fd);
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

    vfs_unlink("/dual_abi_ll_deny");
    vfs_unlink("/dual_abi_ll_dir/ok");
    vfs_rmdir("/dual_abi_ll_dir");
    vfs_mkdir("/dual_abi_ll_dir", 0755);
    WAIT_REQP("landlock", (fd = vfs_openat2(AT_FDCWD, "/dual_abi_ll_dir/ok",
                                            O_CREAT | O_RDWR, 0644, 0)) >= 0);
    vfs_close(fd);
    WAIT_REQP("landlock", (fd = vfs_openat2(AT_FDCWD, "/dual_abi_ll_deny",
                                            O_CREAT | O_RDWR, 0644, 0)) >= 0);
    vfs_close(fd);
    fd = -1;

    landlock_spawn_rule_t rule = {0};
    strncpy(rule.path, "/dual_abi_ll_dir", sizeof(rule.path) - 1);
    rule.access = LANDLOCK_ACCESS_FS_READ_FILE;
    WAIT_REQP("landlock-install",
              landlock_install_task_rules(cur, LANDLOCK_ACCESS_FS_READ_FILE, &rule, 1) == 0);
    installed = 1;
    WAIT_REQP("landlock-allow",
              (okfd = vfs_openat2(AT_FDCWD, "/dual_abi_ll_dir/ok", O_RDONLY, 0, 0)) >= 0);
    WAIT_REQP("landlock-deny",
              (deny = vfs_openat2(AT_FDCWD, "/dual_abi_ll_deny", O_RDONLY, 0, 0)) == -EACCES);
    deny = -1;
    landlock_release_task(cur);
    installed = 0;
    WAIT_REQP("landlock-release",
              (deny = vfs_openat2(AT_FDCWD, "/dual_abi_ll_deny", O_RDONLY, 0, 0)) >= 0);
    printf("[OPEN-LANDLOCK] PASS\n");
    ok = 1;

out:
    if (fd >= 0) vfs_close(fd);
    if (okfd >= 0) vfs_close(okfd);
    if (deny >= 0) vfs_close(deny);
    if (installed) landlock_release_task(cur);
    vfs_unlink("/dual_abi_ll_deny");
    vfs_unlink("/dual_abi_ll_dir/ok");
    vfs_rmdir("/dual_abi_ll_dir");
    return ok;
}

void a20_open_sideeffect_test_run(void)
{
    const char *path = "/dual_abi_open_probe", *stage = "setup";
    static const char payload[] = "abcdef";
    task_t *cur = proc_current();

    vfs_unlink(path);
    int ok = open_sideeffect_check_excl_trunc(path, payload, &stage) &&
             open_sideeffect_check_reldir_opath(path, &stage) &&
             open_sideeffect_check_copyout(cur, &stage) &&
             open_sideeffect_check_romount(&stage) &&
             open_sideeffect_check_landlock(cur, &stage);
    vfs_unlink(path);
    printf(ok ? "[OPEN-SIDEEFFECT] PASS\n" : "[OPEN-SIDEEFFECT] FAIL %s\n", stage);
}

static const char *const g_fifo_signal_path = "/dual_abi_fifo_probe";
static volatile int g_fifo_signal_started;
static volatile int g_fifo_signal_done;
static volatile int64_t g_fifo_signal_result;

static void fifo_signal_opener(void)
{
    __atomic_store_n(&g_fifo_signal_started, 1, __ATOMIC_RELEASE);
    vfile_t *vf = NULL;
    int64_t r = vfs_open_ref(NULL, g_fifo_signal_path, O_RDONLY, 0, 0, &vf);
    if (r == 0 && vf) vfs_put_file(vf);
    __atomic_store_n(&g_fifo_signal_result, r, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fifo_signal_done, 1, __ATOMIC_RELEASE);
}

static int fifo_open_fd_count(task_t *task)
{
    int count = 0, start = 0;
    for (;;) {
        int fd = -1;
        vfile_t *vf = NULL;
        if (fdtable_next_open(task, start, &fd, &vf) <= 0)
            break;
        vfs_put_file(vf);
        count++;
        start = fd + 1;
    }
    return count;
}

static int fifo_check_nonblock_enxio(const char *s_open, const char *s_err,
                                     const char **stage)
{
    int fd = vfs_openat2(AT_FDCWD, g_fifo_signal_path, O_WRONLY | O_NONBLOCK, 0, 0);
    if (fd >= 0) {
        vfs_close(fd);
        *stage = s_open;
        return 0;
    }
    if (fd != -ENXIO) {
        *stage = s_err;
        return 0;
    }
    return 1;
}

void a20_fifo_signal_test_run(void)
{
    task_t *cur = proc_current();
    int ok = 0, child_pid = -1;
    const char *stage = "task";

    WAIT_REQ("task", cur != NULL);
    vfs_unlink(g_fifo_signal_path);
    WAIT_REQ("mknod", vfs_mknod(g_fifo_signal_path, S_IFIFO | 0644, 0) == 0);
    if (!fifo_check_nonblock_enxio("baseline-writer", "baseline-error", &stage))
        goto out;

    int fds_before = fifo_open_fd_count(cur);
    __atomic_store_n(&g_fifo_signal_started, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fifo_signal_done, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fifo_signal_result, 0, __ATOMIC_RELEASE);

    WAIT_REQ("spawn", (child_pid = proc_alloc(fifo_signal_opener)) >= 0);
    WAIT_REQ("started", wait_test_counter_reaches(&g_fifo_signal_started, 1, 2000));
    proc_sleep_until(timer_get_ticks() + MS_TO_TICKS(5));

    task_t *child = proc_find_get(child_pid);
    WAIT_REQ("signal", child != NULL);
    int sent = signal_send_task(child, SIGUSR1);
    proc_put(child);
    WAIT_REQ("signal", sent >= 0);

    uint64_t wait_deadline = timer_get_ticks() + MS_TO_TICKS(5000);
    uint64_t retry_at = timer_get_ticks() + MS_TO_TICKS(100);
    while (!__atomic_load_n(&g_fifo_signal_done, __ATOMIC_ACQUIRE) &&
           timer_get_ticks() < wait_deadline) {
        proc_sleep_until(timer_get_ticks() + MS_TO_TICKS(10));
        if (timer_get_ticks() >= retry_at) {
            wait_test_signal_pid(child_pid, SIGUSR1);
            retry_at = timer_get_ticks() + MS_TO_TICKS(100);
        }
    }
    WAIT_REQ("wait", __atomic_load_n(&g_fifo_signal_done, __ATOMIC_ACQUIRE));
    WAIT_REQ("result",
             __atomic_load_n(&g_fifo_signal_result, __ATOMIC_ACQUIRE) == -ERESTARTSYS);
    if (!fifo_check_nonblock_enxio("reader-leaked", "endpoint-error", &stage))
        goto out;

    int rfd = vfs_openat2(AT_FDCWD, g_fifo_signal_path, O_RDONLY | O_NONBLOCK, 0, 0);
    WAIT_REQ("reuse", rfd >= 0);
    int wfd = vfs_openat2(AT_FDCWD, g_fifo_signal_path, O_WRONLY | O_NONBLOCK, 0, 0);
    vfs_close(rfd);
    WAIT_REQ("reuse", wfd >= 0);
    vfs_close(wfd);
    WAIT_REQ("fd-reservation", fifo_open_fd_count(cur) == fds_before);
    ok = 1;

out:
    if (child_pid >= 0 && !__atomic_load_n(&g_fifo_signal_done, __ATOMIC_ACQUIRE))
        wait_test_signal_pid(child_pid, SIGKILL);
    vfs_unlink(g_fifo_signal_path);
    printf(ok ? "[OPEN-FIFO-SIGNAL] PASS\n" : "[OPEN-FIFO-SIGNAL] FAIL %s\n", stage);
}

static int fd_limit_check_baseline(task_t *cur, const char **stage)
{
    int expect_fd = 0;
    for (;;) {
        int fd = -1;
        vfile_t *vf = NULL;
        if (fdtable_next_open(cur, expect_fd, &fd, &vf) <= 0)
            break;
        vfs_put_file(vf);
        if (fd != expect_fd || expect_fd > 2) {
            *stage = "baseline-extra";
            return 0;
        }
        expect_fd = fd + 1;
    }
    if (expect_fd != 3) {
        *stage = "baseline-missing";
        return 0;
    }
    return 1;
}

void a20_fd_limit_test_run(void)
{
    task_t *cur = proc_current();
    int f_low = -1, f_100 = -1, f_63 = -1, f_64 = -1, f_last = -1, f_200 = -1;
    uint32_t saved_nofile = 0;
    int limit_changed = 0, ok = 0;
    const char *stage = "task";

    WAIT_REQ("task", cur != NULL);
    if (!fd_limit_check_baseline(cur, &stage))
        goto out;

    WAIT_REQ("dupfd-high", (f_100 = fdtable_dup_current(0, 100, 0)) == 100);
    WAIT_REQ("lowest-after-high", (f_low = fdtable_dup_current(0, 0, 0)) == 3);
    wait_test_close_fd(&f_low);
    wait_test_close_fd(&f_100);

    WAIT_REQ("word-boundary", (f_63 = fdtable_dup_current(0, 63, 0)) == 63 &&
                              (f_64 = fdtable_dup_current(0, 64, 0)) == 64);
    WAIT_REQ("lowest-cross-word", (f_low = fdtable_dup_current(0, 0, 0)) == 3);
    wait_test_close_fd(&f_low);
    wait_test_close_fd(&f_63);
    wait_test_close_fd(&f_64);

#ifdef CONFIG_FDTABLE_CHUNKED
    uint32_t saved_high_nofile = cur->limits.nofile;
    cur->limits.nofile = MAX_FILES;
#endif
    WAIT_REQ("last-valid", (f_last = fdtable_dup_current(0, MAX_FILES - 1, 0)) == MAX_FILES - 1);
    WAIT_REQ("over-last", fdtable_dup_current(0, MAX_FILES, 0) == -EMFILE);
    wait_test_close_fd(&f_last);
#ifdef CONFIG_FDTABLE_CHUNKED
    cur->limits.nofile = saved_high_nofile;
#endif
    printf("[FD-LOWEST] PASS\n");

    WAIT_REQ("soft-high", (f_200 = fdtable_dup_current(0, 200, 0)) == 200);
    saved_nofile = cur->limits.nofile;
    limit_changed = 1;
    cur->limits.nofile = 100;
    WAIT_REQ("soft-lookup", fdtable_get_current(200) == 200);
    WAIT_REQ("soft-deny", fdtable_dup_current(0, 150, 0) == -EMFILE);
    WAIT_REQ("soft-lowest", (f_low = fdtable_dup_current(0, 0, 0)) == 3);
    wait_test_close_fd(&f_low);
    WAIT_REQ("soft-close", fdtable_close_current(200) == 0);
    f_200 = -1;
    cur->limits.nofile = saved_nofile;
    limit_changed = 0;
    printf("[FD-SOFTLIMIT] PASS\n");
    ok = 1;

out:
    wait_test_close_fd(&f_low);
    wait_test_close_fd(&f_100);
    wait_test_close_fd(&f_63);
    wait_test_close_fd(&f_64);
    wait_test_close_fd(&f_last);
    wait_test_close_fd(&f_200);
    if (limit_changed) cur->limits.nofile = saved_nofile;
    printf(ok ? "[FD-LIMIT] PASS\n" : "[FD-LIMIT] FAIL %s\n", stage);
}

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
    vfile_t *rd = NULL, *wr = NULL;
    int ok = 0, result = -9999;
    const char *stage = "pipe";

    WAIT_REQ("pipe", pipe_create_vfiles(&rd, &wr, O_NONBLOCK) == 0);
    g_wait_race_phase = phase;
    g_wait_race_fired = 0;
    g_wait_race_wr = wr;

    readiness_interest_t interest = {
        .fd = -1, .vfile = rd, .events = POLLIN,
        .flags = READINESS_F_GLOBAL_FD, .expected_identity = rd->identity,
    };
    uint64_t deadline = timer_get_ticks() + (TICKS_PER_SEC > 0 ? TICKS_PER_SEC : 1);
    result = readiness_wait_once(&interest, 1, NULL, 0, 1, deadline, true);
    if (phase == READINESS_TEST_AFTER_SAMPLE && result == READINESS_RETRY)
        result = readiness_wait_once(&interest, 1, NULL, 0, 1, deadline, true);
    WAIT_REQ("result", result == 1);
    ok = 1;

out:
    g_wait_race_phase = -1;
    g_wait_race_wr = NULL;
    wait_test_put_vf(&rd);
    wait_test_put_vf(&wr);
    if (ok) printf("%s PASS\n", marker);
    else printf("[WAIT-RACE] FAIL %s/%s r=%d fired=%d\n", marker, stage, result, g_wait_race_fired);
    return ok;
}

void a20_wait_race_test_run(void)
{
    int ok = 1;
    g_wait_race_task = proc_current();
    readiness_test_set_hook(wait_race_hook);
    ok &= wait_race_once(READINESS_TEST_AFTER_SAMPLE, "[WAIT-RACE-SAMPLE]");
    ok &= wait_race_once(READINESS_TEST_AFTER_ATTACH, "[WAIT-RACE-ATTACH]");
    ok &= wait_race_once(READINESS_TEST_BEFORE_PARK, "[WAIT-RACE-PARK]");
    readiness_test_set_hook(NULL);
    g_wait_race_task = NULL;
    printf(ok ? "[WAIT-RACE] PASS\n" : "[WAIT-RACE] FAIL\n");
}

void a20_wait_lifetime_test_run(void)
{
    a20_eventq_t *eq = NULL;
    vfile_t *rd = NULL, *wr = NULL;
    a20_pending_event_t ev = {0};
    int ok = 0;
    const char *stage = "eventq";

    WAIT_REQ("eventq", (eq = a20_eventq_create(0)) != NULL);
    WAIT_REQ("timeout-result",
             a20_eventq_wait(eq, &ev, 1, 20ULL * 1000 * 1000) == -A20_ERR_TIMED_OUT);
    printf("[WAIT-TIMEOUT] PASS\n");

    WAIT_REQ("target", pipe_create_vfiles(&rd, &wr, O_NONBLOCK) == 0);
    WAIT_REQ("watch", a20_eventq_watch(eq, WAIT_TEST_NATIVE_HANDLE_A, rd,
                                       A20_OBJ_PIPE_ENDPOINT, WAIT_TEST_NATIVE_MASK,
                                       WAIT_TEST_NATIVE_DATA_A, 0) == 0);
    wait_test_put_vf(&rd);
    WAIT_REQ("cancel-after-destroy",
             a20_eventq_cancel(eq, WAIT_TEST_NATIVE_HANDLE_A) == -A20_ERR_NOT_FOUND);
    WAIT_REQ("wait-after-destroy",
             a20_eventq_wait(eq, &ev, 1, 0) == -A20_ERR_WOULD_BLOCK);
    printf("[WAIT-DESTROY] PASS\n");
    ok = 1;

out:
    wait_test_put_vf(&rd);
    wait_test_put_vf(&wr);
    if (eq) a20_eventq_release(eq);
    printf(ok ? "[WAIT-LIFETIME] PASS\n" : "[WAIT-LIFETIME] FAIL %s\n", stage);
}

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

static int wait_concurrency_phase(a20_eventq_t **eqp, vfile_t *rd,
                                  int destroy_phase, int *worker_pid,
                                  const char **stage)
{
    WAIT_REQP(destroy_phase ? "destroy-watch" : "setup",
              a20_eventq_watch(*eqp, WAIT_TEST_NATIVE_HANDLE_A, rd,
                               A20_OBJ_PIPE_ENDPOINT, WAIT_TEST_NATIVE_MASK,
                               WAIT_TEST_NATIVE_DATA_A, 0) == 0);
    __atomic_store_n(&g_notify_race_started, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_notify_race_go, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_notify_race_done, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_notify_race_progress, 0, __ATOMIC_RELEASE);
    WAIT_REQP(destroy_phase ? "destroy-watch" : "cancel-spawn",
              (*worker_pid = proc_alloc(notify_race_worker)) >= 0);
    WAIT_REQP(destroy_phase ? "destroy-start" : "cancel-start",
              wait_test_counter_reaches(&g_notify_race_started, 1, 2000));
    __atomic_store_n(&g_notify_race_go, 1, __ATOMIC_RELEASE);
    WAIT_REQP(destroy_phase ? "destroy-progress" : "cancel-progress",
              wait_test_counter_reaches(&g_notify_race_progress, 1, 2000));
    if (destroy_phase) {
        a20_eventq_release(*eqp);
        *eqp = NULL;
    } else {
        WAIT_REQP("cancel-callback",
                  a20_eventq_cancel(*eqp, WAIT_TEST_NATIVE_HANDLE_A) == 0);
    }
    WAIT_REQP(destroy_phase ? "destroy-worker" : "cancel-worker",
              wait_test_counter_reaches(&g_notify_race_done, 1, 5000));
    *worker_pid = -1;
    if (!destroy_phase) {
        a20_pending_event_t ev = {0};
        WAIT_REQP("cancel-residue",
                  a20_eventq_wait(*eqp, &ev, 1, 0) == -A20_ERR_WOULD_BLOCK);
        printf("[WAIT-CANCEL-RACE] PASS\n");
    } else {
        printf("[WAIT-DESTROY-RACE] PASS\n");
    }
    return 1;
out:
    return 0;
}

void a20_wait_concurrency_test_run(void)
{
    a20_eventq_t *eq = NULL;
    vfile_t *rd = NULL, *wr = NULL;
    int worker_pid = -1, ok = 0;
    const char *stage = "setup";

    WAIT_REQ("setup", pipe_create_vfiles(&rd, &wr, O_NONBLOCK) == 0 &&
                      (eq = a20_eventq_create(0)) != NULL);
    g_notify_race_target = rd;
    if (!wait_concurrency_phase(&eq, rd, 0, &worker_pid, &stage) ||
        !wait_concurrency_phase(&eq, rd, 1, &worker_pid, &stage))
        goto out;
    ok = 1;

out:
    if (worker_pid >= 0) wait_test_signal_pid(worker_pid, SIGKILL);
    if (eq) a20_eventq_release(eq);
    wait_test_put_vf(&rd);
    wait_test_put_vf(&wr);
    g_notify_race_target = NULL;
    if (!ok)
        printf("[WAIT-CANCEL-RACE] FAIL %s progress=%d\n", stage,
               __atomic_load_n(&g_notify_race_progress, __ATOMIC_ACQUIRE));
}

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
    a20_pending_event_t ev = {0};
    int64_t rc = a20_eventq_wait(g_multi_eq, &ev, 1, 2000ULL * 1000 * 1000);
    __atomic_store_n(&g_multi_rc[idx], rc, __ATOMIC_RELEASE);
    __atomic_store_n(&g_multi_events[idx], ev.events, __ATOMIC_RELEASE);
    __atomic_store_n(&g_multi_source[idx], ev.source, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_multi_done, 1, __ATOMIC_RELEASE);
}

void a20_wait_multi_test_run(void)
{
    a20_eventq_t *eq = NULL;
    vfile_t *rd = NULL, *wr = NULL;
    int pids[WAIT_MULTI_COUNT] = {-1, -1, -1}, ok = 0;
    const char *stage = "setup";

    WAIT_REQ("setup", pipe_create_vfiles(&rd, &wr, O_NONBLOCK) == 0 &&
                      (eq = a20_eventq_create(0)) != NULL &&
                      a20_eventq_watch(eq, WAIT_TEST_NATIVE_HANDLE_A, rd,
                                       A20_OBJ_PIPE_ENDPOINT, WAIT_TEST_NATIVE_MASK,
                                       WAIT_TEST_NATIVE_DATA_A, 0) == 0);
    g_multi_eq = eq;
    __atomic_store_n(&g_multi_started, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_multi_done, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_multi_next, 0, __ATOMIC_RELEASE);
    for (int i = 0; i < WAIT_MULTI_COUNT; i++)
        WAIT_REQ("spawn", (pids[i] = proc_alloc(multi_wait_worker)) >= 0);
    WAIT_REQ("started", wait_test_counter_reaches(&g_multi_started, WAIT_MULTI_COUNT, 2000));
    proc_sleep_until(timer_get_ticks() + MS_TO_TICKS(20));
    WAIT_REQ("wake", vfs_write_file(wr, "x", 1) == 1);
    WAIT_REQ("done", wait_test_counter_reaches(&g_multi_done, WAIT_MULTI_COUNT, 5000));
    for (int i = 0; i < WAIT_MULTI_COUNT; i++)
        WAIT_REQ("result",
                 __atomic_load_n(&g_multi_rc[i], __ATOMIC_ACQUIRE) == 1 &&
                 (__atomic_load_n(&g_multi_events[i], __ATOMIC_ACQUIRE) &
                  WAIT_TEST_NATIVE_MASK) != 0 &&
                 __atomic_load_n(&g_multi_source[i], __ATOMIC_ACQUIRE) ==
                     WAIT_TEST_NATIVE_HANDLE_A);
    printf("[WAIT-MULTI] PASS\n");
    ok = 1;

out:
    if (__atomic_load_n(&g_multi_done, __ATOMIC_ACQUIRE) != WAIT_MULTI_COUNT)
        for (int i = 0; i < WAIT_MULTI_COUNT; i++)
            if (pids[i] >= 0) wait_test_signal_pid(pids[i], SIGKILL);
    g_multi_eq = NULL;
    if (eq) a20_eventq_release(eq);
    wait_test_put_vf(&rd);
    wait_test_put_vf(&wr);
    if (!ok)
        printf("[WAIT-MULTI] FAIL %s started=%d done=%d next=%d\n", stage,
               __atomic_load_n(&g_multi_started, __ATOMIC_ACQUIRE),
               __atomic_load_n(&g_multi_done, __ATOMIC_ACQUIRE),
               __atomic_load_n(&g_multi_next, __ATOMIC_ACQUIRE));
}

void a20_wait_nested_test_run(void)
{
    vfile_t *rd = NULL, *wr = NULL;
    int inner = -1, outer = -1, rfd = -1, ok = 0;
    const char *stage = "setup";

    WAIT_REQ("setup", pipe_create_vfiles(&rd, &wr, O_NONBLOCK) == 0 &&
                      (inner = eventpoll_create(0)) >= 0 &&
                      (outer = eventpoll_create(0)) >= 0);
    WAIT_REQ("inner-add", (rfd = fdtable_install_current_vfile(rd, 0)) >= 0);
    rd = NULL;
    WAIT_REQ("inner-add", eventpoll_ctl(inner, EPOLL_CTL_ADD, rfd, EPOLLIN, 0) == 0);
    WAIT_REQ("outer-add", eventpoll_ctl(outer, EPOLL_CTL_ADD, inner, EPOLLIN, 0) == 0);
    WAIT_REQ("cycle", eventpoll_ctl(inner, EPOLL_CTL_ADD, outer, EPOLLIN, 0) == -ELOOP);
    WAIT_REQ("write", vfs_write_file(wr, "z", 1) == 1);
    WAIT_REQ("outer-wait", wait_test_epoll_expect(outer, 0));
    WAIT_REQ("inner-wait", wait_test_epoll_expect(inner, 0));
    printf("[WAIT-NESTED] PASS\n");
    ok = 1;

out:
    wait_test_close_fd(&outer);
    wait_test_close_fd(&inner);
    wait_test_close_fd(&rfd);
    wait_test_put_vf(&rd);
    wait_test_put_vf(&wr);
    if (!ok) printf("[WAIT-NESTED] FAIL %s\n", stage);
}

#else

void a20_dual_abi_wait_test_run(void) {}
void a20_emfile_sideeffect_test_run(void) {}
void a20_open_sideeffect_test_run(void) {}
void a20_wait_race_test_run(void) {}
void a20_fd_limit_test_run(void) {}
void a20_wait_lifetime_test_run(void) {}
void a20_wait_concurrency_test_run(void) {}
void a20_wait_multi_test_run(void) {}
void a20_wait_nested_test_run(void) {}
void a20_fifo_signal_test_run(void) {}

#endif
