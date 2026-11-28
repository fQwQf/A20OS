/*
 * A20OS unified driver manager.
 *
 * The single authority for optional driver discovery and activation.
 * It reads the .a20drv descriptor (the only driver metadata) from every
 * package in the DriverStore and routes each one by placement:
 *
 *   - kernel-module : loaded into the kernel direct-map by the drvmod
 *                     loader; the module registers a unified driver_t and
 *                     binds through the driver core's normal match/probe
 *                     path.
 *   - user-service  : spawned as a native user process that claims the
 *                     device through the udriver framework (one owner per
 *                     device; the core lets only read-only kernel probes
 *                     bind user-owned devices).
 *
 * Boards register module-owned platform devices through their board callback.
 */

#include "core/types.h"
#include "core/defs.h"
#include "core/consts.h"
#include "core/klog.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/errno.h"
#include "proc/proc.h"
#if defined(CONFIG_ABI_NATIVE) || defined(CONFIG_ABI_BOTH)
#include "ipc/handle_table.h"
#endif
#include "mm/elf.h"
#include "fs/vfs.h"
#include "fs/fdtable.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/udriver.h"
#include "drivers/bus/platform_bus.h"
#include "drvmod/drvmod.h"

#if defined(CONFIG_ABI_NATIVE) || defined(CONFIG_ABI_BOTH)
/* Layering contract: core modules include internal IPC headers directly;
 * abi/native/types.h and rights.h are mere re-export shims of ipc/ipc.h. */
#include "ipc/ipc.h"
#include "ipc/handle_table.h"
#endif

/* Generic keeps the root-device substrate built in until an initramfs exists.
 * Once present, /boot/drivers is the early package store; /bin/lib/drivers is
 * the runtime store. Both are ordinary .a20drv directories and are scanned by
 * this manager, so there is no second manifest or activation path.
 *
 * A distro boot (an Alpine/Debian root mounted at /extra) has no FAT32
 * userland disk, so there is no /bin/lib/drivers: the same-named directory
 * inside that root is the runtime store instead.  The two are alternatives,
 * not layers -- only one is scanned, because loading the same module from
 * both would register its drivers twice. */
#define DRIVER_STORE_EARLY    "/boot/drivers"
#define DRIVER_STORE_RUNTIME  "/bin/lib/drivers"
#define DRIVER_STORE_DISTRO   "/extra/lib/drivers"
#define DRIVER_STORE_MAX      64

/* ------------------------------------------------------------------ */
/*  Descriptor reading (ELF .a20drv section)                          */
/* ------------------------------------------------------------------ */

#define DRIVER_MGR_SHT_PROGBITS 1
#define DRIVER_MGR_SHT_STRTAB   3

int driver_descriptor_read(int fd, a20_driver_descriptor_t *out)
{
    if (!out || fd < 0)
        return -EINVAL;
    long file_size = vfs_lseek(fd, 0, SEEK_END);
    if (file_size < 0)
        return -EIO;
    if (vfs_lseek(fd, 0, SEEK_SET) < 0)
        return -EIO;
    uint64_t length = (uint64_t)file_size;

    Elf64_Ehdr eh;
    int r = vfs_read(fd, (char *)&eh, sizeof(eh));
    if (r < (int)sizeof(eh))
        return -ENOEXEC;
    if (memcmp(eh.e_ident, "\177ELF", 4) != 0)
        return -ENOEXEC;
    if (eh.e_ident[4] != ELFCLASS64)
        return -ENOEXEC;
    if (eh.e_shentsize != sizeof(Elf64_Shdr) || !eh.e_shnum ||
        eh.e_shnum > 128 || eh.e_shstrndx >= eh.e_shnum)
        return -ENOEXEC;

    Elf64_Shdr shdrs[128];
    size_t shdr_bytes = (size_t)eh.e_shnum * sizeof(Elf64_Shdr);
    if (eh.e_shoff > length || shdr_bytes > length - eh.e_shoff)
        return -ENOEXEC;
    if (vfs_pread(fd, (char *)shdrs, shdr_bytes, eh.e_shoff) !=
        (int)shdr_bytes)
        return -ENOEXEC;

    Elf64_Shdr *shstr = &shdrs[eh.e_shstrndx];
    if (shstr->sh_type != DRIVER_MGR_SHT_STRTAB || !shstr->sh_size ||
        shstr->sh_offset > length || shstr->sh_size > length - shstr->sh_offset)
        return -ENOEXEC;

    /* LLVM can share the symbol and section-name string tables. Read only
     * enough bytes to compare the descriptor name, including its terminator. */
    const char descriptor_name[] = ".a20drv";
    for (int i = 0; i < eh.e_shnum; i++) {
        Elf64_Shdr *sh = &shdrs[i];
        if (sh->sh_name >= shstr->sh_size ||
            sizeof(descriptor_name) > shstr->sh_size - sh->sh_name)
            continue;
        char name[sizeof(descriptor_name)];
        if (vfs_pread(fd, name, sizeof(name), shstr->sh_offset + sh->sh_name) !=
            (int)sizeof(name))
            return -ENOEXEC;
        if (memcmp(name, descriptor_name, sizeof(name)) != 0)
            continue;
        if (sh->sh_type != DRIVER_MGR_SHT_PROGBITS ||
            sh->sh_size != sizeof(*out) || sh->sh_offset > length ||
            sh->sh_size > length - sh->sh_offset)
            return -ENOEXEC;
        if (vfs_pread(fd, (char *)out, sizeof(*out), sh->sh_offset) !=
            (int)sizeof(*out))
            return -ENOEXEC;
        if (!a20_driver_descriptor_sane(out))
            return -ENOEXEC;
        return 0;
    }
    return -ENOEXEC;
}

