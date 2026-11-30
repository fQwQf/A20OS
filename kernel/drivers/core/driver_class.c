#include "drivers/core/driver_class.h"
#include "drivers/core/driver_protocol_internal.h"
#include "drivers/core/driver_core.h"
#include "core/errno.h"
#include "core/lock.h"
#include "core/stdio.h"
#include "core/string.h"
#include "fs/devnum.h"
#include "net/socket/socket_internal.h"

/* Publications carry their own links. Insertion and removal only touch the
 * ordered registry under the spinlock, with no allocation or reclaim there. */
static struct class_registry_entry *g_class_devices;
static spinlock_t g_class_lock = SPINLOCK_INIT;

static const struct {
    const char *prefix;
    const char *subsystem;
    unsigned major;
} class_description[] = {
    [DEV_CLASS_CHAR]    = {"char",  "char",    240},
    [DEV_CLASS_BLOCK]   = {"disk",  "block",   8},
    [DEV_CLASS_NET]     = {"net",   "net",     0},
    [DEV_CLASS_INPUT]   = {"event", "input",   29},
    [DEV_CLASS_DISPLAY] = {"fb",    "display", 13},
    [DEV_CLASS_AUDIO]   = {"audio", "audio",   116},
    [DEV_CLASS_RTC]     = {"rtc",   "rtc",     254},
};
#define CLASS_COUNT (sizeof(class_description) / sizeof(class_description[0]))

static unsigned next_class_index[CLASS_COUNT];

const char *class_device_subsystem(uint32_t type)
{
    return type < CLASS_COUNT ? class_description[type].subsystem : NULL;
}

void class_device_emit_uevents(const char *action)
{
    if (!action)
        return;
    for (uint32_t type = 1; type < CLASS_COUNT; type++) {
        const char *subsystem = class_device_subsystem(type);
        if (!subsystem)
            continue;
        unsigned first = 0;
        class_device_t *cdev;
        while ((cdev = class_device_get_from_index(type, first))) {
            first = cdev->index + 1;
            netlink_uevent_emit(action, subsystem, cdev->name, cdev->devt);
            class_device_put(cdev);
        }
    }
}

static uint64_t class_devt(const class_device_t *cdev)
{
    uint32_t type = cdev->class_type;
    unsigned major = class_description[type].major;
    unsigned minor = cdev->index;
    /* Leave input minor zero available for the compatibility frontend. */
    if (type == DEV_CLASS_INPUT)
        minor++;
    if (type == DEV_CLASS_NET && class_device_has_file_protocol(cdev))
        major = 241;
    return devnum_make(major, minor);
}

static int class_allocate_index(uint32_t type, uint32_t *index)
{
    unsigned limit = DEVNUM_MAX_MINOR - (type == DEV_CLASS_INPUT);
    unsigned candidate = next_class_index[type];
    if (candidate > limit) {
        /* Filesystems retain stable numeric disk identities for the boot.
         * Other classes can reuse vacant IDs once the namespace wraps. */
        if (type == DEV_CLASS_BLOCK)
            return -ENOSPC;
        candidate = 0;
        for (struct class_registry_entry *entry = g_class_devices; entry;
             entry = entry->next) {
            class_device_t *device = entry->device;
            if (device->class_type < type)
                continue;
            if (device->class_type > type || device->index > candidate)
                break;
            candidate++;
        }
        if (candidate > limit)
            return -ENOSPC;
    }
    *index = candidate;
    return 0;
}

static bool class_name_taken_locked(const char *name)
{
    for (struct class_registry_entry *entry = g_class_devices; entry;
         entry = entry->next)
        if (strcmp(entry->device->name, name) == 0)
            return true;
    return false;
}

/* Called with g_class_lock held.  The first free candidate is the bare base
 * name, so an existing single-instance consumer keeps /dev/vport0. */
static int class_pick_indexed_name_locked(const char *base, char *out,
                                          size_t capacity)
{
    for (unsigned suffix = 0; suffix <= 0xffffU; suffix++) {
        int written = suffix
                          ? snprintf(out, capacity, "%s-%u", base, suffix)
                          : snprintf(out, capacity, "%s", base);
        if (written < 0 || (size_t)written >= capacity)
            return -ENAMETOOLONG;
        if (!class_name_taken_locked(out))
            return 0;
    }
    return -ENOSPC;
}

