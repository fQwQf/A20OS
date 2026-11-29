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
#include "mm/elf.h"
#include "mm/slab.h"
#include "fs/vfs.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/device_cap.h"
#include "proc/service_spawn.h"
#include "drivers/core/udriver.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/bus/pci_bus.h"
#include "drvmod/drvmod.h"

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

int driver_manager_spawn_user(const char *path)
{
    return proc_spawn_native_service(path);
}

static device_t *manager_match_device(const a20_driver_descriptor_t *desc)
{
    for (uint32_t i = 0; i < desc->match_count && i < A20_DRIVER_MAX_MATCH; i++) {
        const a20_driver_match_t *match = &desc->match[i];
        if (match->bus == A20_DRIVER_BUS_MMIO && match->vendor) {
            device_t *dev = device_find_get_by_mmio(match->vendor);
            if (dev)
                return dev;
        }
        if (match->bus == A20_DRIVER_BUS_FIXED && match->vendor) {
            device_t *dev = device_find_get_by_mmio_bus(
                match->vendor, &platform_bus);
            if (dev)
                return dev;
        }
        if (match->bus == A20_DRIVER_BUS_PCI) {
            pci_user_device_info_t info;
            device_t *dev = NULL;
            if (pci_user_device_find((uint16_t)match->vendor,
                                     (uint16_t)match->device, &info) == 0 &&
                pci_device_find_get(0, info.devid, &dev) == 0)
                return dev;
        }
    }
    return NULL;
}

static uint32_t manager_cap_rights(const a20_driver_descriptor_t *desc,
                                   uint32_t bus)
{
    uint32_t rights = 0;
    if (desc->resource_mask & A20_DRIVER_RES_MMIO)
        rights |= A20_DEVICE_CAP_MMIO;
    if (desc->resource_mask & A20_DRIVER_RES_IRQ)
        rights |= A20_DEVICE_CAP_IRQ;
    if (desc->resource_mask & A20_DRIVER_RES_DMA)
        rights |= A20_DEVICE_CAP_DMA;
    if (bus == A20_DRIVER_BUS_PCI)
        rights |= A20_DEVICE_CAP_CFG;
    return rights ? rights : A20_DEVICE_CAP_ALL;
}

static int manager_match_present(const a20_driver_descriptor_t *desc)
{
    for (uint32_t i = 0; i < desc->match_count && i < A20_DRIVER_MAX_MATCH; i++) {
        const a20_driver_match_t *match = &desc->match[i];
        if (udriver_match_present(match->bus, match->vendor, match->device))
            return 1;
        /* Fixed-address packages describe the device by its MMIO base.  The
         * device may be published by firmware or the board fallback long
         * before the runtime store is indexed, so check the registry now
         * instead of waiting for a hotplug notification that never comes. */
        if (match->bus == A20_DRIVER_BUS_FIXED && match->vendor) {
            device_t *dev = device_find_get_by_mmio(match->vendor);
            if (dev) {
                device_put(dev);
                return 1;
            }
        }
        if (match->bus == A20_DRIVER_BUS_PCI) {
            pci_user_device_info_t info;
            if (pci_user_device_find((uint16_t)match->vendor,
                                     (uint16_t)match->device, &info) == 0)
                return 1;
        }
    }
    return 0;
}


/* ------------------------------------------------------------------ */
/*  Store scan and activation                                         */
/* ------------------------------------------------------------------ */

/* 0: activated, 1: no matching device present (retry on hotplug),
 * negative: error. */
