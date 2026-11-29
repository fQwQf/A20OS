/* SPDX-License-Identifier: Apache-2.0
 *
 * SDK v2 class adapters: translate opaque Display/Audio/USB callbacks into
 * the kernel's internal class vtables.  The module never sees driver_t,
 * device_t or the *_ops_t layouts; the binding object owns the internal
 * tables and the module callbacks only receive a20_sdk_dev_t / opaque USB
 * context handles.
 */
#include "drivers/core/driver_core.h"
#include "driver-sdk/a20_drv_sdk_v2.h"
#include "drivers/core/driver_class.h"
#include "drivers/gpu/capabilities.h"
#include "drivers/audio/audio_core.h"
#include "drivers/usb/usb.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/bus/pci_bus.h"
#include "drvmod/lifecycle.h"
#include "core/errno.h"
#include "core/string.h"
#include "mm/slab.h"

_Static_assert(sizeof(a20_sdk_usb_slot_v2_t) == sizeof(usb_slot_t),
               "SDK v2 slot layout");
_Static_assert(sizeof(a20_sdk_usb_setup_v2_t) == sizeof(usb_setup_packet_t),
               "SDK v2 setup packet layout");
_Static_assert(sizeof(a20_sdk_usb_urb_v2_t) == sizeof(usb_urb_t),
               "SDK v2 URB layout");
_Static_assert(offsetof(a20_sdk_usb_urb_v2_t, complete) ==
               offsetof(usb_urb_t, complete), "SDK v2 URB completion");
_Static_assert(offsetof(a20_sdk_usb_urb_v2_t, actual_length) ==
               offsetof(usb_urb_t, actual_length), "SDK v2 URB length");

typedef struct sdk_v2_class_binding {
    driver_t drv;
    struct sdk_v2_class_binding *next;
    struct drvmod_registration registration;
    const a20_sdk_class_driver_v2_t *spec;
    uint32_t class_type;
    device_id_t *id_table;
    firmware_device_id_t *firmware_ids;
    gpu_dev_ops_t display;
    audio_dev_ops_t audio;
    usb_hcd_ops_t usb;
    usb_hcd_t hcd;
    int usb_registered;
} sdk_v2_class_binding_t;

static sdk_v2_class_binding_t *sdk_v2_classes;

static sdk_v2_class_binding_t *sdk_v2_class_from_dev(device_t *dev)
{
    if (!dev || !dev->drv)
        return NULL;
    return (sdk_v2_class_binding_t *)dev->drv;
}

static int sdk_v2_class_probe(device_t *dev)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    if (!b || !drvmod_registration_admits_probe(&b->registration))
        return -ENODEV;
    if (b->registration.owner) {
        int ret = device_probe_use_remove(dev);
        if (ret)
            return ret;
    }
    int ret = b->spec->probe ? b->spec->probe((a20_sdk_dev_t)dev) : 0;
    if (ret)
        return ret;
    if (b->class_type == DEV_CLASS_NONE) {
        const a20_sdk_usb_hcd_ops_v2_t *ops = b->spec->ops;
        if (!ops || !ops->start)
            return -EINVAL;
        b->hcd = (usb_hcd_t){
            .ops = &b->usb,
            .hcd_dev = dev,
            .hub_slot = USB_HUB_NONE,
            .max_ports = ops->max_ports,
            .priv = ops->context,
        };
        ret = usb_core_register_hcd(&b->hcd);
        if (ret)
            return ret;
        b->usb_registered = 1;
    }
    return 0;
}

static int sdk_v2_class_remove(device_t *dev)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    if (!b)
        return 0;
    int ret = 0;
    if (b->usb_registered) {
        ret = usb_core_unregister_hcd(&b->hcd);
        if (ret)
            return ret;
        b->usb_registered = 0;
    }
    return b->spec->remove ? b->spec->remove((a20_sdk_dev_t)dev) : 0;
}

