#include "proc/resource_ns.h"
/*
 * A20OS — sysfs: Minimal /sys filesystem
 *
 * Provides the small Linux-compatible sysfs surface currently consumed by
 * userspace: loop block devices for LTP and DRM display metadata.
 *
 * Structure exposed:
 *   /sys/               (directory)
 *   /sys/block/         (directory)
 *   /sys/block/loop0/   (directory)   .. loop7
 *   /sys/block/loopX/dev   (file)     "7:N\n"
 *   /sys/block/loopX/size  (file)     "0\n" (placeholder)
 *   /sys/block/loopX/uevent (file)    empty
 *   /sys/class/drm/card0/device/modalias
 *   /sys/class/drm/card0-Virtual-1/{enabled,status,modes}
 */

#include "core/defs.h"
#include "core/lock.h"
#include "core/string.h"
#include "core/stdio.h"
#include "fs/vfs.h"
#include "fs/devnum.h"
#include "fs/file.h"
#include "mm/mm.h"
#include "core/errno.h"
#include "drivers/core/driver_class.h"
#include "drivers/bus/pci_bus.h"
#include "net/socket/socket_internal.h"
#include "net/netns.h"
#include "drivers/gpu/framebuffer.h"
#include "drivers/gpu/gpu_core.h"
#include "drivers/input/evdev.h"
#include "drivers/core/driver_core.h"
#include "core/smp.h"

/* Optional arch hook exposing ARM64 MIDR_EL1 via /sys/devices/system/cpu/cpuN/regs/identification/midr_el1. */
__attribute__((weak)) int arch_sysfs_cpu_midr(unsigned cpu, uint64_t *out)
{
    (void)cpu;
    (void)out;
    return -ENOENT;
}
#include "drivers/core/driver_class.h"

/* ---- sysfs node types ---- */

typedef enum {
    SF_ROOT,            /* /sys */
    SF_FS,              /* /sys/fs */
    SF_FS_CGROUP,       /* /sys/fs/cgroup */
    SF_BLOCK,           /* /sys/block */
    SF_BLOCK_LOOP,      /* /sys/block/loopN */
    SF_BLOCK_LOOP_DEV,  /* /sys/block/loopN/dev */
    SF_BLOCK_LOOP_SIZE, /* /sys/block/loopN/size */
    SF_BLOCK_LOOP_UEVENT, /* /sys/block/loopN/uevent */
    SF_CLASS,
    SF_DRM,
    SF_DRM_CARD,
    SF_DRM_CONNECTOR,
    SF_DRM_CARD_DEVICE,
    SF_DRM_MODALIAS,
    SF_DRM_ENABLED,
    SF_DRM_STATUS,
    SF_DRM_MODES,
    SF_NET_LOOPBACK,
    SF_NET_LOOPBACK_ATTR,
    SF_CLASS_TYPE,
    SF_CLASS_DEVICE,
    SF_INPUT_CAPS,
    SF_INPUT_BITMAP,
    SF_INPUT_NAME,
    SF_CLASS_DEVICE_DEV,
    SF_CLASS_DEVICE_UEVENT, /* /sys/class/<sub>/<name>/uevent */
    SF_CLASS_DEVICE_SUBSYS, /* /sys/class/<sub>/<name>/subsystem (symlink) */
    SF_DEVICES,          /* /sys/devices */
    SF_GPU_ROOT,         /* selected GPU's PCI host bridge or platform bus */
    SF_GPU_NODE_DEV,
    SF_GPU_NODE_SUBSYS,
    SF_BUS_PLATFORM,
    SF_DEVICES_VIRTUAL,  /* /sys/devices/virtual */
    SF_DEVICES_VSUB,     /* /sys/devices/virtual/<subsystem> */
    SF_DEVICES_VDEV,     /* /sys/devices/virtual/<subsystem>/<name> */
    SF_DEVICES_VDEV_UEVENT, /* .../<name>/uevent */
    SF_DEVICES_VDEV_DEV,    /* .../<name>/dev */
    SF_DEV,             /* /sys/dev */
    SF_DEV_CHAR,        /* /sys/dev/char */
    SF_DEV_CHAR_ENTRY,  /* /sys/dev/char/<maj>:<min> */
    SF_DEV_CHAR_UEVENT, /* /sys/dev/char/<maj>:<min>/uevent */
    SF_DEV_CHAR_DEVICE, /* /sys/dev/char/<maj>:<min>/device */
    SF_DEV_CHAR_DEVICE_DRM, /* /sys/dev/char/<maj>:<min>/device/drm */
    /* PCI identity the DRM device must expose for libdrm to classify it;
     * see docs/zh/graphics/3d-graphics.md section 9. */
    SF_DEV_CHAR_SUBSYS,          /* /sys/dev/char/<maj>:<min>/subsystem (symlink) */
    SF_DEV_CHAR_DEVICE_SUBSYS,   /* .../device/subsystem (symlink) */
    SF_DEV_CHAR_DEVICE_ATTR,     /* .../device/{revision,vendor,device,subsystem_*} */
    SF_DEV_CHAR_DEVICE_CONFIG,   /* .../device/config (PCI config space) */
    SF_DEV_CHAR_DEVICE_UEVENT,   /* .../device/uevent (PCI_SLOT_NAME=...) */
    SF_DEV_CHAR_DEVICE_DRM_ENTRY, /* .../device/drm/{card0,renderD128} */
    SF_BUS,              /* /sys/bus */
    SF_BUS_PCI,          /* /sys/bus/pci */
    SF_BUS_PCI_DEVICES,  /* /sys/bus/pci/devices */
    SF_BUS_PCI_DEV,      /* /sys/bus/pci/devices/<bdf> */
    SF_FB,                 /* /sys/class/fb */
    SF_FB_DEVICE,          /* /sys/class/fb/fbN */
    SF_FB_NAME,            /* /sys/class/fb/fbN/name */
    SF_FB_BPP,             /* /sys/class/fb/fbN/bits_per_pixel */
    SF_FB_STRIDE,          /* /sys/class/fb/fbN/stride */
    SF_FB_VSIZE,           /* /sys/class/fb/fbN/virtual_size */
    SF_FB_STATE,           /* /sys/class/fb/fbN/state */
    SF_FB_MODE,            /* /sys/class/fb/fbN/mode */
    SF_DEVICES_SYSTEM,     /* /sys/devices/system */
    SF_DEVICES_CPU,        /* /sys/devices/system/cpu */
    SF_CPU_RANGE,          /* /sys/devices/system/cpu/{online,present,possible} */
    SF_CPU_DIR,            /* /sys/devices/system/cpu/cpuN */
    SF_CPU_ONLINE,         /* /sys/devices/system/cpu/cpuN/online */
    SF_CPU_TOPOLOGY,       /* /sys/devices/system/cpu/cpuN/topology */
    SF_CPU_TOPO_PKG,       /* .../topology/physical_package_id */
    SF_CPU_TOPO_CORE,      /* .../topology/core_id */
    SF_CPU_TOPO_SIBLIST,   /* .../topology/thread_siblings_list */
    SF_CPU_TOPO_SIBMAP,    /* .../topology/thread_siblings */
    SF_CPU_REGS,           /* /sys/devices/system/cpu/cpuN/regs */
    SF_CPU_REGS_IDENT,     /* /sys/devices/system/cpu/cpuN/regs/identification */
    SF_CPU_MIDR,           /* .../regs/identification/midr_el1 */
} sf_type_t;

/* Metadata stored in vnode->fs_data */
typedef struct {
    sf_type_t type;
    int       loop_idx;   /* 0-7 for loop nodes, -1 otherwise */
    uint32_t  width;
    uint32_t  height;
    uint32_t  class_type;
    uint64_t  devt;
    class_device_t *class_dev;
    resource_namespace_t *net_ns;
} sysfs_meta_t;

/* Full state for open file handles */
typedef struct {
    sf_type_t type;
    int       loop_idx;
    uint32_t  width;
    uint32_t  height;
    uint64_t  devt;
    char      content[512];
    size_t    content_len;
} sysfs_priv_t;

#define MAX_LOOP_DEVS 8
#define LOOP_MAJOR    7

static const char *const loopback_attrs[] = {
    "ifindex", "mtu", "flags", "address", "operstate", "type", NULL
};

/* ---- helpers ---- */

#define DRM_MAJOR 226

/* DRM exposes the selected GPU, whose identity belongs to the bus enumerator.
 * An MMIO GPU is a platform device; never invent a PCI function for it. */
static int sysfs_gpu_names_for_device(device_t *dev, char *root, size_t root_sz,
                           char *name, size_t name_sz)
{
    uint16_t segment = 0;
    unsigned bus, slot, function;
    if (!dev)
        return -ENODEV;
    if (pci_device_location_segment(dev, &segment, &bus, &slot, &function) == 0) {
        snprintf(root, root_sz, "pci%04x:%02x", segment, bus);
        snprintf(name, name_sz, "%04x:%02x:%02x.%u", segment, bus, slot, function);
        return 1;
    }
    snprintf(root, root_sz, "platform");
    snprintf(name, name_sz, "%s", dev->name);
    return 0;
}

static int sysfs_gpu_names(char *root, size_t root_sz, char *name, size_t name_sz) {
    struct gpu_device_access access;
    int result = gpu_device_default_begin(&access);
    if (result) return result;
    result = sysfs_gpu_names_for_device(access.device, root, root_sz, name, name_sz);
    gpu_device_access_end(&access);
    return result;
}

static int sysfs_gpu_path(char *buf, size_t size, const char *suffix)
{
    char root[32], name[64];
    if (sysfs_gpu_names(root, sizeof(root), name, sizeof(name)) < 0)
        return -ENODEV;
    int n = snprintf(buf, size, "/sys/devices/%s/%s%s", root, name, suffix);
    return n >= 0 && (size_t)n < size ? n : -ENAMETOOLONG;
}

static int sysfs_gpu_names_at(unsigned index, char *root, size_t root_sz,
                              char *name, size_t name_sz)
{
    class_device_t *cdev =
        class_device_get_by_index(DEV_CLASS_DISPLAY, index);
    if (!cdev)
        return -ENODEV;
    int result = sysfs_gpu_names_for_device(cdev->dev, root, root_sz,
                                            name, name_sz);
    class_device_put(cdev);
    return result;
}

static int sysfs_gpu_path_at(unsigned index, char *buf, size_t size,
                             const char *suffix)
{
    char root[32], name[64];
    if (sysfs_gpu_names_at(index, root, sizeof(root), name, sizeof(name)) < 0)
        return -ENODEV;
    int n = snprintf(buf, size, "/sys/devices/%s/%s%s", root, name, suffix);
    return n >= 0 && (size_t)n < size ? n : -ENAMETOOLONG;
}

/* The /sys/devices/<root>/<gpu> path is the default GPU reached without
 * going through a DRM node.  Its "drm" child must still report the DRM
 * minor of that display class instance; otherwise the unset loop_idx (-1)
 * surfaces as card127 / renderD255 in readdir and readlink below it. */