int class_device_publish(struct device *dev)
{
    if (device_is_stopping(dev)) return -ESHUTDOWN;
    class_device_t *cdev;
    int ret = driver_publication_create(dev, &cdev);
    if (ret || !cdev) return ret;
    if (cdev->class_type == DEV_CLASS_NONE) {
        uint64_t flags = spin_lock_irqsave(&g_class_lock);
        __atomic_store_n(&cdev->online, 1, __ATOMIC_RELEASE);
        dev->class_dev = cdev;
        spin_unlock_irqrestore(&g_class_lock, flags);
        return 0; /* Native protocols need neither a legacy class nor devfs. */
    }
    uint64_t flags = spin_lock_irqsave(&g_class_lock);
    ret = class_allocate_index(cdev->class_type, &cdev->index);
    if (ret < 0) {
        spin_unlock_irqrestore(&g_class_lock, flags);
        driver_publication_discard(dev, cdev);
        return ret;
    }
    cdev->devt = class_devt(cdev);
    bool indexed = dev->devfs_name[0] == (char)DEVICE_DEVFS_NAME_INDEXED;
    const char *name = indexed ? dev->devfs_name + 1 : dev->devfs_name;
    if (indexed) {
        ret = class_pick_indexed_name_locked(name, cdev->name,
                                             sizeof(cdev->name));
        if (ret < 0) {
            spin_unlock_irqrestore(&g_class_lock, flags);
            driver_publication_discard(dev, cdev);
            return ret;
        }
    } else if (name[0]) {
        snprintf(cdev->name, sizeof(cdev->name), "%s", name);
    } else {
        snprintf(cdev->name, sizeof(cdev->name), "%s%u",
                 class_description[cdev->class_type].prefix, cdev->index);
    }
    /* DevFS and SysFS resolve class names globally. Check the whole registry
     * for conflicts while locating the sorted insertion position. */
    struct class_registry_entry **where = &g_class_devices;
    for (struct class_registry_entry *entry = g_class_devices; entry;
         entry = entry->next) {
        const class_device_t *other = entry->device;
        if (strcmp(other->name, cdev->name) == 0) {
            spin_unlock_irqrestore(&g_class_lock, flags);
            driver_publication_discard(dev, cdev);
            return -EEXIST;
        }
        if (other->class_type < cdev->class_type ||
            (other->class_type == cdev->class_type && other->index < cdev->index))
            where = &entry->next;
    }
    if (next_class_index[cdev->class_type] <= cdev->index)
        next_class_index[cdev->class_type] = cdev->index + 1;
    struct class_registry_entry *entry = driver_publication_registry_entry(cdev);
    entry->next = *where;
    *where = entry;
    __atomic_store_n(&cdev->online, 1, __ATOMIC_RELEASE);
    dev->class_dev = cdev;
    spin_unlock_irqrestore(&g_class_lock, flags);

    /* Notify udev listeners (NETLINK_KOBJECT_UEVENT) that the device exists;
     * udevd uses this to run its rules and create /dev symlinks/permissions. */
    const char *subsystem = class_device_subsystem(cdev->class_type);
    if (subsystem)
        netlink_uevent_emit("add", subsystem, cdev->name, cdev->devt);
    return 0;
}

void class_device_unpublish(struct device *dev)
{
    class_device_t *cdev = dev ? dev->class_dev : NULL;
    if (!cdev)
        return;
    class_device_mark_offline(dev);
    uint64_t flags = spin_lock_irqsave(&g_class_lock);
    struct class_registry_entry **link = &g_class_devices;
    while (*link && (*link)->device != cdev)
        link = &(*link)->next;
    if (*link)
        *link = (*link)->next;
    dev->class_dev = NULL;
    spin_unlock_irqrestore(&g_class_lock, flags);

    driver_publication_drain_calls(cdev);
    const char *subsystem = class_device_subsystem(cdev->class_type);
    if (subsystem)
        netlink_uevent_emit("remove", subsystem, cdev->name, cdev->devt);
    class_device_put(cdev);
}

