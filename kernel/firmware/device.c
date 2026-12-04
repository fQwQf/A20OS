#include "firmware/device.h"
#include "firmware/irq.h"
#include "drivers/core/driver_core.h"
#include "drivers/bus/platform_bus.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"
#include "core/sync.h"
#include "mm/mm.h"

/* Runtime device publication asks the driver manager to activate an indexed
 * .a20drv package exactly like device_hotplug(ADD) does. */
extern void driver_manager_device_added(device_t *dev);

typedef struct firmware_device {
    platform_device_t platform;
    size_t memory_count, irq_count;
    int resource_error;
    /* Fingerprint used by runtime _CRS refresh to decide whether the device
     * must be unbound and rebuilt.  The raw _CRS copy catches changes that do
     * not alter the generic memory-resource list (for example IRQ routing). */
    uint64_t irq_signature;
    void *crs_snapshot;
    size_t crs_size;
    struct firmware_device *next;
    struct firmware_device *transaction_next;
} firmware_device_t;
static firmware_device_t *devices;
static mutex_t devices_lock = MUTEX_INIT;
static void unlink_device(firmware_device_t *owned) {
    mutex_lock(&devices_lock);
    for (firmware_device_t **p = &devices; *p; p = &(*p)->next)
        if (*p == owned) {
            *p = owned->next;
            break;
        }
    mutex_unlock(&devices_lock);
}
static void firmware_device_release(device_t *dev) {
    firmware_device_t *owned = (firmware_device_t *)dev;
    unlink_device(owned);
    kfree(dev->res);
    kfree(owned->crs_snapshot);
    kfree(owned);
}