static int sysfs_gpu_index_by_name(const char *root, const char *name)
{
    for (unsigned index = 0;; index++) {
        char candidate_root[32], candidate_name[64];
        if (sysfs_gpu_names_at(index, candidate_root, sizeof(candidate_root),
                               candidate_name, sizeof(candidate_name)) < 0)
            return -1;
        if (!strcmp(candidate_root, root) && !strcmp(candidate_name, name))
            return (int)index;
    }
}

/* DRM card numbering is the display class index: cardN is class instance N,
 * renderD(128+N) is its render node.  No table of singleton names exists, so
 * a second GPU appears without editing sysfs. */
static int sysfs_parse_uint(const char *text, unsigned *value)
{
    if (!text || !*text || !value)
        return -EINVAL;
    unsigned result = 0;
    for (const char *p = text; *p; p++) {
        if (*p < '0' || *p > '9')
            return -EINVAL;
        if (result > (~0U - (unsigned)(*p - '0')) / 10U)
            return -ERANGE;
        result = result * 10U + (unsigned)(*p - '0');
    }
    *value = result;
    return 0;
}

static int sysfs_drm_name_parse(const char *name, unsigned *minor,
                                int *connector)
{
    if (!name || !minor)
        return -EINVAL;
    if (connector)
        *connector = 0;
    if (strncmp(name, "card", 4) == 0) {
        const char *p = name + 4;
        unsigned value;
        if (sysfs_parse_uint(p, &value) < 0)
            return -EINVAL;
        while (*p >= '0' && *p <= '9')
            p++;
        if (*p) {
            if (!connector || strcmp(p, "-Virtual-1") != 0)
                return -EINVAL;
            *connector = 1;
        }
        *minor = value;
        return 0;
    }
    if (strncmp(name, "renderD", 7) == 0) {
        unsigned value;
        if (sysfs_parse_uint(name + 7, &value) < 0 || value < 128U)
            return -EINVAL;
        *minor = value;
        return 0;
    }
    return -EINVAL;
}

static unsigned sysfs_drm_gpu_index(unsigned minor)
{
    return minor < 128U ? minor : minor - 128U;
}

static class_device_t *sysfs_display_nth(unsigned nth)
{
    unsigned ordinal = 0;
    for (;;) {
        class_device_t *cdev = class_device_get_nth(ordinal++);
        if (!cdev)
            return NULL;
        if (cdev->class_type != DEV_CLASS_DISPLAY) {
            class_device_put(cdev);
            continue;
        }
        if (nth-- == 0)
            return cdev;
        class_device_put(cdev);
    }
}

static unsigned sysfs_display_count(void)
{
    unsigned count = 0;
    for (;;) {
        class_device_t *cdev = sysfs_display_nth(count);
        if (!cdev)
            break;
        class_device_put(cdev);
        count++;
    }
    return count;
}

static int sysfs_drm_node_online(unsigned minor)
{
    class_device_t *cdev =
        class_device_get_by_index(DEV_CLASS_DISPLAY,
                                  sysfs_drm_gpu_index(minor));
    if (!cdev)
        return 0;
    class_device_put(cdev);
    return 1;
}

static int sysfs_drm_node_name(unsigned minor, char *name, size_t size)
{
    int n = minor < 128U ? snprintf(name, size, "card%u", minor)
                         : snprintf(name, size, "renderD%u", minor);
    return n >= 0 && (size_t)n < size ? 0 : -ENAMETOOLONG;
}

static int sysfs_devchar_resolve(uint64_t devt, char *name, size_t name_sz,
                                 uint32_t *type_out)
{
    class_device_t *cdev = class_device_get_by_devt(devt);
    if (!cdev)
        return -ENOENT;
    snprintf(name, name_sz, "%s", cdev->name);
    *type_out = cdev->class_type;
    class_device_put(cdev);
    return 0;
}

/* Find the class device whose devt matches devt; returns its subsystem and a
 * DEVNAME (path under /dev) derived from the class.  DRM card0 (226:0) is
 * special-cased because it is a static devfs node, not a class device.
 * The DEVNAME is built into the caller's buffer: a shared static buffer let
 * two CPUs opening uevent files race on the same bytes. */
static int sysfs_devchar_name(uint64_t devt, char *devname, size_t devname_sz,
                              const char **subsystem_out)
{
    unsigned maj = devnum_major(devt);
    unsigned min = devnum_minor(devt);
    const char *subsystem = NULL;
    char name[CLASS_DEVICE_NAME_MAX];

    if (maj == DRM_MAJOR && sysfs_drm_node_online(min)) {
        subsystem = "drm";
        char node[16];
        if (sysfs_drm_node_name(min, node, sizeof(node)) < 0)
            return -ENAMETOOLONG;
        int n = snprintf(devname, devname_sz, "dri/%s", node);
        if (n < 0 || (size_t)n >= devname_sz)
            return -ENAMETOOLONG;
        *subsystem_out = subsystem;
        return 0;
    }

    uint32_t type = 0;
    if (sysfs_devchar_resolve(devt, name, sizeof(name), &type) < 0)
        return -ENOENT;
    subsystem = class_device_subsystem(type);
    if (!subsystem)
        return -ENOENT;
    int n;
    if (type == DEV_CLASS_INPUT)
        n = snprintf(devname, devname_sz, "input/%s", name);
    else if (type == DEV_CLASS_AUDIO)
        n = snprintf(devname, devname_sz, "snd/%s", name);
    else
        n = snprintf(devname, devname_sz, "%s", name);
    if (n < 0 || (size_t)n >= devname_sz)
        return -ENAMETOOLONG;
    *subsystem_out = subsystem;
    return 0;
}

/* Absolute index (after "." and "..") into /sys/dev/char: 0 is the DRM card,
 * then every published class device in (type, index) order. */
static int sysfs_devchar_entry_at(unsigned idx, char *name, size_t name_sz)
{
    unsigned displays = sysfs_display_count();
    if (idx < displays * 2U) {
        class_device_t *cdev = sysfs_display_nth(idx / 2U);
        if (!cdev)
            return -1;
        unsigned minor = (idx & 1U) ? 128U + cdev->index : cdev->index;
        class_device_put(cdev);
        snprintf(name, name_sz, "%u:%u", DRM_MAJOR, minor);
        return 0;
    }
    class_device_t *cdev = class_device_get_nth(idx - displays * 2U);
    if (!cdev)
        return -1;
    snprintf(name, name_sz, "%u:%u", devnum_major(cdev->devt), devnum_minor(cdev->devt));
    class_device_put(cdev);
    return 0;
}

static void sysfs_display_size(uint32_t *width, uint32_t *height) {
    *width = 1024; *height = 768;
    struct gpu_device_access access;
    if (gpu_device_default_begin(&access)) return;
    uint32_t w, h, bpp;
    if (access.ops->get_info && !access.ops->get_info(access.device, &w, &h, &bpp)) {
        *width = w; *height = h;
    }
    gpu_device_access_end(&access);
}

static sysfs_meta_t *sysfs_meta_create(sf_type_t type, int loop_idx)
{
    sysfs_meta_t *m = (sysfs_meta_t *)kmalloc(sizeof(*m));
    if (!m) return NULL;
    memset(m, 0, sizeof(*m));
    m->type = type;
    m->loop_idx = loop_idx;
    if (type == SF_DRM || type == SF_DRM_CARD || type == SF_DRM_CONNECTOR) {
        sysfs_display_size(&m->width, &m->height);
    }
    return m;
}

/* Order matches libdrm's attribute table in drmGetPciDeviceInfo(). */
static const char *const g_pci_attrs[5] = {
    "revision", "vendor", "device", "subsystem_vendor", "subsystem_device"
};

static int sysfs_pci_attr_index(const char *name)
{
    for (int i = 0; i < 5; i++)
        if (strcmp(name, g_pci_attrs[i]) == 0)
            return i;
    return -1;
}

