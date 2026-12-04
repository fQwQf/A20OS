/* SPDX-License-Identifier: Apache-2.0
 * Native hardware-service process creation.  See proc/service_spawn.h.
 */
#include "core/types.h"
#include "core/defs.h"
#include "core/string.h"
#include "core/errno.h"
#include "proc/proc.h"
#include "proc/service_spawn.h"
#include "fs/vfs.h"
#include "fs/fdtable.h"
#include "mm/elf.h"
#include "ipc/ipc.h"
#include "ipc/handle_table.h"
#include "drivers/udriver/device_cap.h"

#if defined(CONFIG_ABI_NATIVE) || defined(CONFIG_ABI_BOTH)

static struct a20_ht_internal *manager_ht_create(void);
static struct a20_ht_internal *manager_ht_create(void)
{
    extern struct a20_ht_internal *a20_ht_create(void);
    return a20_ht_create();
}

static int64_t manager_handle_install(struct a20_ht_internal *ht, void *obj,
                                      uint16_t type, a20_rights_t rights)
{
    extern int64_t a20_handle_install(struct a20_ht_internal *ht, void *object,
                                      uint16_t type, a20_rights_t rights);
    return a20_handle_install(ht, obj, type, rights);
}

/* Native file handles own vfile references, never Linux descriptor numbers.
 * Drop the temporary descriptor after taking the reference for the handle. */
static uint32_t manager_console_handle(struct a20_ht_internal *ht, int flags,
                                       a20_rights_t rights)
{
    int fd = vfs_open("/dev/console", flags, 0);
    if (fd < 0)
        return 0xFFFFFFFF;
    vfile_t *vf = fdtable_get_current_file_ref(fd);
    fdtable_close_current(fd);
    if (!vf)
        return 0xFFFFFFFF;
    int64_t h = manager_handle_install(ht, vf, A20_OBJ_FILE, rights);
    if (h < 0) {
        vfs_put_file(vf);
        return 0xFFFFFFFF;
    }
    return (uint32_t)h;
}