struct device *firmware_device_find(const fw_node_t *node) {
    return device_find_get_by_firmware(node);
}
int device_dependency_get(struct device *consumer, const char *property,
                          const char *cells, size_t index,
                          struct device **provider, fw_reference_t *reference) {
    if (!consumer || !provider || !reference)
        return -EINVAL;
    *provider = NULL;
    int rc = fw_node_reference(&consumer->firmware_node, property, cells, index,
                               reference);
    if (rc)
        return rc;
    device_t *found = firmware_device_find(&reference->node);
    if (!found)
        return -EPROBE_DEFER;
    rc = device_add_dependency(consumer, found);
    if (!rc && (!found->drv || (found->state != DEV_STATE_PROBED &&
                                found->state != DEV_STATE_RUNNING)))
        rc = -EPROBE_DEFER;
    if (rc) {
        device_put(found);
        return rc;
    }
    *provider = found;
    return 0;
}
struct firmware_provider_hold {
    device_t *provider;
    device_t *consumer;
    struct firmware_provider_hold *next;
};
static struct firmware_provider_hold *provider_holds;
static mutex_t provider_holds_lock = MUTEX_INIT;
static int provider_is_retained(device_t *provider) {
    int held=0;
    mutex_lock(&provider_holds_lock);
    for (struct firmware_provider_hold *p=provider_holds;p;p=p->next)
        if (p->provider==provider) {held=1;break;}
    mutex_unlock(&provider_holds_lock);
    return held;
}
static void release_provider_hold(void *opaque) {
    struct firmware_provider_hold *hold=opaque;
    mutex_lock(&provider_holds_lock);
    for (struct firmware_provider_hold **p=&provider_holds;*p;p=&(*p)->next)
        if (*p==hold) {*p=hold->next;break;}
    mutex_unlock(&provider_holds_lock);
    kfree(hold);
    /* Never enter the driver lifecycle while holding the retention mutex.
     * Its recursive lifecycle lock already serializes probe/remove. */
    driver_retry_deferred();
}
static int retain_provider(device_t *consumer,const fw_node_t *node) {
    int available=fw_node_available(node);
    if (available<=0) return available<0?available:-EINVAL;
    device_t *provider=firmware_device_find(node);
    if (!provider) return -EPROBE_DEFER;
    int duplicate=0;
    mutex_lock(&provider_holds_lock);
    for (struct firmware_provider_hold *p=provider_holds;p;p=p->next)
        if (p->consumer==consumer && p->provider==provider) {duplicate=1;break;}
    mutex_unlock(&provider_holds_lock);
    if (duplicate) {device_put(provider);return 0;}
    /* Called only from the serialized driver probe callback. An existing
     * native binding cannot be safely assumed to preserve firmware clocks. */
    if (provider->drv) {device_put(provider);return -EBUSY;}
    struct firmware_provider_hold *hold=kmalloc(sizeof(*hold));
    if (!hold) {device_put(provider);return -ENOMEM;}
    int rc=device_add_dependency(consumer,provider);
    if (!rc) rc=device_add_resource_action(consumer,release_provider_hold,hold);
    if (!rc) {
        hold->consumer=consumer;hold->provider=provider;
        mutex_lock(&provider_holds_lock);
        hold->next=provider_holds;provider_holds=hold;
        mutex_unlock(&provider_holds_lock);
    } else kfree(hold);
    device_put(provider); /* The managed dependency owns the provider pin. */
    return rc;
}
int firmware_device_retain_resources(struct device *consumer) {
    if (!consumer || !fw_node_valid(&consumer->firmware_node)) return -EINVAL;
    const struct {const char *property,*cells;} references[]={
        {"clocks","#clock-cells"},{"resets","#reset-cells"},
        {"power-domains","#power-domain-cells"},
    };
    for (size_t p=0;p<sizeof(references)/sizeof(references[0]);p++) {
        for (size_t index=0;;index++) {
            fw_reference_t reference;
            int rc=fw_node_reference(&consumer->firmware_node,references[p].property,
                                     references[p].cells,index,&reference);
            if (rc==-ENOENT) break;
            if (rc) return rc;
            rc=retain_provider(consumer,&reference.node);
            if (rc) return rc;
        }
    }
    return 0;
}
int firmware_device_prepare(struct device *device) {
    if (provider_is_retained(device)) return -EPROBE_DEFER;
    firmware_device_t *owned;
    mutex_lock(&devices_lock);
    for (owned = devices; owned; owned = owned->next)
        if (&owned->platform.dev == device)
            break;
    mutex_unlock(&devices_lock);
    if (!owned)
        return 0;
    if (owned->resource_error)
        return owned->resource_error;
    for (size_t i = 0; i < owned->irq_count; i++) {
        fw_reference_t reference;
        uint32_t irq, flags;
        resource_t *resource = &device->res[owned->memory_count + i];
        *resource = (resource_t){0};
        int rc = fw_node_irq(&device->firmware_node, i, &reference);
        if (rc)
            return rc;
        rc = fw_irq_resolve(&reference, &irq, &flags);
        if (rc == -EPROBE_DEFER && device->drv && device->drv->irq_optional)
            continue;
        if (rc)
            return rc;
        *resource = (resource_t){
            .type = RES_IRQ, .start = irq, .end = irq, .flags = flags};
    }
    return 0;
}
int firmware_device_irq(struct device *device, size_t index) {
    if (!device || index > 0x7fffffffU) return -EINVAL;
    const resource_t *resource = device_get_resource(device, RES_IRQ, (int)index);
    if (resource) {
        if (resource->start != resource->end) return -EINVAL;
        if (resource->start >= PLATFORM_IRQ_MAX_LINES) return -ERANGE;
        return (int)resource->start;
    }
    if (!fw_node_valid(&device->firmware_node)) return -ENODEV;
    fw_reference_t reference;
    int rc = fw_node_irq(&device->firmware_node, index, &reference);
    if (rc) return rc == -ENOENT ? -ENODEV : rc;
    uint32_t irq, flags;
    rc = fw_irq_resolve(&reference, &irq, &flags);
    if (rc) return rc;
    return irq < PLATFORM_IRQ_MAX_LINES ? (int)irq : -ERANGE;
}
static int has_identity(const fw_node_t *node) {
    fw_property_t property;
    const char *names[] = {"compatible", "hardware-id", "acpi,hid", "acpi,cid"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        int rc = fw_node_property(node, names[i], &property);
        if (!rc && property.size)
            return 1;
        if (rc && rc != -ENOENT)
            return rc;
    }
    return 0;
}
static uint64_t firmware_hash_mix(uint64_t hash, uint64_t value) {
    hash ^= value;
    return hash * 1099511628211ULL;
}

/*
 * Count and fingerprint the resources a firmware node currently advertises.
 * The IRQ signature covers the reference (provider + cells), not the resolved
 * GSI: resolution happens in firmware_device_prepare() because it may defer.
 */