static sysfs_priv_t *sysfs_priv_create(resource_namespace_t *net_ns, sf_type_t type, int loop_idx,
                                       uint32_t width, uint32_t height,
                                       uint64_t devt, class_device_t *publication)
{
    sysfs_priv_t *p = (sysfs_priv_t *)kmalloc(sizeof(*p));
    if (!p) return NULL;
    memset(p, 0, sizeof(*p));
    p->type = type;
    p->loop_idx = loop_idx;
    p->width = width;
    p->height = height;
    p->devt = devt;

    /* Capture one publication for both identity and driver reads. Selection
     * may change during these callbacks; never mix its replacement into this
     * open's immutable content snapshot. Non-GPU attributes take no GPU call. */
    struct gpu_device_access access = {0};
    class_device_t *gpu_publication = NULL;
    if (type >= SF_FB_NAME && type <= SF_FB_MODE) {
        if (gpu_device_access_begin(publication, &access))
            return p;
    } else if (type == SF_DRM_MODALIAS || type == SF_DEV_CHAR_DEVICE_ATTR ||
               type == SF_DEV_CHAR_DEVICE_CONFIG || type == SF_DEV_CHAR_DEVICE_UEVENT) {
        if (devnum_major(devt) == DRM_MAJOR) {
            gpu_publication = class_device_get_by_index(
                DEV_CLASS_DISPLAY, sysfs_drm_gpu_index(devnum_minor(devt)));
        }
        if (gpu_publication) {
            (void)gpu_device_access_begin(gpu_publication, &access);
        } else {
            (void)gpu_device_default_begin(&access);
        }
    }
    device_t *dev = access.device;
    const gpu_dev_ops_t *ops = access.ops;

    /* Generate content on open */
    if (type == SF_NET_LOOPBACK_ATTR) {
        unsigned up = net_ns && net_ns->netns
                          ? a20_netns_loopback_up(net_ns->netns) : 1;
        unsigned mtu = net_ns && net_ns->netns
                           ? a20_netns_loopback_mtu(net_ns->netns) : 65536;
        int n = 0;
        switch (loop_idx) {
        case 0: n = snprintf(p->content, sizeof(p->content), "1\n"); break;
        case 1: n = snprintf(p->content, sizeof(p->content), "%u\n", mtu); break;
        case 2: n = snprintf(p->content, sizeof(p->content), "0x%x\n", 8 | (up ? 1 | 64 : 0)); break;
        case 3: n = snprintf(p->content, sizeof(p->content), "00:00:00:00:00:00\n"); break;
        case 4: n = snprintf(p->content, sizeof(p->content), "%s\n", up ? "unknown" : "down"); break;
        case 5: n = snprintf(p->content, sizeof(p->content), "772\n"); break;
        }
        p->content_len = n > 0 ? (size_t)n : 0;
    } else if (type == SF_BLOCK_LOOP_DEV) {
        int n = snprintf(p->content, sizeof(p->content),
                         "%d:%d\n", LOOP_MAJOR, loop_idx);
        p->content_len = (size_t)(n > 0 ? n : 0);
    } else if (type == SF_BLOCK_LOOP_SIZE) {
        p->content[0] = '0';
        p->content[1] = '\n';
        p->content_len = 2;
    } else if (type == SF_CPU_RANGE) {
        unsigned ncpus = smp_online_cpu_count();
        if (ncpus == 0) ncpus = 1;
        int n = (ncpus <= 1)
            ? snprintf(p->content, sizeof(p->content), "0\n")
            : snprintf(p->content, sizeof(p->content), "0-%u\n", ncpus - 1);
        p->content_len = (size_t)(n > 0 ? n : 0);
    } else if (type == SF_CPU_ONLINE) {
        memcpy(p->content, "1\n", 2);
        p->content_len = 2;
    } else if (type == SF_CPU_TOPO_PKG) {
        /* Synthetic flat topology: A20OS does not yet parse ACPI PPTT/DT
         * cpu-map clusters, so online CPUs report a single package with
         * one hardware thread per core (no SMT siblings). */
        memcpy(p->content, "0\n", 2);
        p->content_len = 2;
    } else if (type == SF_CPU_TOPO_CORE || type == SF_CPU_TOPO_SIBLIST) {
        int n = snprintf(p->content, sizeof(p->content), "%d\n", loop_idx >= 0 ? loop_idx : 0);
        p->content_len = (size_t)(n > 0 ? n : 0);
    } else if (type == SF_CPU_TOPO_SIBMAP) {
        unsigned cpu = loop_idx >= 0 ? (unsigned)loop_idx : 0U;
        uint64_t mask = (cpu < 64U) ? (1ULL << cpu) : 1ULL;
        int n = snprintf(p->content, sizeof(p->content), "%08lx\n", (unsigned long)mask);
        p->content_len = (size_t)(n > 0 ? n : 0);
    } else if (type == SF_CPU_MIDR) {
        uint64_t midr = 0;
        if (arch_sysfs_cpu_midr(loop_idx >= 0 ? (unsigned)loop_idx : 0U, &midr) == 0) {
            int n = snprintf(p->content, sizeof(p->content), "0x%016lx\n", (unsigned long)midr);
            p->content_len = (size_t)(n > 0 ? n : 0);
        }
    } else if (type == SF_DRM_ENABLED) {
        memcpy(p->content, "enabled\n", 8);
        p->content_len = 8;
    } else if (type == SF_DRM_STATUS) {
        memcpy(p->content, "connected\n", 10);
        p->content_len = 10;
    } else if (type == SF_DRM_MODES) {
        int n = snprintf(p->content, sizeof(p->content), "%ux%u\n", width, height);
        p->content_len = (size_t)(n > 0 ? n : 0);
    } else if (type == SF_DRM_MODALIAS) {
        char root[32], name[64];
        int pci = sysfs_gpu_names_for_device(dev, root, sizeof(root), name, sizeof(name));
        int n;
        if (pci > 0) {
            unsigned cls = pci_class_code(dev);
            n = snprintf(p->content, sizeof(p->content),
                         "pci:v%08Xd%08Xsv%08Xsd%08Xbc%02Xsc%02Xi%02X\n",
                         pci_cfg_read16(dev, 0), pci_cfg_read16(dev, 2),
                         pci_cfg_read16(dev, 0x2c), pci_cfg_read16(dev, 0x2e),
                         cls >> 16, (cls >> 8) & 0xff, cls & 0xff);
        } else {
            n = snprintf(p->content, sizeof(p->content), "platform:%s\n",
                         pci == 0 ? name : "unknown");
        }
        p->content_len = n > 0 ? (size_t)n : 0;
    } else if (type == SF_CLASS_DEVICE_DEV) {
        int n = snprintf(p->content, sizeof(p->content), "%lu:%lu\n",
                         (unsigned long)devnum_major(devt),
                         (unsigned long)devnum_minor(devt));
        p->content_len = (size_t)(n > 0 ? n : 0);
    } else if (type == SF_CLASS_DEVICE_UEVENT) {
        char devname[64];
        const char *subsystem = NULL;
        if (sysfs_devchar_name(devt, devname, sizeof(devname), &subsystem) == 0) {
            const char *base = strrchr(devname, '/');
            base = base ? base + 1 : devname;
            int n = snprintf(p->content, sizeof(p->content),
                             "MAJOR=%lu\nMINOR=%lu\nDEVNAME=%s\nSUBSYSTEM=%s\n"
                             "DEVPATH=/class/%s/%s\n",
                             (unsigned long)devnum_major(devt),
                             (unsigned long)devnum_minor(devt),
                             devname, subsystem, subsystem, base);
            p->content_len = (size_t)(n > 0 ? n : 0);
        } else {
            p->content_len = 0;
        }
    } else if (type == SF_DEV_CHAR_UEVENT) {
        char devname[64];
        const char *subsystem = NULL;
        if (sysfs_devchar_name(devt, devname, sizeof(devname), &subsystem) == 0) {
            int n = snprintf(p->content, sizeof(p->content),
                             "MAJOR=%lu\nMINOR=%lu\nDEVNAME=%s\nSUBSYSTEM=%s\n",
                             (unsigned long)devnum_major(devt),
                             (unsigned long)devnum_minor(devt),
                             devname, subsystem);
            p->content_len = (size_t)(n > 0 ? n : 0);
        } else {
            p->content_len = 0;
        }
    } else if (type == SF_DEVICES_VDEV_DEV) {
        int n = snprintf(p->content, sizeof(p->content), "%lu:%lu\n",
                         (unsigned long)devnum_major(devt),
                         (unsigned long)devnum_minor(devt));
        p->content_len = (size_t)(n > 0 ? n : 0);
    } else if (type == SF_DEVICES_VDEV_UEVENT) {
        char devname[64];
        const char *subsystem = NULL;
        if (sysfs_devchar_name(devt, devname, sizeof(devname), &subsystem) == 0) {
            int n = snprintf(p->content, sizeof(p->content),
                             "MAJOR=%lu\nMINOR=%lu\nDEVNAME=%s\nSUBSYSTEM=%s\n"
                             "DEVPATH=/devices/virtual/%s/%s\n",
                             (unsigned long)devnum_major(devt),
                             (unsigned long)devnum_minor(devt),
                             devname, subsystem, subsystem,
                             strrchr(devname, '/') ? strrchr(devname, '/') + 1
                                                   : devname);
            p->content_len = (size_t)(n > 0 ? n : 0);
        } else {
            p->content_len = 0;
        }
    } else if (type == SF_DEV_CHAR_DEVICE_ATTR) {
        if (pci_device_location(dev, NULL, NULL, NULL) < 0) goto out;
        unsigned value = 0;
        switch (loop_idx) {
        case 0: value = pci_cfg_read8(dev, 0x08); break;
        case 1: value = pci_cfg_read16(dev, 0x00); break;
        case 2: value = pci_cfg_read16(dev, 0x02); break;
        case 3: value = pci_cfg_read16(dev, 0x2c); break;
        case 4: value = pci_cfg_read16(dev, 0x2e); break;
        }
        int n = snprintf(p->content, sizeof(p->content), "0x%04x\n", value);
        p->content_len = (size_t)(n > 0 ? n : 0);
    } else if (type == SF_DEV_CHAR_DEVICE_CONFIG) {
        if (pci_device_location(dev, NULL, NULL, NULL) < 0) goto out;
        for (unsigned offset = 0; offset < 64; offset += 4) {
            uint32_t value = pci_cfg_read32(dev, offset);
            for (unsigned byte = 0; byte < 4; byte++)
                p->content[offset + byte] = (char)(value >> (byte * 8));
        }
        p->content_len = 64;
    } else if (type == SF_DEV_CHAR_DEVICE_UEVENT) {
        char root[32], name[64];
        int pci = sysfs_gpu_names_for_device(dev, root, sizeof(root), name, sizeof(name));
        int n;
        if (pci > 0)
            n = snprintf(p->content, sizeof(p->content),
                         "PCI_SLOT_NAME=%s\nPCI_ID=%04X:%04X\n"
                         "PCI_SUBSYS_ID=%04X:%04X\n",
                         name, pci_cfg_read16(dev, 0), pci_cfg_read16(dev, 2),
                         pci_cfg_read16(dev, 0x2c), pci_cfg_read16(dev, 0x2e));
        else
            n = snprintf(p->content, sizeof(p->content),
                         "MODALIAS=platform:%s\n", pci == 0 ? name : "unknown");
        p->content_len = n > 0 ? (size_t)n : 0;
    } else if (type == SF_GPU_NODE_DEV) {
        unsigned dmaj = devnum_major((uint32_t)loop_idx);
        unsigned dmin = devnum_minor((uint32_t)loop_idx);
        int n = snprintf(p->content, sizeof(p->content), "%u:%u\n", dmaj, dmin);
        p->content_len = (size_t)(n > 0 ? n : 0);
    } else if (type == SF_FB_NAME) {
        const char *name = dev->drv->name ? dev->drv->name : dev->name;
        p->content_len = snprintf(p->content, sizeof(p->content), "%s\n", name);
    } else if (type == SF_FB_BPP) {
        uint32_t w, h, bpp = 32;
        if (ops) {
            if (ops->get_info) ops->get_info(dev, &w, &h, &bpp);
        }
        int n = snprintf(p->content, sizeof(p->content), "%u\n", bpp);
        p->content_len = (size_t)(n > 0 ? n : 0);
    } else if (type == SF_FB_STRIDE) {
        uint32_t w, h, bpp;
        uint32_t stride = 0;
        if (ops) {
            if (ops->get_fb && ops->get_info) {
                uintptr_t phys; size_t sz;
                if (ops->get_fb(dev, &phys, &sz) == 0 &&
                    ops->get_info(dev, &w, &h, &bpp) == 0 && h > 0)
                    stride = (uint32_t)(sz / h);
            }
        }
        int n = snprintf(p->content, sizeof(p->content), "%u\n", stride);
        p->content_len = (size_t)(n > 0 ? n : 0);
    } else if (type == SF_FB_VSIZE) {
        uint32_t w, h, bpp;
        w = 1024; h = 768;
        if (ops) {
            if (ops->get_info) ops->get_info(dev, &w, &h, &bpp);
        }
        int n = snprintf(p->content, sizeof(p->content), "%u,%u\n", w, h);
        p->content_len = (size_t)(n > 0 ? n : 0);
    } else if (type == SF_FB_STATE) {
        memcpy(p->content, "0\n", 2);
        p->content_len = 2;
    } else if (type == SF_FB_MODE) {
        uint32_t w, h, bpp;
        if (ops->get_info && !ops->get_info(dev, &w, &h, &bpp))
            p->content_len = snprintf(p->content, sizeof(p->content), "U:%ux%u-0\n", w, h);
    } else {
        p->content_len = 0;
    }

out:
    gpu_device_access_end(&access);
    if (p->content_len >= sizeof(p->content))
        p->content_len = sizeof(p->content) - 1;
    return p;
}

