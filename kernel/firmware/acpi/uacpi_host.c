#include "firmware/acpi.h"
#include "core/errno.h"
#ifdef CONFIG_UACPI
#include "core/defs.h"
#include "core/sync.h"
#include "firmware/device.h"
#include "mm/slab.h"
#include "core/string.h"
#include "core/stdio.h"
#include "firmware/device.h"
#include "drivers/bus/pci_bus.h"
#include "drivers/bus/pci_hal.h"
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include <uacpi/resources.h>
#include <uacpi/notify.h>
#include <uacpi/event.h>
#include <uacpi/sleep.h>
#include <uacpi/notify.h>
#include <uacpi/kernel_api.h>

struct acpi_irq {
    uint32_t number, flags;
};

/*
 * Resource fields are replaced as a unit by runtime _CRS re-evaluation.  A
 * per-record spinlock guards the pointers/counts and every firmware-node
 * accessor copies out under it.  The raw uacpi_resources object exposed by
 * the _CRS property is retained for the namespace lifetime because that ABI
 * returns a borrowed pointer and cannot tell us when the caller is done.
 */
typedef struct acpi_node_record {
    struct acpi_node_record *all_next, *parent, *first_child, *last_child,
        *next;
    uacpi_namespace_node *handle;
    char name[5];
    uacpi_namespace_node_info *info;
    uacpi_resources *crs;
    fw_resource_t *resources;
    struct acpi_irq *irqs;
    size_t resource_count, irq_count;
    char *cid;
    size_t cid_size;
    uint32_t sta;
    uint32_t i2c_address, i2c_speed, hid_desc_register;
    uacpi_namespace_node *gpio_attention;
    uint16_t gpio_pin;
    uint8_t gpio_active_low;
    int hid_desc_error;
    int sta_error, crs_error;
    spinlock_t state_lock;
} acpi_node_record_t;
static acpi_context_t active_context;
static acpi_node_record_t *records, *root_record;
static int namespace_state, snapshot_error;
static uint32_t tpm2_start_method;
static int tpm2_method_valid;
static const fw_node_ops_t acpi_ops;

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr *out) {
    if (!out || !active_context.rsdp)
        return UACPI_STATUS_NOT_FOUND;
    *out = active_context.rsdp;
    return UACPI_STATUS_OK;
}
void *uacpi_kernel_map(uacpi_phys_addr pa, uacpi_size size) {
    if (!active_context.mapper.map || !size || size - 1 > ~(uint64_t)0 - pa)
        return UACPI_MAP_FAILED;
    const void *p =
        active_context.mapper.map(active_context.mapper.opaque, pa, size);
    if (!p && active_context.mapper.map_region)
        p = active_context.mapper.map_region(active_context.mapper.opaque, pa,
                                             size);
    return p ? (void *)p : UACPI_MAP_FAILED;
}
void uacpi_kernel_unmap(void *ptr, uacpi_size size) {
    if (ptr && ptr != UACPI_MAP_FAILED && active_context.mapper.unmap)
        active_context.mapper.unmap(active_context.mapper.opaque, ptr, size);
}
void uacpi_kernel_log(uacpi_log_level level, const uacpi_char *text) {
    (void)level;
    printf("[uACPI] %s", text);
}
static int error(uacpi_status status) {
    if (status == UACPI_STATUS_OK)
        return 0;
    if (status == UACPI_STATUS_NOT_FOUND)
        return -ENOENT;
    if (status == UACPI_STATUS_OUT_OF_MEMORY)
        return -ENOMEM;
    return -EINVAL;
}
static fw_node_t node_for(acpi_node_record_t *r) {
    return (fw_node_t){&acpi_ops, r, (uint64_t)(uintptr_t)r->handle};
}
static acpi_node_record_t *record_for(const fw_node_t *n) {
    return n && n->ops == &acpi_ops ? (acpi_node_record_t *)n->context : NULL;
}
static acpi_node_record_t *record_find(uacpi_namespace_node *handle) {
    for (acpi_node_record_t *r = records; r; r = r->all_next)
        if (r->handle == handle)
            return r;
    return NULL;
}
static acpi_node_record_t *record_add(uacpi_namespace_node *handle) {
    if (!handle)
        return NULL;
    if (uacpi_namespace_node_depth(handle) > 64) {
        snapshot_error = -E2BIG;
        return NULL;
    }
    acpi_node_record_t *r = record_find(handle);
    if (r)
        return r;
    acpi_node_record_t *parent =
        record_add(uacpi_namespace_node_parent(handle));
    if (snapshot_error)
        return NULL;
    r = kmalloc(sizeof(*r));
    if (!r) {
        snapshot_error = -ENOMEM;
        return NULL;
    }
    memset(r, 0, sizeof(*r));
    spin_init(&r->state_lock);
    r->handle = handle;
    r->parent = parent;
    uacpi_object_name name = uacpi_namespace_node_name(handle);
    memcpy(r->name, name.text, 4);
    r->all_next = records;
    records = r;
    r->sta = 0xf;
    r->hid_desc_error = -ENOENT;
    if (parent) {
        if (parent->last_child)
            parent->last_child->next = r;
        else
            parent->first_child = r;
        parent->last_child = r;
    }
    return r;
}
static int append_resource(acpi_node_record_t *r, enum fw_resource_type type,
                           uint64_t address, uint64_t length) {
    if (!length || length - 1 > ~(uint64_t)0 - address)
        return -EINVAL;
    if (r->resource_count >= 256)
        return 0;
    size_t bytes = (r->resource_count + 1) * sizeof(*r->resources);
    fw_resource_t *new = kmalloc(bytes);
    if (!new)
        return -ENOMEM;
    if (r->resources)
        memcpy(new, r->resources, bytes - sizeof(*new));
    new[r->resource_count++] =
        (fw_resource_t){type, address, length, 0, "_CRS"};
    kfree(r->resources);
    r->resources = new;
    return 0;
}
static int append_irq(acpi_node_record_t *r, uint32_t number,
                      unsigned triggering, unsigned polarity) {
    if (polarity > 1 || triggering > 1)
        return -EINVAL;
    if (r->irq_count >= 256)
        return 0;
    size_t bytes = (r->irq_count + 1) * sizeof(*r->irqs);
    struct acpi_irq *new = kmalloc(bytes);
    if (!new)
        return -ENOMEM;
    if (r->irqs)
        memcpy(new, r->irqs, bytes - sizeof(*new));
    unsigned flags = triggering == UACPI_TRIGGERING_EDGE ? (polarity ? 2 : 1)
                                                         : (polarity ? 8 : 4);
    new[r->irq_count++] = (struct acpi_irq){number, flags};
    kfree(r->irqs);
    r->irqs = new;
    return 0;
}
static int address_resource(acpi_node_record_t *r,
                            const uacpi_resource_address_common *c,
                            uint64_t min, uint64_t max, uint64_t translation,
                            uint64_t len) {
    if (c->direction == UACPI_PRODUCER || c->type == UACPI_RANGE_BUS)
        return 0;
    if (c->type != UACPI_RANGE_MEMORY && c->type != UACPI_RANGE_IO)
        return 0;
    /*
     * A range descriptor is not one CPU resource.  Real laptop PCI root
     * bridges publish QWord/DWord memory ranges with min != max and the
     * fixed-address flags clear; the old -EINVAL here poisoned the bridge's
     * _CRS and aborted the whole firmware enumeration before VFS.  Keep the
     * raw _CRS for the device driver and skip the range in the generic
     * resource list.
     */
    if (!c->fixed_min_address || !c->fixed_max_address || min != max)
        return 0;
    if (!len)
        len = 1;
    if (translation > ~(uint64_t)0 - min ||
        len - 1 > ~(uint64_t)0 - (min + translation))
        return 0;
    return append_resource(
        r, c->type == UACPI_RANGE_IO ? FW_RESOURCE_IO : FW_RESOURCE_MEMORY,
        min + translation, len);
}
static uacpi_iteration_decision resource_snapshot(void *opaque,
                                                  uacpi_resource *res) {
    acpi_node_record_t *r = opaque;
    int rc = 0;
    switch (res->type) {
        case UACPI_RESOURCE_TYPE_IO:
            if (res->io.minimum != res->io.maximum)
                break;
            rc = append_resource(r, FW_RESOURCE_IO, res->io.minimum,
                                 res->io.length);
            break;
        case UACPI_RESOURCE_TYPE_FIXED_IO:
            rc = append_resource(r, FW_RESOURCE_IO, res->fixed_io.address,
                                 res->fixed_io.length);
            break;
        case UACPI_RESOURCE_TYPE_MEMORY24:
            if (res->memory24.minimum != res->memory24.maximum)
                break;
            rc = append_resource(r, FW_RESOURCE_MEMORY,
                                 (uint64_t)res->memory24.minimum << 8,
                                 (uint64_t)res->memory24.length << 8);
            break;
        case UACPI_RESOURCE_TYPE_MEMORY32:
            if (res->memory32.minimum != res->memory32.maximum)
                break;
            rc = append_resource(r, FW_RESOURCE_MEMORY, res->memory32.minimum,
                                 res->memory32.length);
            break;
        case UACPI_RESOURCE_TYPE_FIXED_MEMORY32:
            rc = append_resource(r, FW_RESOURCE_MEMORY,
                                 res->fixed_memory32.address,
                                 res->fixed_memory32.length);
            break;
#define ADDRESS_CASE(bits, member)                                             \
    case UACPI_RESOURCE_TYPE_ADDRESS##bits:                                    \
        rc = address_resource(                                                 \
            r, &res->member.common, res->member.minimum, res->member.maximum,  \
            res->member.translation_offset, res->member.address_length);       \
        break
            ADDRESS_CASE(16, address16);
            ADDRESS_CASE(32, address32);
            ADDRESS_CASE(64, address64);
            ADDRESS_CASE(64_EXTENDED, address64_extended);
#undef ADDRESS_CASE
        case UACPI_RESOURCE_TYPE_IRQ:
            for (unsigned i = 0; !rc && i < res->irq.num_irqs; i++)
                rc = append_irq(r, res->irq.irqs[i], res->irq.triggering,
                                res->irq.polarity);
            break;
        case UACPI_RESOURCE_TYPE_EXTENDED_IRQ:
            if (res->extended_irq.direction == UACPI_PRODUCER)
                break;
            if (res->extended_irq.source.length)
                break;
            for (unsigned i = 0; !rc && i < res->extended_irq.num_irqs; i++)
                rc = append_irq(r, res->extended_irq.irqs[i],
                                res->extended_irq.triggering,
                                res->extended_irq.polarity);
            break;
        case UACPI_RESOURCE_TYPE_SERIAL_I2C_CONNECTION:
            if (!r->i2c_address &&
                res->i2c_connection.addressing_mode == UACPI_I2C_7BIT &&
                res->i2c_connection.slave_address <= 0x7f) {
                r->i2c_address = res->i2c_connection.slave_address;
                r->i2c_speed = res->i2c_connection.connection_speed;
            }
            break;
        case UACPI_RESOURCE_TYPE_GPIO_CONNECTION: {
            const uacpi_resource_gpio_connection *gpio = &res->gpio_connection;
            if (r->gpio_attention ||
                gpio->type != UACPI_GPIO_CONNECTION_INTERRUPT ||
                gpio->direction != UACPI_CONSUMER ||
                gpio->intr.triggering != UACPI_TRIGGERING_LEVEL ||
                gpio->intr.polarity > UACPI_POLARITY_ACTIVE_LOW ||
                gpio->pin_table_length != 1 || !gpio->source.length)
                break;
            uacpi_namespace_node *provider;
            if (!uacpi_namespace_node_resolve_from_aml_namepath(
                    r->handle, gpio->source.string, &provider)) {
                r->gpio_attention = provider;
                r->gpio_pin = gpio->pin_table[0];
                r->gpio_active_low = gpio->intr.polarity == UACPI_POLARITY_ACTIVE_LOW;
            }
            break;
        }
        /* The remaining connection descriptors are not CPU resources. */
        case UACPI_RESOURCE_TYPE_SERIAL_SPI_CONNECTION:
        case UACPI_RESOURCE_TYPE_SERIAL_UART_CONNECTION:
        case UACPI_RESOURCE_TYPE_SERIAL_CSI2_CONNECTION:
        case UACPI_RESOURCE_TYPE_PIN_FUNCTION:
        case UACPI_RESOURCE_TYPE_PIN_CONFIGURATION:
        case UACPI_RESOURCE_TYPE_PIN_GROUP:
        case UACPI_RESOURCE_TYPE_PIN_GROUP_FUNCTION:
        case UACPI_RESOURCE_TYPE_PIN_GROUP_CONFIGURATION:
        case UACPI_RESOURCE_TYPE_GENERIC_REGISTER:
            break;
        case UACPI_RESOURCE_TYPE_END_TAG:
        case UACPI_RESOURCE_TYPE_VENDOR_SMALL:
        case UACPI_RESOURCE_TYPE_VENDOR_LARGE:
            break;
        default:
            /* Unknown descriptor: keep it in the decoded _CRS, do not poison the
             * device's whole resource list. */
            break;
    }
    if (rc)
        r->crs_error = rc;
    return rc ? UACPI_ITERATION_DECISION_BREAK
              : UACPI_ITERATION_DECISION_CONTINUE;
}