static void sdk_v2_class_quiesce(device_t *dev)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    if (b && b->spec->quiesce)
        b->spec->quiesce((a20_sdk_dev_t)dev);
}

static int sdk_v2_class_match(device_t *dev)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    if (!b)
        return 0;
    return b->spec->match ? b->spec->match((a20_sdk_dev_t)dev) : 1;
}

/* ---- Display ---- */

static int sdk_v2_display_get_info(device_t *dev, uint32_t *width,
                                   uint32_t *height, uint32_t *bpp)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    const a20_sdk_display_ops_v2_t *ops = b ? b->spec->ops : NULL;
    if (!ops || !ops->get_info)
        return -EOPNOTSUPP;
    return ops->get_info((a20_sdk_dev_t)dev, width, height, bpp);
}

static int sdk_v2_display_get_fb(device_t *dev, uintptr_t *fb_paddr,
                                 size_t *fb_size)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    const a20_sdk_display_ops_v2_t *ops = b ? b->spec->ops : NULL;
    if (!ops || !ops->get_fb)
        return -EOPNOTSUPP;
    uint64_t paddr = 0;
    size_t size = 0;
    int ret = ops->get_fb((a20_sdk_dev_t)dev, &paddr, &size);
    if (!ret) {
        if (fb_paddr)
            *fb_paddr = (uintptr_t)paddr;
        if (fb_size)
            *fb_size = size;
    }
    return ret;
}

static int sdk_v2_display_flush(device_t *dev, uint32_t x, uint32_t y,
                                uint32_t w, uint32_t h)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    const a20_sdk_display_ops_v2_t *ops = b ? b->spec->ops : NULL;
    if (!ops || !ops->flush)
        return 0;
    return ops->flush((a20_sdk_dev_t)dev, x, y, w, h);
}

static int sdk_v2_display_ioctl(device_t *dev, unsigned long req, void *arg)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    const a20_sdk_display_ops_v2_t *ops = b ? b->spec->ops : NULL;
    if (!ops || !ops->ioctl)
        return -ENOTTY;
    return ops->ioctl((a20_sdk_dev_t)dev, req, arg);
}

static int sdk_v2_display_get_edid(device_t *dev, uint8_t *buf, size_t cap)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    const a20_sdk_display_ops_v2_t *ops = b ? b->spec->ops : NULL;
    if (!ops || !ops->get_edid)
        return -EOPNOTSUPP;
    return ops->get_edid((a20_sdk_dev_t)dev, buf, cap);
}

static int sdk_v2_display_get_capabilities(device_t *dev,
                                           struct gpu_capabilities *out)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    const a20_sdk_display_ops_v2_t *ops = b ? b->spec->ops : NULL;
    if (!ops || !out)
        return -EINVAL;
    uint64_t flags = 0;
    if (ops->capabilities & A20_SDK_GPU_CAP_SCANOUT)
        flags |= GPU_CAP_SCANOUT;
    if (ops->capabilities & A20_SDK_GPU_CAP_RENDER)
        flags |= GPU_CAP_RENDER;
    if (ops->capabilities & A20_SDK_GPU_CAP_RAM_SCANOUT)
        flags |= GPU_CAP_RAM_SCANOUT;
    if (ops->capabilities & A20_SDK_GPU_CAP_BOOT_SCANOUT)
        flags |= GPU_CAP_BOOT_SCANOUT;
    out->flags = flags;
    return 0;
}

static int sdk_v2_display_get_layout(device_t *dev,
                                     gpu_scanout_layout_t *layout)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    const a20_sdk_display_ops_v2_t *ops = b ? b->spec->ops : NULL;
    if (!ops || !ops->get_layout || !layout)
        return -EOPNOTSUPP;
    a20_sdk_scanout_layout_v2_t v2;
    memset(&v2, 0, sizeof(v2));
    int ret = ops->get_layout((a20_sdk_dev_t)dev, &v2);
    if (!ret) {
        layout->stride = v2.stride;
        layout->red_mask = v2.red_mask;
        layout->green_mask = v2.green_mask;
        layout->blue_mask = v2.blue_mask;
        layout->reserved_mask = v2.reserved_mask;
    }
    return ret;
}