static int spawn_native_service(const char *path, struct device *device,
                                uint32_t cap_rights)
{
    if (!path)
        return -EINVAL;

    int fd = vfs_open(path, O_RDONLY, 0);
    if (fd < 0)
        return fd;
    elf_load_info_t info;
    memset(&info, 0, sizeof(info));
    int r = elf_load(fd, path, &info);
    vfs_close(fd);
    if (r < 0)
        return r;
    if (!info.is_native_abi) {
        elf_load_info_discard(&info);
        return -EINVAL;
    }

    size_t total_vm = 0;
    for (mm_seg_t *v = info.mmap; v; v = v->next)
        total_vm += (v->end - v->start) / PAGE_SIZE;

    int pid = proc_alloc_user_image(info.entry, info.stack_top, info.pgdir,
                                    info.mmap, info.brk, info.stack_top,
                                    total_vm, info.tls_tp
#ifdef CONFIG_NOMMU
                                    , info.nommu_allocs,
                                    info.nommu_alloc_sizes,
                                    info.nommu_alloc_types,
                                    info.num_nommu_allocs
#endif
                                    , 1);
    if (pid < 0) {
        elf_load_info_discard(&info);
        return pid;
    }

    task_t *task = proc_find_get(pid);
    if (!task)
        return -ENOMEM;
    task->abi_mode = 1;

    struct a20_ht_internal *ht = manager_ht_create();
    if (!ht) {
        proc_force_exit(task, 1);
        proc_publish_deferred_task(task);
        proc_put(task);
        return -ENOMEM;
    }
    __atomic_store_n(&task->a20_ht, ht, __ATOMIC_RELEASE);

    uint32_t stdin_h = manager_console_handle(ht, O_RDONLY,
        A20_RIGHT_READ | A20_RIGHT_SEEK | A20_RIGHT_DUP);
    uint32_t stdout_h = manager_console_handle(ht, O_WRONLY,
        A20_RIGHT_WRITE | A20_RIGHT_SEEK | A20_RIGHT_DUP);
    uint32_t stderr_h = manager_console_handle(ht, O_WRONLY,
        A20_RIGHT_WRITE | A20_RIGHT_SEEK | A20_RIGHT_DUP);

    a20_handle_t self_h = 0;
    {
        int64_t h = a20_handle_install_task(ht, task, A20_OBJ_TASK,
                                            A20_RIGHT_WAIT | A20_RIGHT_SIGNAL |
                                                A20_RIGHT_STAT | A20_RIGHT_DUP);
        if (h >= 0)
            self_h = (a20_handle_t)h;
    }

    uint32_t root_h = 0, cwd_h = 0;
    int root_fd = vfs_open("/", O_RDONLY, 0);
    if (root_fd >= 0) {
        vfile_t *root_vf = fdtable_get_current_file_ref(root_fd);
        fdtable_close_current(root_fd); /* the handles own the refs */
        if (!root_vf)
            return -EBADF;
        int64_t h = manager_handle_install(
            ht, root_vf, A20_OBJ_DIRECTORY,
            A20_RIGHT_READ | A20_RIGHT_STAT | A20_RIGHT_DUP |
            A20_RIGHT_TRANSFER);
        if (h >= 0) {
            root_h = (uint32_t)h;
            /* The second handle owns its own reference. */
            vfile_get(root_vf);
            int64_t h2 = manager_handle_install(
                ht, root_vf, A20_OBJ_DIRECTORY,
                A20_RIGHT_READ | A20_RIGHT_STAT | A20_RIGHT_DUP);
            if (h2 >= 0)
                cwd_h = (uint32_t)h2;
            else
                vfs_put_file(root_vf);
            if (!cwd_h)
                cwd_h = root_h;
        } else {
            vfs_put_file(root_vf);
        }
    }

    uint32_t registry_h = 0;
    {
        extern int64_t a20_registry_install_client(struct a20_ht_internal *ht);
        int64_t h = a20_registry_install_client(ht);
        if (h >= 0)
            registry_h = (uint32_t)h;
    }

    a20_handle_t device_h = A20_HANDLE_NULL;
    if (device) {
        struct a20_device_cap *cap =
            device_cap_create(device, cap_rights, pid);
        if (!cap) {
            proc_force_exit(task, 1);
            proc_publish_deferred_task(task);
            proc_put(task);
            return -EBUSY;
        }
        int64_t h = manager_handle_install(
            ht, cap, A20_OBJ_DEVICE_CAP,
            A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_MAP |
                A20_RIGHT_STAT | A20_RIGHT_DUP | A20_RIGHT_TRANSFER |
                A20_RIGHT_CONTROL);
        if (h < 0) {
            device_cap_put(cap);
            proc_force_exit(task, 1);
            proc_publish_deferred_task(task);
            proc_put(task);
            return (int)h;
        }
        device_h = (a20_handle_t)h;
    }

    char *argv[] = { (char *)path, NULL };
    uint64_t sp = elf_setup_stack_a20(info.stack_top, 1, argv, NULL, &info,
                                      stdin_h, stdout_h, stderr_h,
                                      (uint32_t)self_h, root_h, cwd_h, 0,
                                      registry_h, NULL, 0, device_h);
    if (sp == 0) {
        proc_force_exit(task, 1);
        proc_publish_deferred_task(task);
        proc_put(task);
        return -EINVAL;
    }

    trap_context_t *trap = task->trap_ctx;
    TRAP_CTX_SP(trap) = sp;
    TRAP_CTX_SET_ARG0(trap, sp);

    proc_publish_deferred_task(task);
    proc_put(task);
    klog_event(KLOG_INFO, "DRIVERMGR", "spawned user-service driver '%s' pid=%d\n", path, pid);
    return pid;
}

int proc_spawn_native_service(const char *path)
{
    return spawn_native_service(path, NULL, 0);
}

int proc_spawn_native_service_with_device(const char *path,
                                          struct device *device,
                                          uint32_t cap_rights)
{
    return spawn_native_service(path, device, cap_rights);
}

#else /* !CONFIG_ABI_NATIVE */

int proc_spawn_native_service(const char *path)
{
    (void)path;
    return -EOPNOTSUPP;
}

int proc_spawn_native_service_with_device(const char *path,
                                          struct device *device,
                                          uint32_t cap_rights)
{
    (void)path;
    (void)device;
    (void)cap_rights;
    return -EOPNOTSUPP;
}

#endif /* CONFIG_ABI_NATIVE */