static int record_matches(acpi_node_record_t *r, const char *id);

static int hid_descriptor_register(acpi_node_record_t *r)
{
    /* HID-over-I2C _DSM, revision 1, function 1. UUID in ACPI byte order. */
    static const uint8_t guid[] = {
        0xf7, 0xf6, 0xdf, 0x3c, 0x67, 0x42, 0x55, 0x45,
        0xad, 0x05, 0xb3, 0x0a, 0x3d, 0x89, 0x38, 0xde,
    };
    uacpi_object *args[] = {
        uacpi_object_create_buffer((uacpi_data_view){
            .const_bytes = guid, .length = sizeof(guid),
        }),
        uacpi_object_create_integer(1),
        uacpi_object_create_integer(1),
        uacpi_object_create_package((uacpi_object_array){0}),
    };
    uint64_t value;
    int rc = -ENOMEM;
    if (args[0] && args[1] && args[2] && args[3]) {
        uacpi_object_array params = {.objects = args, .count = ARRAY_SIZE(args)};
        rc = error(uacpi_eval_integer(r->handle, "_DSM", &params, &value));
        if (!rc) {
            if (value > 0xffffU)
                rc = -EINVAL;
            else
                r->hid_desc_register = (uint32_t)value;
        }
    }
    for (size_t i = 0; i < ARRAY_SIZE(args); i++)
        uacpi_object_unref(args[i]);
    return rc;
}