/* Reading dev->class_dev on its own races class_device_unpublish(), which
 * clears the field and then drops the last reference: a caller that read the
 * pointer just before the clear can be left holding freed memory.  Taking the
 * reference under g_class_lock makes the load and the refcount bump a single
 * event relative to the clear, so a non-NULL return is always a live cdev and
 * unpublish's own put cannot run ahead of this one.  Callers that want to keep
 * a class device past the call should use class_device_get_by_*() instead. */
class_device_t *class_device_ref_for_device(const struct device *dev)
{
    if (!dev)
        return NULL;
    uint64_t flags = spin_lock_irqsave(&g_class_lock);
    class_device_t *cdev = dev->class_dev;
    class_device_get(cdev);
    spin_unlock_irqrestore(&g_class_lock, flags);
    return cdev;
}

static class_device_t *class_device_get_match(const char *name,
                                               uint32_t type,
                                               unsigned nth,
                                               int use_name)
{
    class_device_t *result = NULL;
    unsigned found = 0;
    uint64_t flags = spin_lock_irqsave(&g_class_lock);
    for (struct class_registry_entry *entry = g_class_devices; entry;
         entry = entry->next) {
        class_device_t *candidate = entry->device;
        int match = use_name ? strcmp(candidate->name, name) == 0 :
                               (type == DEV_CLASS_NONE ||
                                candidate->class_type == type);
        /* Rank lookups enumerate online publications densely. An offline
         * entry may remain registered while quiesce/drain is in progress;
         * it must not look like end-of-list to consumers. Stable publication
         * indices are handled separately by class_device_get_by_index(). */
        if (!match || !__atomic_load_n(&candidate->online, __ATOMIC_ACQUIRE))
            continue;
        if (found++ == nth) {
            class_device_get(candidate);
            result = candidate;
            break;
        }
    }
    spin_unlock_irqrestore(&g_class_lock, flags);
    return result;
}

class_device_t *class_device_get_by_name(const char *name)
{
    return name ? class_device_get_match(name, 0, 0, 1) : NULL;
}

class_device_t *class_device_get_by_type(uint32_t class_type, unsigned index)
{
    return class_device_get_match(NULL, class_type, index, 0);
}
static class_device_t *class_device_find_from_index(uint32_t type, unsigned first,
                                                    bool refresh_only)
{
    class_device_t *result = NULL;
    uint64_t flags = spin_lock_irqsave(&g_class_lock);
    for (struct class_registry_entry *entry = g_class_devices; entry;
         entry = entry->next) {
        class_device_t *cdev = entry->device;
        if (cdev->class_type > type)
            break;
        if (cdev->class_type == type && cdev->index >= first &&
            (!refresh_only || __atomic_load_n(&entry->display_refresh, __ATOMIC_ACQUIRE)) &&
            __atomic_load_n(&cdev->online, __ATOMIC_ACQUIRE)) {
            class_device_get(cdev);
            result = cdev;
            break;
        }
    }
    spin_unlock_irqrestore(&g_class_lock, flags);
    return result;
}

class_device_t *class_device_get_from_index(uint32_t type, unsigned first)
{
    return class_device_find_from_index(type, first, false);
}

class_device_t *class_device_get_by_index(uint32_t type, unsigned index)
{
    class_device_t *cdev = class_device_get_from_index(type, index);
    if (cdev && cdev->index != index) {
        class_device_put(cdev);
        return NULL;
    }
    return cdev;
}

void class_device_enable_display_refresh(class_device_t *cdev)
{
    struct class_registry_entry *entry = driver_publication_registry_entry(cdev);
    __atomic_store_n(&entry->display_refresh, true, __ATOMIC_RELEASE);
}

class_device_t *class_device_next_display_refresh(unsigned first)
{
    return class_device_find_from_index(DEV_CLASS_DISPLAY, first, true);
}

