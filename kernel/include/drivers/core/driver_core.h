/*
 * A20OS Unified Driver Model — Core Definitions
 *
 * Provides the fundamental data structures for device/driver/bus
 * abstraction.  All driver code includes only this header (plus
 * driver_class.h and driver_hwapi.h) — never any arch/ headers.
 *
 * Native per-binding protocols, explicit resource ownership and fallible
 * execution shutdown. Bus and ABI adapters share this lifecycle.
 */
#ifndef _DRIVER_CORE_H
#define _DRIVER_CORE_H

#include "core/types.h"
#include "firmware/node.h"
#include "core/defs.h"
#include "core/sync.h"
#include "drivers/driver_descriptor.h"
/* For CLASS_DEVICE_NAME_MAX (the class-device publication object and the
 * devfs_name field of device_t must agree on the name length). */
#include "drivers/core/driver_class.h"

/* ============================================================
 * Forward declarations
 * ============================================================ */
struct device;
struct driver;
struct bus_type;
struct class_device;

/* ============================================================
 * device_id — identifies a device for driver matching
 *
 * For PCI:  vendor/device are PCI vendor/device IDs
 * For VirtIO: vendor = VIRTIO_VENDOR, device = VIRTIO_DEV_*
 * For platform: firmware IDs are matched by the bus; static presets use IDs
 * ============================================================ */
#define VENDOR_ANY   0xFFFFFFFFUL
#define DEVICE_ANY   0xFFFFFFFFUL

typedef struct device_id {
    uint32_t vendor;
    uint32_t device;
    uint32_t subvendor;       /* optional, VENDOR_ANY if unused */
    uint32_t subdevice;       /* optional, DEVICE_ANY if unused */
    uint64_t driver_data;     /* opaque data passed to driver probe */
} device_id_t;

/* ============================================================
 * resource — describes a hardware resource (MMIO, IRQ, DMA)
 * ============================================================ */
enum resource_type {
    RES_UNUSED = 0,
    RES_IRQ,
    RES_MMIO,
    RES_DMA,
    RES_MEM,
    RES_IOPORT,
};

#define IORESOURCE_IRQ_EDGE     0x01
#define IORESOURCE_IRQ_LEVEL    0x02
#define IORESOURCE_MMIO_32BIT   0x04
#define IORESOURCE_MMIO_64BIT   0x08
#define IORESOURCE_DMA_COHERENT 0x10
#define IORESOURCE_PREFETCH     0x20
/* Require a read-only, noncacheable mapping of a firmware-owned window. */
#define IORESOURCE_MMIO_FIRMWARE_RO 0x40

typedef struct resource {
    enum resource_type type;
    uint64_t           start;      /* inclusive CPU physical address / port / IRQ */
    uint64_t           end;        /* inclusive */
    uint32_t           flags;
    const char        *name;       /* optional label */
} resource_t;

/* ============================================================
 * device — represents a hardware device instance
 *
 * Created by bus enumeration or board preset.  Bound to at most
 * one driver at a time.
 * ============================================================ */
#define DEV_STATE_UNINIT    0
#define DEV_STATE_PROBED    1
#define DEV_STATE_RUNNING   2
#define DEV_STATE_SUSPENDED 3
#define DEV_STATE_REMOVED   4
#define DEV_STATE_REMOVING  5
#define DEV_STATE_DEFERRED  6
/* Explicitly managed failed probe; consumer cleanup may precede quiesce. */
#define DEV_STATE_PROBE_CLEANUP 7
/* Opt-in prepare may block teardown before any consumer is unbound. */
#define DEV_STATE_PREPARING 8

typedef struct firmware_device_id {
    const char *id;
    const char *source; /* NULL accepts any firmware provider */
    uint64_t driver_data;
} firmware_device_id_t;
struct device_resource_action;
struct device_dependency;

