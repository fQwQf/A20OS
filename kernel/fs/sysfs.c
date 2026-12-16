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

static void sysfs_set_literal(sysfs_priv_t *p, const char *s)
{
    size_t n = strlen(s);
    if (n >= sizeof(p->content))
        n = sizeof(p->content) - 1;
    memcpy(p->content, s, n);
    p->content_len = n;
}

static void sysfs_fmt_cpu(sysfs_priv_t *p, sf_type_t type, int loop_idx)
{
    int n = 0;
    if (type == SF_CPU_RANGE) {
        unsigned ncpus = smp_online_cpu_count();
        n = (ncpus <= 1)
                ? snprintf(p->content, sizeof(p->content), "0\n")
                : snprintf(p->content, sizeof(p->content), "0-%u\n", ncpus - 1);
    } else if (type == SF_CPU_TOPO_CORE || type == SF_CPU_TOPO_SIBLIST) {
        n = snprintf(p->content, sizeof(p->content), "%d\n", loop_idx >= 0 ? loop_idx : 0);
    } else if (type == SF_CPU_TOPO_SIBMAP) {
        unsigned cpu = loop_idx >= 0 ? (unsigned)loop_idx : 0U;
        uint64_t mask = (cpu < 64U) ? (1ULL << cpu) : 1ULL;
        n = snprintf(p->content, sizeof(p->content), "%08lx\n", (unsigned long)mask);
    } else if (type == SF_CPU_MIDR) {
        uint64_t midr = 0;
        if (arch_sysfs_cpu_midr(loop_idx >= 0 ? (unsigned)loop_idx : 0U, &midr) == 0)
            n = snprintf(p->content, sizeof(p->content), "0x%016lx\n", (unsigned long)midr);
    }
    p->content_len = n > 0 ? (size_t)n : 0;
}

static void sysfs_fmt_uevent(sysfs_priv_t *p, sf_type_t type, uint64_t devt)
{
    char devname[64];
    const char *subsystem = NULL;
    if (sysfs_devchar_name(devt, devname, sizeof(devname), &subsystem) != 0)
        return;
    const char *base = strrchr(devname, '/');
    base = base ? base + 1 : devname;
    const char *prefix = (type == SF_CLASS_DEVICE_UEVENT) ? "/class" :
                         (type == SF_DEVICES_VDEV_UEVENT) ? "/devices/virtual" : NULL;
    int n = prefix
        ? snprintf(p->content, sizeof(p->content),
                   "MAJOR=%lu\nMINOR=%lu\nDEVNAME=%s\nSUBSYSTEM=%s\nDEVPATH=%s/%s/%s\n",
                   (unsigned long)devnum_major(devt), (unsigned long)devnum_minor(devt),
                   devname, subsystem, prefix, subsystem, base)
        : snprintf(p->content, sizeof(p->content),
                   "MAJOR=%lu\nMINOR=%lu\nDEVNAME=%s\nSUBSYSTEM=%s\n",
                   (unsigned long)devnum_major(devt), (unsigned long)devnum_minor(devt),
                   devname, subsystem);
    p->content_len = n > 0 ? (size_t)n : 0;
}

static void sysfs_fmt_gpu_pci(sysfs_priv_t *p, sf_type_t type, int loop_idx,
                              device_t *dev)
{
    if (type == SF_DEV_CHAR_DEVICE_ATTR) {
        static const uint8_t cfg_off[5] = { 0x08, 0x00, 0x02, 0x2c, 0x2e };
        if (pci_device_location(dev, NULL, NULL, NULL) < 0) return;
        unsigned value = 0;
        if (loop_idx == 0) value = pci_cfg_read8(dev, cfg_off[0]);
        else if (loop_idx >= 1 && loop_idx < 5) value = pci_cfg_read16(dev, cfg_off[loop_idx]);
        int n = snprintf(p->content, sizeof(p->content), "0x%04x\n", value);
        p->content_len = n > 0 ? (size_t)n : 0;
        return;
    }
    if (type == SF_DEV_CHAR_DEVICE_CONFIG) {
        if (pci_device_location(dev, NULL, NULL, NULL) < 0) return;
        for (unsigned offset = 0; offset < 64; offset += 4) {
            uint32_t value = pci_cfg_read32(dev, offset);
            for (unsigned b = 0; b < 4; b++)
                p->content[offset + b] = (char)(value >> (b * 8));
        }
        p->content_len = 64;
        return;
    }
    char root[32], name[64];
    int pci = sysfs_gpu_names_for_device(dev, root, sizeof(root), name, sizeof(name));
    int n = 0;
    if (type == SF_DRM_MODALIAS) {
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
    } else if (pci > 0) {
        n = snprintf(p->content, sizeof(p->content),
                     "PCI_SLOT_NAME=%s\nPCI_ID=%04X:%04X\nPCI_SUBSYS_ID=%04X:%04X\n",
                     name, pci_cfg_read16(dev, 0), pci_cfg_read16(dev, 2),
                     pci_cfg_read16(dev, 0x2c), pci_cfg_read16(dev, 0x2e));
    } else {
        n = snprintf(p->content, sizeof(p->content),
                     "MODALIAS=platform:%s\n", pci == 0 ? name : "unknown");
    }
    p->content_len = n > 0 ? (size_t)n : 0;
}

static void sysfs_fmt_fb(sysfs_priv_t *p, sf_type_t type,
                         device_t *dev, const gpu_dev_ops_t *ops)
{
    uint32_t w = 1024, h = 768, bpp = 32;
    int n = 0;
    if (type == SF_FB_STATE) {
        sysfs_set_literal(p, "0\n");
        return;
    }
    if (type == SF_FB_NAME) {
        const char *name = dev->drv->name ? dev->drv->name : dev->name;
        n = snprintf(p->content, sizeof(p->content), "%s\n", name);
    } else if (type == SF_FB_BPP) {
        if (ops && ops->get_info) ops->get_info(dev, &w, &h, &bpp);
        n = snprintf(p->content, sizeof(p->content), "%u\n", bpp);
    } else if (type == SF_FB_STRIDE) {
        uint32_t stride = 0;
        uintptr_t phys; size_t sz;
        if (ops && ops->get_fb && ops->get_info &&
            ops->get_fb(dev, &phys, &sz) == 0 &&
            ops->get_info(dev, &w, &h, &bpp) == 0 && h > 0)
            stride = (uint32_t)(sz / h);
        n = snprintf(p->content, sizeof(p->content), "%u\n", stride);
    } else if (type == SF_FB_VSIZE) {
        if (ops && ops->get_info) ops->get_info(dev, &w, &h, &bpp);
        n = snprintf(p->content, sizeof(p->content), "%u,%u\n", w, h);
    } else if (type == SF_FB_MODE) {
        if (ops->get_info && !ops->get_info(dev, &w, &h, &bpp))
            n = snprintf(p->content, sizeof(p->content), "U:%ux%u-0\n", w, h);
    }
    p->content_len = n > 0 ? (size_t)n : 0;
}