class_device_t *class_device_get_by_devt(uint64_t devt)
{
    class_device_t *result = NULL;
    uint64_t flags = spin_lock_irqsave(&g_class_lock);
    for (struct class_registry_entry *entry = g_class_devices; entry;
         entry = entry->next) {
        class_device_t *cdev = entry->device;
        if (cdev->devt == devt && __atomic_load_n(&cdev->online, __ATOMIC_ACQUIRE)) {
            class_device_get(cdev);
            result = cdev;
            break;
        }
    }
    spin_unlock_irqrestore(&g_class_lock, flags);
    return result;
}

class_device_t *class_device_get_nth(unsigned index)
{
    return class_device_get_match(NULL, DEV_CLASS_NONE, index, 0);
}

int class_device_has_devnode(const class_device_t *cdev)
{
    return cdev && (cdev->class_type == DEV_CLASS_CHAR ||
                    cdev->class_type == DEV_CLASS_BLOCK ||
                    cdev->class_type == DEV_CLASS_AUDIO ||
                    cdev->class_type == DEV_CLASS_RTC ||
                    (cdev->class_type == DEV_CLASS_NET && class_device_has_file_protocol(cdev)));
}

uint8_t class_device_dirent_type(const class_device_t *cdev)
{
    return cdev && cdev->class_type == DEV_CLASS_BLOCK ? 6 : 2;
}

int class_net_ready(class_device_t *cdev)
{
    const void *table;
    if (class_device_ops_begin(cdev, DEV_CLASS_NET, &table)) return 0;
    const net_dev_ops_t *ops = table;
    int ready = ops->send && ops->recv && ops->mac;
    class_device_call_end(cdev);
    return ready;
}
#define NET_OPERATION(name, arguments, expression) \
int name arguments { \
    const void *table; \
    int rc = class_device_ops_begin(cdev, DEV_CLASS_NET, &table); \
    if (rc) return rc; \
    const net_dev_ops_t *ops = table; \
    rc = (expression); \
    class_device_call_end(cdev); \
    return rc; \
}
NET_OPERATION(class_net_send, (class_device_t *cdev, const void *packet, size_t length),
              ops->send ? ops->send(cdev->dev, packet, length) : -EOPNOTSUPP)
NET_OPERATION(class_net_recv, (class_device_t *cdev, void *packet, size_t length),
              ops->recv ? ops->recv(cdev->dev, packet, length) : -EOPNOTSUPP)
NET_OPERATION(class_net_send_sg, (class_device_t *cdev, const net_iovec_t *iov, unsigned count),
              ops->send_sg ? ops->send_sg(cdev->dev, iov, count) : -EOPNOTSUPP)
NET_OPERATION(class_net_link_up, (class_device_t *cdev),
              ops->link_up ? ops->link_up(cdev->dev) : 1)
NET_OPERATION(class_net_rx_irq_driven, (class_device_t *cdev),
              ops->rx_irq_driven ? ops->rx_irq_driven(cdev->dev) : 0)
#undef NET_OPERATION
void class_net_poll(class_device_t *cdev)
{
    const void *table;
    if (class_device_ops_begin(cdev, DEV_CLASS_NET, &table)) return;
    const net_dev_ops_t *ops = table;
    if (ops->poll) ops->poll(cdev->dev);
    class_device_call_end(cdev);
}
uint32_t class_net_caps(class_device_t *cdev)
{
    const void *table;
    if (class_device_ops_begin(cdev, DEV_CLASS_NET, &table)) return 0;
    const net_dev_ops_t *ops = table;
    uint32_t caps = ops->caps ? ops->caps(cdev->dev) : 0;
    if (!ops->send_sg) caps &= ~NET_DEV_CAP_TX_SG;
    class_device_call_end(cdev);
    return caps;
}
int class_net_copy_mac(class_device_t *cdev, uint8_t out[6])
{
    if (!out) return -EINVAL;
    const void *table;
    int rc = class_device_ops_begin(cdev, DEV_CLASS_NET, &table);
    if (rc) return rc;
    const net_dev_ops_t *ops = table;
    const uint8_t *mac = ops->mac ? ops->mac(cdev->dev) : NULL;
    if (mac) memcpy(out, mac, 6);
    class_device_call_end(cdev);
    return mac ? 0 : -EOPNOTSUPP;
}
