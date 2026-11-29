/* Romulus13 IPTS touchpad on QUP2 SE3. */
#include "drivers/hid/ipts/ipts-touchpad.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_register.h"
#include "core/errno.h"
#include "surface_qspi.h"
#include "surface_workers.h"

#ifdef CONFIG_SURFACE_TOUCHPAD
static int transfer(void *context, bool read, uint8_t opcode, uint32_t address,
                    unsigned dummy, void *data, size_t size)
{
    return surface_qspi_transfer(context, read, opcode, address, dummy, data, size);
}

static int open_bus(device_t *dev, struct hid_spi_io *io)
{
    struct surface_qspi *bus = NULL;
    int rc = surface_qspi_open(dev, &bus);
    /* Even a partial acquisition is owned until remove succeeds. */
    *io = (struct hid_spi_io){.context = bus, .transfer = transfer};
    return rc;
}

static int close_bus(void *context)
{
    struct surface_qspi *bus = context;
    return surface_qspi_close(&bus);
}

static bool attention(void *bus) { return surface_qspi_attention(bus); }
static void power_on(void *bus) { surface_qspi_power_on(bus); }
static void reset(void *bus, bool asserted) { surface_qspi_reset(bus, asserted); }

static const struct ipts_platform_ops romulus_touchpad = {
    .open = open_bus, .close = close_bus, .attention = attention,
    .power_on = power_on, .reset = reset, .reset_ms = 300, .power_ms = 1100,
};

static int touchpad_probe(device_t *dev)
{
    return surface_workers_ready() ? ipts_touchpad_probe(dev, &romulus_touchpad) : -EPROBE_DEFER;
}

static const firmware_device_id_t touchpad_ids[] = {
    /* Standard SPI-HID binding; the a20 id describes the ACPI-only fallback
     * device that also carries the QUP/GPI/clock/GPIO windows. */
    {.id = "hid-over-spi"},
    {.id = "a20,romulus13-touchpad"},
    {0},
};
static driver_t touchpad_driver = {
    .name = "surface-touchpad", .bus = &platform_bus, .firmware_ids = touchpad_ids,
    .probe = touchpad_probe, .remove = ipts_touchpad_remove,
    .class_type = DEV_CLASS_INPUT, .class_ops = &ipts_input_ops,
};
DRIVER_REGISTER(touchpad_driver);
#endif