static void sysfs_fmt_loopback(sysfs_priv_t *p, resource_namespace_t *net_ns, int loop_idx)
{
    unsigned up = net_ns && net_ns->netns ? a20_netns_loopback_up(net_ns->netns) : 1;
    unsigned mtu = net_ns && net_ns->netns ? a20_netns_loopback_mtu(net_ns->netns) : 65536;
    int n = 0;
    if (loop_idx == 0) n = snprintf(p->content, sizeof(p->content), "1\n");
    else if (loop_idx == 1) n = snprintf(p->content, sizeof(p->content), "%u\n", mtu);
    else if (loop_idx == 2) n = snprintf(p->content, sizeof(p->content), "0x%x\n", 8 | (up ? 1 | 64 : 0));
    else if (loop_idx == 3) n = snprintf(p->content, sizeof(p->content), "00:00:00:00:00:00\n");
    else if (loop_idx == 4) n = snprintf(p->content, sizeof(p->content), "%s\n", up ? "unknown" : "down");
    else if (loop_idx == 5) n = snprintf(p->content, sizeof(p->content), "772\n");
    p->content_len = n > 0 ? (size_t)n : 0;
}

static int sysfs_fmt_gpu_attr(sysfs_priv_t *p, sf_type_t type, int loop_idx,
                              uint64_t devt, class_device_t *publication)
{
    struct gpu_device_access access = {0};
    if (type >= SF_FB_NAME && type <= SF_FB_MODE) {
        if (!gpu_device_access_begin(publication, &access))
            sysfs_fmt_fb(p, type, access.device, access.ops);
    } else if (type == SF_DRM_MODALIAS || type == SF_DEV_CHAR_DEVICE_ATTR ||
               type == SF_DEV_CHAR_DEVICE_CONFIG || type == SF_DEV_CHAR_DEVICE_UEVENT) {
        class_device_t *gpu_pub = (devnum_major(devt) == DRM_MAJOR)
            ? class_device_get_by_index(DEV_CLASS_DISPLAY, sysfs_drm_gpu_index(devnum_minor(devt)))
            : NULL;
        (void)(gpu_pub ? gpu_device_access_begin(gpu_pub, &access)
                       : gpu_device_default_begin(&access));
        if (gpu_pub)
            class_device_put(gpu_pub);
        sysfs_fmt_gpu_pci(p, type, loop_idx, access.device);
    } else {
        return 0;
    }
    gpu_device_access_end(&access);
    return 1;
}