static int firmware_count_resources(const fw_node_t *node, size_t *memory_count,
                                    size_t *irq_count, int *resource_error,
                                    uint64_t *irq_signature) {
    *memory_count = 0;
    *irq_count = 0;
    *resource_error = 0;
    *irq_signature = 1469598103934665603ULL;
    fw_resource_t range;
    int rc;
    while (!(rc = fw_node_resource(node, *memory_count, &range)))
        (*memory_count)++;
    if (rc == -EOPNOTSUPP) {
        *resource_error = rc;
        *memory_count = 0;
    } else if (rc != -ENOENT) {
        /* ACPI firmware is hostile input: one device with a range or an
         * unparseable _CRS must not abort discovery for every other node.
         * Static/FDT trees stay strict so a malformed test tree still fails
         * closed and rolls back. */
        *resource_error = rc;
        kerr("[FIRMWARE] %s _CRS: %d; continuing\n",
             fw_node_name(node) ? fw_node_name(node) : "?", rc);
        if (!fw_node_source(node) || strcmp(fw_node_source(node), "acpi") != 0)
            return rc;
    }
    fw_reference_t reference;
    while (!(rc = fw_node_irq(node, *irq_count, &reference))) {
        *irq_signature = firmware_hash_mix(*irq_signature, reference.node.id);
        *irq_signature = firmware_hash_mix(*irq_signature, reference.count);
        for (size_t i = 0; i < reference.count &&
                           i < FW_REFERENCE_MAX_ARGS; i++)
            *irq_signature = firmware_hash_mix(*irq_signature,
                                                reference.args[i]);
        (*irq_count)++;
    }
    *irq_signature = firmware_hash_mix(*irq_signature, (uint64_t)(uint32_t)rc);
    if (rc == -EOPNOTSUPP) {
        *resource_error = rc;
        *irq_count = 0;
    } else if (rc != -ENOENT) {
        *resource_error = rc;
        kerr("[FIRMWARE] %s IRQ: %d; continuing\n",
             fw_node_name(node) ? fw_node_name(node) : "?", rc);
        if (!fw_node_source(node) || strcmp(fw_node_source(node), "acpi") != 0)
            return rc;
    }
    if (*memory_count > 0x7fffffffU ||
        *irq_count > 0x7fffffffU - *memory_count ||
        *memory_count + *irq_count > SIZE_MAX / sizeof(resource_t))
        return -EOVERFLOW;
    return 0;
}

static int firmware_build_resources(const fw_node_t *node,
                                    size_t memory_count, size_t irq_count,
                                    resource_t **out) {
    size_t total = memory_count + irq_count;
    resource_t *res = total ? kcalloc(total, sizeof(*res)) : NULL;
    if (total && !res)
        return -ENOMEM;
    for (size_t i = 0; i < memory_count; i++) {
        fw_resource_t range;
        int rc = fw_node_resource(node, i, &range);
        if (rc) {
            kfree(res);
            return rc;
        }
        res[i] = (resource_t){
            .type = range.type == FW_RESOURCE_IO ? RES_IOPORT : RES_MMIO,
            .start = range.address,
            .end = range.address + range.size - 1,
            .flags = range.flags,
            .name = range.name};
    }
    *out = res;
    return 0;
}

/* Keep the raw _CRS bytes so a notification that only changes interrupt
 * routing or resource descriptors is still detected even when the generic
 * memory-resource list looks identical. */
static int firmware_crs_snapshot(const fw_node_t *node, void **out,
                                 size_t *out_size) {
    *out = NULL;
    *out_size = 0;
    fw_property_t property;
    int rc = fw_node_property(node, "_CRS", &property);
    if (rc == -ENOENT || rc == -EOPNOTSUPP)
        return 0;
    if (rc)
        return rc;
    if (!property.size)
        return 0;
    void *copy = kmalloc(property.size);
    if (!copy)
        return -ENOMEM;
    memcpy(copy, property.data, property.size);
    *out = copy;
    *out_size = property.size;
    return 0;
}

static int firmware_crs_equal(const void *a, size_t a_size, const void *b,
                              size_t b_size) {
    if (!a || !b)
        return a == b && a_size == b_size;
    return a_size == b_size && !memcmp(a, b, a_size);
}