typedef struct device {
    const char        *name;       /* e.g. "virtio-net0" */
    struct device     *parent;     /* bus device or NULL */
    struct bus_type   *bus;        /* owning bus */
    struct driver     *drv;        /* bound driver (NULL = unbound) */
    void              *drv_priv;   /* driver private data (driver allocates) */
    void              *plat_data;  /* platform/board data */
    const device_id_t *matched_id; /* ID entry that caused the match */
    const device_id_t *hardware_id; /* platform/non-enumerable identity */
    resource_t        *res;        /* resource array */
    int                res_count;
    int                state;      /* DEV_STATE_* */
    int                user_owned; /* owned by a user-service driver; only
                                    * read-only kernel probes may bind */
    struct class_device *class_dev; /* core-owned userspace publication */

    /* Bus-master DMA address mask: the address bits this device's DMA engine
     * can be handed.  Appended last because a driver_t/device_t pair is shared
     * with loadable .a20drv modules, whose layout must keep matching.
     *
     * 0 -- the value every zero-initialised device_t carries -- means "not
     * declared", and dma_get_mask() reports it as DMA_MASK_64BIT.  That is what
     * keeps a bus enumerator or board file that never calls dma_set_mask() on
     * the full 64-bit window without having to edit every static device_t, and
     * it is also the honest default: nothing narrows a device until its driver
     * has read a capability out of the hardware and said so.
     * dma_set_mask() rejects a mask that is not a run of low-order ones rather
     * than rounding it, so this field never holds a half-declared window. */
    uint64_t           dma_mask;

    /* Node name the driver wants for the devfs entry class_device_publish()
     * creates, e.g. "vport0" instead of the generated "char0".  NULL -- the
     * zero-initialised default -- keeps the generated name.  Appended last for
     * the same reason as dma_mask: the layout is shared with loadable .a20drv
     * modules.  Set it from probe() with device_set_devfs_name(), which the
     * driver calls before returning 0, because publication happens right after
     * probe returns. */
    char               devfs_name[CLASS_DEVICE_NAME_MAX];
    fw_node_t          firmware_node;
    /* Board-verified identity supplement for incomplete firmware; immutable
     * string storage outlives this device. It never replaces firmware data. */
    const char        *software_id;
    const firmware_device_id_t *firmware_match;
    struct device_resource_action *resource_actions;
    struct device_dependency *dependencies;
    unsigned references;
    struct device *parent_reference; /* Core lifetime pin, released at final put. */
    void (*release)(struct device *);
    int                probe_error; /* last probe result; -EPROBE_DEFER is retriable */
    /* Per-binding lifecycle lock.  Registry mutations remain serialized by the
     * core mutex, while probe/quiesce/remove callbacks run with that mutex
     * released and this object-local lock held.  Appended last so existing
     * field offsets stay stable for module ABIs. */
    mutex_t            lifecycle_lock;
    /* Set while drv->probe() runs with the global lifecycle mutex released.
     * Registry teardown observes it and refuses to start an unbind rather
     * than blocking on a probe that may itself need a registry API. */
    unsigned           probe_active;
} device_t;

/* Lifecycle observation only; callers pin metadata and use a discovery
 * transaction when this must agree with binding/config observations. */
static inline bool device_is_stopping(const device_t *dev) {
    if (!dev) return false;
    int state = dev->state;
    return state == DEV_STATE_REMOVING || state == DEV_STATE_PROBE_CLEANUP ||
           state == DEV_STATE_PREPARING;
}

/* ============================================================
 * driver — represents a driver implementation
 *
 * One driver can match many devices (via id_table).
 * class_type + class_ops provide the subsystem-level interface.
 * ============================================================ */
#define DEV_CLASS_NONE   0
#define DEV_CLASS_CHAR   1
#define DEV_CLASS_BLOCK  2
#define DEV_CLASS_NET    3
#define DEV_CLASS_INPUT  4
#define DEV_CLASS_DISPLAY 5
#define DEV_CLASS_AUDIO  6
#define DEV_CLASS_RTC    7