/* ---- Audio ---- */

static int sdk_v2_audio_read(device_t *dev, void *buf, size_t count)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    const a20_sdk_audio_ops_v2_t *ops = b ? b->spec->ops : NULL;
    if (!ops || !ops->read)
        return -EOPNOTSUPP;
    return ops->read((a20_sdk_dev_t)dev, buf, count);
}

static int sdk_v2_audio_write(device_t *dev, const void *buf, size_t count)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    const a20_sdk_audio_ops_v2_t *ops = b ? b->spec->ops : NULL;
    if (!ops || !ops->write)
        return -EOPNOTSUPP;
    return ops->write((a20_sdk_dev_t)dev, buf, count);
}

static int sdk_v2_audio_set_format(device_t *dev,
                                   const a20_audio_format_t *format)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    const a20_sdk_audio_ops_v2_t *ops = b ? b->spec->ops : NULL;
    if (!ops || !ops->set_format || !format)
        return -EOPNOTSUPP;
    a20_sdk_audio_format_v2_t v2 = {
        .rate = format->rate,
        .channels = format->channels,
        .format = format->format,
    };
    return ops->set_format((a20_sdk_dev_t)dev, &v2);
}

static int sdk_v2_audio_tone(device_t *dev, const a20_audio_tone_t *tone)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    const a20_sdk_audio_ops_v2_t *ops = b ? b->spec->ops : NULL;
    if (!ops || !ops->tone || !tone)
        return -EOPNOTSUPP;
    a20_sdk_audio_tone_v2_t v2 = {
        .frequency_hz = tone->frequency_hz,
        .duration_ms = tone->duration_ms,
    };
    return ops->tone((a20_sdk_dev_t)dev, &v2);
}

static int sdk_v2_audio_stop(device_t *dev)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    const a20_sdk_audio_ops_v2_t *ops = b ? b->spec->ops : NULL;
    return ops && ops->stop ? ops->stop((a20_sdk_dev_t)dev) : 0;
}

static int sdk_v2_audio_drain(device_t *dev)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    const a20_sdk_audio_ops_v2_t *ops = b ? b->spec->ops : NULL;
    return ops && ops->drain ? ops->drain((a20_sdk_dev_t)dev) : 0;
}

static int sdk_v2_audio_poll(device_t *dev, short events)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    const a20_sdk_audio_ops_v2_t *ops = b ? b->spec->ops : NULL;
    return ops && ops->poll ? ops->poll((a20_sdk_dev_t)dev, events) : 0;
}

static int sdk_v2_audio_ioctl(device_t *dev, unsigned long req, void *arg)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    const a20_sdk_audio_ops_v2_t *ops = b ? b->spec->ops : NULL;
    if (!ops || !ops->ioctl)
        return -ENOTTY;
    return ops->ioctl((a20_sdk_dev_t)dev, req, arg);
}

static int sdk_v2_audio_close(device_t *dev)
{
    sdk_v2_class_binding_t *b = sdk_v2_class_from_dev(dev);
    const a20_sdk_audio_ops_v2_t *ops = b ? b->spec->ops : NULL;
    return ops && ops->close ? ops->close((a20_sdk_dev_t)dev) : 0;
}

/* ---- USB host controller ---- */

static sdk_v2_class_binding_t *sdk_v2_usb_binding(struct usb_hcd *hcd)
{
    return (sdk_v2_class_binding_t *)((char *)hcd->ops -
                                      offsetof(sdk_v2_class_binding_t, usb));
}

