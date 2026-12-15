#ifndef _DRIVERS_DRIVER_DESCRIPTOR_H
#define _DRIVERS_DRIVER_DESCRIPTOR_H

#include "core/types.h"

/*
 * A20OS unified driver package metadata.
 *
 * Every optional driver is a single `.a20drv` file whose ELF `.a20drv`
 * section carries this descriptor.  It is the ONLY metadata source for
 * driver discovery and placement: name, device type, deployment placement
 * (kernel-module vs user-service), driver ABI, resource requirements and
 * the set of device identities the driver may own.
 *
 * The descriptor is written by A20_DRIVER_DESCRIPTOR() in the driver
 * source, read by the loader/manager (kernel) and by drvctl (user) for
 * validation and listing.  There is deliberately no sidecar manifest.
 */

#define A20_DRIVER_DESCRIPTOR_MAGIC   0x41323044U /* "A20D" */
#define A20_DRIVER_DESCRIPTOR_VERSION 2U

/* Bump whenever a driver's binary interface changes shape: a vtable a module
 * hands the kernel (net_dev_ops_t and friends), a struct a module reads from
 * the kernel, or a symbol it resolves against.  Checked on every load by
 * a20_driver_descriptor_sane(), so a stale module is refused rather than
 * called through a layout that no longer matches.
 *
 * 2: net_dev_ops_t grew send_sg() and caps() (scatter-gather transmit and a
 * negotiated-capability query).  Both are appended, so a module built against
 * ABI 1 still has a shorter vtable -- which the kernel would read past the end
 * of -- and must be refused rather than called.
 * 3: gpu_dev_ops_t gains bidirectional 3D transfer and resource scanout;
 * the old readback callback and following submit slot change layout.
 * vfile_ops_t also gains a generic mmap callback for shared device buffers.
 * 4: block_dev_ops_t appends the optional synchronous write_batch callback,
 * and block_dev_t appends its matching callback. Old modules have shorter
 * block vtables and are rejected before the kernel can read beyond them. */
/* 5: firmware nodes and explicit probe state in device_t; MMIO resources
 * uniformly contain CPU physical addresses rather than mapped pointers. */
/* 8: USB host-controller operations and hub topology metadata changed. */
/* 9: driver_t adds quiesce, called before draining active class calls. */
/* 10: usb_hcd_ops_t appends fallible endpoint release. Rebuild all modules. */
/* 11: gpu_dev_ops_t appends owning RAM scanout capture. */
/* 12: gpu_dev_ops_t appends explicit native capability discovery. Old GPU
 * tables are shorter; all module/service descriptors must be rebuilt. */
/* 13: usb_urb_t appends synchronous bulk actual_length. Old URBs are shorter.
 * 14: virtio_transport_t gains byte-granular read8/write8 config hooks.
 * 15: virtio_transport_t appends shm[] regions and gpu_dev_ops_t appends
 *     VirtIO-GPU 3D/Venus capset, blob, and ring-submit callbacks. */
#define A20_DRIVER_ABI 15U
/* Design boundary: A20_DRIVER_ABI is a build-time contract with this kernel,
 * not a stable binary interface.  Any shape change bumps it and requires every
 * internal-ABI package to be rebuilt.  The loader rejects a mismatch before
 * relocation or vtable use, so an old package is never called through the
 * wrong layout.  Stable external packages use the independently versioned
 * SDK ABIs below, whose opaque handles do not expose driver_t layouts. */
#define A20_DRIVER_ABI_SDK_V1 0x00010001U
#define A20_DRIVER_ABI_SDK_V2 0x00020001U

enum a20_driver_placement {
    A20_DRIVER_PLACEMENT_KERNEL_MODULE = 1,
    A20_DRIVER_PLACEMENT_USER_SERVICE = 2,
};

enum a20_driver_type {
    A20_DRIVER_TYPE_RTC = 1,
    A20_DRIVER_TYPE_BLOCK,
    A20_DRIVER_TYPE_INPUT,
    A20_DRIVER_TYPE_AUDIO,
    A20_DRIVER_TYPE_SECURITY,
    A20_DRIVER_TYPE_NET,
    A20_DRIVER_TYPE_DISPLAY,
    A20_DRIVER_TYPE_USB,
    /* Character-class drivers whose data plane is a byte stream (virtio-console
     * port 0).  Appended, so the numeric values of the types above are frozen
     * and a module built against an older header still names the same type. */
    A20_DRIVER_TYPE_CHAR,
};

/* Device identity buses (kept in sync with drvmod drv_device_id.bus). */
enum a20_driver_bus {
    A20_DRIVER_BUS_FIXED = 0,
    A20_DRIVER_BUS_PCI = 1,
    A20_DRIVER_BUS_USB = 2,
    A20_DRIVER_BUS_MMIO = 3,
    /* vendor = VIRTIO_ID_* from <drivers/virtio_ids.h>, device = zero-based
     * instance among matching user-owned virtio-mmio windows.  The identity
     * is the transport's device ID, never a board physical address. */
    A20_DRIVER_BUS_VIRTIO = 4,
    /* ACPI _HID/_CID modalias; the string lives in the optional .a20drvid
     * section, because an ACPI hardware ID does not fit in a 32-bit cell. */
    A20_DRIVER_BUS_ACPI = 5,
    /* Device-tree "compatible" modalias, also carried in .a20drvid. */
    A20_DRIVER_BUS_DT = 6,
};