static int register_node(const fw_node_t *node, device_t *parent,
                         firmware_device_t **created) {
    device_t *existing = firmware_device_find(node);
    if (existing) {
        device_put(existing);
        return 0;
    }
    int rc = has_identity(node);
    if (rc <= 0)
        return rc;
    const char *type;
    if (!fw_node_read_string(node, "device_type", 0, &type) &&
        (!strcmp(type, "cpu") || !strcmp(type, "memory")))
        return 0;
    size_t memory_count = 0, irq_count = 0;
    int resource_error = 0;
    uint64_t irq_signature = 0;
    rc = firmware_count_resources(node, &memory_count, &irq_count,
                                  &resource_error, &irq_signature);
    if (rc)
        return rc;
    firmware_device_t *owned = kcalloc(1, sizeof(*owned));
    if (!owned)
        return -ENOMEM;
    owned->memory_count = memory_count;
    owned->irq_count = irq_count;
    owned->resource_error = resource_error;
    owned->irq_signature = irq_signature;
    device_t *dev = &owned->platform.dev;
    dev->name = fw_node_name(node);
    if (!dev->name) {
        kfree(owned);
        return -EINVAL;
    }
    dev->firmware_node = *node;
    dev->release = firmware_device_release;
    dev->parent = parent;
    dev->res_count = (int)(memory_count + irq_count);
    rc = firmware_build_resources(node, memory_count, irq_count, &dev->res);
    if (rc) {
        kfree(owned);
        return rc;
    }
    rc = firmware_crs_snapshot(node, &owned->crs_snapshot, &owned->crs_size);
    if (rc) {
        kfree(dev->res);
        kfree(owned);
        return rc;
    }
    /* Publish ownership before registration, since registration can probe. */
    mutex_lock(&devices_lock);
    owned->next = devices;
    devices = owned;
    mutex_unlock(&devices_lock);
    rc = platform_device_register(&owned->platform);
    if (!rc) {
        owned->transaction_next = *created;
        *created = owned;
        device_put(dev); /* Registry owns the published object. */
        return 0;
    }
    unlink_device(owned);
    kfree(dev->res);
    kfree(owned->crs_snapshot);
    kfree(owned);
    return rc;
}
static int walk(const fw_node_t *node, device_t *parent, unsigned depth,
                firmware_device_t **created) {
    if (depth > 64) {
        kerr("[FIRMWARE] %s: depth limit; skipping subtree\n",
             fw_node_name(node) ? fw_node_name(node) : "?");
        return 0;
    }
    int rc = fw_node_available(node);
    if (rc < 0) {
        kerr("[FIRMWARE] %s _STA: %d; skipping node\n",
             fw_node_name(node) ? fw_node_name(node) : "?", rc);
        return 0;
    }
    if (rc) {
        int rr = register_node(node, parent, created);
        if (rr < 0) {
            kerr("[FIRMWARE] %s register: %d; failing enumeration\n",
                 fw_node_name(node) ? fw_node_name(node) : "?", rr);
            return rr;
        }
    }
    rc = fw_node_children_available(node);
    if (rc < 0) {
        kerr("[FIRMWARE] %s children _STA: %d; skipping children\n",
             fw_node_name(node) ? fw_node_name(node) : "?", rc);
        return 0;
    }
    if (rc == 0)
        return 0;
    device_t *registered = firmware_device_find(node);
    if (registered)
        parent = registered;
    fw_node_t child, previous;
    int has_previous = 0;
    int child_rc = 0;
    while ((rc = fw_node_next_child(node, has_previous ? &previous : NULL,
                                    &child)) == 0) {
        previous = child;
        has_previous = 1;
        child_rc = walk(&child, parent, depth + 1, created);
        if (child_rc)
            break;
    }
    if (registered)
        device_put(registered);
    /* A child failure is structural for static/FDT trees and must roll the
     * whole enumeration back; `next_child` itself failing is a malformed
     * iterator, which is not worth panicking the machine over. */
    if (child_rc)
        return child_rc;
    if (rc != -ENOENT) {
        kerr("[FIRMWARE] %s next child: %d; continuing\n",
             fw_node_name(node) ? fw_node_name(node) : "?", rc);
        return 0;
    }
    return 0;
}

/* Borrowed lookup: the caller holds a reference to @dev, which keeps the
 * firmware_device_t allocation (and its list membership) alive. */
static firmware_device_t *firmware_owned_find(device_t *dev) {
    firmware_device_t *owned;
    mutex_lock(&devices_lock);
    for (owned = devices; owned; owned = owned->next)
        if (&owned->platform.dev == dev)
            break;
    mutex_unlock(&devices_lock);
    return owned;
}