/* ---- vnode operations ---- */

/* Map a subsystem name ("input", "drm", ...) to its device class, or
 * DEV_CLASS_NONE if unknown. */
static uint32_t sysfs_class_type_by_subsystem(const char *name)
{
    for (uint32_t type = 1; type <= DEV_CLASS_RTC; type++) {
        const char *sub = class_device_subsystem(type);
        if (sub && strcmp(sub, name) == 0)
            return type;
    }
    return DEV_CLASS_NONE;
}

static const char *const input_caps_names[] = {
    "ev", "key", "rel", "abs", "msc", "led", "snd", "sw", "ff"
};
static const unsigned input_caps_types[] = {0, 1, 2, 3, 4, 17, 18, 5, 21};

static int sysfs_lookup(vnode_t *dir, const char *name, vnode_t **out)
{
    if (!name || !*name) return -ENOENT;

    sysfs_meta_t *dm = (sysfs_meta_t *)dir->fs_data;
    if (!dm) return -ENOENT;

    sf_type_t child_type = SF_ROOT;
    int child_idx = -1;

    class_device_t *dynamic_cdev = NULL;
    uint32_t dynamic_class = DEV_CLASS_NONE;
    char gpu_root[32], gpu_name[64];
    int gpu_pci = sysfs_gpu_names(gpu_root, sizeof(gpu_root),
                                  gpu_name, sizeof(gpu_name));
    if (dm->type == SF_ROOT && strcmp(name, "block") == 0) {
        child_type = SF_BLOCK;
    } else if (dm->type == SF_ROOT && strcmp(name, "class") == 0) {
        child_type = SF_CLASS;
    } else if (dm->type == SF_ROOT && strcmp(name, "dev") == 0) {
        child_type = SF_DEV;
    } else if (dm->type == SF_ROOT && strcmp(name, "devices") == 0) {
        child_type = SF_DEVICES;
    } else if (dm->type == SF_ROOT && strcmp(name, "fs") == 0) {
        child_type = SF_FS;
    } else if (dm->type == SF_ROOT && strcmp(name, "bus") == 0) {
        child_type = SF_BUS;
    } else if (dm->type == SF_BUS && strcmp(name, "pci") == 0) {
        child_type = SF_BUS_PCI;
    } else if (dm->type == SF_BUS && strcmp(name, "platform") == 0) {
        child_type = SF_BUS_PLATFORM;
    } else if ((dm->type == SF_BUS_PCI || dm->type == SF_BUS_PLATFORM) &&
               strcmp(name, "devices") == 0) {
        child_type = SF_BUS_PCI_DEVICES;
        child_idx = dm->type == SF_BUS_PCI ? 1 : 0;
    } else if (dm->type == SF_BUS_PCI_DEVICES &&
               gpu_pci >= 0 && dm->loop_idx == gpu_pci &&
               strcmp(name, gpu_name) == 0) {
        child_type = SF_BUS_PCI_DEV;
    } else if (dm->type == SF_FS && strcmp(name, "cgroup") == 0) {
        child_type = SF_FS_CGROUP;
    } else if (dm->type == SF_DEVICES && strcmp(name, "virtual") == 0) {
        child_type = SF_DEVICES_VIRTUAL;
    } else if (dm->type == SF_DEVICES && strcmp(name, "system") == 0) {
        child_type = SF_DEVICES_SYSTEM;
    } else if (dm->type == SF_DEVICES_SYSTEM && strcmp(name, "cpu") == 0) {
        child_type = SF_DEVICES_CPU;
    } else if (dm->type == SF_DEVICES_CPU) {
        if (strcmp(name, "online") == 0 || strcmp(name, "present") == 0 ||
            strcmp(name, "possible") == 0) {
            child_type = SF_CPU_RANGE;
        } else if (name[0] == 'c' && name[1] == 'p' && name[2] == 'u' && name[3] != '\0') {
            const char *num = name + 3;
            unsigned idx = 0;
            while (*num) {
                if (*num < '0' || *num > '9') return -ENOENT;
                idx = idx * 10U + (unsigned)(*num - '0');
                num++;
            }
            unsigned ncpus = smp_online_cpu_count();
            if (ncpus == 0) ncpus = 1;
            if (idx >= ncpus) return -ENOENT;
            child_type = SF_CPU_DIR;
            child_idx = (int)idx;
        } else {
            return -ENOENT;
        }
    } else if (dm->type == SF_CPU_DIR) {
        child_idx = dm->loop_idx;
        if (strcmp(name, "online") == 0) child_type = SF_CPU_ONLINE;
        else if (strcmp(name, "topology") == 0) child_type = SF_CPU_TOPOLOGY;
        else if (strcmp(name, "regs") == 0) {
            uint64_t midr = 0;
            if (arch_sysfs_cpu_midr((unsigned)dm->loop_idx, &midr) != 0)
                return -ENOENT;
            child_type = SF_CPU_REGS;
        } else return -ENOENT;
    } else if (dm->type == SF_CPU_TOPOLOGY) {
        child_idx = dm->loop_idx;
        if (strcmp(name, "physical_package_id") == 0) child_type = SF_CPU_TOPO_PKG;
        else if (strcmp(name, "core_id") == 0) child_type = SF_CPU_TOPO_CORE;
        else if (strcmp(name, "thread_siblings_list") == 0) child_type = SF_CPU_TOPO_SIBLIST;
        else if (strcmp(name, "thread_siblings") == 0) child_type = SF_CPU_TOPO_SIBMAP;
        else return -ENOENT;
    } else if (dm->type == SF_CPU_REGS && strcmp(name, "identification") == 0) {
        child_type = SF_CPU_REGS_IDENT;
        child_idx = dm->loop_idx;
    } else if (dm->type == SF_CPU_REGS_IDENT && strcmp(name, "midr_el1") == 0) {
        child_type = SF_CPU_MIDR;
        child_idx = dm->loop_idx;
    } else if (dm->type == SF_DEVICES && gpu_pci >= 0 &&
               strcmp(name, gpu_root) == 0) {
        child_type = SF_GPU_ROOT;
    } else if (dm->type == SF_GPU_ROOT && gpu_pci >= 0 &&
               strcmp(name, gpu_name) == 0) {
        child_type = SF_DEV_CHAR_DEVICE;
        int index = sysfs_gpu_index_by_name(gpu_root, gpu_name);
        if (index >= 0)
            child_idx = (DRM_MAJOR << 8) | index;
    } else if (dm->type == SF_DEVICES_VIRTUAL) {
        uint32_t ct = sysfs_class_type_by_subsystem(name);
        if (ct == DEV_CLASS_NONE)
            return -ENOENT;
        child_type = SF_DEVICES_VSUB;
        dynamic_class = ct;
    } else if (dm->type == SF_NET_LOOPBACK) {
        child_type = SF_NET_LOOPBACK_ATTR;
        for (int i = 0; loopback_attrs[i]; i++)
            if (!strcmp(name, loopback_attrs[i])) child_idx = i;
        if (child_idx < 0) return -ENOENT;
    } else if ((dm->type == SF_CLASS_TYPE || dm->type == SF_DEVICES_VSUB) &&
               dm->class_type == DEV_CLASS_NET && !resource_ns_is_initial(dm->net_ns)) {
        if (strcmp(name, "lo")) return -ENOENT;
        child_type = SF_NET_LOOPBACK;
    } else if (dm->type == SF_DEVICES_VSUB) {
        class_device_t *cdev = class_device_get_by_name(name);
        if (!cdev || cdev->class_type != dm->class_type) {
            class_device_put(cdev);
            return -ENOENT;
        }
        child_type = SF_DEVICES_VDEV;
        dynamic_class = dm->class_type;
        dynamic_cdev = cdev;
    } else if (dm->type == SF_DEVICES_VDEV && strcmp(name, "uevent") == 0) {
        child_type = SF_DEVICES_VDEV_UEVENT;
        dynamic_class = dm->class_type;
        dynamic_cdev = dm->class_dev;
        class_device_get(dynamic_cdev);
    } else if (dm->type == SF_DEVICES_VDEV && strcmp(name, "dev") == 0) {
        child_type = SF_DEVICES_VDEV_DEV;
        dynamic_class = dm->class_type;
        dynamic_cdev = dm->class_dev;
        class_device_get(dynamic_cdev);
    } else if (dm->type == SF_DEV && strcmp(name, "char") == 0) {
        child_type = SF_DEV_CHAR;
    } else if (dm->type == SF_DEV_CHAR) {
        /* /sys/dev/char/<maj>:<min>: accept only existing devices */
        uint32_t devt;
        if (!devnum_parse(name, &devt))
            return -ENOENT;
        char devname[64];
        const char *subsystem = NULL;
        if (sysfs_devchar_name(devt, devname, sizeof(devname), &subsystem) < 0)
            return -ENOENT;
        child_type = SF_DEV_CHAR_ENTRY;
        child_idx = (int)devt;
        dynamic_class = DEV_CLASS_NONE;
    } else if (dm->type == SF_DEV_CHAR_ENTRY && strcmp(name, "uevent") == 0) {
        child_type = SF_DEV_CHAR_UEVENT;
        child_idx = dm->loop_idx;
    } else if (dm->type == SF_DEV_CHAR_ENTRY && strcmp(name, "device") == 0) {
        child_type = SF_DEV_CHAR_DEVICE;
        child_idx = dm->loop_idx;
    } else if (dm->type == SF_DEV_CHAR_DEVICE && strcmp(name, "drm") == 0) {
        child_type = SF_DEV_CHAR_DEVICE_DRM;
        child_idx = dm->loop_idx;
    } else if (dm->type == SF_DEV_CHAR_ENTRY && strcmp(name, "subsystem") == 0) {
        child_type = SF_DEV_CHAR_SUBSYS;
        child_idx = dm->loop_idx;
    } else if (dm->type == SF_DEV_CHAR_DEVICE && strcmp(name, "subsystem") == 0) {
        child_type = SF_DEV_CHAR_DEVICE_SUBSYS;
        child_idx = dm->loop_idx;
    } else if (dm->type == SF_DEV_CHAR_DEVICE && strcmp(name, "modalias") == 0) {
        child_type = SF_DRM_MODALIAS;
    } else if (dm->type == SF_DEV_CHAR_DEVICE && strcmp(name, "config") == 0) {
        if (gpu_pci != 1) return -ENOENT;
        child_type = SF_DEV_CHAR_DEVICE_CONFIG;
        child_idx = dm->loop_idx;
    } else if (dm->type == SF_DEV_CHAR_DEVICE && strcmp(name, "uevent") == 0) {
        child_type = SF_DEV_CHAR_DEVICE_UEVENT;
        child_idx = dm->loop_idx;
    } else if (dm->type == SF_DEV_CHAR_DEVICE) {
        if (gpu_pci != 1) return -ENOENT;
        child_type = SF_DEV_CHAR_DEVICE_ATTR;
        child_idx = sysfs_pci_attr_index(name);
        if (child_idx < 0)
            return -ENOENT;
    } else if (dm->type == SF_DEV_CHAR_DEVICE_DRM) {
        unsigned minor;
        if (sysfs_drm_name_parse(name, &minor, NULL) < 0 ||
            !sysfs_drm_node_online(minor))
            return -ENOENT;
        child_type = SF_DEV_CHAR_DEVICE_DRM_ENTRY;
        child_idx = (DRM_MAJOR << 8) | (int)minor;
    } else if (dm->type == SF_DEV_CHAR_DEVICE_DRM_ENTRY) {
        child_idx = dm->loop_idx;
        if (!strcmp(name, "device")) child_type = SF_DRM_CARD_DEVICE;
        else if (!strcmp(name, "dev")) child_type = SF_GPU_NODE_DEV;
        else if (!strcmp(name, "uevent")) child_type = SF_DEV_CHAR_UEVENT;
        else if (!strcmp(name, "subsystem")) child_type = SF_GPU_NODE_SUBSYS;
        else return -ENOENT;
    } else if (dm->type == SF_CLASS && strcmp(name, "drm") == 0) {
        child_type = SF_DRM;
    } else if (dm->type == SF_CLASS && strcmp(name, "fb") == 0) {
        child_type = SF_FB;
        dynamic_class = DEV_CLASS_DISPLAY;
    } else if (dm->type == SF_FB) {
        dynamic_cdev = class_device_get_by_name(name);
        if (!dynamic_cdev || dynamic_cdev->class_type != DEV_CLASS_DISPLAY ||
            !fb_device_has_scanout(dynamic_cdev)) {
            class_device_put(dynamic_cdev);
            return -ENOENT;
        }
        child_type = SF_FB_DEVICE;
        dynamic_class = DEV_CLASS_DISPLAY;
    } else if (dm->type == SF_FB_DEVICE) {
        if (strcmp(name, "dev") == 0) child_type = SF_CLASS_DEVICE_DEV;
        else if (strcmp(name, "name") == 0) child_type = SF_FB_NAME;
        else if (strcmp(name, "bits_per_pixel") == 0) child_type = SF_FB_BPP;
        else if (strcmp(name, "stride") == 0) child_type = SF_FB_STRIDE;
        else if (strcmp(name, "virtual_size") == 0) child_type = SF_FB_VSIZE;
        else if (strcmp(name, "state") == 0) child_type = SF_FB_STATE;
        else if (strcmp(name, "mode") == 0) child_type = SF_FB_MODE;
        else return -ENOENT;
        if (!fb_device_has_scanout(dm->class_dev))
            return -ENOENT;
        dynamic_class = DEV_CLASS_DISPLAY;
        dynamic_cdev = dm->class_dev;
        class_device_get(dynamic_cdev);
    } else if (dm->type == SF_CLASS) {
        static const struct { const char *name; uint32_t type; } classes[] = {
            { "char", DEV_CLASS_CHAR }, { "block", DEV_CLASS_BLOCK },
            { "net", DEV_CLASS_NET }, { "input", DEV_CLASS_INPUT },
            { "display", DEV_CLASS_DISPLAY }, { "audio", DEV_CLASS_AUDIO },
            { "rtc", DEV_CLASS_RTC },
        };
        for (size_t i = 0; i < ARRAY_SIZE(classes); i++) {
            if (strcmp(name, classes[i].name) == 0) {
                child_type = SF_CLASS_TYPE;
                dynamic_class = classes[i].type;
                break;
            }
        }
        if (dynamic_class == DEV_CLASS_NONE)
            return -ENOENT;
    } else if (dm->type == SF_CLASS_TYPE) {
        dynamic_cdev = class_device_get_by_name(name);
        if (!dynamic_cdev || dynamic_cdev->class_type != dm->class_type) {
            class_device_put(dynamic_cdev);
            return -ENOENT;
        }
        child_type = SF_CLASS_DEVICE;
        dynamic_class = dm->class_type;
    } else if ((dm->type == SF_CLASS_DEVICE || dm->type == SF_DEVICES_VDEV) &&
               dm->class_type == DEV_CLASS_INPUT &&
               (!strcmp(name, "capabilities") || !strcmp(name, "properties") ||
                !strcmp(name, "name"))) {
        child_type = !strcmp(name, "capabilities") ? SF_INPUT_CAPS :
                     !strcmp(name, "name") ? SF_INPUT_NAME : SF_INPUT_BITMAP;
        child_idx = INPUT_EVENT_TYPES; /* properties rather than event bits */
        dynamic_class = dm->class_type;
        dynamic_cdev = dm->class_dev;
        class_device_get(dynamic_cdev);
    } else if (dm->type == SF_INPUT_CAPS) {
        unsigned i;
        for (i = 0; i < ARRAY_SIZE(input_caps_names); i++)
            if (!strcmp(name, input_caps_names[i])) break;
        if (i == ARRAY_SIZE(input_caps_names)) return -ENOENT;
        child_type = SF_INPUT_BITMAP;
        child_idx = input_caps_types[i];
        dynamic_class = dm->class_type;
        dynamic_cdev = dm->class_dev;
        class_device_get(dynamic_cdev);
    } else if (dm->type == SF_CLASS_DEVICE && strcmp(name, "dev") == 0) {
        child_type = SF_CLASS_DEVICE_DEV;
        dynamic_class = dm->class_type;
        dynamic_cdev = dm->class_dev;
        class_device_get(dynamic_cdev);
    } else if (dm->type == SF_CLASS_DEVICE && strcmp(name, "uevent") == 0) {
        child_type = SF_CLASS_DEVICE_UEVENT;
        dynamic_class = dm->class_type;
        dynamic_cdev = dm->class_dev;
        class_device_get(dynamic_cdev);
    } else if ((dm->type == SF_CLASS_DEVICE || dm->type == SF_DEVICES_VDEV) &&
               strcmp(name, "subsystem") == 0) {
        child_type = SF_CLASS_DEVICE_SUBSYS;
        dynamic_class = dm->class_type;
        dynamic_cdev = dm->class_dev;
        class_device_get(dynamic_cdev);
    } else if (dm->type == SF_DRM) {
        unsigned minor;
        int connector = 0;
        if (sysfs_drm_name_parse(name, &minor, &connector) < 0 ||
            !sysfs_drm_node_online(minor))
            return -ENOENT;
        child_type = connector ? SF_DRM_CONNECTOR : SF_DRM_CARD;
        child_idx = (DRM_MAJOR << 8) | (int)minor;
    } else if (dm->type == SF_DRM_CONNECTOR) {
        if (strcmp(name, "enabled") == 0) child_type = SF_DRM_ENABLED;
        else if (strcmp(name, "status") == 0) child_type = SF_DRM_STATUS;
        else if (strcmp(name, "modes") == 0) child_type = SF_DRM_MODES;
        else return -ENOENT;
    } else if (dm->type == SF_BLOCK) {
        if (name[0] == 'l' && name[1] == 'o' && name[2] == 'o' &&
            name[3] == 'p') {
            const char *num = name + 4;
            int idx = 0;
            if (!*num) return -ENOENT;
            while (*num) {
                if (*num < '0' || *num > '9') return -ENOENT;
                idx = idx * 10 + (*num - '0');
                num++;
            }
            if (idx < 0 || idx >= MAX_LOOP_DEVS) return -ENOENT;
            child_type = SF_BLOCK_LOOP;
            child_idx = idx;
        } else {
            return -ENOENT;
        }
    } else if (dm->type == SF_BLOCK_LOOP) {
        if (strcmp(name, "dev") == 0) {
            child_type = SF_BLOCK_LOOP_DEV;
            child_idx = dm->loop_idx;
        } else if (strcmp(name, "size") == 0) {
            child_type = SF_BLOCK_LOOP_SIZE;
            child_idx = dm->loop_idx;
        } else if (strcmp(name, "uevent") == 0) {
            child_type = SF_BLOCK_LOOP_UEVENT;
            child_idx = dm->loop_idx;
        } else {
            return -ENOENT;
        }
    } else {
        return -ENOENT;
    }

    vnode_t *vn = (vnode_t *)kmalloc(sizeof(vnode_t));
    if (!vn) {
        class_device_put(dynamic_cdev);
        return -ENOMEM;
    }
    memset(vn, 0, sizeof(*vn));

    int is_dir = (child_type == SF_INPUT_CAPS || child_type == SF_ROOT || child_type == SF_FS ||
                  child_type == SF_FS_CGROUP || child_type == SF_BLOCK ||
                  child_type == SF_BLOCK_LOOP || child_type == SF_CLASS ||
                  child_type == SF_DRM || child_type == SF_DRM_CARD ||
                  child_type == SF_DRM_CONNECTOR || child_type == SF_DRM_CARD_DEVICE ||
                  child_type == SF_NET_LOOPBACK || child_type == SF_CLASS_TYPE || child_type == SF_CLASS_DEVICE ||
                  child_type == SF_DEVICES || child_type == SF_GPU_ROOT ||
                  child_type == SF_DEVICES_VIRTUAL ||
                  child_type == SF_DEVICES_VSUB || child_type == SF_DEVICES_VDEV ||
                  child_type == SF_DEV || child_type == SF_DEV_CHAR ||
                  child_type == SF_DEV_CHAR_ENTRY ||
                  child_type == SF_DEV_CHAR_DEVICE ||
                  child_type == SF_DEV_CHAR_DEVICE_DRM ||
                  child_type == SF_DEV_CHAR_DEVICE_DRM_ENTRY ||
                  child_type == SF_BUS || child_type == SF_BUS_PCI ||
                  child_type == SF_BUS_PLATFORM ||
                  child_type == SF_BUS_PCI_DEVICES || child_type == SF_BUS_PCI_DEV ||
                  child_type == SF_FB || child_type == SF_FB_DEVICE ||
                  child_type == SF_DEVICES_SYSTEM || child_type == SF_DEVICES_CPU ||
                  child_type == SF_CPU_DIR || child_type == SF_CPU_TOPOLOGY ||
                  child_type == SF_CPU_REGS || child_type == SF_CPU_REGS_IDENT);

    vn->ino = (uint64_t)((child_type << 8) | (((uint32_t)child_idx + 1) & 0xffU));
    if (dynamic_cdev) {
        vn->ino = (1ULL << 48) | ((uint64_t)child_type << 40) |
                  ((uint64_t)dynamic_class << 32) | ((uint64_t)dynamic_cdev->index << 10) |
                  (((uint32_t)child_idx + 1) & 0x3ffU);
    } else if (child_type == SF_DEV_CHAR_ENTRY || child_type == SF_DEV_CHAR_UEVENT) {
        vn->ino = (1ULL << 40) | ((uint64_t)child_type << 32) | (uint32_t)child_idx;
    }
    if (child_type == SF_DRM_CARD || child_type == SF_DRM_CARD_DEVICE ||
        child_type == SF_GPU_NODE_SUBSYS || child_type == SF_BUS_PCI_DEV ||
        child_type == SF_DEV_CHAR_ENTRY) {
        vn->type = VFS_FT_SYMLINK;
        vn->mode = S_IFLNK | 0777;
    } else if (child_type == SF_CLASS_DEVICE_SUBSYS ||
               (child_type == SF_CLASS_DEVICE && dynamic_class == DEV_CLASS_INPUT)) {
        vn->type = VFS_FT_SYMLINK;
        vn->mode = S_IFLNK | 0777;
    } else if (child_type == SF_CLASS_DEVICE_UEVENT) {
        /* uevent files are writable so udevadm trigger can coldplug. */
        vn->type = VFS_FT_REGULAR;
        vn->mode = S_IFREG | 0644;
    } else if (child_type == SF_DEV_CHAR_SUBSYS ||
               child_type == SF_DEV_CHAR_DEVICE_SUBSYS) {
        vn->type = VFS_FT_SYMLINK;
        vn->mode = S_IFLNK | 0777;
    } else {
        vn->type = is_dir ? VFS_FT_DIR : VFS_FT_REGULAR;
        vn->mode = is_dir ? (S_IFDIR | 0555) : (S_IFREG | 0444);
    }
    vnode_ref_init(vn, 1);
    vn->parent = dir;
    vnode_get(dir);
    vn->ops = dir->ops;
    /* Synthetic attributes must bypass the disk page cache. This also keeps
     * generated records independent of their nominal stat size. */
    vn->mnt = dir->mnt;

    sysfs_meta_t *meta = sysfs_meta_create(child_type, child_idx);
    if (meta) {
        meta->net_ns = resource_ns_get(dm->net_ns);
        meta->class_type = dynamic_class;
        meta->class_dev = dynamic_cdev;
        meta->devt = dynamic_cdev ? dynamic_cdev->devt : 0;
        if (child_type == SF_DEV_CHAR_ENTRY || child_type == SF_DEV_CHAR_UEVENT ||
            child_type == SF_DEV_CHAR_DEVICE ||
            child_type == SF_DEV_CHAR_DEVICE_DRM ||
            child_type == SF_DEV_CHAR_DEVICE_DRM_ENTRY ||
            child_type == SF_GPU_NODE_DEV)
            meta->devt = (uint32_t)child_idx;
        if (dm->type == SF_DRM_CONNECTOR) {
            meta->width = dm->width;
            meta->height = dm->height;
        }
        if (child_type == SF_DRM_MODES) {
            char modes[32];
            int n = snprintf(modes, sizeof(modes), "%ux%u\n", meta->width, meta->height);
            vn->size = (size_t)(n > 0 ? n : 0);
        } else if (child_type == SF_DRM_ENABLED) {
            vn->size = sizeof("enabled\n") - 1;
        } else if (child_type == SF_DRM_STATUS) {
            vn->size = sizeof("connected\n") - 1;
        } else if (child_type == SF_DRM_MODALIAS) {
            vn->size = sizeof("of:NgpuTdisplayCvirtio,gpuC\n") - 1;
        } else if (child_type == SF_BLOCK_LOOP_DEV) {
            char tmp[32];
            int n = snprintf(tmp, sizeof(tmp), "%d:%d\n", LOOP_MAJOR, child_idx);
            vn->size = (size_t)(n > 0 ? n : 0);
        } else if (child_type == SF_BLOCK_LOOP_SIZE) {
            vn->size = 2;
        } else if (child_type == SF_CLASS_DEVICE_DEV) {
            vn->size = 16;
        } else if (child_type == SF_CLASS_DEVICE_UEVENT) {
            vn->size = 96;
        } else if (child_type == SF_DEVICES_VDEV_DEV) {
            vn->size = 16;
        } else if (child_type == SF_DEVICES_VDEV_UEVENT) {
            vn->size = 96;
        } else if (child_type == SF_DEV_CHAR_UEVENT) {
            vn->size = 64;
        } else if (child_type == SF_DEV_CHAR_DEVICE_ATTR) {
            vn->size = 16;
        } else if (child_type == SF_DEV_CHAR_DEVICE_CONFIG) {
            vn->size = 64;
        } else if (child_type == SF_DEV_CHAR_DEVICE_UEVENT) {
            vn->size = 96;
        } else if (child_type == SF_DEV_CHAR_DEVICE_DRM_ENTRY) {
            vn->size = 16;
        } else if (child_type == SF_FB_NAME) {
            vn->size = 9;
        } else if (child_type == SF_FB_BPP) {
            vn->size = 4;
        } else if (child_type == SF_FB_STRIDE) {
            vn->size = 8;
        } else if (child_type == SF_FB_VSIZE) {
            vn->size = 16;
        } else if (child_type == SF_FB_STATE) {
            vn->size = 2;
        } else if (child_type == SF_FB_MODE) {
            vn->size = 13;
        } else if (child_type == SF_CPU_RANGE || child_type == SF_CPU_ONLINE ||
                   child_type == SF_CPU_TOPO_PKG || child_type == SF_CPU_TOPO_CORE ||
                   child_type == SF_CPU_TOPO_SIBLIST || child_type == SF_CPU_TOPO_SIBMAP ||
                   child_type == SF_CPU_MIDR) {
            vn->size = 24;
        }
    } else {
        class_device_put(dynamic_cdev);
        vnode_put(dir);
        kfree(vn);
        return -ENOMEM;
    }
    vn->fs_data = meta;

    *out = vn;
    return 0;
}