/* Optional string identity table emitted by A20_DRIVER_ID_TABLE().  The
 * 112-byte descriptor stays unchanged (and version 2), so existing packages
 * remain valid; a loader that does not understand .a20drvid simply ignores
 * packages whose only identity is a modalias. */
#define A20_DRIVER_ID_MAGIC       0x41323049U /* "A20I" */
#define A20_DRIVER_ID_TABLE_VERSION 1U
#define A20_DRIVER_MAX_IDS        8
#define A20_DRIVER_ID_MAX         32

typedef struct a20_driver_id {
    uint32_t bus;                 /* A20_DRIVER_BUS_ACPI or BUS_DT */
    char id[A20_DRIVER_ID_MAX];   /* NUL-terminated HID/CID/compatible */
} a20_driver_id_t;

typedef struct a20_driver_id_table {
    uint32_t magic;
    uint32_t version;
    uint32_t count;
    uint32_t reserved;
    a20_driver_id_t ids[A20_DRIVER_MAX_IDS];
} a20_driver_id_table_t;

static inline int a20_driver_id_table_sane(const a20_driver_id_table_t *t)
{
    if (!t || t->magic != A20_DRIVER_ID_MAGIC ||
        t->version != A20_DRIVER_ID_TABLE_VERSION ||
        t->count > A20_DRIVER_MAX_IDS)
        return 0;
    for (uint32_t i = 0; i < t->count; i++)
        if ((t->ids[i].bus != A20_DRIVER_BUS_ACPI &&
             t->ids[i].bus != A20_DRIVER_BUS_DT) ||
            !t->ids[i].id[0] ||
            t->ids[i].id[A20_DRIVER_ID_MAX - 1] != '\0')
            return 0;
    return 1;
}

/* Resource requirement flags (resource_mask). */
#define A20_DRIVER_RES_MMIO    0x1U
#define A20_DRIVER_RES_IRQ     0x2U
#define A20_DRIVER_RES_IOPORT  0x4U
#define A20_DRIVER_RES_DMA     0x8U

/* Lifecycle ownership flags (flags). */
#define A20_DRIVER_FLAG_SUPERVISED 0x1U /* user-service lifecycle (spawn,
                                         * restart, health) owned by an
                                         * external service supervisor
                                         * (svcmgr); the kernel driver
                                         * manager records it but does not
                                         * auto-activate it */
#define A20_DRIVER_FLAG_UNLOADABLE 0x2U /* SDK module using managed callbacks */

#define A20_DRIVER_MAX_MATCH 4

typedef struct a20_driver_match {
    uint32_t bus;      /* A20_DRIVER_BUS_* */
    uint32_t vendor;
    uint32_t device;
} a20_driver_match_t;

/* Optional numeric match extension emitted by A20_DRIVER_MATCH_TABLE().
 * The v2 descriptor keeps its four inline entries; extra IDs do not change
 * its 112-byte layout.  The table is metadata read from the package file by
 * the driver manager, not a module runtime structure. */
#define A20_DRIVER_MATCH_TABLE_MAGIC 0x4132304DU /* "A20M" */
#define A20_DRIVER_MATCH_TABLE_VERSION 1U
#define A20_DRIVER_MAX_EXTRA_MATCH 8

typedef struct a20_driver_match_table {
    uint32_t magic;
    uint32_t version;
    uint32_t count;
    uint32_t reserved;
    a20_driver_match_t match[A20_DRIVER_MAX_EXTRA_MATCH];
} a20_driver_match_table_t;

static inline int a20_driver_match_table_sane(
    const a20_driver_match_table_t *table)
{
    if (!table || table->magic != A20_DRIVER_MATCH_TABLE_MAGIC ||
        table->version != A20_DRIVER_MATCH_TABLE_VERSION ||
        table->count > A20_DRIVER_MAX_EXTRA_MATCH)
        return 0;
    for (uint32_t i = 0; i < table->count; i++)
        if (table->match[i].bus > A20_DRIVER_BUS_VIRTIO)
            return 0;
    return 1;
}

typedef struct a20_driver_descriptor {
    uint32_t magic;
    uint32_t version;
    uint32_t placement;      /* A20_DRIVER_PLACEMENT_* */
    uint32_t type;           /* A20_DRIVER_TYPE_* */
    char name[32];
    uint32_t abi;            /* A20_DRIVER_ABI */
    uint32_t resource_mask;  /* A20_DRIVER_RES_* */
    uint32_t flags;          /* A20_DRIVER_FLAG_* */
    a20_driver_match_t match[A20_DRIVER_MAX_MATCH];
    uint32_t match_count;
} a20_driver_descriptor_t;

/* Shared on-disk ABI for the module loader and drvctl. */
_Static_assert(sizeof(a20_driver_descriptor_t) == 112,
               "v2 descriptor layout is a binary ABI");