static int firmware_memory_equal(const resource_t *old, size_t old_count,
                                 const resource_t *fresh,
                                 size_t fresh_count) {
    if (old_count != fresh_count)
        return 0;
    for (size_t i = 0; i < fresh_count; i++)
        if (old[i].type != fresh[i].type ||
            old[i].start != fresh[i].start ||
            old[i].end != fresh[i].end ||
            old[i].flags != fresh[i].flags)
            return 0;
    return 1;
}

/*
 * Replace a live firmware device's resource generation.  The driver is
 * unbound through the normal core teardown before its resource array changes,
 * then re-registered so probe() sees the new addresses/IRQs.  A failed remove
 * retains the old binding and generation; the next notification retries.
 */
static int firmware_refresh_one(const fw_node_t *node,
                                firmware_device_t *owned, int *changed) {
    size_t memory_count = 0, irq_count = 0;
    int resource_error = 0;
    uint64_t irq_signature = 0;
    int rc = firmware_count_resources(node, &memory_count, &irq_count,
                                      &resource_error, &irq_signature);
    if (rc)
        return rc;
    resource_t *fresh = NULL;
    rc = firmware_build_resources(node, memory_count, irq_count, &fresh);
    if (rc)
        return rc;
    void *fresh_crs = NULL;
    size_t fresh_crs_size = 0;
    rc = firmware_crs_snapshot(node, &fresh_crs, &fresh_crs_size);
    if (rc) {
        kfree(fresh);
        return rc;
    }
    device_t *dev = &owned->platform.dev;
    int differs =
        owned->memory_count != memory_count ||
        owned->irq_count != irq_count ||
        owned->resource_error != resource_error ||
        owned->irq_signature != irq_signature ||
        !firmware_memory_equal(dev->res, owned->memory_count, fresh,
                               memory_count) ||
        !firmware_crs_equal(owned->crs_snapshot, owned->crs_size, fresh_crs,
                            fresh_crs_size);
    if (!differs) {
        kfree(fresh);
        kfree(fresh_crs);
        return 0;
    }

    rc = device_unregister(dev);
    if (rc) {
        kfree(fresh);
        kfree(fresh_crs);
        return rc;
    }
    resource_t *old_res = dev->res;
    void *old_crs = owned->crs_snapshot;
    dev->res = fresh;
    dev->res_count = (int)(memory_count + irq_count);
    owned->memory_count = memory_count;
    owned->irq_count = irq_count;
    owned->resource_error = resource_error;
    owned->irq_signature = irq_signature;
    owned->crs_snapshot = fresh_crs;
    owned->crs_size = fresh_crs_size;
    rc = device_register(dev);
    if (!rc && !dev->drv)
        driver_manager_device_added(dev);
    kfree(old_res);
    kfree(old_crs);
    if (!rc)
        (*changed)++;
    return rc;
}

/*
 * Walk a notified firmware subtree.  Existing devices whose _STA became
 * unavailable are unregistered, newly available ones are registered (even if
 * an earlier boot skipped them), and changed resources trigger a rebind.
 * ACPI permits functioning children below a non-present parent, so the walk
 * descends regardless of the parent's _STA.
 */
static int firmware_refresh_node(const fw_node_t *node, device_t *fallback_parent,
                                 unsigned depth, int *changed) {
    if (depth > 64) {
        kerr("[FIRMWARE] %s: refresh depth limit; skipping subtree\n",
             fw_node_name(node) ? fw_node_name(node) : "?");
        return 0;
    }
    device_t *existing = firmware_device_find(node);
    int avail = fw_node_available(node);
    if (avail < 0) {
        kwarn("[FIRMWARE] %s _STA: %d; retaining current device\n",
              fw_node_name(node) ? fw_node_name(node) : "?", avail);
    } else if (!avail) {
        if (existing) {
            int rc = device_hotplug(existing, BUS_EVENT_REMOVE);
            if (rc) {
                kwarn("[FIRMWARE] %s remove: %d; retained\n",
                      fw_node_name(node) ? fw_node_name(node) : "?", rc);
            } else {
                (*changed)++;
                device_put(existing);
                existing = NULL;
            }
        }
    } else if (!existing) {
        firmware_device_t *created = NULL;
        int rc = register_node(node, fallback_parent, &created);
        if (rc < 0) {
            kwarn("[FIRMWARE] %s hot-add: %d\n",
                  fw_node_name(node) ? fw_node_name(node) : "?", rc);
        } else if (created) {
            (*changed)++;
            existing = firmware_device_find(node);
            if (existing && !existing->drv)
                driver_manager_device_added(existing);
        }
    } else {
        firmware_device_t *owned = firmware_owned_find(existing);
        if (owned) {
            int rc = firmware_refresh_one(node, owned, changed);
            if (rc)
                kwarn("[FIRMWARE] %s resource refresh: %d; retained\n",
                      fw_node_name(node) ? fw_node_name(node) : "?", rc);
        }
    }

    device_t *child_parent = existing ? existing : fallback_parent;
    fw_node_t child, previous;
    int has_previous = 0;
    int rc;
    while ((rc = fw_node_next_child(node, has_previous ? &previous : NULL,
                                    &child)) == 0) {
        previous = child;
        has_previous = 1;
        int child_rc =
            firmware_refresh_node(&child, child_parent, depth + 1, changed);
        if (child_rc)
            kwarn("[FIRMWARE] %s child refresh: %d; continuing\n",
                  fw_node_name(node) ? fw_node_name(node) : "?", child_rc);
    }
    if (rc != -ENOENT)
        kwarn("[FIRMWARE] %s next child: %d; refresh incomplete\n",
              fw_node_name(node) ? fw_node_name(node) : "?", rc);
    if (existing)
        device_put(existing);
    return 0;
}