typedef struct driver {
    const char         *name;      /* e.g. "virtio-net" */
    const device_id_t  *id_table;  /* NULL-terminated array */
    struct bus_type    *bus;       /* bus this driver lives on */

    /* Firmware identity table, terminated by an entry with id == NULL. */
    const firmware_device_id_t *firmware_ids;

    /* Optional protocol-level narrowing after the bus ID match.  It must not
     * access device registers or allocate resources. */
    int  (*match)(device_t *dev);

    /* lifecycle. Failed probe normally owns hardware rollback. It can opt in
     * to core quiesce/remove cleanup with device_probe_use_remove() first. */
    int  (*probe)(device_t *dev);
    /* After quiesce/class drain. 0 commits teardown; failure retains binding,
     * drv_priv, devres and dependencies offline in REMOVING. Must retain all
     * hardware-accessible storage on error and support explicit retry. */
    int  (*remove)(device_t *dev);
    int  (*suspend)(device_t *dev);   /* optional */
    int  (*resume)(device_t *dev);    /* optional */
    /* Legacy callback retained for source/layout compatibility. Terminal
     * shutdown uses the fallible remove lifecycle, never this void hook. */
    void (*shutdown)(device_t *dev);
    void (*progress)(device_t *dev);  /* optional non-IRQ completion drain */

    /* subsystem interface */
    const void         *class_ops;    /* block_dev_ops_t*, net_dev_ops_t*, etc. */
    uint32_t            class_type;   /* DEV_CLASS_BLOCK, DEV_CLASS_NET, ... */

    /* module linkage (NULL = built-in) */
    void               *module;

    /* read-only probe: may bind user-owned devices but must not claim or
     * destructively initialize them (dual-placement kernel shell). */
    int                 read_only_probe;
    /* Polling-only adapters may omit IRQ resources while their controller
     * domain is unavailable. Malformed IRQ descriptors remain fatal. */
    int                 irq_optional;
    /* Optional task-context stop phase, after class calls have been disabled
     * but BEFORE the core waits for active calls. Cancel/wake requests and
     * stop DMA/IRQ/work producers here; retain storage until remove(). This
     * does not permit freeing memory after an unconfirmed hardware stop:
     * record that failure privately and report it from remove(). It
     * must also tolerate a successful probe whose class publication failed.
     * The lifecycle mutex is held: do not wait for work that needs it. A
     * legacy failed probe still rolls back its own hardware before returning.
     * With device_probe_use_remove(), this and remove must tolerate partial
     * initialization, including a NULL drv_priv.
     * Runs once per teardown; failed remove retries do not repeat quiesce. */
    void (*quiesce)(device_t *dev);
} driver_t;

/* ============================================================
 * bus_type — represents a bus (PCI, VirtIO-MMIO, platform)
 *
 * Responsible for device discovery and driver matching.
 * ============================================================ */
typedef struct bus_type {
    const char  *name;          /* "pci", "virtio-mmio", "platform" */

    /* driver-device matching */
    int   (*match)(device_t *dev, const driver_t *drv);
    int   (*probe)(device_t *dev);
    int   (*remove)(device_t *dev);

    /* resource management (optional) */
    int   (*alloc_resource)(device_t *dev, resource_t *res);
    void  (*free_resource)(device_t *dev, resource_t *res);

    /* hotplug notification (optional) */
    void  (*hotplug)(device_t *dev, int event);

    /* Core-owned teardown after a driver's remove() succeeded (or a probe
     * failed before a remove existed).  The bus releases resources it handed
     * out itself, such as MSI-X vector ranges and the enabled capability. */
    void  (*cleanup)(device_t *dev);
} bus_type_t;

/* bus hotplug events */
#define BUS_EVENT_ADD       0
#define BUS_EVENT_REMOVE    1

/* ============================================================
 * Core API — registration and discovery
 * DRIVER_SMOKE_MATRIX: static gate covers virtio-blk, virtio-net, UART, PTY,
 * loop, PCI, and virtio-mmio build/probe anchors before section 7 is complete.
 * ============================================================ */

/*
 * Registration APIs reject NULL/incomplete objects with -EINVAL and duplicate
 * pointer registration with -EEXIST.  Registration may synchronously invoke
 * probe on existing objects; unregistration synchronously invokes remove.
 * These entry points run in task/boot context and must not be called by IRQ
 * handlers. Bus probes may publish child devices; arbitrary recursive driver
 * registration and self-unregistration from lifecycle callbacks are invalid.
 */
void driver_core_init(void);
#ifdef CONFIG_DRIVER_REGISTRY_RUST
typedef void *(*driver_registry_grow_fn)(void *old, size_t bytes);
int a20_driver_registry_insert(void **slots, int *count, int *capacity,
                               void *item, driver_registry_grow_fn grow);
