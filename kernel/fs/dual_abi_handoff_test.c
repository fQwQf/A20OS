/*
 * Dual-ABI task-share and exec fd/handle handoff acceptance tests.
 */
#if defined(CONFIG_DUAL_ABI_WAIT_TEST) && \
    (defined(CONFIG_ABI_NATIVE) || defined(CONFIG_ABI_BOTH))

#include "core/types.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/fcntl.h"
#include "core/errno.h"
#include "core/lock.h"
#include "mm/slab.h"
#include "fs/file.h"
#include "fs/fdtable.h"
#include "fs/vfs.h"
#include "ipc/handle_table.h"
#include "ipc/ipc.h"
#include "proc/proc.h"
#include "proc/exec.h"
#include "abi/native/rights.h"
#include "abi/native/types.h"

#define HANDOFF_REQ(st, cond)  do { stage = (st); if (!(cond)) goto out; } while (0)
#define HANDOFF_REQP(st, cond) do { *stage = (st); if (!(cond)) goto out; } while (0)

static void handoff_put_vf(vfile_t **vf)
{
    if (*vf) {
        vfs_put_file(*vf);
        *vf = NULL;
    }
}

void a20_dual_abi_share_test_task_init(task_t *t, int pid)
{
    memset(t, 0, sizeof(*t));
    spin_init(&t->park_lock);
    t->pid = pid;
    t->tgid = pid;
    t->limits.nofile = MAX_FILES;
    t->limits.nofile_max = MAX_FILES;
}

static int task_share_check_fd_offset(task_t *t, int fd, vfile_t *expect,
                                      int64_t offset)
{
    vfile_t *vf = fdtable_get_file_ref(t, fd, NULL);
    int match = vf && vf == expect && vfs_lseek_vfile(vf, 0, SEEK_CUR) == offset;
    if (vf) vfs_put_file(vf);
    return match;
}

static int task_share_check_exec_split(task_t *src, task_t *shared,
                                       vfile_t *svf, int *efd_out,
                                       const char **stage)
{
    fdtable_share(shared, src);
    HANDOFF_REQP("exec-fail-share", shared->files == src->files);
    int efd = fdtable_dup(shared, 3, 0, O_CLOEXEC);
    *efd_out = efd;
    HANDOFF_REQP("exec-fail-share", efd >= 0 && fdtable_get_cloexec(shared, efd) == 1);

    fdtable_test_set_unshare_fail(1);
    int ur = fdtable_unshare(shared);
    fdtable_test_set_unshare_fail(0);
    HANDOFF_REQP("exec-fail", ur == -ENOMEM && shared->files == src->files &&
                              task_share_check_fd_offset(shared, 3, svf, 7) &&
                              fdtable_get(shared, efd) == efd &&
                              fdtable_get(src, efd) == efd &&
                              fdtable_get(src, 3) == 3 &&
                              fdtable_get_cloexec(shared, efd) == 1 &&
                              fdtable_get_cloexec(src, efd) == 1);
    printf("[SHARE-EXEC-FAIL] PASS\n");

    HANDOFF_REQP("exec-split", fdtable_unshare(shared) == 0 && shared->files != src->files);
    fdtable_close_on_exec(shared);
    HANDOFF_REQP("exec-split", fdtable_get(shared, efd) == -EBADF &&
                               fdtable_get(shared, 3) == 3 &&
                               fdtable_get(src, efd) == efd &&
                               fdtable_get(src, 3) == 3 &&
                               task_share_check_fd_offset(shared, 3, svf, 7));
    printf("[SHARE-EXEC-SPLIT] PASS\n");
    return 1;
out:
    return 0;
}