int firmware_device_refresh(const fw_node_t *root) {
    if (!fw_node_valid(root))
        return -EINVAL;
    device_t *parent = NULL;
    fw_node_t parent_node;
    if (!fw_node_parent(root, &parent_node))
        parent = firmware_device_find(&parent_node);
    int changed = 0;
    int rc = firmware_refresh_node(root, parent, 0, &changed);
    if (parent)
        device_put(parent);
    if (rc)
        return rc;
    if (changed)
        klog_event(KLOG_INFO, "FIRMWARE", "%s: %d device change(s) from notification\n",
                   fw_node_source(root), changed);
    return changed;
}

/* Remove firmware devices whose _STA now reports absent.  The caller has
 * already refreshed the ACPI records, and PCIe removal is handled separately
 * by pci_rescan(); this covers dock/tablet/hot-removed non-PCI devices. */
void firmware_device_prune_absent(void)
{
    size_t count = 0;
    mutex_lock(&devices_lock);
    for (firmware_device_t *owned = devices; owned; owned = owned->next)
        count++;
    if (!count) {
        mutex_unlock(&devices_lock);
        return;
    }
    device_t **snapshot = kmalloc(count * sizeof(*snapshot));
    if (!snapshot) {
        mutex_unlock(&devices_lock);
        return;
    }
    size_t used = 0;
    for (firmware_device_t *owned = devices; owned && used < count;
         owned = owned->next)
        if (device_get(&owned->platform.dev))
            snapshot[used++] = &owned->platform.dev;
    mutex_unlock(&devices_lock);

    for (size_t i = 0; i < used; i++) {
        device_t *dev = snapshot[i];
        if (!device_is_registered(dev))
            continue;
        int available = fw_node_available(&dev->firmware_node);
        if (available != 0)
            continue;
        int rc = device_unregister(dev);
        if (rc)
            klog_event(KLOG_WARN, "FIRMWARE", "%s remove failed: %d; binding retained\n",
                       dev->name ? dev->name : "?", rc);
        else
            klog_event(KLOG_INFO, "FIRMWARE", "%s removed (_STA absent)\n",
                       dev->name ? dev->name : "?");
    }
    for (size_t i = 0; i < used; i++)
        device_put(snapshot[i]);
    kfree(snapshot);
}

/* Apply a refreshed _CRS to devices that are not currently bound.  A bound
 * driver owns its parsed resource view; changing it underneath the driver
 * would require a full rebind, so the old copy is retained and logged. */