static int sysfs_stat(vnode_t *vn, kstat_t *st)
{
    memset(st, 0, sizeof(*st));
    st->st_ino = vn->ino;
    st->st_mode = vn->mode;
    st->st_uid = 0;
    st->st_gid = 0;
    st->st_size = vn->size;
    st->st_nlink = 1;
    return 0;
}

static void sysfs_release(vnode_t *vn)
{
    if (vn->fs_data) {
        sysfs_meta_t *meta = vn->fs_data;
        resource_ns_put(meta->net_ns);
        class_device_put(meta->class_dev);
        kfree(meta);
    }
    vnode_put(vn->parent);
    kfree(vn);
}

static vfile_t *sysfs_open_vnode(vnode_t *vn, int flags);

static int sysfs_readlink(vnode_t *vn, char *buf, size_t sz)
{
    if (!vn || !buf || sz == 0)
        return -EINVAL;
    sysfs_meta_t *dm = (sysfs_meta_t *)vn->fs_data;
    if (!dm)
        return -EINVAL;

    if (dm->type == SF_DRM_CARD_DEVICE) {
        unsigned minor = (unsigned)(dm->loop_idx & 0xff);
        return sysfs_gpu_path_at(sysfs_drm_gpu_index(minor), buf, sz, "");
    }
    if (dm->type == SF_BUS_PCI_DEV)
        return sysfs_gpu_path(buf, sz, "");
    if (dm->type == SF_DRM_CARD) {
        char node[16];
        if (sysfs_drm_node_name((unsigned)(dm->loop_idx & 0xff), node,
                                sizeof(node)) < 0)
            return -ENAMETOOLONG;
        char suffix[32];
        int n = snprintf(suffix, sizeof(suffix), "/drm/%s", node);
        if (n < 0 || (size_t)n >= sizeof(suffix))
            return -ENAMETOOLONG;
        return sysfs_gpu_path_at(sysfs_drm_gpu_index(
                                     (unsigned)(dm->loop_idx & 0xff)),
                                 buf, sz, suffix);
    }
    if (dm->type == SF_GPU_NODE_SUBSYS) {
        const char *target = "/sys/class/drm";
        size_t n = strlen(target);
        if (n >= sz) return -ENAMETOOLONG;
        memcpy(buf, target, n + 1);
        return (int)n;
    }

    if (dm->type == SF_DEV_CHAR_SUBSYS || dm->type == SF_DEV_CHAR_DEVICE_SUBSYS) {
        char root[32], name[64];
        int pci = sysfs_gpu_names(root, sizeof(root), name, sizeof(name));
        const char *target = dm->type == SF_DEV_CHAR_SUBSYS ? "/sys/class/drm" :
                             (pci > 0 ? "/sys/bus/pci" : "/sys/bus/platform");
        size_t n = strlen(target);
        if (n + 1 > sz)
            return -ENAMETOOLONG;
        memcpy(buf, target, n + 1);
        return (int)n;
    }

    if (dm->type == SF_CLASS_DEVICE && dm->class_type == DEV_CLASS_INPUT &&
        dm->class_dev) {
        int n = snprintf(buf, sz, "../../devices/virtual/input/%s", dm->class_dev->name);
        return (n > 0 && (size_t)n < sz) ? n : -ENAMETOOLONG;
    }

    if (dm->type == SF_CLASS_DEVICE_SUBSYS) {
        const char *sub = class_device_subsystem(dm->class_type);
        if (!sub)
            return -ENOENT;
        int n = snprintf(buf, sz, "/sys/class/%s", sub);
        return (n > 0 && (size_t)n < sz) ? n : -ENAMETOOLONG;
    }

    if (dm->type == SF_DEV_CHAR_ENTRY) {
        /* /sys/dev/char/<maj>:<min> is a relative symlink to the class
         * device path, matching the Linux layout where both are links to
         * the same real /sys/devices path.  libudev's
         * udev_device_new_from_devnum() resolves this symlink via
         * util_resolve_sys_link(), and the resulting syspath must equal the
         * one an enumerate from /sys/class yields — libinput's
         * evdev_device_have_same_syspath() compares them exactly. */
        char devname[64];
        const char *subsystem = NULL;
        uint64_t devt = dm->devt;
        if (devt == 0)
            devt = (uint32_t)dm->loop_idx;
        if (sysfs_devchar_name(devt, devname, sizeof(devname), &subsystem) < 0)
            return -ENOENT;
        if (devnum_major(devt) == DRM_MAJOR) {
            char node[16];
            if (sysfs_drm_node_name(devnum_minor(devt), node,
                                    sizeof(node)) < 0)
                return -ENAMETOOLONG;
            char suffix[32];
            int n = snprintf(suffix, sizeof(suffix), "/drm/%s", node);
            if (n < 0 || (size_t)n >= sizeof(suffix))
                return -ENAMETOOLONG;
            return sysfs_gpu_path_at(sysfs_drm_gpu_index(
                                         devnum_minor(devt)),
                                     buf, sz, suffix);
        }
        const char *base = strrchr(devname, '/');
        base = base ? base + 1 : devname;
        int n = snprintf(buf, sz, !strcmp(subsystem, "input") ?
                         "../../devices/virtual/%s/%s" : "../../class/%s/%s",
                         subsystem, base);
        return (n > 0 && (size_t)n < sz) ? n : -ENAMETOOLONG;
    }

    return -EINVAL;
}