static int manager_activate_path(const char *path, const char *name,
                                 int allow_user_services)
{
    int fd = vfs_open(path, O_RDONLY, 0);
    if (fd < 0)
        return -ENOENT;
    a20_driver_descriptor_t desc;
    int r = driver_descriptor_read(fd, &desc);
    if (r < 0) {
        kinfo("[DRIVERMGR] %s: invalid descriptor (%d)\n", path, r);
        vfs_close(fd);
        return r;
    }
    switch (desc.placement) {
    case A20_DRIVER_PLACEMENT_KERNEL_MODULE: {
        int mid = drvmod_load(fd, name);
        vfs_close(fd);
        if (mid < 0) {
            kinfo("[DRIVERMGR] %s: module load failed (%d)\n", path, mid);
            return mid;
        }
        return 0;
    }
    case A20_DRIVER_PLACEMENT_USER_SERVICE: {
        if (!allow_user_services) {
            kinfo("[DRIVERMGR] %s: deferred user-service package\n", path);
            vfs_close(fd);
            return 1;
        }
        if (desc.flags & A20_DRIVER_FLAG_SUPERVISED) {
            kinfo("[DRIVERMGR] %s: lifecycle supervised externally, "
                  "recorded only\n", path);
            vfs_close(fd);
            return 1;
        }
        device_t *dev = manager_match_device(&desc);
        int present = dev != NULL || manager_match_present(&desc);
        uint32_t bus = desc.match_count ? desc.match[0].bus
                                        : A20_DRIVER_BUS_FIXED;
        uint32_t rights = manager_cap_rights(&desc, bus);
        vfs_close(fd);
        if (!present) {
            if (dev)
                device_put(dev);
            kinfo("[DRIVERMGR] %s: device absent, user service idle\n", path);
            return 1;
        }
        int pid = dev ? proc_spawn_native_service_with_device(path, dev, rights)
                      : driver_manager_spawn_user(path);
        if (dev)
            device_put(dev);
        if (pid < 0) {
            kinfo("[DRIVERMGR] %s: user service spawn failed (%d)\n",
                  path, pid);
            return pid;
        }
        return 0;
    }
    default:
        kinfo("[DRIVERMGR] %s: unknown placement %u\n", path, desc.placement);
        vfs_close(fd);
        return -EINVAL;
    }
}

int driver_manager_activate(const char *store_path)
{
    if (!store_path)
        return -EINVAL;
    const char *name = store_path;
    for (const char *p = store_path; *p; p++)
        if (*p == '/')
            name = p + 1;
    int ret = manager_activate_path(store_path, name, 1);
    drvmod_init_all();
    return ret < 0 ? ret : 0;
}

int driver_manager_activate_package(const char *name)
{
    if (!name || !name[0] || strlen(name) >= 64)
        return -EINVAL;
    for (const char *p = name; *p; p++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return -EINVAL;
    }
    char path[160];
    int n = snprintf(path, sizeof(path), "%s/%s.a20drv",
                     DRIVER_STORE_RUNTIME, name);
    if (n <= 0 || (size_t)n >= sizeof(path))
        return -ENAMETOOLONG;
    int ret = driver_manager_activate(path);
    if (ret != -ENOENT)
        return ret;
    n = snprintf(path, sizeof(path), "%s/%s.a20drv",
                 DRIVER_STORE_DISTRO, name);
    if (n <= 0 || (size_t)n >= sizeof(path))
        return -ENAMETOOLONG;
    return driver_manager_activate(path);
}

/* ------------------------------------------------------------------ */
/*  Runtime package index                                             */
/* ------------------------------------------------------------------ */

struct driver_index_entry {
    struct driver_index_entry *next;
    char path[160];
    char name[64];
    a20_driver_descriptor_t desc;
    int activated;
};

static struct driver_index_entry *g_driver_index;
static mutex_t g_driver_index_lock = MUTEX_INIT;

static void manager_index_add(const char *path, const char *name,
                              const a20_driver_descriptor_t *desc)
{
    struct driver_index_entry *entry = kcalloc(1, sizeof(*entry));
    if (!entry)
        return;
    snprintf(entry->path, sizeof(entry->path), "%s", path);
    snprintf(entry->name, sizeof(entry->name), "%s", name);
    entry->desc = *desc;
    mutex_lock(&g_driver_index_lock);
    entry->next = g_driver_index;
    g_driver_index = entry;
    mutex_unlock(&g_driver_index_lock);
}

static int manager_index_store(const char *store, int optional)
{
    int dfd = vfs_open(store, O_RDONLY, 0);
    if (dfd < 0) {
        if (!optional)
            kinfo("[DRIVERMGR] store %s not found (%d)\n", store, dfd);
        return 0;
    }
    char dents[512];
    for (;;) {
        int n = vfs_getdents64(dfd, dents, sizeof(dents));
        if (n <= 0)
            break;
        for (int off = 0;
             off + (int)offsetof(vfs_dirent64_t, d_name) < n; ) {
            vfs_dirent64_t *de = (vfs_dirent64_t *)(dents + off);
            if (de->d_reclen < (int)offsetof(vfs_dirent64_t, d_name) ||
                off + de->d_reclen > n)
                break;
            const char *nm = de->d_name;
            size_t nlen = strlen(nm);
            if (nlen > 7 && strcmp(nm + nlen - 7, ".a20drv") == 0) {
                char path[160];
                snprintf(path, sizeof(path), "%s/%s", store, nm);
                int fd = vfs_open(path, O_RDONLY, 0);
                if (fd >= 0) {
                    a20_driver_descriptor_t desc;
                    if (driver_descriptor_read(fd, &desc) == 0)
                        manager_index_add(path, nm, &desc);
                    vfs_close(fd);
                }
            }
            off += de->d_reclen;
        }
    }
    vfs_close(dfd);
    return 1;
}