static int sdk_v2_usb_start(struct usb_hcd *hcd)
{
    sdk_v2_class_binding_t *b = sdk_v2_usb_binding(hcd);
    const a20_sdk_usb_hcd_ops_v2_t *ops = b->spec->ops;
    return ops->start ? ops->start(ops->context) : -EOPNOTSUPP;
}

static int sdk_v2_usb_poll(struct usb_hcd *hcd)
{
    sdk_v2_class_binding_t *b = sdk_v2_usb_binding(hcd);
    const a20_sdk_usb_hcd_ops_v2_t *ops = b->spec->ops;
    return ops->poll ? ops->poll(ops->context) : 0;
}

static int sdk_v2_usb_reset_port(struct usb_hcd *hcd, unsigned port,
                                 uint8_t *speed)
{
    sdk_v2_class_binding_t *b = sdk_v2_usb_binding(hcd);
    const a20_sdk_usb_hcd_ops_v2_t *ops = b->spec->ops;
    return ops->reset_port ? ops->reset_port(ops->context, port, speed)
                           : -EOPNOTSUPP;
}

static int sdk_v2_usb_port_connected(struct usb_hcd *hcd, unsigned port)
{
    sdk_v2_class_binding_t *b = sdk_v2_usb_binding(hcd);
    const a20_sdk_usb_hcd_ops_v2_t *ops = b->spec->ops;
    return ops->port_connected ? ops->port_connected(ops->context, port) : 0;
}

static int sdk_v2_usb_alloc_slot(struct usb_hcd *hcd, unsigned port,
                                 uint8_t speed, uint8_t hub_slot,
                                 uint8_t address, usb_slot_t *out)
{
    sdk_v2_class_binding_t *b = sdk_v2_usb_binding(hcd);
    const a20_sdk_usb_hcd_ops_v2_t *ops = b->spec->ops;
    if (!ops->alloc_slot || !out)
        return -EOPNOTSUPP;
    return ops->alloc_slot(ops->context, port, speed, hub_slot, address,
                           (a20_sdk_usb_slot_v2_t *)out);
}

static int sdk_v2_usb_update_ep0_mps(struct usb_hcd *hcd, uint8_t slot,
                                     uint16_t max_packet)
{
    sdk_v2_class_binding_t *b = sdk_v2_usb_binding(hcd);
    const a20_sdk_usb_hcd_ops_v2_t *ops = b->spec->ops;
    return ops->update_ep0_mps ? ops->update_ep0_mps(ops->context, slot,
                                                     max_packet)
                               : -EOPNOTSUPP;
}

static int sdk_v2_usb_control(struct usb_hcd *hcd, uint8_t slot,
                              const usb_setup_packet_t *setup, void *data)
{
    sdk_v2_class_binding_t *b = sdk_v2_usb_binding(hcd);
    const a20_sdk_usb_hcd_ops_v2_t *ops = b->spec->ops;
    return ops->control ? ops->control(ops->context, slot,
                                       (const a20_sdk_usb_setup_v2_t *)setup,
                                       data)
                        : -EOPNOTSUPP;
}

static int sdk_v2_usb_get_descriptor(struct usb_hcd *hcd, uint8_t slot,
                                     uint8_t type, uint16_t len, void *buf)
{
    sdk_v2_class_binding_t *b = sdk_v2_usb_binding(hcd);
    const a20_sdk_usb_hcd_ops_v2_t *ops = b->spec->ops;
    return ops->get_descriptor ? ops->get_descriptor(ops->context, slot, type,
                                                     len, buf)
                               : -EOPNOTSUPP;
}

static int sdk_v2_usb_configure_endpoint(struct usb_hcd *hcd,
                                         struct usb_device *dev, uint8_t addr,
                                         uint8_t ep_type, uint16_t max_packet,
                                         uint8_t interval)
{
    sdk_v2_class_binding_t *b = sdk_v2_usb_binding(hcd);
    const a20_sdk_usb_hcd_ops_v2_t *ops = b->spec->ops;
    return ops->configure_endpoint ? ops->configure_endpoint(
               ops->context, dev, addr, ep_type, max_packet, interval)
                                   : -EOPNOTSUPP;
}