static vnode_ops_t g_sysfs_vnode_ops = {
    .lookup  = sysfs_lookup,
    .stat    = sysfs_stat,
    .open    = sysfs_open_vnode,
    .release = sysfs_release,
    .readlink = sysfs_readlink,
};

/* ---- file operations ---- */

static int sysfs_fread(vfile_t *vf, char *buf, size_t count)
{
    if (!vf || !vf->priv) return -EBADF;
    sysfs_priv_t *p = (sysfs_priv_t *)vf->priv;

    if (vf->offset >= p->content_len) return 0;
    size_t avail = p->content_len - vf->offset;
    if (count > avail) count = avail;
    memcpy(buf, p->content + vf->offset, count);
    vf->offset += count;
    return (int)count;
}

static long sysfs_flseek(vfile_t *vf, long offset, int whence)
{
    if (!vf || !vf->priv) return -EBADF;
    sysfs_priv_t *p = (sysfs_priv_t *)vf->priv;
    long new_off;
    switch (whence) {
    case 0: new_off = offset; break;
    case 1: new_off = (long)vf->offset + offset; break;
    case 2: new_off = (long)p->content_len + offset; break;
    default: return -EINVAL;
    }
    if (new_off < 0) return -EINVAL;
    vf->offset = (size_t)new_off;
    return new_off;
}