static int manager_entry_matches_device(const struct driver_index_entry *entry,
                                        int bus, uint32_t vendor,
                                        uint32_t device)
{
    if (!entry->desc.match_count)
        return 1; /* unfiltered package: activate with the first probe pass */
    for (uint32_t i = 0; i < entry->desc.match_count &&
                       i < A20_DRIVER_MAX_MATCH; i++) {
        if (entry->desc.match[i].bus != (uint32_t)bus)
            continue;
        if (entry->desc.match[i].vendor == vendor &&
            entry->desc.match[i].device == device)
            return 1;
    }
    return 0;
}

static void manager_activate_boot_pass(void)
{
    mutex_lock(&g_driver_index_lock);
    for (struct driver_index_entry *entry = g_driver_index; entry;
         entry = entry->next) {
        if (entry->activated)
            continue;
        if (entry->desc.placement == A20_DRIVER_PLACEMENT_KERNEL_MODULE) {
            if (entry->desc.match_count &&
                !manager_match_present(&entry->desc))
                continue;
            entry->activated = 1;
            mutex_unlock(&g_driver_index_lock);
            int ret = manager_activate_path(entry->path, entry->name, 0);
            if (ret < 0)
                entry->activated = 0;
            mutex_lock(&g_driver_index_lock);
            continue;
        }
        entry->activated = 1;
        mutex_unlock(&g_driver_index_lock);
        int ret = manager_activate_path(entry->path, entry->name, 1);
        if (ret != 0)
            entry->activated = 0;
        mutex_lock(&g_driver_index_lock);
    }
    mutex_unlock(&g_driver_index_lock);
}

static void manager_activate_matching(int bus, uint32_t vendor,
                                      uint32_t device)
{
    mutex_lock(&g_driver_index_lock);
    for (struct driver_index_entry *entry = g_driver_index; entry;
         entry = entry->next) {
        if (entry->activated)
            continue;
        if (!manager_entry_matches_device(entry, bus, vendor, device))
            continue;
        int user = entry->desc.placement ==
                   A20_DRIVER_PLACEMENT_USER_SERVICE;
        /* The index mutex only orders the activated flag; module loading and
         * service spawn run without it so probe can register new drivers. */
        entry->activated = 1;
        mutex_unlock(&g_driver_index_lock);
        int ret = manager_activate_path(entry->path, entry->name, user);
        if (ret != 0)
            entry->activated = 0;
        mutex_lock(&g_driver_index_lock);
    }
    mutex_unlock(&g_driver_index_lock);
}

/* Defined by driver_core.  Runs after a device has been published without a
 * matching driver, in task context and outside the driver lifecycle lock. */
void driver_manager_device_added(device_t *dev)
{
    if (!dev)
        return;
    if (dev->bus == &pci_bus) {
        uint32_t id = pci_device_id(dev);
        manager_activate_matching(A20_DRIVER_BUS_PCI, id >> 16, id & 0xffffU);
        return;
    }
    if (dev->res_count > 0) {
        for (int i = 0; i < dev->res_count; i++)
            if (dev->res[i].type == RES_MMIO) {
                manager_activate_matching(A20_DRIVER_BUS_MMIO,
                                          (uint32_t)dev->res[i].start, 0);
                break;
            }
    }
    manager_activate_matching(A20_DRIVER_BUS_FIXED, 0, 0);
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
            }
            off += de->d_reclen;
        }
    }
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
    const char *store = NULL;
    if (manager_index_store(DRIVER_STORE_RUNTIME, 1))
        store = DRIVER_STORE_RUNTIME;
    else if (manager_index_store(DRIVER_STORE_DISTRO, 1))
        store = DRIVER_STORE_DISTRO;
    if (store)
        kinfo("[DRIVERMGR] runtime store indexed: %s\n", store);
    manager_activate_boot_pass();
    drvmod_init_all();
    kinfo("[DRIVERMGR] runtime driver manager init done\n");
}