int a20_driver_registry_remove(void **slots, int *count, void *item);
#endif
/* Format registered drivers for /proc/drivers. */
int  driver_core_list_drivers(char *buf, size_t sz);
int  driver_core_list_devices(char *buf, size_t sz);
int  driver_register(driver_t *drv);
/* Failure retains driver registration/code ownership and remaining bindings.
 * Suppresses new matching bindings during withdrawal; recursive teardown is
 * -EBUSY. Already stopped devices are not automatically rebound on failure. */
int  driver_unregister(driver_t *drv);
int  device_register(device_t *dev);
/* Call from this device's probe BEFORE initializing hardware. Allocation-free,
 * idempotent opt-in: on a nonzero probe result the core runs the normal
 * fallible quiesce/remove pipeline, including any published consumers.
 * Callbacks must handle partial initialization. Cleanup failure preserves
 * binding/devres/dependencies and original probe_error; explicit unregister
 * retries cleanup without re-probing. Successful probe is unchanged.
 * 0 on acceptance; no remove -> -EOPNOTSUPP; not current probe -> -EINVAL;
 * unpublished device -> -ENODEV. No state is armed on API failure. */
int device_probe_use_remove(device_t *dev);
/* From this device's current probe, after device_probe_use_remove(): register
 * a fallible preparation before ANY consumer/child unbind. Install before
 * activating hardware. LIFO, no allocation during teardown. 0 checkpoints
 * this action; retries skip completed actions. Error retains binding, graph,
 * devres and context offline in PREPARING (or PROBE_CLEANUP on probe failure).
 * The callback freezes/drains its hardware without releasing storage needed
 * by consumers/remove; it must tolerate partial initialization. Same task /
 * lifecycle-mutex constraints as remove. Context lives until final devres
 * release; arrange its release separately. NULL callback/wrong phase ->
 * -EINVAL; unpublished device -> -ENODEV; allocation failure -> -ENOMEM. */
int device_add_remove_prepare(device_t *dev, int (*prepare)(void *), void *context);

/* Probe-only managed execution owner. Registers a fallible stop AFTER child /
 * consumer teardown and BEFORE quiesce and active-call drain. Install before
 * enabling request producers/hardware. Automatically opts into managed probe
 * rollback, including when metadata allocation fails. All unfinished actions
 * are attempted on each teardown; successful stops are checkpointed. Failure
 * returns with publication offline and binding/code/resources intact, without
 * waiting for active calls. A successful stop must leave no future DMA or
 * callbacks using its execution context, and resolve accepted requests after
 * their storage can safely retire. release (optional) runs only after remove
 * succeeds, in normal LIFO devres order. Context ownership transfers only on
 * success; on failure the caller still owns it. No allocation during stop.
 * Stops/release are task context under lifecycle serialization; never acquire
 * that serialization from request completion paths. Return 0 or negative
 * errno (positive errors normalize to EIO). No remove -> EOPNOTSUPP.
 * This phase is not the pre-consumer hardware freeze of remove_prepare. */
int device_add_execution_action(device_t *, int (*stop)(void *),
                                 void (*release)(void *), void *context);

/* Synchronous, task context. Commit unregister only after successful remove.
 * Failure keeps the registry pin/binding/resources for retry; some consumers
 * may already have stopped. No automatic rollback/re-probe or forced free.
 * NULL -> -EINVAL; not registered -> -ENOENT; positive remove -> -EIO. */
int device_unregister(device_t *dev);
/* Publish a bus add/remove event through the normal device lifecycle.  Bus
 * callbacks observe ADD after probe and REMOVE after remove has completed. */
int  device_hotplug(device_t *dev, int event);
int  bus_register(bus_type_t *bus);
void bus_unregister(bus_type_t *bus);

/* probe a specific device against all registered drivers */
int  bus_probe_device(device_t *dev);