/*
 * Fill all runtime-evaluated fields of @r from @node.  @r may be a scratch
 * record that has never been linked into the namespace tree; only the state
 * fields and handle are consumed here.  Metadata (_HID/_CID/_UID/_ADR) is
 * immutable for a namespace node and therefore fetched only once.
 */
static int fill_record(acpi_node_record_t *r, uacpi_namespace_node *node,
                       int fetch_info) {
    if (!r || !node)
        return -EINVAL;
    r->handle = node;
    if (fetch_info && !r->info) {
        uacpi_status status = uacpi_get_namespace_node_info(node, &r->info);
        if (status)
            return error(status);
        size_t cid_size = 0;
        for (unsigned i = 0; i < r->info->cid.num_ids; i++) {
            if (r->info->cid.ids[i].size > ~(size_t)0 - cid_size)
                return -E2BIG;
            cid_size += r->info->cid.ids[i].size;
        }
        if (cid_size) {
            r->cid = kmalloc(cid_size);
            if (!r->cid)
                return -ENOMEM;
            r->cid_size = cid_size;
            size_t off = 0;
            for (unsigned i = 0; i < r->info->cid.num_ids; i++) {
                uacpi_id_string *id = &r->info->cid.ids[i];
                memcpy(r->cid + off, id->value, id->size);
                off += id->size;
            }
        }
    }
    r->sta_error = error(uacpi_eval_sta(node, &r->sta));
    if (r->sta_error || !(r->sta & (1U | 8U)) || !(r->sta & 1U))
        return 0;
    uacpi_status status = uacpi_get_current_resources(node, &r->crs);
    if (status != UACPI_STATUS_NOT_FOUND) {
        r->crs_error = error(status);
        if (!status) {
            status = uacpi_for_each_resource(r->crs, resource_snapshot, r);
            if (status)
                r->crs_error = error(status);
        }
    }
    if (r->i2c_address && record_matches(r, "PNP0C50"))
        r->hid_desc_error = hid_descriptor_register(r);
    return 0;
}