void firmware_device_refresh_resources(void)
{
    size_t count = 0;
    mutex_lock(&devices_lock);
    for (firmware_device_t *owned = devices; owned; owned = owned->next)
        count++;
    if (!count) {
        mutex_unlock(&devices_lock);
        return;
    }
    device_t **snapshot = kmalloc(count * sizeof(*snapshot));
    if (!snapshot) {
        mutex_unlock(&devices_lock);
        return;
    }
    size_t used = 0;
    for (firmware_device_t *owned = devices; owned && used < count;
         owned = owned->next) {
        if (!device_get(&owned->platform.dev))
            continue;
        snapshot[used++] = &owned->platform.dev;
    }
    mutex_unlock(&devices_lock);

    for (size_t d = 0; d < used; d++) {
        device_t *dev = snapshot[d];
        if (dev->drv || device_is_stopping(dev))
            continue;
        mutex_lock(&dev->lifecycle_lock);
        if (dev->drv) {
            mutex_unlock(&dev->lifecycle_lock);
            continue;
        }
        const fw_node_t *node = &dev->firmware_node;
        size_t memory_count = 0, irq_count = 0;
        fw_resource_t range;
        fw_reference_t reference;
        int count_rc;
        while ((count_rc = fw_node_resource(node, memory_count, &range)) == 0)
            memory_count++;
        if (count_rc != -ENOENT) {
            mutex_unlock(&dev->lifecycle_lock);
            continue;
        }
        while ((count_rc = fw_node_irq(node, irq_count, &reference)) == 0)
            irq_count++;
        if (count_rc != -ENOENT) {
            mutex_unlock(&dev->lifecycle_lock);
            continue;
        }
        if (memory_count > 0x7fffffffU || irq_count > 0x7fffffffU - memory_count ||
            memory_count + irq_count > SIZE_MAX / sizeof(resource_t)) {
            mutex_unlock(&dev->lifecycle_lock);
            continue;
        }
        resource_t *fresh = kcalloc(memory_count + irq_count, sizeof(*fresh));
        if (!fresh) {
            mutex_unlock(&dev->lifecycle_lock);
            continue;
        }
        int read_error = 0;
        for (size_t i = 0; i < memory_count; i++) {
            if (fw_node_resource(node, i, &range)) {
                read_error = 1;
                break;
            }
            fresh[i] = (resource_t){
                .type = range.type == FW_RESOURCE_IO ? RES_IOPORT : RES_MMIO,
                .start = range.address,
                .end = range.address + range.size - 1,
                .flags = range.flags,
                .name = range.name,
            };
        }
        if (read_error) {
            kfree(fresh);
            mutex_unlock(&dev->lifecycle_lock);
            continue;
        }
        bool changed = dev->res_count != (int)(memory_count + irq_count);
        for (size_t i = 0; !changed && i < memory_count; i++)
            changed = dev->res[i].type != fresh[i].type ||
                      dev->res[i].start != fresh[i].start ||
                      dev->res[i].end != fresh[i].end ||
                      dev->res[i].flags != fresh[i].flags;
        if (!changed) {
            kfree(fresh);
            mutex_unlock(&dev->lifecycle_lock);
            continue;
        }
        kfree(dev->res);
        dev->res = fresh;
        dev->res_count = (int)(memory_count + irq_count);
        /* IRQ entries are zeroed and materialized by firmware_device_prepare()
         * on the next probe, exactly like a freshly registered device. */
        klog_event(KLOG_INFO, "FIRMWARE", "%s: _CRS refreshed (%zu mem, %zu irq)\n",
                   dev->name ? dev->name : "?", memory_count, irq_count);
        mutex_unlock(&dev->lifecycle_lock);
    }
    for (size_t d = 0; d < used; d++)
        device_put(snapshot[d]);
    kfree(snapshot);
}

int firmware_device_enumerate(const fw_node_t *root) {
    if (!fw_node_valid(root))
        return -EINVAL;
    driver_discovery_begin();
    fw_irq_domain_t *created;
    int rc = firmware_irq_domains_prepare(root, &created);
    if (rc) {
        driver_discovery_end();
        return rc;
    }
    int before = driver_device_count();
    firmware_device_t *discovered = NULL;
    rc = walk(root, NULL, 0, &discovered);
    if (rc) {
        /* Children were prepended after parents. Roll back in reverse order
         * while discovery still prevents probes and their side effects. */
        firmware_device_t *owned = discovered;
        while (owned) {
            firmware_device_t *next = owned->transaction_next;
            device_unregister(&owned->platform.dev);
            owned = next;
        }
        firmware_irq_domains_abort(created);
    }
    driver_discovery_end();
    if (rc) {
        klog_event(KLOG_ERR, "FIRMWARE", "%s enumeration failed at %d registered devices: %d\n",
                   fw_node_source(root), driver_device_count() - before, rc);
        return rc;
    }
    int count = driver_device_count() - before;
    klog_event(KLOG_INFO, "FIRMWARE", "%s: %d devices discovered\n", fw_node_source(root),
               count);
    return count;
}