resource_t *device_get_resource(device_t *dev, enum resource_type type, int index);
typedef struct driver_resource_claim driver_resource_claim_t;
/* Process-context cooperative ownership of inclusive MMIO or I/O-port ranges.
 * Copies type/start/end; owner must carry a live reference and remains pinned
 * until release. Different owners cannot overlap within the same namespace;
 * one owner may hold overlapping claims, each with its own lifetime. I/O ports
 * are limited to 0..ffffh. Request clears out on error; release(NULL) is a no-op.
 * Manual claims survive unbind and must be released explicitly, exactly once.
 * The owner pin protects storage, not a live binding: callers must serialize
 * admission with their device's stopping/removal state.
 * All MMIO claims also reject storage protected by drivers/dma/memory.h.
 * This is not a physical-page reservation, allocator or CPU access revocation;
 * raw architecture mapping/port access does not participate automatically. */
int driver_resource_request(device_t *owner, const resource_t *,
                              driver_resource_claim_t **out);
/* Stronger, process-context claim: owner must be registered. Under the
 * lifecycle mutex, checks every other published device's MMIO/RES_MEM or
 * I/O-port declarations, then creates a claim. No ancestor/window exceptions
 * are inferred. Registration of a conflicting declaration is rejected while
 * this claim survives, including after its owner has been unregistered.
 * Resource mutation must use the bus discovery transaction and range check
 * below. Boot storage reservations are imported separately (memory.h);
 * this interface does not revoke raw hardware access. */
int driver_resource_request_checked(device_t *owner, const resource_t *,
                                      driver_resource_claim_t **out);
/* Observation only, not a claim. Checks published declarations and active
 * claims, ignoring owner (NULL ignores none). busy_end receives the greatest conflicting inclusive
 * end on -EBUSY, zero otherwise. Optional output; valid address zero is allowed.
 * Bus mutators must hold driver_discovery_begin/end across this check AND the
 * hardware/metadata update. Checked claims use that same lifecycle mutex. */
int driver_resource_check_range(device_t *owner, const resource_t *, uint64_t *busy_end);
/* Active claims plus protected storage, for retaining a firmware BAR without
 * treating enclosing/duplicate firmware declarations as active users. Bus
 * mutators use the same discovery transaction as check_range(). */
int driver_resource_check_claims(device_t *owner, const resource_t *);
void driver_resource_release(driver_resource_claim_t *);
/* Managed claims/maps are for serialized probe/lifecycle context, like other
 * devres operations. Resource must be an element of dev->res. Explicit claim
 * is also useful for port I/O; it is released on probe failure or after remove.
 * Checked map clears out on error and retains its own claim until unmap ends.
 * Existing pointer-returning MMIO helpers use this same exclusive path. */
int device_claim_resource(device_t *dev, const resource_t *);
int device_map_resource_exclusive(device_t *dev, const resource_t *, void **out);
/* MMIO resources always carry physical addresses. Mapping is architecture-owned. */
void *device_map_mmio(device_t *dev, int index);
void *device_map_resource(device_t *dev, const resource_t *resource);
int device_add_resource_action(device_t *dev, void (*release)(void *), void *data);
/* Probe/lifecycle context with exclusive access to this device's devres list.
 * Detach and execute the newest exact callback/data match once. No new
 * allocation, no implicit hardware stop. Unknown match -> ENOENT; invalid
 * device/callback -> EINVAL. Callback runs after detaching its action, and
 * remaining actions keep their order. Not for active class/IRQ contexts. */
int device_release_resource_action(device_t *dev, void (*release)(void *), void *data);
/* Core-owned full binding teardown, after accepted remove (or legacy failed
 * probe rollback). Drivers must not drain this list on a live/offline binding:
 * it also owns core publication receipts. Release a driver's individual
 * action with device_release_resource_action() when rolling back a local step. */
void device_release_resources(device_t *dev);
/* Registration, child-parent topology and progress snapshots retain device
 * objects. Dynamically allocated buses provide release(); the creator drops
 * its initial reference after unregistering (or transfers ownership to the
 * registry after registration). Static devices may leave release unset. A
 * registered child's parent remains pinned until the child's final put. */
device_t *device_get(device_t *dev);
/* Registry membership observation, independent of binding/state. Caller holds
 * a device reference; a pin alone does not imply registration. Use a discovery
 * transaction across this check and lifecycle-dependent use. No extra pin. */