void a20_task_share_test_run(void)
{
    const char *path = "/dual_abi_share_probe", *stage = "alloc";
    static const char payload[] = "abcdef";
    task_t *src = kcalloc(1, sizeof(*src));
    task_t *dst = kcalloc(1, sizeof(*dst));
    task_t *shared = kcalloc(1, sizeof(*shared));
    vfile_t *seed = NULL, *svf = NULL, *dvf = NULL;
    int efd = -1, ok = 0;

    HANDOFF_REQ("alloc", src && dst && shared);
    a20_dual_abi_share_test_task_init(src, 1001);
    a20_dual_abi_share_test_task_init(dst, 1002);
    a20_dual_abi_share_test_task_init(shared, 1003);
    fdtable_init(src);

    vfs_unlink(path);
    HANDOFF_REQ("file", vfs_open_ref(NULL, path, O_CREAT | O_RDWR | O_TRUNC, 0644, 0, &seed) == 0 &&
                        vfs_write_file(seed, payload, 6) == 6 &&
                        vfs_lseek_vfile(seed, 0, SEEK_SET) == 0);
    HANDOFF_REQ("install", fdtable_install_vfile(src, seed, 0) == 3);
    seed = NULL;
    HANDOFF_REQ("install", (svf = fdtable_get_file_ref(src, 3, NULL)) != NULL &&
                           vfs_write_file(svf, payload, 6) == 6 &&
                           vfs_lseek_vfile(svf, 0, SEEK_CUR) == 6);

    HANDOFF_REQ("fork-copy", fdtable_copy_checked(dst, src) == 0 &&
                             (dvf = fdtable_get_file_ref(dst, 3, NULL)) == svf &&
                             vfs_lseek_vfile(dvf, 0, SEEK_CUR) == 6 &&
                             vfs_write_file(dvf, "x", 1) == 1 &&
                             vfs_lseek_vfile(svf, 0, SEEK_CUR) == 7);
    printf("[SHARE-FORK] PASS\n");
    handoff_put_vf(&dvf);
    fdtable_release_files(dst);

    fdtable_share(shared, src);
    HANDOFF_REQ("clone-files", shared->files == src->files &&
                               fdtable_unshare(shared) == 0 &&
                               shared->files != src->files &&
                               task_share_check_fd_offset(shared, 3, svf, 7));
    printf("[SHARE-CLONE-FILES] PASS\n");

    int cfd = fdtable_dup(shared, 3, 0, O_CLOEXEC);
    HANDOFF_REQ("cloexec", cfd >= 0 && fdtable_get_cloexec(shared, cfd) == 1);
    fdtable_close_on_exec(shared);
    HANDOFF_REQ("cloexec", fdtable_get(shared, cfd) == -EBADF &&
                           fdtable_get(shared, 3) == 3 &&
                           fdtable_get(src, 3) == 3);
    printf("[SHARE-CLOEXEC] PASS\n");

    if (!task_share_check_exec_split(src, shared, svf, &efd, &stage))
        goto out;
    ok = 1;

out:
    fdtable_test_set_unshare_fail(0);
    if (efd >= 0) fdtable_close(src, efd);
    handoff_put_vf(&dvf);
    handoff_put_vf(&svf);
    handoff_put_vf(&seed);
    if (dst) fdtable_release_files(dst);
    if (shared) fdtable_release_files(shared);
    if (src) fdtable_release_files(src);
    kfree(dst);
    kfree(shared);
    kfree(src);
    vfs_unlink(path);
    printf(ok ? "[SHARE-COPY] PASS\n" : "[SHARE-COPY] FAIL %s\n", stage);
}

static int exec_handoff_expect_handle(struct a20_ht_internal *ht,
                                      a20_handle_t h, uint16_t type,
                                      uint32_t rights, void *expect_obj)
{
    a20_handle_entry_t entry;
    if (a20_handle_lookup_ref_internal(ht, h, type, rights, &entry) < 0)
        return 0;
    int match = entry.object == expect_obj;
    a20_object_release(entry.object, entry.type);
    return match;
}

void a20_exec_fd_handoff_test_run(void)
{
    const char *path = "/dual_abi_exec_fd_probe", *stage = "setup";
    task_t *t = kcalloc(1, sizeof(*t));
    struct a20_ht_internal *ht = NULL;
    vfile_t *vf = NULL, *cloexec_vf = NULL, *file_obj = NULL, *restored = NULL;
    uint32_t limit = 0;
    int ok = 0;

    HANDOFF_REQ("setup", t != NULL);
    a20_dual_abi_share_test_task_init(t, 3405);
    fdtable_init(t);
    vfs_unlink(path);
    HANDOFF_REQ("file", vfs_open_ref(NULL, path, O_CREAT | O_RDWR | O_TRUNC, 0644, 0, &vf) == 0 &&
                        fdtable_install_at(t, 7, vf, 0) == 0);
    vf = NULL;
    HANDOFF_REQ("file", vfs_open_ref(NULL, "/", O_RDONLY, 0, 0, &cloexec_vf) == 0 &&
                        fdtable_install_at(t, 9, cloexec_vf, O_CLOEXEC) == 0);
    cloexec_vf = NULL;
    HANDOFF_REQ("file", (file_obj = fdtable_get_file_ref(t, 7, NULL)) != NULL);
    HANDOFF_REQ("handoff", (ht = a20_ht_create()) != NULL &&
                           a20_exec_native_fd_handoff_test(t, ht, &limit) == 0);
    HANDOFF_REQ("limit", limit == 8);
    HANDOFF_REQ("handle-object",
                exec_handoff_expect_handle(ht, A20_NATIVE_FD_HANDLE_BASE + 7,
                                           A20_OBJ_FILE, A20_RIGHT_READ, file_obj));
    a20_handle_entry_t entry;
    if (a20_handle_lookup_ref_internal(ht, A20_NATIVE_FD_HANDLE_BASE + 9,
                                       A20_OBJ_FILE, A20_RIGHT_READ, &entry) >= 0) {
        a20_object_release(entry.object, entry.type);
        stage = "cloexec-live";
        goto out;
    }
    printf("[EXEC-FD-HANDOFF] PASS fd=7 handle=%u cloexec_fd=9 dropped\n",
           (unsigned)(A20_NATIVE_FD_HANDLE_BASE + 7));

    t->a20_ht = ht;
    t->a20_stdin_h = (a20_handle_t)(A20_NATIVE_FD_HANDLE_BASE + 7);
    (void)fdtable_close(t, 0);
    a20_exec_native_stdio_restore_test(t);
    HANDOFF_REQ("stdio-object",
                (restored = fdtable_get_file_ref(t, 0, NULL)) == file_obj);
    printf("[EXEC-STDIO-RESTORE] PASS fd=0 handle=%u\n", (unsigned)t->a20_stdin_h);
    fdtable_close_all_fds(t);
    HANDOFF_REQ("one-abi", fdtable_get(t, 0) < 0 && fdtable_get(t, 7) < 0);
    printf("[ONE-ABI-STATE] PASS\n");
    ok = 1;

out:
    handoff_put_vf(&restored);
    handoff_put_vf(&file_obj);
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
    handoff_put_vf(&vf);
    handoff_put_vf(&cloexec_vf);
    vfs_unlink(path);
    if (!ok) printf("[EXEC-FD-HANDOFF] FAIL %s\n", stage);
}