static int sysfs_class_readdir(vfile_t *vf, sysfs_meta_t *dm,
                               void *dirp, size_t count)
{
    size_t pos = vf->offset;
    size_t written = 0;
    char *out = dirp;
    unsigned fb_first = 0;
    size_t fb_skip = pos > 2 ? pos - 2 : 0;
    for (;;) {
        const char *name;
        class_device_t *cdev = NULL;
        if (pos == 0) name = ".";
        else if (pos == 1) name = "..";
        else if (dm->class_type == DEV_CLASS_NET && !resource_ns_is_initial(dm->net_ns)) {
            if (pos != 2) break;
            name = "lo";
        } else if (dm->type == SF_FB) {
            while ((cdev = class_device_get_from_index(DEV_CLASS_DISPLAY, fb_first))) {
                fb_first = cdev->index + 1;
                if (fb_device_has_scanout(cdev)) {
                    if (!fb_skip) break;
                    fb_skip--;
                }
                class_device_put(cdev);
            }
            if (!cdev) break;
            name = cdev->name;
        } else {
            cdev = class_device_get_by_type(dm->class_type,
                                             (unsigned)(pos - 2));
            if (!cdev)
                break;
            name = cdev->name;
        }
        size_t nlen = strlen(name);
        size_t reclen = (offsetof(vfs_dirent64_t, d_name) + nlen + 1 + 7) & ~7UL;
        if (written + reclen > count) {
            class_device_put(cdev);
            break;
        }
        vfs_dirent64_t *de = (vfs_dirent64_t *)(out + written);
        memset(de, 0, reclen);
        de->d_ino = pos + 1;
        de->d_off = (int64_t)(pos + 1);
        de->d_reclen = (uint16_t)reclen;
        de->d_type = dm->type == SF_CLASS_TYPE && dm->class_type == DEV_CLASS_INPUT && pos >= 2 ? 10 : 4;
        memcpy(de->d_name, name, nlen + 1);
        class_device_put(cdev);
        written += reclen;
        pos++;
    }
    vf->offset = pos;
    return (int)written;
}

/* /sys/dev/char/<maj>:<min> directory listing (a vnode holds one devt). */
static int sysfs_devchar_readdir(vfile_t *vf, sysfs_meta_t *dm,
                                 void *dirp, size_t count)
{
    (void)dm;
    size_t pos = vf->offset;
    size_t written = 0;
    char *out = dirp;
    for (;;) {
        const char *name;
        uint8_t dtype;
        if (pos == 0) { name = "."; dtype = 4; }
        else if (pos == 1) { name = ".."; dtype = 4; }
        else if (pos == 2) { name = "device"; dtype = 4; }
        else if (pos == 3) { name = "uevent"; dtype = 8; }
        else break;

        size_t nlen = strlen(name);
        size_t reclen = (offsetof(vfs_dirent64_t, d_name) + nlen + 1 + 7) & ~7UL;
        if (written + reclen > count)
            break;
        vfs_dirent64_t *de = (vfs_dirent64_t *)(out + written);
        memset(de, 0, reclen);
        de->d_ino = pos + 1;
        de->d_off = (int64_t)(pos + 1);
        de->d_reclen = (uint16_t)reclen;
        de->d_type = dtype;
        memcpy(de->d_name, name, nlen + 1);
        written += reclen;
        pos++;
    }
    vf->offset = pos;
    return (int)written;
}

/* /sys/dev/char listing: DRM card0 followed by every published class device. */
static int sysfs_devchar_dir_readdir(vfile_t *vf, void *dirp, size_t count)
{
    size_t pos = vf->offset;
    size_t written = 0;
    char *out = dirp;
    for (;;) {
        const char *name;
        char scratch[32];
        if (pos == 0) name = ".";
        else if (pos == 1) name = "..";
        else {
            if (sysfs_devchar_entry_at((unsigned)(pos - 2), scratch,
                                       sizeof(scratch)) < 0)
                break;
            name = scratch;
        }
        size_t nlen = strlen(name);
        size_t reclen = (offsetof(vfs_dirent64_t, d_name) + nlen + 1 + 7) & ~7UL;
        if (written + reclen > count)
            break;
        vfs_dirent64_t *de = (vfs_dirent64_t *)(out + written);
        memset(de, 0, reclen);
        de->d_ino = pos + 1;
        de->d_off = (int64_t)(pos + 1);
        de->d_reclen = (uint16_t)reclen;
        de->d_type = pos >= 2 ? 10 : 4;
        memcpy(de->d_name, name, nlen + 1);
        written += reclen;
        pos++;
    }
    vf->offset = pos;
    return (int)written;
}