bool device_is_registered(const device_t *dev);
void device_put(device_t *dev);
int device_add_dependency(device_t *consumer, device_t *provider);
/* Returned devices carry a reference; release it with device_put(). */
device_t *device_find_get_by_firmware(const fw_node_t *node);
device_t *device_find_get_by_firmware_id(const char *id);
device_t *device_find_get_by_mmio(uint64_t physical);
/* Find a registered VirtIO-MMIO bus device by VirtIO device ID (e.g. 16=GPU). */
device_t *device_find_get_by_virtio_type(uint32_t device_type);
/* Same lookup restricted to devices published on @bus.  Firmware-owned
 * resources and the transport child created on top of them share an MMIO
 * base; board policy must act on the canonical platform device, while a
 * capability open may bind the richer transport object. */
device_t *device_find_get_by_mmio_bus(uint64_t physical, const bus_type_t *bus);
void *arch_device_map_mmio(uint64_t physical, size_t size, uint32_t flags);
void arch_device_unmap_mmio(void *address, size_t size);
/* Task-context topology/binding coordination; does not suppress probes.
 * begin/end may nest in the owning task/boot context. try_begin returns 0
 * only for a new outer entry, -EAGAIN if busy (including this owner); pair
 * end only with successful entry. Not an IRQ/spinlock API or an object pin.
 * A successful try can still invoke sleeping/bounded driver operations. */
void driver_lifecycle_begin(void);
int driver_lifecycle_try_begin(void);
void driver_lifecycle_end(void);
/* Serialize discovery and suppress probes until its paired end. */
void driver_discovery_begin(void);
void driver_discovery_end(void);
int driver_retry_deferred(void);
int driver_device_count(void);
int driver_core_kexec_prepare(void);
/* Terminal: run while other CPUs can still complete/drain device calls.
 * Failures retain resources; cleanup may be retried, new bindings stay closed. */
int driver_core_shutdown_all(void);

/*
 * Ask for a specific devfs node name for this device, e.g. "vport0" instead of
 * the generated "char3".  Callable only from probe(), before it returns: the
 * class device is published immediately afterwards and copies the name then.
 * Rejects an empty name, a name longer than CLASS_DEVICE_NAME_MAX - 1, and any
 * name carrying '/', so a driver cannot steer the name outside the device's
 * own devfs directory.  Returns 0 on success, -EINVAL otherwise.
 */
int device_set_devfs_name(device_t *dev, const char *name);

/*
 * Choose an instance-aware devfs node name.  The first publication gets
 * @base unchanged (preserving /dev/vport0 and /dev/hwrng for existing
 * consumers); later publications get the first free "<base>-N".  The name is
 * selected atomically with class publication, so two devices probing in
 * parallel cannot reserve the same node.  Callable only from probe().
 */
int device_set_devfs_name_indexed(device_t *dev, const char *base);
/* Internal encoding for device_set_devfs_name_indexed(); a literal name can
 * never start with this control byte because device_set_devfs_name() rejects
 * control characters. */
#define DEVICE_DEVFS_NAME_INDEXED 0x01

/* IRQ-safe lookup by rank among currently published devices of this class.
 * Returned device carries a reference for device_put. Persistent disk handles
 * use class_device_get_by_index and its stable class index instead. */
device_t *device_find_get_by_class(uint32_t class_type, int index);

/* probe all unbound devices against registered drivers */
void driver_probe_all(void);
void driver_progress_class(uint32_t class_type);

/* ------------------------------------------------------------------ */
/*  Unified driver manager                                             */
/* ------------------------------------------------------------------ */

/* Read the .a20drv descriptor section from an open ELF file. */
int driver_descriptor_read(int fd, a20_driver_descriptor_t *out);
/* Read the optional .a20drvid ACPI/DT modalias table.  1 means the package
 * has no table, 0 means @out was filled, negative is a malformed section. */
int driver_id_table_read(int fd, a20_driver_id_table_t *out);
/* Read the optional .a20drvm numeric match extension.  1 means absent,
 * 0 means @out was filled, negative is a malformed section. */
int driver_match_table_read(int fd, a20_driver_match_table_t *out);

/* Driver manager bootstrap: register module-owned devices, scan the
 * DriverStore (/bin/lib/drivers) and activate every .a20drv package.
 * Called once from init_kthread after the filesystem is available. */