void a20_exec_handoff_test_run(void)
{
    const char *path = "/dual_abi_exec_handoff_probe", *stage = "setup";
    task_t probe = {0};
    vfile_t *file_vf = NULL, *dir_vf = NULL;
    uint32_t fh = 0, dh = 0;
    int ok = 0;

    vfs_unlink(path);
    HANDOFF_REQ("setup", vfs_open_ref(NULL, path, O_CREAT | O_RDWR | O_TRUNC, 0644, 0, &file_vf) == 0 &&
                         vfs_open_ref(NULL, "/", O_RDONLY, 0, 0, &dir_vf) == 0);
    vfile_get(file_vf);
    vfile_get(dir_vf);
    int file_holds = vfile_ref_read(file_vf);
    int dir_holds = vfile_ref_read(dir_vf);

    HANDOFF_REQ("rollback", a20_exec_native_handoff_test(&probe, 0, file_vf, dir_vf, &fh, &dh) == 0);
    HANDOFF_REQ("rollback-table", probe.a20_ht == NULL);
    HANDOFF_REQ("rollback-refs", vfile_ref_read(file_vf) == file_holds - 1 &&
                                 vfile_ref_read(dir_vf) == dir_holds - 1);
    printf("[EXEC-HANDOFF-ROLLBACK] PASS\n");

    vfile_get(file_vf);
    vfile_get(dir_vf);
    HANDOFF_REQ("commit", a20_exec_native_handoff_test(&probe, 1, file_vf, dir_vf, &fh, &dh) == 0);
    HANDOFF_REQ("commit-table", probe.a20_ht != NULL);
    struct a20_ht_internal *ht = (struct a20_ht_internal *)probe.a20_ht;
    HANDOFF_REQ("commit-file",
                exec_handoff_expect_handle(ht, (a20_handle_t)fh, A20_OBJ_FILE,
                                           A20_RIGHT_READ, file_vf));
    HANDOFF_REQ("commit-dir",
                exec_handoff_expect_handle(ht, (a20_handle_t)dh, A20_OBJ_DIRECTORY,
                                           A20_RIGHT_READ | A20_RIGHT_STAT, dir_vf));
    HANDOFF_REQ("commit-refs", vfile_ref_read(file_vf) == file_holds &&
                               vfile_ref_read(dir_vf) == dir_holds);
    HANDOFF_REQ("commit-remove", a20_handle_remove(ht, (a20_handle_t)fh) == 0 &&
                                 a20_handle_remove(ht, (a20_handle_t)dh) == 0);
    HANDOFF_REQ("commit-drop", vfile_ref_read(file_vf) == file_holds - 1 &&
                               vfile_ref_read(dir_vf) == dir_holds - 1);
    a20_ht_put_ref(ht);
    probe.a20_ht = NULL;
    printf("[EXEC-HANDOFF-COMMIT] PASS\n");
    ok = 1;

out:
    if (probe.a20_ht) {
        a20_ht_put_ref((struct a20_ht_internal *)probe.a20_ht);
        probe.a20_ht = NULL;
    }
    handoff_put_vf(&file_vf);
    handoff_put_vf(&dir_vf);
    vfs_unlink(path);
    if (!ok) printf("[EXEC-HANDOFF] FAIL %s\n", stage);
}

#else

void a20_task_share_test_run(void) {}
void a20_exec_fd_handoff_test_run(void) {}
void a20_exec_handoff_test_run(void) {}

#endif