static uacpi_iteration_decision
snapshot(void *opaque, uacpi_namespace_node *node, uacpi_u32 depth) {
    (void)opaque;
    (void)depth;
    acpi_node_record_t *r = record_add(node);
    if (!r)
        return UACPI_ITERATION_DECISION_BREAK;
    int rc = fill_record(r, node, 1);
    if (rc) {
        snapshot_error = rc;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    if (r->sta_error || !(r->sta & (1U | 8U)))
        return UACPI_ITERATION_DECISION_NEXT_PEER;
    return UACPI_ITERATION_DECISION_CONTINUE;
}



static const char *node_name(const fw_node_t *n) {
    return record_for(n)->name;
}
static int parent(const fw_node_t *n, fw_node_t *out) {
    acpi_node_record_t *r = record_for(n);
    if (!r || !out)
        return -EINVAL;
    if (!r->parent)
        return -ENOENT;
    *out = node_for(r->parent);
    return 0;
}
static int next_child(const fw_node_t *n, const fw_node_t *prev,
                      fw_node_t *out) {
    acpi_node_record_t *r = record_for(n), *p = record_for(prev);
    if (!r || !out || (prev && (!p || p->parent != r)))
        return -EINVAL;
    r = prev ? p->next : r->first_child;
    if (!r)
        return -ENOENT;
    *out = node_for(r);
    return 0;
}
static int record_matches(acpi_node_record_t *r, const char *id) {
    if (!r || !r->info || !id)
        return 0;
    if (r->info->hid.value && !strcmp(r->info->hid.value, id))
        return 1;
    for (unsigned i = 0; i < r->info->cid.num_ids; i++)
        if (!strcmp(r->info->cid.ids[i].value, id))
            return 1;
    return 0;
}
static int property(const fw_node_t *n, const char *name, fw_property_t *out) {
    acpi_node_record_t *r = record_for(n);
    if (!r || !out || !name)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&r->state_lock);
    int sta_error = r->sta_error, crs_error = r->crs_error;
    int hid_desc_error = r->hid_desc_error;
    uint32_t i2c_address = r->i2c_address, i2c_speed = r->i2c_speed;
    uacpi_resources *crs = r->crs;
    const void *data = NULL;
    size_t size = 0;
    if (!strcmp(name, "acpi,sta") || !strcmp(name, "_STA")) {
        if (sta_error) {
            spin_unlock_irqrestore(&r->state_lock, flags);
            return sta_error;
        }
        /*
         * The property ABI is pointer-based.  `sta` and the I2C scalars are
         * naturally aligned 32-bit values replaced under this lock, so a
         * caller that copies immediately observes one complete generation.
         */
        data = &r->sta;
        size = sizeof(r->sta);
    } else if (!strcmp(name, "acpi,tpm2-start-method") && tpm2_method_valid &&
               record_matches(r, "MSFT0101")) {
        data = &tpm2_start_method;
        size = sizeof(tpm2_start_method);
    } else if (!strcmp(name, "acpi,i2c-address") && i2c_address) {
        data = &r->i2c_address;
        size = sizeof(r->i2c_address);
    } else if (!strcmp(name, "acpi,i2c-speed") && i2c_speed) {
        data = &r->i2c_speed;
        size = sizeof(r->i2c_speed);
    } else if (!strcmp(name, "acpi,hid-descriptor-register")) {
        if (hid_desc_error) {
            spin_unlock_irqrestore(&r->state_lock, flags);
            return hid_desc_error;
        }
        data = &r->hid_desc_register;
        size = sizeof(r->hid_desc_register);
    } else if (r->info) {
        if ((!strcmp(name, "acpi,hid") || !strcmp(name, "_HID") ||
             !strcmp(name, "hardware-id")) &&
            r->info->hid.value) {
            data = r->info->hid.value;
            size = r->info->hid.size;
        } else if (!strcmp(name, "acpi,cid") || !strcmp(name, "_CID")) {
            data = r->cid;
            size = r->cid_size;
        } else if ((!strcmp(name, "acpi,uid") || !strcmp(name, "_UID")) &&
                   r->info->uid.value) {
            data = r->info->uid.value;
            size = r->info->uid.size;
        } else if ((!strcmp(name, "acpi,adr") || !strcmp(name, "_ADR")) &&
                   (r->info->flags & UACPI_NS_NODE_INFO_HAS_ADR)) {
            data = &r->info->adr;
            size = sizeof(r->info->adr);
        } else if (!strcmp(name, "_CRS") && crs) {
            if (crs_error) {
                spin_unlock_irqrestore(&r->state_lock, flags);
                return crs_error;
            }
            data = crs->entries;
            size = crs->length;
        }
    }
    spin_unlock_irqrestore(&r->state_lock, flags);
    if (!data || !size)
        return -ENOENT;
    *out = (fw_property_t){data, size, FW_ORDER_NATIVE};
    return 0;
}
static int reference(const fw_node_t *n, const char *name, const char *cells,
                     size_t index, fw_reference_t *out) {
    acpi_node_record_t *r = record_for(n);
    if (!r || !name || !out)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&r->state_lock);
    uint32_t i2c_address = r->i2c_address;
    uacpi_namespace_node *attention = r->gpio_attention;
    uint16_t pin = r->gpio_pin;
    uint8_t active_low = r->gpio_active_low;
    spin_unlock_irqrestore(&r->state_lock, flags);
    if (!cells || strcmp(cells, "#gpio-cells") || index ||
        strcmp(name, "acpi,gpio-attention") || !i2c_address || !attention)
        return -ENOENT;
    acpi_node_record_t *provider = record_find(attention);
    if (!provider)
        return -ENOENT;
    uint64_t pflags = spin_lock_irqsave(&provider->state_lock);
    int sta_error = provider->sta_error;
    uint32_t sta = provider->sta;
    spin_unlock_irqrestore(&provider->state_lock, pflags);
    if (sta_error || (sta & 3U) != 3U)
        return -ENOENT;
    *out = (fw_reference_t){.node = node_for(provider), .count = 2,
                            .args = {pin, active_low}};
    return 0;
}
static int resource(const fw_node_t *n, size_t index, fw_resource_t *out) {
    acpi_node_record_t *r = record_for(n);
    if (!r || !out)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&r->state_lock);
    int rc = r->crs_error;
    if (!rc && index >= r->resource_count)
        rc = -ENOENT;
    if (!rc)
        *out = r->resources[index];
    spin_unlock_irqrestore(&r->state_lock, flags);
    return rc;
}
static int irq(const fw_node_t *n, size_t index, fw_reference_t *out) {
    acpi_node_record_t *r = record_for(n);
    if (!r || !out)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&r->state_lock);
    int rc = r->crs_error;
    if (!rc && index >= r->irq_count)
        rc = -ENOENT;
    if (!rc)
        *out = (fw_reference_t){.node = node_for(root_record),
                                .count = 2,
                                .args = {r->irqs[index].number,
                                         r->irqs[index].flags}};
    spin_unlock_irqrestore(&r->state_lock, flags);
    return rc;
}
static int available(const fw_node_t *n) {
    acpi_node_record_t *r = record_for(n);
    if (!r)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&r->state_lock);
    int rc = r->sta_error ? r->sta_error : (r->sta & 3U) == 3U;
    spin_unlock_irqrestore(&r->state_lock, flags);
    return rc;
}
static int children_available(const fw_node_t *n) {
    acpi_node_record_t *r = record_for(n);
    if (!r)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&r->state_lock);
    int rc = r->sta_error ? r->sta_error : !!(r->sta & (1U | 8U));
    spin_unlock_irqrestore(&r->state_lock, flags);
    return rc;
}
static int match_id(const fw_node_t *n, const char *id) {
    return record_matches(record_for(n), id);
}

static int resource_equal(const fw_resource_t *a, const fw_resource_t *b) {
    return a->type == b->type && a->address == b->address &&
           a->size == b->size && a->flags == b->flags;
}
static int irq_equal(const struct acpi_irq *a, const struct acpi_irq *b) {
    return a->number == b->number && a->flags == b->flags;
}
static int crs_equal(const uacpi_resources *a, const uacpi_resources *b) {
    if (!a || !b)
        return a == b;
    return a->length == b->length &&
           !memcmp(a->entries, b->entries, a->length);
}