static int sdk_v2_usb_submit_interrupt(struct usb_hcd *hcd, usb_urb_t *urb)
{
    sdk_v2_class_binding_t *b = sdk_v2_usb_binding(hcd);
    const a20_sdk_usb_hcd_ops_v2_t *ops = b->spec->ops;
    return ops->submit_interrupt ? ops->submit_interrupt(
               ops->context, (a20_sdk_usb_urb_v2_t *)urb)
                                 : -EOPNOTSUPP;
}

static int sdk_v2_usb_submit_bulk(struct usb_hcd *hcd, usb_urb_t *urb)
{
    sdk_v2_class_binding_t *b = sdk_v2_usb_binding(hcd);
    const a20_sdk_usb_hcd_ops_v2_t *ops = b->spec->ops;
    return ops->submit_bulk ? ops->submit_bulk(
               ops->context, (a20_sdk_usb_urb_v2_t *)urb)
                            : -EOPNOTSUPP;
}

static int sdk_v2_usb_abort_slot(struct usb_hcd *hcd, uint8_t slot)
{
    sdk_v2_class_binding_t *b = sdk_v2_usb_binding(hcd);
    const a20_sdk_usb_hcd_ops_v2_t *ops = b->spec->ops;
    return ops->abort_slot ? ops->abort_slot(ops->context, slot)
                           : -EOPNOTSUPP;
}

static int sdk_v2_usb_configure_hub(struct usb_hcd *hcd,
                                    struct usb_device *dev, uint8_t ports,
                                    uint8_t tt_think_time)
{
    sdk_v2_class_binding_t *b = sdk_v2_usb_binding(hcd);
    const a20_sdk_usb_hcd_ops_v2_t *ops = b->spec->ops;
    return ops->configure_hub ? ops->configure_hub(ops->context, dev, ports,
                                                   tt_think_time)
                              : 0;
}

static int sdk_v2_usb_release_endpoint(struct usb_hcd *hcd,
                                       struct usb_device *dev, uint8_t addr)
{
    sdk_v2_class_binding_t *b = sdk_v2_usb_binding(hcd);
    const a20_sdk_usb_hcd_ops_v2_t *ops = b->spec->ops;
    return ops->release_endpoint ? ops->release_endpoint(ops->context, dev,
                                                         addr)
                                 : -EOPNOTSUPP;
}

static void sdk_v2_class_binding_free(sdk_v2_class_binding_t *binding)
{
    drvmod_untrack_registration(&binding->registration);
    kfree(binding->id_table);
    kfree(binding->firmware_ids);
    kfree(binding);
}

static int sdk_v2_class_withdraw(struct drvmod_registration *registration)
{
    sdk_v2_class_binding_t *binding =
        (void *)((char *)registration -
                 offsetof(sdk_v2_class_binding_t, registration));
    int ret = driver_unregister(&binding->drv);
    if (ret)
        return ret;
    sdk_v2_class_binding_t **link = &sdk_v2_classes;
    while (*link != binding)
        link = &(*link)->next;
    *link = binding->next;
    sdk_v2_class_binding_free(binding);
    return 0;
}