static sysfs_priv_t *sysfs_priv_create(resource_namespace_t *net_ns, sf_type_t type, int loop_idx,
                                       uint32_t width, uint32_t height,
                                       uint64_t devt, class_device_t *publication)
{
    static const struct { sf_type_t type; const char *text; } literals[] = {
        { SF_BLOCK_LOOP_SIZE, "0\n" },
        { SF_CPU_ONLINE,      "1\n" },
        { SF_CPU_TOPO_PKG,    "0\n" }, /* flat topology: single package, no SMT */
        { SF_DRM_ENABLED,     "enabled\n" },
        { SF_DRM_STATUS,      "connected\n" },
    };
    sysfs_priv_t *p = (sysfs_priv_t *)kmalloc(sizeof(*p));
    if (!p) return NULL;
    memset(p, 0, sizeof(*p));
    p->type = type;
    p->loop_idx = loop_idx;
    p->width = width;
    p->height = height;
    p->devt = devt;

    for (size_t i = 0; i < ARRAY_SIZE(literals); i++) {
        if (literals[i].type == type) {
            sysfs_set_literal(p, literals[i].text);
            return p;
        }
    }

    int n = -1;
    if (sysfs_fmt_gpu_attr(p, type, loop_idx, devt, publication)) {
        /* formatted above */
    } else if (type == SF_NET_LOOPBACK_ATTR) {
        sysfs_fmt_loopback(p, net_ns, loop_idx);
    } else if (type == SF_CPU_RANGE || (type >= SF_CPU_TOPO_CORE && type <= SF_CPU_TOPO_SIBMAP) ||
               type == SF_CPU_MIDR) {
        sysfs_fmt_cpu(p, type, loop_idx);
    } else if (type == SF_CLASS_DEVICE_UEVENT || type == SF_DEV_CHAR_UEVENT ||
               type == SF_DEVICES_VDEV_UEVENT) {
        sysfs_fmt_uevent(p, type, devt);
    } else if (type == SF_BLOCK_LOOP_DEV) {
        n = snprintf(p->content, sizeof(p->content), "%d:%d\n", LOOP_MAJOR, loop_idx);
    } else if (type == SF_DRM_MODES) {
        n = snprintf(p->content, sizeof(p->content), "%ux%u\n", width, height);
    } else if (type == SF_CLASS_DEVICE_DEV || type == SF_DEVICES_VDEV_DEV ||
               type == SF_GPU_NODE_DEV) {
        uint64_t id = (type == SF_GPU_NODE_DEV) ? (uint32_t)loop_idx : devt;
        n = snprintf(p->content, sizeof(p->content), "%lu:%lu\n",
                     (unsigned long)devnum_major(id), (unsigned long)devnum_minor(id));
    }
    if (n > 0)
        p->content_len = (size_t)n;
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

typedef struct {
    const char *name;
    sf_type_t   type;
} sysfs_name_child_t;

typedef struct {
    sf_type_t       type;
    int             idx;
    uint32_t        class_type;
    class_device_t *cdev;
} sysfs_lookup_res_t;

typedef int (*sysfs_lookup_fn_t)(const sysfs_meta_t *dm, const char *name,
                                 sysfs_lookup_res_t *res);

enum {
    SF_KIND_DIR    = 0,
    SF_KIND_REG    = 1,
    SF_KIND_LINK   = 2,
    SF_KIND_REG_RW = 3,
};

enum {
    SF_FLAG_DEVT_FROM_IDX = 1U << 0,
    SF_FLAG_INO_DEVCHAR   = 1U << 1,
    SF_FLAG_INHERIT_IDX   = 1U << 2,
    SF_FLAG_RETAIN_CDEV   = 1U << 3,
    SF_FLAG_NEED_SCANOUT  = 1U << 4,
};

typedef struct {
    uint8_t                    kind;
    uint8_t                    flags;
    uint16_t                   size;
    const sysfs_name_child_t  *children;
    uint8_t                    nchildren;
    sysfs_lookup_fn_t          lookup;
} sysfs_node_desc_t;

static int sysfs_match_child(const sysfs_name_child_t *tbl, size_t count,
                             const char *name, sf_type_t *out)
{
    for (size_t i = 0; i < count; i++) {
        if (strcmp(name, tbl[i].name) == 0) {
            *out = tbl[i].type;
            return 0;
        }
    }
    return -ENOENT;
}

static int sysfs_parse_prefixed_uint(const char *name, const char *prefix,
                                     size_t prefix_len, unsigned limit,
                                     unsigned *out)
{
    unsigned val = 0;
    if (strncmp(name, prefix, prefix_len) != 0 ||
        sysfs_parse_uint(name + prefix_len, &val) < 0 || val >= limit)
        return -ENOENT;
    *out = val;
    return 0;
}

static void sysfs_retain_cdev(const sysfs_meta_t *dm, sysfs_lookup_res_t *res)
{
    res->class_type = dm->class_type;
    res->cdev = dm->class_dev;
    class_device_get(res->cdev);
}

static int sysfs_lookup_cpu(const sysfs_meta_t *dm, const char *name,
                            sysfs_lookup_res_t *res)
{
    if (dm->type == SF_DEVICES_CPU) {
        if (!strcmp(name, "online") || !strcmp(name, "present") ||
            !strcmp(name, "possible")) {
            res->type = SF_CPU_RANGE;
            return 0;
        }
        unsigned ncpus = smp_online_cpu_count();
        unsigned idx = 0;
        if (sysfs_parse_prefixed_uint(name, "cpu", 3, ncpus ? ncpus : 1U, &idx) < 0)
            return -ENOENT;
        res->type = SF_CPU_DIR;
        res->idx = (int)idx;
        return 0;
    }
    res->idx = dm->loop_idx;
    if (!strcmp(name, "online")) { res->type = SF_CPU_ONLINE; return 0; }
    if (!strcmp(name, "topology")) { res->type = SF_CPU_TOPOLOGY; return 0; }
    if (!strcmp(name, "regs")) {
        uint64_t midr = 0;
        if (arch_sysfs_cpu_midr((unsigned)dm->loop_idx, &midr) != 0)
            return -ENOENT;
        res->type = SF_CPU_REGS;
        return 0;
    }
    return -ENOENT;
}

static int sysfs_lookup_dev_char(const sysfs_meta_t *dm, const char *name,
                                 sysfs_lookup_res_t *res)
{
    if (dm->type == SF_DEV_CHAR) {
        uint32_t devt;
        char devname[64];
        const char *subsystem = NULL;
        if (!devnum_parse(name, &devt) ||
            sysfs_devchar_name(devt, devname, sizeof(devname), &subsystem) < 0)
            return -ENOENT;
        res->type = SF_DEV_CHAR_ENTRY;
        res->idx = (int)devt;
        return 0;
    }
    if (dm->type == SF_DEV_CHAR_DEVICE_DRM) {
        unsigned minor;
        if (sysfs_drm_name_parse(name, &minor, NULL) < 0 ||
            !sysfs_drm_node_online(minor))
            return -ENOENT;
        res->type = SF_DEV_CHAR_DEVICE_DRM_ENTRY;
        res->idx = (DRM_MAJOR << 8) | (int)minor;
        return 0;
    }
    /* SF_DEV_CHAR_DEVICE: static children matched first by table; handle
     * modalias (idx=-1) and PCI-only config/attrs here. */
    if (!strcmp(name, "modalias")) { res->type = SF_DRM_MODALIAS; return 0; }
    char gpu_root[32], gpu_name[64];
    if (sysfs_gpu_names(gpu_root, sizeof(gpu_root), gpu_name, sizeof(gpu_name)) != 1)
        return -ENOENT;
    if (!strcmp(name, "config")) {
        res->type = SF_DEV_CHAR_DEVICE_CONFIG;
        res->idx = dm->loop_idx;
        return 0;
    }
    int attr = sysfs_pci_attr_index(name);
    if (attr < 0)
        return -ENOENT;
    res->type = SF_DEV_CHAR_DEVICE_ATTR;
    res->idx = attr;
    return 0;
}

static int sysfs_lookup_class_dir(const sysfs_meta_t *dm, const char *name,
                                  sysfs_lookup_res_t *res)
{
    static const struct { const char *name; uint32_t type; } classes[] = {
        { "char", DEV_CLASS_CHAR }, { "block", DEV_CLASS_BLOCK },
        { "net", DEV_CLASS_NET }, { "input", DEV_CLASS_INPUT },
        { "display", DEV_CLASS_DISPLAY }, { "audio", DEV_CLASS_AUDIO },
        { "rtc", DEV_CLASS_RTC },
    };
    if (dm->type == SF_DEVICES_VIRTUAL) {
        uint32_t ct = sysfs_class_type_by_subsystem(name);
        if (ct == DEV_CLASS_NONE) return -ENOENT;
        res->type = SF_DEVICES_VSUB;
        res->class_type = ct;
        return 0;
    }
    if (!strcmp(name, "drm")) { res->type = SF_DRM; return 0; }
    if (!strcmp(name, "fb")) {
        res->type = SF_FB;
        res->class_type = DEV_CLASS_DISPLAY;
        return 0;
    }
    for (size_t i = 0; i < ARRAY_SIZE(classes); i++) {
        if (!strcmp(name, classes[i].name)) {
            res->type = SF_CLASS_TYPE;
            res->class_type = classes[i].type;
            return 0;
        }
    }
    return -ENOENT;
}

static int sysfs_lookup_fb(const sysfs_meta_t *dm, const char *name,
                           sysfs_lookup_res_t *res)
{
    (void)dm;
    class_device_t *cdev = class_device_get_by_name(name);
    if (!cdev || cdev->class_type != DEV_CLASS_DISPLAY ||
        !fb_device_has_scanout(cdev)) {
        class_device_put(cdev);
        return -ENOENT;
    }
    res->type = SF_FB_DEVICE;
    res->class_type = DEV_CLASS_DISPLAY;
    res->cdev = cdev;
    return 0;
}

static int sysfs_lookup_cdev_dir(const sysfs_meta_t *dm, const char *name,
                                 sysfs_lookup_res_t *res)
{
    if (dm->class_type == DEV_CLASS_NET && !resource_ns_is_initial(dm->net_ns)) {
        if (strcmp(name, "lo") != 0) return -ENOENT;
        res->type = SF_NET_LOOPBACK;
        return 0;
    }
    class_device_t *cdev = class_device_get_by_name(name);
    if (!cdev || cdev->class_type != dm->class_type) {
        class_device_put(cdev);
        return -ENOENT;
    }
    res->type = (dm->type == SF_CLASS_TYPE) ? SF_CLASS_DEVICE : SF_DEVICES_VDEV;
    res->class_type = dm->class_type;
    res->cdev = cdev;
    return 0;
}

static int sysfs_lookup_cdev_attr(const sysfs_meta_t *dm, const char *name,
                                  sysfs_lookup_res_t *res)
{
    if (dm->type == SF_INPUT_CAPS) {
        for (unsigned i = 0; i < ARRAY_SIZE(input_caps_names); i++) {
            if (!strcmp(name, input_caps_names[i])) {
                res->type = SF_INPUT_BITMAP;
                res->idx = (int)input_caps_types[i];
                sysfs_retain_cdev(dm, res);
                return 0;
            }
        }
        return -ENOENT;
    }
    if (dm->type == SF_NET_LOOPBACK) {
        for (int i = 0; loopback_attrs[i]; i++) {
            if (!strcmp(name, loopback_attrs[i])) {
                res->type = SF_NET_LOOPBACK_ATTR;
                res->idx = i;
                return 0;
            }
        }
        return -ENOENT;
    }
    if (dm->class_type != DEV_CLASS_INPUT)
        return -ENOENT;
    if (!strcmp(name, "capabilities")) res->type = SF_INPUT_CAPS;
    else if (!strcmp(name, "name")) res->type = SF_INPUT_NAME;
    else if (!strcmp(name, "properties")) res->type = SF_INPUT_BITMAP;
    else return -ENOENT;
    res->idx = INPUT_EVENT_TYPES;
    sysfs_retain_cdev(dm, res);
    return 0;
}

static int sysfs_lookup_bus_gpu(const sysfs_meta_t *dm, const char *name,
                                sysfs_lookup_res_t *res)
{
    if (dm->type == SF_BUS_PCI || dm->type == SF_BUS_PLATFORM) {
        if (strcmp(name, "devices") != 0) return -ENOENT;
        res->type = SF_BUS_PCI_DEVICES;
        res->idx = (dm->type == SF_BUS_PCI) ? 1 : 0;
        return 0;
    }
    char gpu_root[32], gpu_name[64];
    int gpu_pci = sysfs_gpu_names(gpu_root, sizeof(gpu_root), gpu_name, sizeof(gpu_name));
    if (gpu_pci < 0)
        return -ENOENT;
    if (dm->type == SF_DEVICES) {
        if (strcmp(name, gpu_root) != 0) return -ENOENT;
        res->type = SF_GPU_ROOT;
        return 0;
    }
    if (dm->type == SF_BUS_PCI_DEVICES) {
        if (dm->loop_idx != gpu_pci || strcmp(name, gpu_name) != 0) return -ENOENT;
        res->type = SF_BUS_PCI_DEV;
        return 0;
    }
    if (strcmp(name, gpu_name) != 0) return -ENOENT;
    res->type = SF_DEV_CHAR_DEVICE;
    int index = sysfs_gpu_index_by_name(gpu_root, gpu_name);
    if (index >= 0)
        res->idx = (DRM_MAJOR << 8) | index;
    return 0;
}

static int sysfs_lookup_drm_or_block(const sysfs_meta_t *dm, const char *name,
                                     sysfs_lookup_res_t *res)
{
    if (dm->type == SF_BLOCK) {
        unsigned idx = 0;
        if (sysfs_parse_prefixed_uint(name, "loop", 4, MAX_LOOP_DEVS, &idx) < 0)
            return -ENOENT;
        res->type = SF_BLOCK_LOOP;
        res->idx = (int)idx;
        return 0;
    }
    unsigned minor;
    int connector = 0;
    if (sysfs_drm_name_parse(name, &minor, &connector) < 0 ||
        !sysfs_drm_node_online(minor))
        return -ENOENT;
    res->type = connector ? SF_DRM_CONNECTOR : SF_DRM_CARD;
    res->idx = (DRM_MAJOR << 8) | (int)minor;
    return 0;
}

static const sysfs_name_child_t g_sf_root_ch[] = {
    { "block", SF_BLOCK }, { "class", SF_CLASS }, { "dev", SF_DEV },
    { "devices", SF_DEVICES }, { "fs", SF_FS }, { "bus", SF_BUS },
};
static const sysfs_name_child_t g_sf_bus_ch[] = {
    { "pci", SF_BUS_PCI }, { "platform", SF_BUS_PLATFORM },
};
static const sysfs_name_child_t g_sf_fs_ch[] = { { "cgroup", SF_FS_CGROUP } };
static const sysfs_name_child_t g_sf_dev_ch[] = { { "char", SF_DEV_CHAR } };
static const sysfs_name_child_t g_sf_devices_ch[] = {
    { "virtual", SF_DEVICES_VIRTUAL }, { "system", SF_DEVICES_SYSTEM },
};
static const sysfs_name_child_t g_sf_sys_ch[] = { { "cpu", SF_DEVICES_CPU } };
static const sysfs_name_child_t g_sf_topo_ch[] = {
    { "physical_package_id", SF_CPU_TOPO_PKG }, { "core_id", SF_CPU_TOPO_CORE },
    { "thread_siblings_list", SF_CPU_TOPO_SIBLIST }, { "thread_siblings", SF_CPU_TOPO_SIBMAP },
};
static const sysfs_name_child_t g_sf_regs_ch[] = { { "identification", SF_CPU_REGS_IDENT } };
static const sysfs_name_child_t g_sf_ident_ch[] = { { "midr_el1", SF_CPU_MIDR } };
static const sysfs_name_child_t g_sf_char_ent_ch[] = {
    { "uevent", SF_DEV_CHAR_UEVENT }, { "device", SF_DEV_CHAR_DEVICE },
    { "subsystem", SF_DEV_CHAR_SUBSYS },
};
static const sysfs_name_child_t g_sf_char_dev_ch[] = {
    { "drm", SF_DEV_CHAR_DEVICE_DRM }, { "subsystem", SF_DEV_CHAR_DEVICE_SUBSYS },
    { "uevent", SF_DEV_CHAR_DEVICE_UEVENT },
};
static const sysfs_name_child_t g_sf_drm_ent_ch[] = {
    { "device", SF_DRM_CARD_DEVICE }, { "subsystem", SF_GPU_NODE_SUBSYS },
    { "dev", SF_GPU_NODE_DEV }, { "uevent", SF_DEV_CHAR_UEVENT },
};
static const sysfs_name_child_t g_sf_drm_conn_ch[] = {
    { "enabled", SF_DRM_ENABLED }, { "status", SF_DRM_STATUS }, { "modes", SF_DRM_MODES },
};
static const sysfs_name_child_t g_sf_loop_ch[] = {
    { "dev", SF_BLOCK_LOOP_DEV }, { "size", SF_BLOCK_LOOP_SIZE }, { "uevent", SF_BLOCK_LOOP_UEVENT },
};
static const sysfs_name_child_t g_sf_fb_ch[] = {
    { "dev", SF_CLASS_DEVICE_DEV }, { "name", SF_FB_NAME },
    { "bits_per_pixel", SF_FB_BPP }, { "stride", SF_FB_STRIDE },
    { "virtual_size", SF_FB_VSIZE }, { "state", SF_FB_STATE },
    { "mode", SF_FB_MODE },
};
static const sysfs_name_child_t g_sf_cls_dev_ch[] = {
    { "dev", SF_CLASS_DEVICE_DEV }, { "uevent", SF_CLASS_DEVICE_UEVENT },
    { "subsystem", SF_CLASS_DEVICE_SUBSYS },
};
static const sysfs_name_child_t g_sf_vdev_ch[] = {
    { "uevent", SF_DEVICES_VDEV_UEVENT }, { "dev", SF_DEVICES_VDEV_DEV },
    { "subsystem", SF_CLASS_DEVICE_SUBSYS },
};

#define SF_DIR_CH(arr, flg, fn) { SF_KIND_DIR, (flg), 0, (arr), (uint8_t)ARRAY_SIZE(arr), (fn) }
#define SF_DIR_FN(fn)           { SF_KIND_DIR, 0, 0, NULL, 0, (fn) }
#define SF_REG(sz)              { SF_KIND_REG, 0, (sz), NULL, 0, NULL }
#define SF_LINK                 { SF_KIND_LINK, 0, 0, NULL, 0, NULL }

static const sysfs_node_desc_t g_sysfs_node_desc[] = {
    [SF_ROOT]                      = SF_DIR_CH(g_sf_root_ch, 0, NULL),
    [SF_FS]                        = SF_DIR_CH(g_sf_fs_ch, 0, NULL),
    [SF_BLOCK]                     = SF_DIR_FN(sysfs_lookup_drm_or_block),
    [SF_BLOCK_LOOP]                = SF_DIR_CH(g_sf_loop_ch, SF_FLAG_INHERIT_IDX, NULL),
    [SF_BLOCK_LOOP_DEV]            = SF_REG(0),
    [SF_BLOCK_LOOP_SIZE]           = SF_REG(2),
    [SF_BLOCK_LOOP_UEVENT]         = SF_REG(0),
    [SF_CLASS]                     = SF_DIR_FN(sysfs_lookup_class_dir),
    [SF_DRM]                       = SF_DIR_FN(sysfs_lookup_drm_or_block),
    [SF_DRM_CARD]                  = SF_LINK,
    [SF_DRM_CONNECTOR]             = SF_DIR_CH(g_sf_drm_conn_ch, 0, NULL),
    [SF_DRM_CARD_DEVICE]           = SF_LINK,
    [SF_DRM_MODALIAS]              = SF_REG(sizeof("of:NgpuTdisplayCvirtio,gpuC\n") - 1),
    [SF_DRM_ENABLED]               = SF_REG(sizeof("enabled\n") - 1),
    [SF_DRM_STATUS]                = SF_REG(sizeof("connected\n") - 1),
    [SF_DRM_MODES]                 = SF_REG(0),
    [SF_NET_LOOPBACK]              = SF_DIR_FN(sysfs_lookup_cdev_attr),
    [SF_NET_LOOPBACK_ATTR]         = SF_REG(0),
    [SF_CLASS_TYPE]                = SF_DIR_FN(sysfs_lookup_cdev_dir),
    [SF_CLASS_DEVICE]              = SF_DIR_CH(g_sf_cls_dev_ch, SF_FLAG_RETAIN_CDEV, sysfs_lookup_cdev_attr),
    [SF_INPUT_CAPS]                = SF_DIR_FN(sysfs_lookup_cdev_attr),
    [SF_INPUT_BITMAP]              = SF_REG(0),
    [SF_INPUT_NAME]                = SF_REG(0),
    [SF_CLASS_DEVICE_DEV]          = SF_REG(16),
    [SF_CLASS_DEVICE_UEVENT]       = { SF_KIND_REG_RW, 0, 96, NULL, 0, NULL },
    [SF_CLASS_DEVICE_SUBSYS]       = SF_LINK,
    [SF_DEVICES]                   = SF_DIR_CH(g_sf_devices_ch, 0, sysfs_lookup_bus_gpu),
    [SF_GPU_ROOT]                  = SF_DIR_FN(sysfs_lookup_bus_gpu),
    [SF_GPU_NODE_DEV]              = { SF_KIND_REG, SF_FLAG_DEVT_FROM_IDX, 0, NULL, 0, NULL },
    [SF_GPU_NODE_SUBSYS]           = SF_LINK,
    [SF_BUS_PLATFORM]              = SF_DIR_FN(sysfs_lookup_bus_gpu),
    [SF_DEVICES_VIRTUAL]           = SF_DIR_FN(sysfs_lookup_class_dir),
    [SF_DEVICES_VSUB]              = SF_DIR_FN(sysfs_lookup_cdev_dir),
    [SF_DEVICES_VDEV]              = SF_DIR_CH(g_sf_vdev_ch, SF_FLAG_RETAIN_CDEV, sysfs_lookup_cdev_attr),
    [SF_DEVICES_VDEV_UEVENT]       = SF_REG(96),
    [SF_DEVICES_VDEV_DEV]          = SF_REG(16),
    [SF_DEV]                       = SF_DIR_CH(g_sf_dev_ch, 0, NULL),
    [SF_DEV_CHAR]                  = SF_DIR_FN(sysfs_lookup_dev_char),
    [SF_DEV_CHAR_ENTRY]            = { SF_KIND_LINK, SF_FLAG_DEVT_FROM_IDX | SF_FLAG_INO_DEVCHAR | SF_FLAG_INHERIT_IDX, 0, g_sf_char_ent_ch, (uint8_t)ARRAY_SIZE(g_sf_char_ent_ch), NULL },
    [SF_DEV_CHAR_UEVENT]           = { SF_KIND_REG, SF_FLAG_DEVT_FROM_IDX | SF_FLAG_INO_DEVCHAR, 64, NULL, 0, NULL },
    [SF_DEV_CHAR_DEVICE]           = SF_DIR_CH(g_sf_char_dev_ch, SF_FLAG_DEVT_FROM_IDX | SF_FLAG_INHERIT_IDX, sysfs_lookup_dev_char),
    [SF_DEV_CHAR_DEVICE_DRM]       = { SF_KIND_DIR, SF_FLAG_DEVT_FROM_IDX, 0, NULL, 0, sysfs_lookup_dev_char },
    [SF_DEV_CHAR_SUBSYS]           = SF_LINK,
    [SF_DEV_CHAR_DEVICE_SUBSYS]    = SF_LINK,
    [SF_DEV_CHAR_DEVICE_ATTR]      = SF_REG(16),
    [SF_DEV_CHAR_DEVICE_CONFIG]    = SF_REG(64),
    [SF_DEV_CHAR_DEVICE_UEVENT]    = SF_REG(96),
    [SF_DEV_CHAR_DEVICE_DRM_ENTRY] = { SF_KIND_DIR, SF_FLAG_DEVT_FROM_IDX | SF_FLAG_INHERIT_IDX, 16, g_sf_drm_ent_ch, (uint8_t)ARRAY_SIZE(g_sf_drm_ent_ch), NULL },
    [SF_BUS]                       = SF_DIR_CH(g_sf_bus_ch, 0, NULL),
    [SF_BUS_PCI]                   = SF_DIR_FN(sysfs_lookup_bus_gpu),
    [SF_BUS_PCI_DEVICES]           = SF_DIR_FN(sysfs_lookup_bus_gpu),
    [SF_BUS_PCI_DEV]               = SF_LINK,
    [SF_FB]                        = SF_DIR_FN(sysfs_lookup_fb),
    [SF_FB_DEVICE]                 = SF_DIR_CH(g_sf_fb_ch, SF_FLAG_RETAIN_CDEV | SF_FLAG_NEED_SCANOUT, NULL),
    [SF_FB_NAME]                   = SF_REG(9),
    [SF_FB_BPP]                    = SF_REG(4),
    [SF_FB_STRIDE]                 = SF_REG(8),
    [SF_FB_VSIZE]                  = SF_REG(16),
    [SF_FB_STATE]                  = SF_REG(2),
    [SF_FB_MODE]                   = SF_REG(13),
    [SF_DEVICES_SYSTEM]            = SF_DIR_CH(g_sf_sys_ch, 0, NULL),
    [SF_DEVICES_CPU]               = SF_DIR_FN(sysfs_lookup_cpu),
    [SF_CPU_RANGE]                 = SF_REG(24),
    [SF_CPU_DIR]                   = SF_DIR_FN(sysfs_lookup_cpu),
    [SF_CPU_ONLINE]                = SF_REG(24),
    [SF_CPU_TOPOLOGY]              = SF_DIR_CH(g_sf_topo_ch, SF_FLAG_INHERIT_IDX, NULL),
    [SF_CPU_TOPO_PKG]              = SF_REG(24),
    [SF_CPU_TOPO_CORE]             = SF_REG(24),
    [SF_CPU_TOPO_SIBLIST]          = SF_REG(24),
    [SF_CPU_TOPO_SIBMAP]           = SF_REG(24),
    [SF_CPU_REGS]                  = SF_DIR_CH(g_sf_regs_ch, SF_FLAG_INHERIT_IDX, NULL),
    [SF_CPU_REGS_IDENT]            = SF_DIR_CH(g_sf_ident_ch, SF_FLAG_INHERIT_IDX, NULL),
    [SF_CPU_MIDR]                  = SF_REG(24),
};

static int sysfs_resolve_child(const sysfs_meta_t *dm, const char *name,
                               sysfs_lookup_res_t *res)
{
    if ((size_t)dm->type >= ARRAY_SIZE(g_sysfs_node_desc))
        return -ENOENT;
    const sysfs_node_desc_t *d = &g_sysfs_node_desc[dm->type];
    if (d->children &&
        sysfs_match_child(d->children, d->nchildren, name, &res->type) == 0) {
        if ((d->flags & SF_FLAG_NEED_SCANOUT) && !fb_device_has_scanout(dm->class_dev))
            return -ENOENT;
        if (d->flags & SF_FLAG_INHERIT_IDX)
            res->idx = dm->loop_idx;
        if (d->flags & SF_FLAG_RETAIN_CDEV)
            sysfs_retain_cdev(dm, res);
        return 0;
    }
    return d->lookup ? d->lookup(dm, name, res) : -ENOENT;
}

static int sysfs_lookup(vnode_t *dir, const char *name, vnode_t **out)
{
    if (!name || !*name) return -ENOENT;
    sysfs_meta_t *dm = (sysfs_meta_t *)dir->fs_data;
    if (!dm) return -ENOENT;

    sysfs_lookup_res_t res = { SF_ROOT, -1, DEV_CLASS_NONE, NULL };
    int rc = sysfs_resolve_child(dm, name, &res);
    if (rc < 0)
        return rc;

    vnode_t *vn = (vnode_t *)kmalloc(sizeof(vnode_t));
    if (!vn) {
        class_device_put(res.cdev);
        return -ENOMEM;
    }
    memset(vn, 0, sizeof(*vn));

    const sysfs_node_desc_t desc = g_sysfs_node_desc[res.type];
    if (res.cdev) {
        vn->ino = (1ULL << 48) | ((uint64_t)res.type << 40) |
                  ((uint64_t)res.class_type << 32) | ((uint64_t)res.cdev->index << 10) |
                  (((uint32_t)res.idx + 1) & 0x3ffU);
    } else if (desc.flags & SF_FLAG_INO_DEVCHAR) {
        vn->ino = (1ULL << 40) | ((uint64_t)res.type << 32) | (uint32_t)res.idx;
    } else {
        vn->ino = (uint64_t)((res.type << 8) | (((uint32_t)res.idx + 1) & 0xffU));
    }

    uint8_t kind = desc.kind;
    if (res.type == SF_CLASS_DEVICE && res.class_type == DEV_CLASS_INPUT)
        kind = SF_KIND_LINK;
    if (kind == SF_KIND_LINK) {
        vn->type = VFS_FT_SYMLINK;
        vn->mode = S_IFLNK | 0777;
    } else if (kind == SF_KIND_DIR) {
        vn->type = VFS_FT_DIR;
        vn->mode = S_IFDIR | 0555;
    } else {
        vn->type = VFS_FT_REGULAR;
        /* uevent files are writable so udevadm trigger can coldplug. */
        vn->mode = S_IFREG | (kind == SF_KIND_REG_RW ? 0644 : 0444);
    }
    vnode_ref_init(vn, 1);
    vn->parent = dir;
    vnode_get(dir);
    vn->ops = dir->ops;
    /* Synthetic attributes must bypass the disk page cache. This also keeps
     * generated records independent of their nominal stat size. */
    vn->mnt = dir->mnt;

    sysfs_meta_t *meta = sysfs_meta_create(res.type, res.idx);
    if (!meta) {
        class_device_put(res.cdev);
        vnode_put(dir);
        kfree(vn);
        return -ENOMEM;
    }
    meta->net_ns = resource_ns_get(dm->net_ns);
    meta->class_type = res.class_type;
    meta->class_dev = res.cdev;
    meta->devt = (desc.flags & SF_FLAG_DEVT_FROM_IDX)
                     ? (uint32_t)res.idx
                     : (res.cdev ? res.cdev->devt : 0);
    if (dm->type == SF_DRM_CONNECTOR) {
        meta->width = dm->width;
        meta->height = dm->height;
    }

    vn->size = desc.size;
    if (res.type == SF_DRM_MODES) {
        char modes[32];
        int n = snprintf(modes, sizeof(modes), "%ux%u\n", meta->width, meta->height);
        vn->size = (size_t)(n > 0 ? n : 0);
    } else if (res.type == SF_BLOCK_LOOP_DEV) {
        char tmp[32];
        int n = snprintf(tmp, sizeof(tmp), "%d:%d\n", LOOP_MAJOR, res.idx);
        vn->size = (size_t)(n > 0 ? n : 0);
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

static int sysfs_copy_link(const char *target, char *buf, size_t sz)
{
    size_t n = strlen(target);
    if (n >= sz)
        return -ENAMETOOLONG;
    memcpy(buf, target, n + 1);
    return (int)n;
}

static int sysfs_drm_symlink(unsigned minor, char *buf, size_t sz)
{
    char node[16], suffix[32];
    if (sysfs_drm_node_name(minor, node, sizeof(node)) < 0)
        return -ENAMETOOLONG;
    int n = snprintf(suffix, sizeof(suffix), "/drm/%s", node);
    if (n < 0 || (size_t)n >= sizeof(suffix))
        return -ENAMETOOLONG;
    return sysfs_gpu_path_at(sysfs_drm_gpu_index(minor), buf, sz, suffix);
}

static int sysfs_readlink_devchar(const sysfs_meta_t *dm, char *buf, size_t sz)
{
    char devname[64];
    const char *subsystem = NULL;
    uint64_t devt = dm->devt ? dm->devt : (uint32_t)dm->loop_idx;
    if (sysfs_devchar_name(devt, devname, sizeof(devname), &subsystem) < 0)
        return -ENOENT;
    if (devnum_major(devt) == DRM_MAJOR)
        return sysfs_drm_symlink(devnum_minor(devt), buf, sz);
    const char *base = strrchr(devname, '/');
    base = base ? base + 1 : devname;
    int n = snprintf(buf, sz, !strcmp(subsystem, "input") ?
                     "../../devices/virtual/%s/%s" : "../../class/%s/%s",
                     subsystem, base);
    return (n > 0 && (size_t)n < sz) ? n : -ENAMETOOLONG;
}

static int sysfs_readlink(vnode_t *vn, char *buf, size_t sz)
{
    if (!vn || !buf || sz == 0 || !vn->fs_data)
        return -EINVAL;
    const sysfs_meta_t *dm = (const sysfs_meta_t *)vn->fs_data;
    switch (dm->type) {
    case SF_DRM_CARD_DEVICE:
        return sysfs_gpu_path_at(sysfs_drm_gpu_index((unsigned)(dm->loop_idx & 0xff)), buf, sz, "");
    case SF_BUS_PCI_DEV:
        return sysfs_gpu_path(buf, sz, "");
    case SF_DRM_CARD:
        return sysfs_drm_symlink((unsigned)(dm->loop_idx & 0xff), buf, sz);
    case SF_GPU_NODE_SUBSYS:
    case SF_DEV_CHAR_SUBSYS:
        return sysfs_copy_link("/sys/class/drm", buf, sz);
    case SF_DEV_CHAR_DEVICE_SUBSYS: {
        char root[32], name[64];
        int pci = sysfs_gpu_names(root, sizeof(root), name, sizeof(name));
        return sysfs_copy_link(pci > 0 ? "/sys/bus/pci" : "/sys/bus/platform", buf, sz);
    }
    case SF_CLASS_DEVICE:
        if (dm->class_type != DEV_CLASS_INPUT || !dm->class_dev)
            return -EINVAL;
        {
            int n = snprintf(buf, sz, "../../devices/virtual/input/%s", dm->class_dev->name);
            return (n > 0 && (size_t)n < sz) ? n : -ENAMETOOLONG;
        }
    case SF_CLASS_DEVICE_SUBSYS: {
        const char *sub = class_device_subsystem(dm->class_type);
        if (!sub) return -ENOENT;
        int n = snprintf(buf, sz, "/sys/class/%s", sub);
        return (n > 0 && (size_t)n < sz) ? n : -ENAMETOOLONG;
    }
    case SF_DEV_CHAR_ENTRY:
        return sysfs_readlink_devchar(dm, buf, sz);
    default:
        return -EINVAL;
    }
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

static int sysfs_emit_dirent(char *out, size_t count, size_t *written,
                             size_t pos, const char *name, uint8_t dtype)
{
    size_t nlen = strlen(name);
    size_t reclen = (offsetof(vfs_dirent64_t, d_name) + nlen + 1 + 7) & ~7UL;
    if (*written + reclen > count)
        return 0;
    vfs_dirent64_t *de = (vfs_dirent64_t *)(out + *written);
    memset(de, 0, reclen);
    de->d_ino = pos + 1;
    de->d_off = (int64_t)(pos + 1);
    de->d_reclen = (uint16_t)reclen;
    de->d_type = dtype;
    memcpy(de->d_name, name, nlen + 1);
    *written += reclen;
    return 1;
}

static int sysfs_class_readdir(vfile_t *vf, sysfs_meta_t *dm,
                               void *dirp, size_t count)
{
    size_t pos = vf->offset, written = 0;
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
            cdev = class_device_get_by_type(dm->class_type, (unsigned)(pos - 2));
            if (!cdev) break;
            name = cdev->name;
        }
        uint8_t dtype = (dm->type == SF_CLASS_TYPE && dm->class_type == DEV_CLASS_INPUT && pos >= 2) ? 10 : 4;
        int ok = sysfs_emit_dirent((char *)dirp, count, &written, pos, name, dtype);
        class_device_put(cdev);
        if (!ok) break;
        pos++;
    }
    vf->offset = pos;
    return (int)written;
}

/* /sys/dev/char listing: DRM card0 followed by every published class device. */
static int sysfs_devchar_dir_readdir(vfile_t *vf, void *dirp, size_t count)
{
    size_t pos = vf->offset, written = 0;
    for (;;) {
        char scratch[32];
        const char *name = (pos == 0) ? "." : (pos == 1) ? ".." : scratch;
        if (pos >= 2 &&
            sysfs_devchar_entry_at((unsigned)(pos - 2), scratch, sizeof(scratch)) < 0)
            break;
        if (!sysfs_emit_dirent((char *)dirp, count, &written, pos, name, pos >= 2 ? 10 : 4))
            break;
        pos++;
    }
    vf->offset = pos;
    return (int)written;
}

typedef struct {
    const char *name;
    uint8_t     dtype;
} sysfs_dir_ent_t;

static inline uint8_t sysfs_kind_dtype(uint8_t kind)
{
    if (kind == SF_KIND_DIR) return 4;
    return (kind == SF_KIND_LINK) ? 10 : 8;
}

static void sysfs_dir_push_list(sysfs_dir_ent_t *entries, int *nent,
                                const char *const *names, size_t count,
                                uint8_t dtype)
{
    for (size_t i = 0; i < count && *nent < 64; i++) {
        entries[*nent].name = names[i];
        entries[*nent].dtype = dtype;
        (*nent)++;
    }
}

static void sysfs_dir_push_gpu_cpu(const sysfs_meta_t *dm,
                                   sysfs_dir_ent_t *entries, int *nent,
                                   char drm_names[48][20], unsigned *ndrm,
                                   char gpu_root[32], char gpu_name[64])
{
    if (dm->type == SF_DEVICES_CPU) {
        static const char *const cpu_ranges[] = { "online", "present", "possible" };
        sysfs_dir_push_list(entries, nent, cpu_ranges, ARRAY_SIZE(cpu_ranges), 8);
        unsigned ncpus = smp_online_cpu_count();
        if (ncpus == 0) ncpus = 1;
        if (ncpus > 48) ncpus = 48;
        for (unsigned i = 0; i < ncpus && *nent < 63 && *ndrm < 48; i++) {
            snprintf(drm_names[*ndrm], sizeof(drm_names[0]), "cpu%u", i);
            entries[(*nent)++] = (sysfs_dir_ent_t){ drm_names[(*ndrm)++], 4 };
        }
    } else if (dm->type == SF_CPU_DIR) {
        entries[(*nent)++] = (sysfs_dir_ent_t){ "online", 8 };
        entries[(*nent)++] = (sysfs_dir_ent_t){ "topology", 4 };
        uint64_t midr = 0;
        if (arch_sysfs_cpu_midr((unsigned)dm->loop_idx, &midr) == 0)
            entries[(*nent)++] = (sysfs_dir_ent_t){ "regs", 4 };
    } else if (dm->type == SF_DEV_CHAR_DEVICE_DRM) {
        unsigned index = sysfs_drm_gpu_index((unsigned)(dm->loop_idx & 0xff));
        snprintf(drm_names[*ndrm], sizeof(drm_names[0]), "card%u", index);
        entries[(*nent)++] = (sysfs_dir_ent_t){ drm_names[(*ndrm)++], 4 };
        snprintf(drm_names[*ndrm], sizeof(drm_names[0]), "renderD%u", 128U + index);
        entries[(*nent)++] = (sysfs_dir_ent_t){ drm_names[(*ndrm)++], 4 };
    } else if (dm->type == SF_DRM) {
        unsigned displays = sysfs_display_count();
        if (displays > 20) displays = 20;
        for (unsigned i = 0; i < displays && *ndrm + 3 <= 48; i++) {
            class_device_t *cdev = sysfs_display_nth(i);
            if (!cdev) break;
            unsigned index = cdev->index;
            class_device_put(cdev);
            snprintf(drm_names[*ndrm], sizeof(drm_names[0]), "card%u", index);
            entries[(*nent)++] = (sysfs_dir_ent_t){ drm_names[(*ndrm)++], 10 };
            snprintf(drm_names[*ndrm], sizeof(drm_names[0]), "renderD%u", 128U + index);
            entries[(*nent)++] = (sysfs_dir_ent_t){ drm_names[(*ndrm)++], 10 };
            snprintf(drm_names[*ndrm], sizeof(drm_names[0]), "card%u-Virtual-1", index);
            entries[(*nent)++] = (sysfs_dir_ent_t){ drm_names[(*ndrm)++], 4 };
        }
    } else if (dm->type == SF_DEV_CHAR_DEVICE) {
        entries[(*nent)++] = (sysfs_dir_ent_t){ "modalias", 8 };
        if (sysfs_gpu_names(gpu_root, 32, gpu_name, 64) > 0) {
            entries[(*nent)++] = (sysfs_dir_ent_t){ "config", 8 };
            sysfs_dir_push_list(entries, nent, g_pci_attrs, 5, 8);
        }
    } else if (dm->type == SF_DEVICES || dm->type == SF_GPU_ROOT ||
               dm->type == SF_BUS_PCI_DEVICES) {
        int gpu_pci = sysfs_gpu_names(gpu_root, 32, gpu_name, 64);
        if (gpu_pci < 0) return;
        if (dm->type == SF_DEVICES)
            entries[(*nent)++] = (sysfs_dir_ent_t){ gpu_root, 4 };
        else if (dm->type == SF_GPU_ROOT)
            entries[(*nent)++] = (sysfs_dir_ent_t){ gpu_name, 4 };
        else if (gpu_pci == dm->loop_idx)
            entries[(*nent)++] = (sysfs_dir_ent_t){ gpu_name, 10 };
    }
}

static void sysfs_dir_push_dynamic(const sysfs_meta_t *dm,
                                   sysfs_dir_ent_t *entries, int *nent,
                                   char drm_names[48][20], unsigned *ndrm,
                                   char gpu_root[32], char gpu_name[64])
{
    static const char *const vsub_names[] = {
        "drm", "char", "block", "net", "input", "display", "audio",
    };
    static const char *const class_names[] = {
        "drm", "fb", "char", "block", "net", "input", "display", "audio",
    };
    static const char *const loop_names[8] = {
        "loop0", "loop1", "loop2", "loop3", "loop4", "loop5", "loop6", "loop7",
    };
    static const char *const bus_dev_names[] = { "devices" };
    static const struct {
        sf_type_t type; const char *const *names; uint8_t count; uint8_t dtype;
    } static_lists[] = {
        { SF_DEVICES_VIRTUAL, vsub_names, ARRAY_SIZE(vsub_names), 4 },
        { SF_CLASS, class_names, ARRAY_SIZE(class_names), 4 },
        { SF_INPUT_CAPS, input_caps_names, ARRAY_SIZE(input_caps_names), 8 },
        { SF_BLOCK, loop_names, MAX_LOOP_DEVS < 8 ? MAX_LOOP_DEVS : 8, 4 },
        { SF_BUS_PCI, bus_dev_names, 1, 4 },
        { SF_BUS_PLATFORM, bus_dev_names, 1, 4 },
    };
    for (size_t i = 0; i < ARRAY_SIZE(static_lists); i++) {
        if (static_lists[i].type == dm->type) {
            sysfs_dir_push_list(entries, nent, static_lists[i].names,
                                static_lists[i].count, static_lists[i].dtype);
            return;
        }
    }
    if (dm->type == SF_NET_LOOPBACK) {
        for (int i = 0; loopback_attrs[i] && *nent < 64; i++)
            entries[(*nent)++] = (sysfs_dir_ent_t){ loopback_attrs[i], 8 };
    } else if ((dm->type == SF_DEVICES_VDEV || dm->type == SF_CLASS_DEVICE) &&
               dm->class_type == DEV_CLASS_INPUT) {
        entries[(*nent)++] = (sysfs_dir_ent_t){ "capabilities", 4 };
        entries[(*nent)++] = (sysfs_dir_ent_t){ "properties", 8 };
        entries[(*nent)++] = (sysfs_dir_ent_t){ "name", 8 };
    } else {
        sysfs_dir_push_gpu_cpu(dm, entries, nent, drm_names, ndrm, gpu_root, gpu_name);
    }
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

    sysfs_dir_ent_t entries[64];
    char drm_names[48][20], gpu_root[32], gpu_name[64];
    unsigned ndrm_names = 0;
    int nent = 0;

    entries[nent++] = (sysfs_dir_ent_t){ ".", 4 };
    entries[nent++] = (sysfs_dir_ent_t){ "..", 4 };

    if (dm->type == SF_DEV_CHAR_ENTRY) {
        entries[nent++] = (sysfs_dir_ent_t){ "device", 4 };
        entries[nent++] = (sysfs_dir_ent_t){ "uevent", 8 };
    } else {
        if ((size_t)dm->type < ARRAY_SIZE(g_sysfs_node_desc)) {
            const sysfs_node_desc_t *d = &g_sysfs_node_desc[dm->type];
            for (uint8_t i = 0; i < d->nchildren && nent < 64; i++) {
                sf_type_t ct = d->children[i].type;
                entries[nent++] = (sysfs_dir_ent_t){
                    d->children[i].name,
                    sysfs_kind_dtype(g_sysfs_node_desc[ct].kind),
                };
            }
        }
        sysfs_dir_push_dynamic(dm, entries, &nent, drm_names, &ndrm_names, gpu_root, gpu_name);
    }

    size_t pos = vf->offset, written = 0;
    while (pos < (size_t)nent && written < count) {
        if (!sysfs_emit_dirent((char *)dirp, count, &written, pos,
                               entries[pos].name, entries[pos].dtype))
            break;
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