/* ------------------------------------------------------------------ */
/*  Module-owned device registration                                  */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/*  User-service activation                                           */
/* ------------------------------------------------------------------ */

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

int driver_manager_spawn_user(const char *path)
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

    char *argv[] = { (char *)path, NULL };
    uint64_t sp = elf_setup_stack_a20(info.stack_top, 1, argv, NULL, &info,
                                      stdin_h, stdout_h, stderr_h,
                                      (uint32_t)self_h, root_h, cwd_h, 0,
                                      registry_h, NULL, 0);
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
    kinfo("[DRIVERMGR] spawned user-service driver '%s' pid=%d\n", path, pid);
    return pid;
}

#else /* !CONFIG_ABI_NATIVE */

int driver_manager_spawn_user(const char *path)
{
    (void)path;
    return -EOPNOTSUPP;
}

#endif /* CONFIG_ABI_NATIVE */

/* ------------------------------------------------------------------ */
/*  Store scan and activation                                         */
/* ------------------------------------------------------------------ */

static void manager_activate_path(const char *path, const char *name,
                                  int allow_user_services)
{
    int fd = vfs_open(path, O_RDONLY, 0);
    if (fd < 0)
        return;
    a20_driver_descriptor_t desc;
    int r = driver_descriptor_read(fd, &desc);
    if (r < 0) {
        kinfo("[DRIVERMGR] %s: invalid descriptor (%d)\n", path, r);
        vfs_close(fd);
        return;
    }
    switch (desc.placement) {
    case A20_DRIVER_PLACEMENT_KERNEL_MODULE: {
        int mid = drvmod_load(fd, name);
        if (mid < 0)
            kinfo("[DRIVERMGR] %s: module load failed (%d)\n", path, mid);
        break;
    }
    case A20_DRIVER_PLACEMENT_USER_SERVICE: {
        if (!allow_user_services) {
            kinfo("[DRIVERMGR] %s: deferred user-service package\n", path);
            break;
        }
        if (desc.flags & A20_DRIVER_FLAG_SUPERVISED) {
            kinfo("[DRIVERMGR] %s: lifecycle supervised externally, "
                  "recorded only\n", path);
            break;
        }
        int present = 0;
        for (uint32_t i = 0; i < desc.match_count; i++)
            if (udriver_match_present(desc.match[i].bus,
                                      desc.match[i].vendor,
                                      desc.match[i].device)) {
                present = 1;
                break;
            }
        if (present) {
            int pid = driver_manager_spawn_user(path);
            if (pid < 0)
                kinfo("[DRIVERMGR] %s: user service spawn failed (%d)\n",
                      path, pid);
        } else {
            kinfo("[DRIVERMGR] %s: device absent, user service idle\n", path);
        }
        break;
    }
    default:
        kinfo("[DRIVERMGR] %s: unknown placement %u\n", path, desc.placement);
    }
    vfs_close(fd);
}

int driver_manager_activate(const char *store_path)
{
    if (!store_path)
        return -EINVAL;
    const char *name = store_path;
    for (const char *p = store_path; *p; p++)
        if (*p == '/')
            name = p + 1;
    manager_activate_path(store_path, name, 1);
    drvmod_init_all();
    return 0;
}

static int manager_scan_store(const char *store, int optional,
                              int allow_user_services)
{
    int dfd = vfs_open(store, O_RDONLY, 0);
    if (dfd < 0) {
        if (!optional)
            kinfo("[DRIVERMGR] store %s not found (%d)\n", store, dfd);
        return 0;
    }
    char dents[512];
    int scanned = 0;
    for (;;) {
        int n = vfs_getdents64(dfd, dents, sizeof(dents));
        if (n <= 0)
            break;
        for (int off = 0; off + (int)offsetof(vfs_dirent64_t, d_name) < n; ) {
            vfs_dirent64_t *de = (vfs_dirent64_t *)(dents + off);
            if (de->d_reclen < (int)offsetof(vfs_dirent64_t, d_name) ||
                off + de->d_reclen > n)
                break;
            const char *nm = de->d_name;
            size_t nlen = strlen(nm);
            if (nlen > 7 && strcmp(nm + nlen - 7, ".a20drv") == 0) {
                char path[128];
                snprintf(path, sizeof(path), "%s/%s", store, nm);
                manager_activate_path(path, nm, allow_user_services);
                if (++scanned >= DRIVER_STORE_MAX)
                    goto out;
            }
            off += de->d_reclen;
        }
    }
out:
    vfs_close(dfd);
    return 1;
}

void driver_manager_early_init(void)
{
    kinfo("[DRIVERMGR] early driver store init\n");
    manager_scan_store(DRIVER_STORE_EARLY, 1, 0);
    drvmod_init_all();
    kinfo("[DRIVERMGR] early driver store init done\n");
}

void driver_manager_init(void)
{
    kinfo("[DRIVERMGR] runtime driver manager init\n");
    /* The classic layout mounts the FAT32 userland disk at /bin and its store
     * is the only one.  A distro boot has no such disk, so fall back to the
     * same path inside the distro root at /extra.  First store that exists
     * wins, for the reason in the DRIVER_STORE_DISTRO comment above. */
    if (manager_scan_store(DRIVER_STORE_RUNTIME, 1, 1))
        kinfo("[DRIVERMGR] runtime store: %s\n", DRIVER_STORE_RUNTIME);
    else if (manager_scan_store(DRIVER_STORE_DISTRO, 1, 1))
        kinfo("[DRIVERMGR] runtime store: %s\n", DRIVER_STORE_DISTRO);
    drvmod_init_all();
    kinfo("[DRIVERMGR] runtime driver manager init done\n");
}