static int sdk_v2_class_register_locked(const a20_sdk_class_driver_v2_t *spec,
                                        uint32_t expected_class)
{
    if (!spec ||
        spec->struct_size < offsetof(a20_sdk_class_driver_v2_t, ops) +
                            sizeof(spec->ops) ||
        spec->sdk_abi != A20_DRIVER_ABI_SDK_V2 || !spec->name ||
        !spec->name[0] || spec->class_type != expected_class)
        return -EINVAL;

    bus_type_t *bus = NULL;
    if (spec->bus == A20_SDK_BUS_PLATFORM)
        bus = &platform_bus;
    else if (spec->bus == A20_SDK_BUS_PCI)
        bus = &pci_bus;
    else if (spec->bus != A20_SDK_BUS_NONE)
        return -EINVAL;

    for (sdk_v2_class_binding_t *at = sdk_v2_classes; at; at = at->next)
        if (at->spec == spec)
            return -EEXIST;

    sdk_v2_class_binding_t *b = kcalloc(1, sizeof(*b));
    if (!b)
        return -ENOMEM;
    b->registration.withdraw = sdk_v2_class_withdraw;
    size_t spec_bytes = spec->struct_size < sizeof(*spec) ? spec->struct_size
                                                          : sizeof(*spec);
    int rc = drvmod_track_registration(spec, spec_bytes, &b->registration);
    if (rc || (b->registration.owner && !spec->remove)) {
        sdk_v2_class_binding_free(b);
        return rc ? rc : -EINVAL;
    }
    b->spec = spec;
    b->class_type = expected_class;
    b->drv.name = spec->name;
    b->drv.bus = bus;
    b->drv.class_type = expected_class;
    b->drv.irq_optional = spec->irq_optional ? 1 : 0;
    b->drv.probe = sdk_v2_class_probe;
    b->drv.remove = sdk_v2_class_remove;
    b->drv.quiesce = spec->quiesce ? sdk_v2_class_quiesce : NULL;
    b->drv.match = spec->match ? sdk_v2_class_match : NULL;

    if (expected_class == DEV_CLASS_DISPLAY) {
        const a20_sdk_display_ops_v2_t *ops = spec->ops;
        if (!ops || ops->struct_size < sizeof(*ops))
            goto fail_einval;
        b->display.get_info = sdk_v2_display_get_info;
        b->display.get_fb = sdk_v2_display_get_fb;
        b->display.flush = sdk_v2_display_flush;
        b->display.ioctl = sdk_v2_display_ioctl;
        b->display.get_edid = sdk_v2_display_get_edid;
        b->display.get_layout = sdk_v2_display_get_layout;
        b->display.get_capabilities = sdk_v2_display_get_capabilities;
        b->drv.class_ops = &b->display;
    } else if (expected_class == DEV_CLASS_AUDIO) {
        const a20_sdk_audio_ops_v2_t *ops = spec->ops;
        if (!ops || ops->struct_size < sizeof(*ops))
            goto fail_einval;
        b->audio.caps = (a20_audio_caps_t){
            .version = ops->caps.version,
            .flags = ops->caps.flags,
            .min_rate = ops->caps.min_rate,
            .max_rate = ops->caps.max_rate,
        };
        b->audio.pcm_format = (a20_audio_format_t){
            .rate = ops->pcm_format.rate,
            .channels = ops->pcm_format.channels,
            .format = ops->pcm_format.format,
        };
        b->audio.read = sdk_v2_audio_read;
        b->audio.write = sdk_v2_audio_write;
        b->audio.set_format = sdk_v2_audio_set_format;
        b->audio.tone = sdk_v2_audio_tone;
        b->audio.stop = sdk_v2_audio_stop;
        b->audio.drain = sdk_v2_audio_drain;
        b->audio.poll = sdk_v2_audio_poll;
        b->audio.ioctl = sdk_v2_audio_ioctl;
        b->audio.close = sdk_v2_audio_close;
        b->drv.class_ops = &b->audio;
    } else if (expected_class == DEV_CLASS_NONE) {
        const a20_sdk_usb_hcd_ops_v2_t *ops = spec->ops;
        if (!ops || ops->struct_size < sizeof(*ops) || !ops->start ||
            !ops->max_ports)
            goto fail_einval;
        b->usb.start = sdk_v2_usb_start;
        b->usb.poll = sdk_v2_usb_poll;
        b->usb.reset_port = sdk_v2_usb_reset_port;
        b->usb.port_connected = sdk_v2_usb_port_connected;
        b->usb.alloc_slot = sdk_v2_usb_alloc_slot;
        b->usb.update_ep0_mps = sdk_v2_usb_update_ep0_mps;
        b->usb.control = sdk_v2_usb_control;
        b->usb.get_descriptor = sdk_v2_usb_get_descriptor;
        b->usb.configure_endpoint = sdk_v2_usb_configure_endpoint;
        b->usb.submit_interrupt = sdk_v2_usb_submit_interrupt;
        b->usb.submit_bulk = sdk_v2_usb_submit_bulk;
        b->usb.abort_slot = sdk_v2_usb_abort_slot;
        b->usb.configure_hub = sdk_v2_usb_configure_hub;
        b->usb.release_endpoint = sdk_v2_usb_release_endpoint;
    } else {
        goto fail_einval;
    }

    if (spec->id_table) {
        size_t n = 0;
        while (spec->id_table[n].vendor != 0 || spec->id_table[n].device != 0)
            n++;
        b->id_table = kmalloc((n + 1) * sizeof(device_id_t));
        if (!b->id_table)
            goto fail;
        memset(b->id_table, 0, (n + 1) * sizeof(device_id_t));
        for (size_t i = 0; i < n; i++) {
            b->id_table[i].vendor = spec->id_table[i].vendor;
            b->id_table[i].device = spec->id_table[i].device;
            b->id_table[i].subvendor = spec->id_table[i].subvendor;
            b->id_table[i].subdevice = spec->id_table[i].subdevice;
        }
        b->drv.id_table = b->id_table;
    }
    if (spec->firmware_ids) {
        size_t n = 0;
        while (spec->firmware_ids[n])
            n++;
        b->firmware_ids = kmalloc((n + 1) * sizeof(firmware_device_id_t));
        if (!b->firmware_ids)
            goto fail;
        memset(b->firmware_ids, 0, (n + 1) * sizeof(firmware_device_id_t));
        for (size_t i = 0; i < n; i++)
            b->firmware_ids[i].id = spec->firmware_ids[i];
        b->drv.firmware_ids = b->firmware_ids;
    }

    int registered = driver_register(&b->drv);
    if (registered) {
        sdk_v2_class_binding_free(b);
        return registered;
    }
    b->next = sdk_v2_classes;
    sdk_v2_classes = b;
    return 0;

fail_einval:
    sdk_v2_class_binding_free(b);
    return -EINVAL;
fail:
    sdk_v2_class_binding_free(b);
    return -ENOMEM;
}