/* generic deployment activation is deliberately split around root mounting:
 * early packages may provide the root device, while runtime activation may
 * create user-service processes after proc_init(). */
void driver_manager_early_init(void);
void driver_manager_init(void);

/* Activate a single driver package from the store (used by rescan). */
int driver_manager_activate(const char *store_path);

/* Activate an installed package by base name, resolving the runtime or
 * distro store.  Used by drvctl so install takes effect immediately. */
int driver_manager_activate_package(const char *name);

/* Spawn a user-service driver as a native user process. */
int driver_manager_spawn_user(const char *path);

/* ============================================================
 * Board configuration — one per board preset
 *
 * Provided by kernel/arch/<arch>/boards/<board>/board.c
 * Selected at compile time by BOARD=<name> in Makefile
 * ============================================================ */
typedef struct irqchip_ops {
    void     (*init)(void);
    void     (*enable_irq)(uint32_t irq);
    void     (*disable_irq)(uint32_t irq);
    uint32_t (*ack)(void);
    void     (*eoi)(uint32_t irq);
} irqchip_ops_t;

typedef struct timer_ops {
    void     (*init)(void);
    void     (*set_interval)(uint64_t ticks);
    uint64_t (*read_ticks)(void);
    uint64_t (*ticks_per_sec)(void);
} timer_ops_t;

typedef struct smp_platform_ops smp_platform_ops_t;

typedef struct board_config {
    const char            *name;         /* "qemu-virt-rv64" */
    paddr_t                ram_base;
    paddr_t                ram_end;
    const irqchip_ops_t   *irqchip;
    const timer_ops_t     *timer;
    const smp_platform_ops_t *smp;
    void                 (*early_init)(void);   /* UART + MMIO setup */
    void                 (*poweroff)(void);
    void                 (*reboot)(void);

    /* bus enumeration: board calls device_register() for each device */
    void                 (*enumerate_devices)(void);
    /* Self-enumerating buses supplement firmware platform devices. */
    void                 (*enumerate_buses)(void);
    /* Devices reserved for runtime module/user-service discovery. */
    void                 (*configure_devices)(void);

    /* Board-specific handoff and user-service resource policy. */
    void                 (*prepare_scheduler)(void);
    int                    defer_network_init;
    int                  (*user_mmio_allowed)(uint64_t phys, uint64_t size);
    int                  (*user_mmio_owned)(uint64_t phys);
    int                  (*user_mmio_present)(uint64_t phys);
    int                  (*user_mmio_index)(uint64_t phys);
    int                  (*format_interrupts)(char *buf, size_t size);

    /*
     * Set when the board's timer interrupt cannot preempt, so idle_loop() must
     * spin with interrupts left enabled rather than sleep on arch_idle_wait().
     * The LS2K1000 cooperative recovery profile is the case: its firmware hands
     * over in a state where the timer never delivers, so nothing would ever wake
     * a sleeping idle task.
     *
     * Polarity matters -- every other field here is a pointer, so a
     * static initializer leaves this at 0, and 0 has to mean "the timer works"
     * or every board that does not mention it would silently stop sleeping.
     */
    int                  idle_cannot_sleep;

    /*
     * Both of these are firmware facts about the board's boot handoff, not
     * properties of the instruction set, so they live here rather than in an
     * ARCH_HAS_* macro.  The StarFive VisionFive 2 is the case in tree: its
     * firmware does not grant U-mode access to the RISC-V time CSR on every
     * boot hart, and its console UART has no wired interrupt.
     *
     * Like idle_cannot_sleep, 0 must be the normal case so that a board which
     * does not mention them gets the working behaviour.
     */

    /* Set when U-mode cannot reliably read the arch's time counter, so the vDSO
     * must not advertise it.  libc would otherwise retry the faulting rdtime
     * forever instead of falling back to the syscall path. */
    int                  vdso_user_timer_unreliable;

    /* Set when the console UART delivers no interrupt, so receive has to be
     * driven by polling. */
    int                  uart_rx_is_polled;
} board_config_t;

/* Global board config — defined in kernel/arch/<arch>/boards/<board>/board.c */
extern const board_config_t *const current_board;

#endif /* _DRIVER_CORE_H */