static int sysfs_freaddir(vfile_t *vf, void *dirp, size_t count)
{
    if (!vf || !vf->vnode) return -EBADF;
    sysfs_meta_t *dm = (sysfs_meta_t *)vf->vnode->fs_data;
    if (!dm) return -ENOENT;
    if (dm->type == SF_CLASS_TYPE || dm->type == SF_DEVICES_VSUB || dm->type == SF_FB)
        return sysfs_class_readdir(vf, dm, dirp, count);
    if (dm->type == SF_DEV_CHAR)
        return sysfs_devchar_dir_readdir(vf, dirp, count);
    if (dm->type == SF_DEV_CHAR_ENTRY)
        return sysfs_devchar_readdir(vf, dm, dirp, count);

    /* Build list of entries for this directory */
    struct {
        const char *name;
        uint8_t dtype;
    } entries[64];
    char drm_names[48][20];
    unsigned ndrm_names = 0;
    int nent = 0;
    char gpu_root[32], gpu_name[64];
    int gpu_pci = sysfs_gpu_names(gpu_root, sizeof(gpu_root),
                                  gpu_name, sizeof(gpu_name));

    entries[nent].name = ".";  entries[nent].dtype = 4; nent++;
    entries[nent].name = ".."; entries[nent].dtype = 4; nent++;

    if (dm->type == SF_NET_LOOPBACK) {
        for (int i = 0; loopback_attrs[i]; i++) {
            entries[nent].name = loopback_attrs[i]; entries[nent++].dtype = 8;
        }
    } else if (dm->type == SF_ROOT) {
        entries[nent].name = "block"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "class"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "dev"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "devices"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "fs"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "bus"; entries[nent].dtype = 4; nent++;
    } else if (dm->type == SF_BUS) {
        entries[nent].name = "pci"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "platform"; entries[nent].dtype = 4; nent++;
    } else if (dm->type == SF_BUS_PCI || dm->type == SF_BUS_PLATFORM) {
        entries[nent].name = "devices"; entries[nent].dtype = 4; nent++;
    } else if (dm->type == SF_BUS_PCI_DEVICES) {
        if (gpu_pci >= 0 && gpu_pci == dm->loop_idx) {
            entries[nent].name = gpu_name; entries[nent].dtype = 10; nent++;
        }
    } else if (dm->type == SF_FS) {
        entries[nent].name = "cgroup"; entries[nent].dtype = 4; nent++;
    } else if (dm->type == SF_DEVICES) {
        entries[nent].name = "virtual"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "system"; entries[nent].dtype = 4; nent++;
        if (gpu_pci >= 0) {
            entries[nent].name = gpu_root; entries[nent].dtype = 4; nent++;
        }
    } else if (dm->type == SF_DEVICES_SYSTEM) {
        entries[nent].name = "cpu"; entries[nent].dtype = 4; nent++;
    } else if (dm->type == SF_DEVICES_CPU) {
        entries[nent].name = "online"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "present"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "possible"; entries[nent].dtype = 8; nent++;
        /* Dense 0..ncpus-1 synthetic CPU enumeration bounded by the local
         * dirent staging array (48 entries; CONFIG_NR_CPUS <= 32 on current
         * targets). */
        unsigned ncpus = smp_online_cpu_count();
        if (ncpus == 0) ncpus = 1;
        if (ncpus > 48) ncpus = 48;
        for (unsigned i = 0; i < ncpus && nent < 63 && ndrm_names < 48; i++) {
            snprintf(drm_names[ndrm_names], sizeof(drm_names[0]), "cpu%u", i);
            entries[nent].name = drm_names[ndrm_names++]; entries[nent].dtype = 4; nent++;
        }
    } else if (dm->type == SF_CPU_DIR) {
        entries[nent].name = "online"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "topology"; entries[nent].dtype = 4; nent++;
        uint64_t midr = 0;
        if (arch_sysfs_cpu_midr((unsigned)dm->loop_idx, &midr) == 0) {
            entries[nent].name = "regs"; entries[nent].dtype = 4; nent++;
        }
    } else if (dm->type == SF_CPU_TOPOLOGY) {
        entries[nent].name = "physical_package_id"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "core_id"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "thread_siblings_list"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "thread_siblings"; entries[nent].dtype = 8; nent++;
    } else if (dm->type == SF_CPU_REGS) {
        entries[nent].name = "identification"; entries[nent].dtype = 4; nent++;
    } else if (dm->type == SF_CPU_REGS_IDENT) {
        entries[nent].name = "midr_el1"; entries[nent].dtype = 8; nent++;
    } else if (dm->type == SF_GPU_ROOT) {
        if (gpu_pci >= 0) {
            entries[nent].name = gpu_name; entries[nent].dtype = 4; nent++;
        }
    } else if (dm->type == SF_DEV_CHAR_DEVICE) {
        entries[nent].name = "drm"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "subsystem"; entries[nent].dtype = 10; nent++;
        entries[nent].name = "uevent"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "modalias"; entries[nent].dtype = 8; nent++;
        if (gpu_pci > 0) {
            entries[nent].name = "config"; entries[nent].dtype = 8; nent++;
            for (int i = 0; i < 5; i++) {
                entries[nent].name = g_pci_attrs[i]; entries[nent].dtype = 8; nent++;
            }
        }
    } else if (dm->type == SF_DEV_CHAR_DEVICE_DRM) {
        unsigned minor = (unsigned)(dm->loop_idx & 0xff);
        unsigned index = sysfs_drm_gpu_index(minor);
        snprintf(drm_names[ndrm_names], sizeof(drm_names[0]), "card%u", index);
        entries[nent].name = drm_names[ndrm_names++]; entries[nent].dtype = 4; nent++;
        snprintf(drm_names[ndrm_names], sizeof(drm_names[0]), "renderD%u",
                 128U + index);
        entries[nent].name = drm_names[ndrm_names++]; entries[nent].dtype = 4; nent++;
    } else if (dm->type == SF_DEV_CHAR_DEVICE_DRM_ENTRY) {
        entries[nent].name = "device"; entries[nent].dtype = 10; nent++;
        entries[nent].name = "subsystem"; entries[nent].dtype = 10; nent++;
        entries[nent].name = "dev"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "uevent"; entries[nent].dtype = 8; nent++;
    } else if (dm->type == SF_DEVICES_VIRTUAL) {
        entries[nent].name = "drm"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "char"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "block"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "net"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "input"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "display"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "audio"; entries[nent].dtype = 4; nent++;
    } else if (dm->type == SF_DEVICES_VDEV) {
        entries[nent].name = "uevent"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "dev"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "subsystem"; entries[nent].dtype = 10; nent++;
        if (dm->class_type == DEV_CLASS_INPUT) {
            entries[nent].name = "capabilities"; entries[nent].dtype = 4; nent++;
            entries[nent].name = "properties"; entries[nent].dtype = 8; nent++;
            entries[nent].name = "name"; entries[nent].dtype = 8; nent++;
        }
    } else if (dm->type == SF_DEV) {
        entries[nent].name = "char"; entries[nent].dtype = 4; nent++;
    } else if (dm->type == SF_CLASS) {
        entries[nent].name = "drm"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "fb"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "char"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "block"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "net"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "input"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "display"; entries[nent].dtype = 4; nent++;
        entries[nent].name = "audio"; entries[nent].dtype = 4; nent++;
    } else if (dm->type == SF_FB_DEVICE) {
        entries[nent].name = "dev"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "name"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "bits_per_pixel"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "stride"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "virtual_size"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "state"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "mode"; entries[nent].dtype = 8; nent++;
    } else if (dm->type == SF_CLASS_DEVICE) {
        entries[nent].name = "dev"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "uevent"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "subsystem"; entries[nent].dtype = 10; nent++;
        if (dm->class_type == DEV_CLASS_INPUT) {
            entries[nent].name = "capabilities"; entries[nent].dtype = 4; nent++;
            entries[nent].name = "properties"; entries[nent].dtype = 8; nent++;
            entries[nent].name = "name"; entries[nent].dtype = 8; nent++;
        }
    } else if (dm->type == SF_INPUT_CAPS) {
        for (unsigned i = 0; i < ARRAY_SIZE(input_caps_names); i++) {
            entries[nent].name = input_caps_names[i]; entries[nent].dtype = 8; nent++;
        }
    } else if (dm->type == SF_DRM) {
        unsigned displays = sysfs_display_count();
        if (displays > 20)
            displays = 20; /* drm_names[] holds 48 names */
        for (unsigned i = 0; i < displays && ndrm_names + 3 <= 48; i++) {
            class_device_t *cdev = sysfs_display_nth(i);
            if (!cdev)
                break;
            unsigned index = cdev->index;
            class_device_put(cdev);
            snprintf(drm_names[ndrm_names], sizeof(drm_names[0]),
                     "card%u", index);
            entries[nent].name = drm_names[ndrm_names++]; entries[nent].dtype = 10; nent++;
            snprintf(drm_names[ndrm_names], sizeof(drm_names[0]),
                     "renderD%u", 128U + index);
            entries[nent].name = drm_names[ndrm_names++]; entries[nent].dtype = 10; nent++;
            snprintf(drm_names[ndrm_names], sizeof(drm_names[0]),
                     "card%u-Virtual-1", index);
            entries[nent].name = drm_names[ndrm_names++]; entries[nent].dtype = 4; nent++;
        }
    } else if (dm->type == SF_DRM_CONNECTOR) {
        entries[nent].name = "enabled"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "status"; entries[nent].dtype = 8; nent++;
        entries[nent].name = "modes"; entries[nent].dtype = 8; nent++;
    } else if (dm->type == SF_BLOCK) {
        for (int i = 0; i < MAX_LOOP_DEVS && nent < 15; i++) {
            static const char *loop_names[8] = {
                "loop0", "loop1", "loop2", "loop3",
                "loop4", "loop5", "loop6", "loop7"
            };
            entries[nent].name = loop_names[i];
            entries[nent].dtype = 4;
            nent++;
        }
    } else if (dm->type == SF_BLOCK_LOOP) {
        entries[nent].name = "dev";    entries[nent].dtype = 8; nent++;
        entries[nent].name = "size";   entries[nent].dtype = 8; nent++;
        entries[nent].name = "uevent"; entries[nent].dtype = 8; nent++;
    }

    size_t pos = vf->offset;
    size_t written = 0;
    char *out = (char *)dirp;

    while (pos < (size_t)nent && written < count) {
        const char *name = entries[pos].name;
        size_t nlen = strlen(name);
        size_t reclen = offsetof(vfs_dirent64_t, d_name) + nlen + 1;
        reclen = (reclen + 7) & ~7UL;

        if (written + reclen > count) break;

        vfs_dirent64_t *de = (vfs_dirent64_t *)(out + written);
        memset(de, 0, reclen);
        de->d_ino = pos + 1;
        de->d_off = (int64_t)(pos + 1);
        de->d_reclen = (uint16_t)reclen;
        de->d_type = entries[pos].dtype;
        memcpy(de->d_name, name, nlen + 1);

        written += reclen;
        pos++;
    }

    vf->offset = pos;
    return (int)written;
}

static int sysfs_fclose(vfile_t *vf)
{
    if (vf->priv) kfree(vf->priv);
    vf->priv = NULL;
    return 0;
}

/* Coldplug: writing an action ("add") to a uevent file re-broadcasts the
 * device's uevent so udevd processes it (runs rules) — the standard trigger
 * path that udevadm trigger relies on. */
static int sysfs_fwrite(vfile_t *vf, const char *buf, size_t count)
{
    if (!vf || !vf->priv) return -EBADF;
    sysfs_priv_t *p = (sysfs_priv_t *)vf->priv;
    if (p->type != SF_CLASS_DEVICE_UEVENT && p->type != SF_DEVICES_VDEV_UEVENT)
        return -EINVAL;
    char action[16];
    size_t n = count < sizeof(action) - 1 ? count : sizeof(action) - 1;
    memcpy(action, buf, n);
    action[n] = 0;
    char *nl = strchr(action, '\n');
    if (nl) *nl = 0;
    if (action[0] == 0)
        return -EINVAL;
    char devname[64];
    const char *subsystem = NULL;
    if (sysfs_devchar_name(p->devt, devname, sizeof(devname), &subsystem) < 0)
        return -ENOENT;
    const char *base = strrchr(devname, '/');
    base = base ? base + 1 : devname;
    netlink_uevent_emit(action, subsystem, base, p->devt);
    return (int)count;
}

static vfile_ops_t g_sysfs_fops = {
    .read    = sysfs_fread,
    .write   = sysfs_fwrite,
    .lseek   = sysfs_flseek,
    .readdir = sysfs_freaddir,
    .close   = sysfs_fclose,
};

/* ---- mount & open ---- */

vnode_t *sysfs_mount(void)
{
    vnode_t *root = (vnode_t *)kmalloc(sizeof(vnode_t));
    if (!root) return NULL;
    memset(root, 0, sizeof(*root));
    root->ino = 0;
    root->type = VFS_FT_DIR;
    root->mode = S_IFDIR | 0555;
    vnode_ref_init(root, 1);
    root->ops = &g_sysfs_vnode_ops;

    sysfs_meta_t *meta = sysfs_meta_create(SF_ROOT, -1);
    if (meta) meta->net_ns = resource_ns_task_get(proc_current(), PROCNS_NET);
    root->fs_data = meta;
    return root;
}

/* Linux sysfs bitmaps are native unsigned-long groups, most significant
 * group first. Build groups from wire bits so this also works on big endian. */
static int sysfs_input_content(sysfs_priv_t *p, class_device_t *device)
{
    struct input_device_info *info = kcalloc(1, sizeof(*info));
    if (!info) return -ENOMEM;
    int ret = input_device_get_info(device, info);
    if (!ret && p->type == SF_INPUT_NAME) {
        p->content_len = snprintf(p->content, sizeof(p->content), "%s\n", info->name);
    } else if (!ret) {
        const uint8_t *bits = p->loop_idx == INPUT_EVENT_TYPES ? info->properties :
                              info->bits[p->loop_idx];
        unsigned long words[INPUT_BITMAP_BYTES / sizeof(unsigned long)] = {0};
        for (unsigned b = 0; b < INPUT_BITMAP_BYTES * 8; b++)
            if (bits[b >> 3] & (1U << (b & 7)))
                words[b / (sizeof(unsigned long) * 8)] |=
                    1UL << (b % (sizeof(unsigned long) * 8));
        unsigned n = ARRAY_SIZE(words);
        while (n > 1 && !words[n - 1]) n--;
        size_t len = 0;
        while (n) {
            n--;
            len += snprintf(p->content + len, sizeof(p->content) - len,
                            "%lx%s", words[n], n ? " " : "\n");
        }
        p->content_len = len;
    }
    kfree(info);
    return ret;
}

static vfile_t *sysfs_open_vnode(vnode_t *vn, int flags)
{
    vfile_t *vf = vfile_alloc();
    if (!vf) return NULL;
    vf->vnode = vn;
    vf->flags = flags;
    vnode_get(vn);
    vf->ops = &g_sysfs_fops;
    vfile_ref_init(vf, 1);

    sysfs_meta_t *meta = (sysfs_meta_t *)vn->fs_data;
    sysfs_priv_t *priv = sysfs_priv_create(
        meta ? meta->net_ns : resource_ns_current(PROCNS_NET),
        meta ? meta->type : SF_ROOT,
        meta ? meta->loop_idx : -1,
        meta ? meta->width : 0,
        meta ? meta->height : 0,
        meta ? meta->devt : 0,
        meta ? meta->class_dev : NULL);
    if (!priv || (meta && (meta->type == SF_INPUT_BITMAP || meta->type == SF_INPUT_NAME) &&
                  sysfs_input_content(priv, meta->class_dev) < 0)) {
        kfree(priv);
        vnode_put(vn);
        vfile_free(vf);
        return NULL;
    }
    vf->priv = priv;
    return vf;
}