int drv_sdk_v2_register_display(const a20_sdk_class_driver_v2_t *spec)
{
    driver_lifecycle_begin();
    int ret = sdk_v2_class_register_locked(spec, DEV_CLASS_DISPLAY);
    driver_lifecycle_end();
    return ret;
}

int drv_sdk_v2_register_audio(const a20_sdk_class_driver_v2_t *spec)
{
    driver_lifecycle_begin();
    int ret = sdk_v2_class_register_locked(spec, DEV_CLASS_AUDIO);
    driver_lifecycle_end();
    return ret;
}

int drv_sdk_v2_register_usb(const a20_sdk_class_driver_v2_t *spec)
{
    driver_lifecycle_begin();
    int ret = sdk_v2_class_register_locked(spec, DEV_CLASS_NONE);
    driver_lifecycle_end();
    return ret;
}

int drv_sdk_v2_unregister_class(const a20_sdk_class_driver_v2_t *spec)
{
    if (!spec)
        return -EINVAL;
    int ret = -ENOENT;
    driver_lifecycle_begin();
    for (sdk_v2_class_binding_t *b = sdk_v2_classes; b; b = b->next) {
        if (b->spec != spec)
            continue;
        ret = sdk_v2_class_withdraw(&b->registration);
        break;
    }
    driver_lifecycle_end();
    return ret;
}