/*
 * Re-evaluate one record into a scratch state, compare it with the published
 * generation, and only then swap the raw arrays under the record lock.  A
 * changed _CRS also marks the device for a firmware-layer replace/rebind so
 * drivers cannot keep mapping an aperture the firmware has moved.
 */
static int refresh_record(acpi_node_record_t *r, int *changed) {
    acpi_node_record_t fresh;
    memset(&fresh, 0, sizeof(fresh));
    fresh.handle = r->handle;
    fresh.info = r->info;
    fresh.cid = r->cid;
    fresh.cid_size = r->cid_size;
    fresh.hid_desc_error = -ENOENT;
    int rc = fill_record(&fresh, r->handle, 1);
    if (rc)
        return rc;

    uint64_t flags = spin_lock_irqsave(&r->state_lock);
    int differs = !r->info;
    if (r->sta != fresh.sta || r->sta_error != fresh.sta_error ||
        r->crs_error != fresh.crs_error ||
        r->hid_desc_error != fresh.hid_desc_error ||
        r->i2c_address != fresh.i2c_address ||
        r->i2c_speed != fresh.i2c_speed ||
        r->hid_desc_register != fresh.hid_desc_register ||
        r->gpio_attention != fresh.gpio_attention ||
        r->gpio_pin != fresh.gpio_pin ||
        r->gpio_active_low != fresh.gpio_active_low ||
        r->resource_count != fresh.resource_count ||
        r->irq_count != fresh.irq_count ||
        !crs_equal(r->crs, fresh.crs))
        differs = 1;
    for (size_t i = 0; !differs && i < r->resource_count; i++)
        if (!resource_equal(&r->resources[i], &fresh.resources[i]))
            differs = 1;
    for (size_t i = 0; !differs && i < r->irq_count; i++)
        if (!irq_equal(&r->irqs[i], &fresh.irqs[i]))
            differs = 1;
    if (!differs) {
        spin_unlock_irqrestore(&r->state_lock, flags);
        kfree(fresh.resources);
        kfree(fresh.irqs);
        if (fresh.crs)
            uacpi_free_resources(fresh.crs);
        *changed = 0;
        return 0;
    }

    fw_resource_t *old_resources = r->resources;
    struct acpi_irq *old_irqs = r->irqs;
    if (!r->info)
        r->info = fresh.info;
    if (!r->cid) {
        r->cid = fresh.cid;
        r->cid_size = fresh.cid_size;
    }
    r->sta = fresh.sta;
    r->sta_error = fresh.sta_error;
    r->crs_error = fresh.crs_error;
    r->hid_desc_error = fresh.hid_desc_error;
    r->i2c_address = fresh.i2c_address;
    r->i2c_speed = fresh.i2c_speed;
    r->hid_desc_register = fresh.hid_desc_register;
    r->gpio_attention = fresh.gpio_attention;
    r->gpio_pin = fresh.gpio_pin;
    r->gpio_active_low = fresh.gpio_active_low;
    r->resources = fresh.resources;
    r->resource_count = fresh.resource_count;
    r->irqs = fresh.irqs;
    r->irq_count = fresh.irq_count;
    /*
     * Retain the previous raw _CRS object: property("_CRS") hands out a
     * borrowed pointer and this ABI cannot know when the caller stops using
     * it.  Parsed arrays are safe to free because accessors copy under lock.
     */
    r->crs = fresh.crs;
    spin_unlock_irqrestore(&r->state_lock, flags);
    kfree(old_resources);
    kfree(old_irqs);
    *changed = 1;
    return 0;
}

struct acpi_refresh_ctx {
    int changed;
    int error;
};