_Static_assert(__builtin_offsetof(a20_driver_descriptor_t, match) == 60,
               "match table offset is part of the ABI");
_Static_assert(A20_DRIVER_BUS_VIRTIO == 4,
               "virtio bus ID is appended to the v2 enum");
_Static_assert(A20_DRIVER_BUS_ACPI == 5 && A20_DRIVER_BUS_DT == 6,
               "modalias bus IDs are appended without renumbering");
_Static_assert(sizeof(a20_driver_id_table_t) == 304,
               "optional .a20drvid table is a fixed binary layout");
_Static_assert(sizeof(a20_driver_match_table_t) == 112,
               "optional .a20drvm table is a fixed binary layout");

static inline int a20_driver_abi_supported(uint32_t abi)
{
    return abi == A20_DRIVER_ABI || abi == A20_DRIVER_ABI_SDK_V1 ||
           abi == A20_DRIVER_ABI_SDK_V2;
}

/* Placement- and type-independent checks; callers layer their own on top. */
static inline int a20_driver_descriptor_sane(const a20_driver_descriptor_t *d)
{
    return d->magic == A20_DRIVER_DESCRIPTOR_MAGIC &&
           d->version == A20_DRIVER_DESCRIPTOR_VERSION &&
           a20_driver_abi_supported(d->abi) &&
           d->match_count <= A20_DRIVER_MAX_MATCH &&
           d->name[0] != '\0';
}

/* Combined base + optional-extension match view.  Invalid or oversized
 * tables yield zero entries so a malformed optional section cannot widen the
 * descriptor's four inline matches. */
static inline uint32_t a20_driver_match_total(
    const a20_driver_descriptor_t *desc,
    const a20_driver_match_table_t *extra)
{
    if (!desc || desc->match_count > A20_DRIVER_MAX_MATCH)
        return 0;
    uint32_t total = desc->match_count;
    if (extra) {
        if (extra->count > A20_DRIVER_MAX_EXTRA_MATCH)
            return 0;
        total += extra->count;
    }
    return total;
}

static inline const a20_driver_match_t *a20_driver_match_at(
    const a20_driver_descriptor_t *desc,
    const a20_driver_match_table_t *extra, uint32_t index)
{
    if (!desc || desc->match_count > A20_DRIVER_MAX_MATCH)
        return NULL;
    if (index < desc->match_count)
        return &desc->match[index];
    index -= desc->match_count;
    if (!extra || extra->count > A20_DRIVER_MAX_EXTRA_MATCH ||
        index >= extra->count)
        return NULL;
    return &extra->match[index];
}


#define A20_DRIVER_MATCH(bus_, vendor_, device_) \
    { (bus_), (vendor_), (device_) }

#define A20_DRIVER_DESCRIPTOR(driver_placement, driver_type, driver_name,     \
                              driver_abi, driver_resmask, driver_flags,      \
                              driver_nmatch, ...)                             \
    static const a20_driver_descriptor_t __a20_driver_descriptor             \
    __attribute__((used, section(".a20drv"))) = {                            \
        .magic = A20_DRIVER_DESCRIPTOR_MAGIC,                                \
        .version = A20_DRIVER_DESCRIPTOR_VERSION,                            \
        .placement = (driver_placement),                                     \
        .type = (driver_type),                                               \
        .name = (driver_name),                                               \
        .abi = (driver_abi),                                                 \
        .resource_mask = (driver_resmask),                                   \
        .flags = (driver_flags),                                             \
        .match_count = (driver_nmatch),                                      \
        .match = { __VA_ARGS__ },                                            \
    }

#define A20_DRIVER_ID(bus_, id_) { (bus_), (id_) }

/* Emit alongside A20_DRIVER_DESCRIPTOR() when the device identity is an ACPI
 * HID/CID or a DT compatible string.  The count is explicit for the same
 * reason as the descriptor's: a file-scope compound-literal sizeof is not a
 * portable constant initializer. */
#define A20_DRIVER_ID_TABLE(id_count, ...)                                    \
    static const a20_driver_id_table_t __a20_driver_id_table                  \
    __attribute__((used, section(".a20drvid"))) = {                           \
        .magic = A20_DRIVER_ID_MAGIC,                                         \
        .version = A20_DRIVER_ID_TABLE_VERSION,                               \
        .count = (id_count),                                                  \
        .ids = { __VA_ARGS__ },                                               \
    }

/* Emit extra numeric IDs without changing the descriptor's inline four.
 * The driver manager combines this table with desc.match for package
 * presence checks and user-service matching. */
#define A20_DRIVER_MATCH_TABLE(match_count, ...)                              \
    static const a20_driver_match_table_t __a20_driver_match_table            \
    __attribute__((used, section(".a20drvm"))) = {                            \
        .magic = A20_DRIVER_MATCH_TABLE_MAGIC,                                \
        .version = A20_DRIVER_MATCH_TABLE_VERSION,                            \
        .count = (match_count),                                               \
        .match = { __VA_ARGS__ },                                             \
    }

#endif /* _DRIVERS_DRIVER_DESCRIPTOR_H */