static uacpi_iteration_decision refresh_callback(void *opaque,
                                                 uacpi_namespace_node *node,
                                                 uacpi_u32 depth) {
    (void)depth;
    struct acpi_refresh_ctx *ctx = opaque;
    acpi_node_record_t *r = record_add(node);
    if (!r) {
        ctx->error = snapshot_error ? snapshot_error : -ENOMEM;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    int changed = 0;
    int rc = refresh_record(r, &changed);
    if (rc) {
        ctx->error = rc;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    ctx->changed += changed;
    return UACPI_ITERATION_DECISION_CONTINUE;
}

/* Refresh @node and every device below it, adding records for nodes that
 * were invisible at boot because an ancestor reported _STA=0. */
static int refresh_subtree(uacpi_namespace_node *node) {
    acpi_node_record_t *r = record_add(node);
    if (!r)
        return snapshot_error ? snapshot_error : -ENOMEM;
    int changed = 0;
    /* The namespace root is not a device object and has no _STA/_CRS of its
     * own; the snapshot below only needs its children. */
    if (r != root_record) {
        int rc = refresh_record(r, &changed);
        if (rc)
            return rc;
    }
    struct acpi_refresh_ctx ctx = {0};
    uacpi_status status = uacpi_namespace_for_each_child(
        node, refresh_callback, NULL, UACPI_OBJECT_DEVICE_BIT, 64, &ctx);
    if (status && status != UACPI_STATUS_NOT_FOUND && !ctx.error)
        ctx.error = error(status);
    return ctx.error ? ctx.error : changed + ctx.changed;
}

int acpi_namespace_refresh(const fw_node_t *node) {
    if (namespace_state != 1)
        return -ENOENT;
    acpi_node_record_t *r = record_for(node);
    if (!r)
        return -EINVAL;
    return refresh_subtree(r->handle);
}

static int record_is_pci_bridge(acpi_node_record_t *r) {
    for (; r; r = r->parent)
        if (record_matches(r, "PNP0A03") || record_matches(r, "PNP0A08"))
            return 1;
    return 0;
}

/*
 * SCI notifications run from the serialized ACPI worker, never from the
 * interrupt handler.  Refresh the ACPI snapshot first, then let the firmware
 * device layer add/remove/replace device_t resources, and finally let the PCI
 * bus rescan config space when a root complex or bridge reported the event.
 */
static void acpi_request_eject(uacpi_namespace_node *node) {
    uacpi_object *arg = uacpi_object_create_integer(1);
    if (!arg)
        return;
    uacpi_object_array args = {.objects = &arg, .count = 1};
    uacpi_status status = uacpi_eval(node, "_EJ0", &args, NULL);
    if (status != UACPI_STATUS_OK && status != UACPI_STATUS_NOT_FOUND)
        status = uacpi_eval(node, "_EJ0", NULL, NULL);
    uacpi_object_unref(arg);
    if (status != UACPI_STATUS_OK && status != UACPI_STATUS_NOT_FOUND)
        printf("[ACPI-HOTPLUG] _EJ0: %s\n", uacpi_status_to_string(status));
}

static uacpi_status acpi_hotplug_notify(uacpi_handle context,
                                        uacpi_namespace_node *node,
                                        uacpi_u64 value) {
    (void)context;
    if (namespace_state != 1)
        return UACPI_STATUS_OK;
    acpi_node_record_t *r = record_add(node);
    if (!r) {
        printf("[ACPI-HOTPLUG] cannot record notified node: %d\n",
               snapshot_error);
        return UACPI_STATUS_OK;
    }
    int pci = record_is_pci_bridge(r);
    /* ACPI eject requests are fulfilled by OSPM calling the slot's _EJ0
     * method before rescanning: QEMU keeps the function visible until that
     * write reaches its hotplug register. */
    if (pci && value == 3)
        acpi_request_eject(node);
    int changed = refresh_subtree(node);
    if (changed < 0)
        printf("[ACPI-HOTPLUG] refresh %s failed: %d\n", r->name, changed);
    /*
     * A child notification can change a sibling's _CRS through a shared
     * container method (for example the memory-hotplug slot status consumed
     * by a DIMM/container device).  Refresh the immediate parent's device
     * subtree as well, and let the firmware layer rebind anything whose
     * resources differ.  The notified node's own log fields stay below.
     */
    acpi_node_record_t *firmware_record = r;
    if (r->parent && r->parent != root_record) {
        int parent_changed = refresh_subtree(r->parent->handle);
        if (parent_changed >= 0) {
            changed += parent_changed;
            firmware_record = r->parent;
        } else {
            printf("[ACPI-HOTPLUG] parent refresh %s failed: %d\n",
                   r->parent->name, parent_changed);
        }
    }
    /* A hot-added host bridge may publish a segment aperture that did not
     * exist at boot; register it before the PCI rescan allocates BARs. */
    (void)acpi_pci_register_mmio_apertures();
    fw_node_t firmware_node = node_for(firmware_record);
    int devices = firmware_device_refresh(&firmware_node);
    uint64_t state_flags = spin_lock_irqsave(&r->state_lock);
    size_t resources = r->resource_count;
    size_t crs_length = r->crs ? r->crs->length : 0;
    uint32_t sta = r->sta;
    spin_unlock_irqrestore(&r->state_lock, state_flags);
    printf("[ACPI-HOTPLUG] notify %s value=0x%llx sta=0x%x changed=%d "
           "resources=%zu crs=%zu devices=%d%s\n",
           r->name, (unsigned long long)value, sta, changed, resources,
           crs_length, devices, pci ? " pci" : "");
    if (pci)
        acpi_pci_hotplug_event();
    return UACPI_STATUS_OK;
}

__attribute__((weak)) void acpi_pci_hotplug_event(void) {}

static const fw_node_ops_t acpi_ops = {
    .source = "acpi",
    .name = node_name,
    .parent = parent,
    .next_child = next_child,
    .property = property,
    .reference = reference,
    .resource = resource,
    .irq = irq,
    .available = available,
    .children_available = children_available,
    .match_id = match_id,
};
int acpi_namespace_root(fw_node_t *out) {
    if (!out)
        return -EINVAL;
    if (namespace_state != 1)
        return -ENOENT;
    *out = node_for(root_record);
    return 0;
}
int acpi_namespace_initialize(const acpi_context_t *context, fw_node_t *out) {
    if (!context || !out)
        return -EINVAL;
    if (namespace_state)
        return namespace_state == 1 ? acpi_namespace_root(out) : -EIO;
    active_context = *context;
    acpi_table_t tpm2;
    if (!acpi_table_find(context, "TPM2", 0, &tpm2)) {
        uint64_t method;
        if (!acpi_table_read(&tpm2, 48, 4, &method)) {
            tpm2_start_method = (uint32_t)method;
            tpm2_method_valid = 1;
        }
        acpi_table_release(context, &tpm2);
    }
    namespace_state = -1;
    uacpi_status status = uacpi_initialize(UACPI_FLAG_BAD_CSUM_FATAL |
                                           UACPI_FLAG_BAD_TBL_SIGNATURE_FATAL |
                                           UACPI_FLAG_PROACTIVE_TBL_CSUM);
    if (!status)
        status = uacpi_namespace_load();
    if (!status)
        status = uacpi_set_interrupt_model(arch_acpi_interrupt_model());
    if (!status)
        status = uacpi_namespace_initialize();
    if (status) {
        printf("[ACPI] uACPI namespace unavailable: %s\n",
               uacpi_status_to_string(status));
        return error(status);
    }
    /*
     * GPEs are disabled until OSPM enables them.  Without this, every SCI
     * source (including PCI hotplug and the power button) is set up in the
     * FADT/GPE blocks but never asserted, so notify handlers never run.
     */
    status = uacpi_finalize_gpe_initialization();
    if (status) {
        printf("[ACPI] cannot finalize GPE initialization: %s\n",
               uacpi_status_to_string(status));
    } else {
        printf("[ACPI] GPE initialization finalized\n");
    }
    status = uacpi_enable_all_runtime_gpes();
    if (status)
        printf("[ACPI] cannot enable runtime GPEs: %s\n",
               uacpi_status_to_string(status));
    else
        printf("[ACPI] runtime GPEs enabled\n");
    root_record = record_add(uacpi_namespace_root());
    if (!root_record)
        return snapshot_error;
    status = uacpi_namespace_for_each_child(uacpi_namespace_root(), snapshot,
                                            NULL, UACPI_OBJECT_DEVICE_BIT,
                                            UACPI_MAX_DEPTH_ANY, NULL);
    if (status || snapshot_error)
        return status ? error(status) : snapshot_error;
    /*
     * The root handler sees every Notify(), including notifications for
     * devices that also have a dedicated handler.  uACPI dispatches it from
     * its worker task after dropping the namespace lock, so the callback may
     * sleep in the driver lifecycle and rescan firmware devices.
     */
    status = uacpi_install_notify_handler(uacpi_namespace_root(),
                                          acpi_hotplug_notify, NULL);
    if (status)
        printf("[ACPI] notify handler unavailable: %s\n",
               uacpi_status_to_string(status));
    else
        printf("[ACPI] runtime notify handler ready\n");
    namespace_state = 1;
    *out = node_for(root_record);
    printf("[ACPI] uACPI %u.%u.%u namespace ready\n", UACPI_MAJOR, UACPI_MINOR,
           UACPI_PATCH);
    return 0;
}

int acpi_pci_root(unsigned segment, unsigned bus, fw_node_t *out) {
    if (!out || namespace_state != 1)
        return -ENOENT;
    for (acpi_node_record_t *r = records; r; r = r->all_next) {
        fw_node_t n = node_for(r);
        if ((!match_id(&n, "PNP0A03") && !match_id(&n, "PNP0A08")) ||
            available(&n) != 1)
            continue;
        uacpi_u64 seg = 0, bbn = 0;
        uacpi_status a = uacpi_eval_simple_integer(r->handle, "_SEG", &seg);
        uacpi_status b = uacpi_eval_simple_integer(r->handle, "_BBN", &bbn);
        if ((a && a != UACPI_STATUS_NOT_FOUND) ||
            (b && b != UACPI_STATUS_NOT_FOUND))
            continue;
        if (seg == segment && bbn == bus) {
            *out = n;
            return 0;
        }
    }
    return -ENOENT;
}
struct pci_aperture_pick {
    uint64_t base, length;
    int below_4g;
    int found;
};

static void pci_aperture_consider(struct pci_aperture_pick *pick,
                                  uint64_t start, uint64_t length)
{
    if (!length || length - 1U > ~(uint64_t)0 - start)
        return;
    int below_4g = start + length - 1U <= 0xffffffffULL;
    if (pick->found && pick->below_4g == below_4g &&
        length <= pick->length)
        return;
    if (pick->found && !below_4g && pick->below_4g)
        return;
    pick->base = start;
    pick->length = length;
    pick->below_4g = below_4g;
    pick->found = 1;
}

static void pci_aperture_address(struct pci_aperture_pick *pick,
                                 const uacpi_resource_address_common *common,
                                 uint64_t min, uint64_t max,
                                 uint64_t translation)
{
    if (common->type != UACPI_RANGE_MEMORY || max < min ||
        translation > ~(uint64_t)0 - min)
        return;
    uint64_t start = min + translation;
    uint64_t end = max + translation;
    if (end < start)
        return;
    pci_aperture_consider(pick, start, end - start + 1U);
}

static uacpi_iteration_decision pci_aperture_resource(void *opaque,
                                                      uacpi_resource *res)
{
    struct pci_aperture_pick *pick = opaque;
    switch (res->type) {
    case UACPI_RESOURCE_TYPE_MEMORY24:
        if (res->memory24.maximum >= res->memory24.minimum)
            pci_aperture_consider(
                pick, (uint64_t)res->memory24.minimum << 8,
                ((uint64_t)res->memory24.maximum -
                 res->memory24.minimum + 1U) << 8);
        break;
    case UACPI_RESOURCE_TYPE_MEMORY32:
        if (res->memory32.maximum >= res->memory32.minimum)
            pci_aperture_consider(
                pick, res->memory32.minimum,
                (uint64_t)res->memory32.maximum -
                    res->memory32.minimum + 1U);
        break;
    case UACPI_RESOURCE_TYPE_FIXED_MEMORY32:
        pci_aperture_consider(pick, res->fixed_memory32.address,
                              res->fixed_memory32.length);
        break;
    case UACPI_RESOURCE_TYPE_ADDRESS16:
        pci_aperture_address(pick, &res->address16.common,
                             res->address16.minimum, res->address16.maximum,
                             res->address16.translation_offset);
        break;
    case UACPI_RESOURCE_TYPE_ADDRESS32:
        pci_aperture_address(pick, &res->address32.common,
                             res->address32.minimum, res->address32.maximum,
                             res->address32.translation_offset);
        break;
    case UACPI_RESOURCE_TYPE_ADDRESS64:
        pci_aperture_address(pick, &res->address64.common,
                             res->address64.minimum, res->address64.maximum,
                             res->address64.translation_offset);
        break;
    case UACPI_RESOURCE_TYPE_ADDRESS64_EXTENDED:
        pci_aperture_address(pick, &res->address64_extended.common,
                             res->address64_extended.minimum,
                             res->address64_extended.maximum,
                             res->address64_extended.translation_offset);
        break;
    default:
        break;
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

/* Decode one host-bridge record into its segment and MMIO aperture. */
static int acpi_pci_aperture_record(acpi_node_record_t *r, uint16_t *segment,
                                    uint64_t *base, uint64_t *length)
{
    fw_node_t n = node_for(r);
    if ((!match_id(&n, "PNP0A03") && !match_id(&n, "PNP0A08")) ||
        available(&n) != 1)
        return -ENOENT;
    uacpi_u64 seg = 0;
    uacpi_status status = uacpi_eval_simple_integer(r->handle, "_SEG", &seg);
    if (status && status != UACPI_STATUS_NOT_FOUND)
        return -ENOENT;
    if (seg > 0xffffU)
        return -EINVAL;
    struct pci_aperture_pick pick = {0};
    status = uacpi_for_each_device_resource(r->handle, "_CRS",
                                            pci_aperture_resource, &pick);
    if (status || !pick.found)
        return -ENOENT;
    *segment = (uint16_t)seg;
    *base = pick.base;
    *length = pick.length;
    return 0;
}

int acpi_pci_mmio_aperture(unsigned segment, uint64_t *base, uint64_t *length)
{
    if (!base || !length || namespace_state != 1)
        return -ENOENT;
    for (acpi_node_record_t *r = records; r; r = r->all_next) {
        uint16_t found_segment;
        uint64_t found_base, found_length;
        if (acpi_pci_aperture_record(r, &found_segment, &found_base,
                                     &found_length))
            continue;
        if (found_segment != segment)
            continue;
        *base = found_base;
        *length = found_length;
        return 0;
    }
    return -ENOENT;
}

int acpi_pci_register_mmio_apertures(void)
{
    if (namespace_state != 1)
        return -ENOENT;
    int registered = 0;
    for (acpi_node_record_t *r = records; r; r = r->all_next) {
        uint16_t segment;
        uint64_t base, length;
        if (acpi_pci_aperture_record(r, &segment, &base, &length))
            continue;
        if (!segment) {
            /* Keep the architecture host window when it exists; segment 0 is
             * special because arch_pci_mmio_window() is its documented
             * source.  AArch64 has no such window, so _CRS fills the gap. */
            uint64_t host_base, host_length;
            if (!arch_pci_mmio_window(&host_base, &host_length) &&
                host_length)
                continue;
        }
        int rc = pci_mmio_aperture_register(segment, base, length);
        if (!rc) {
            registered++;
            klog_event(KLOG_INFO, "ACPI", "PCI segment %u MMIO aperture from _CRS\n",
                       segment);
        } else if (rc != -EEXIST) {
            klog_event(KLOG_WARN, "ACPI", "PCI segment %u: cannot register MMIO aperture: %d\n",
                       segment, rc);
        }
    }
    return registered;
}

int acpi_pci_child(const fw_node_t *n, unsigned dev, unsigned function,
                   fw_node_t *out) {
    acpi_node_record_t *p = record_for(n);
    if (!p || !out)
        return -EINVAL;
    uint64_t adr = (uint64_t)dev << 16 | function;
    for (acpi_node_record_t *r = p->first_child; r; r = r->next) {
        if (r->info && (r->info->flags & UACPI_NS_NODE_INFO_HAS_ADR) &&
            r->info->adr == adr) {
            *out = node_for(r);
            return 0;
        }
    }
    return -ENOENT;
}
struct link_irq {
    size_t index;
    uint32_t gsi;
    int found;
};
static uacpi_iteration_decision link_resource(void *opaque, uacpi_resource *r) {
    struct link_irq *s = opaque;
    if (s->index--)
        return UACPI_ITERATION_DECISION_CONTINUE;
    if (r->type == UACPI_RESOURCE_TYPE_IRQ && r->irq.num_irqs == 1) {
        s->gsi = r->irq.irqs[0];
        s->found = 1;
    } else if (r->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ &&
               r->extended_irq.num_irqs == 1 &&
               !r->extended_irq.source.length) {
        s->gsi = r->extended_irq.irqs[0];
        s->found = 1;
    }
    return UACPI_ITERATION_DECISION_BREAK;
}
int acpi_pci_route(const fw_node_t *n, unsigned dev, unsigned function,
                   unsigned pin, uint32_t *out) {
    acpi_node_record_t *r = record_for(n);
    if (!r || !out || dev > 31 || function > 7 || pin < 1 || pin > 4)
        return -EINVAL;
    uacpi_pci_routing_table *table;
    uacpi_status status = uacpi_get_pci_routing_table(r->handle, &table);
    if (status)
        return error(status);
    int rc = -ENOENT;
    for (size_t i = 0; i < table->num_entries; i++) {
        uacpi_pci_routing_table_entry *e = &table->entries[i];
        unsigned fn = e->address & 0xffffU;
        if ((e->address >> 16) != dev || (fn != 0xffffU && fn != function) ||
            e->pin != pin - 1)
            continue;
        if (!e->source) {
            *out = e->index;
            rc = 0;
            break;
        }
        uacpi_u32 sta;
        status = uacpi_eval_sta(e->source, &sta);
        if (status || (sta & 3U) != 3U) {
            rc = status ? error(status) : -ENOENT;
            break;
        }
        struct link_irq state = {.index = e->index};
        status = uacpi_for_each_device_resource(e->source, "_CRS",
                                                link_resource, &state);
        if (!status && state.found) {
            *out = state.gsi;
            rc = 0;
        } else
            rc = status ? error(status) : -EINVAL;
        break;
    }
    uacpi_free_pci_routing_table(table);
    return rc;
}
int acpi_namespace_poweroff(void) {
    if (namespace_state != 1)
        return -ENOENT;
    uacpi_status status = uacpi_prepare_for_sleep_state(UACPI_SLEEP_STATE_S5);
    printf("[ACPI-POWER] S5 prepare: %s\n", uacpi_status_to_string(status));
    if (status != UACPI_STATUS_OK)
        return error(status);
    printf("[ACPI-POWER] entering firmware S5\n");
    status = uacpi_enter_sleep_state(UACPI_SLEEP_STATE_S5);
    printf("[ACPI-POWER] S5 returned: %s\n", uacpi_status_to_string(status));
    return error(status);
}
int acpi_namespace_reboot(void) {
    if (namespace_state != 1)
        return -ENOENT;
    printf("[ACPI-POWER] requesting FADT reset\n");
    uacpi_status status = uacpi_reboot();
    printf("[ACPI-POWER] FADT reset returned: %s\n", uacpi_status_to_string(status));
    return error(status);
}
#else
int acpi_namespace_reboot(void) { return -EOPNOTSUPP; }
int acpi_namespace_initialize(const acpi_context_t *c, fw_node_t *n) {
    (void)c;
    (void)n;
    return -EOPNOTSUPP;
}
int acpi_namespace_root(fw_node_t *n) {
    (void)n;
    return -ENOENT;
}
int acpi_pci_root(unsigned s, unsigned b, fw_node_t *n) {
    (void)s;
    (void)b;
    (void)n;
    return -ENOENT;
}
int acpi_pci_child(const fw_node_t *n, unsigned d, unsigned f, fw_node_t *o) {
    (void)n;
    (void)d;
    (void)f;
    (void)o;
    return -ENOENT;
}
int acpi_pci_route(const fw_node_t *n, unsigned d, unsigned f, unsigned p,
                   uint32_t *g) {
    (void)n;
    (void)d;
    (void)f;
    (void)p;
    (void)g;
    return -ENOENT;
}
int acpi_pci_mmio_aperture(unsigned segment, uint64_t *base,
                           uint64_t *length) {
    (void)segment;
    (void)base;
    (void)length;
    return -EOPNOTSUPP;
}
int acpi_pci_register_mmio_apertures(void) {
    return -EOPNOTSUPP;
}
int acpi_namespace_poweroff(void) {
    return -EOPNOTSUPP;
}
int acpi_namespace_refresh(const fw_node_t *node) {
    (void)node;
    return -EOPNOTSUPP;
}
#endif
