/*
 * Goldfish RTC driver (QEMU virt, MMIO 0x101000).
 * Module packaging lives in kernel/drvmod/modules/goldfish_rtc.c.
 *
 * The probe is read-only: full device ownership belongs to the user-space
 * rtcd service (dual-placement), so this kernel placement only reads the clock.
 */

#include <stdint.h>
#include "core/string.h"
#include "core/errno.h"
#include "drivers/core/driver_register.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_class.h"
#include "drivers/bus/platform_bus.h"

#define RTC_TIME_LOW  0x00
#define RTC_TIME_HIGH 0x04

#if defined(A20_KERNEL_BUILD) && !defined(CONFIG_DRIVER_MODULE)
#include "drivers/core/driver_hwapi.h"
#include "core/klog.h"
#define drv_log(...) kinfo(__VA_ARGS__)
static int goldfish_read_ns(device_t *dev, uint64_t phys, size_t size,
                            uint64_t *ns_out)
{
    (void)dev;
    volatile uint8_t *va = (volatile uint8_t *)arch_device_map_mmio(phys, size, 0);
    if (!va)
        return -EIO;
    uint32_t lo = readl(va + RTC_TIME_LOW);
    uint32_t hi = readl(va + RTC_TIME_HIGH);
    arch_device_unmap_mmio((void *)va, size);
    *ns_out = ((uint64_t)hi << 32) | lo;
    return 0;
}
#else
static int goldfish_read_ns(device_t *dev, uint64_t phys, size_t size,
                            uint64_t *ns_out)
{
    uintptr_t va = drv_map_mmio(dev, (uintptr_t)phys, size);
    if (!va)
        return -EIO;
    uint32_t lo = drv_read32(dev, RTC_TIME_LOW);
    uint32_t hi = drv_read32(dev, RTC_TIME_HIGH);
    drv_unmap_mmio(dev);
    *ns_out = ((uint64_t)hi << 32) | lo;
    return 0;
}
#endif

static int rtc_probe(device_t *dev)
{
    if (!dev)
        return -ENODEV;
    resource_t *res = device_get_resource(dev, RES_MMIO, 0);
    /* Both 32-bit registers must fit before mapping or touching the device.
     * Map only the read-only snapshot window, not a possibly huge resource. */
    if (!res || res->end < res->start || res->end > UINTPTR_MAX ||
        (res->start & 3u) || res->end - res->start < RTC_TIME_HIGH + 3u)
        return -ENODEV;
    uint64_t t = 0;
    int rc = goldfish_read_ns(dev, res->start,
                              RTC_TIME_HIGH + sizeof(uint32_t), &t);
    if (rc)
        return rc;
    drv_log("[GOLDFISH-RTC] probe ok: epoch_ns=%llu\n", (unsigned long long)t);
    return 0;
}

static int rtc_remove(device_t *dev)
{
#if defined(A20_KERNEL_BUILD) && !defined(CONFIG_DRIVER_MODULE)
    (void)dev;
#else
    if (dev)
        drv_unmap_mmio(dev);
#endif
    return 0;
}


static int rtc_class_read(device_t *dev, uint64_t *seconds)
{
    if (!dev || !seconds)
        return -EINVAL;
    resource_t *res = device_get_resource(dev, RES_MMIO, 0);
    if (!res || res->end < res->start || res->end - res->start < 7 ||
        (res->start & 3u))
        return -ENODEV;
    uint64_t t = 0;
    int rc = goldfish_read_ns(dev, res->start, 8, &t);
    if (rc)
        return rc;
    *seconds = t / 1000000000ULL;
    return 0;
}

static const rtc_dev_ops_t rtc_class_ops = {
    .read_time = rtc_class_read,
    /* The user-space rtcd service owns alarm programming and set_time. */
};

static const firmware_device_id_t firmware_ids[] = {
    {.id = "google,goldfish-rtc"}, {0}
};
static void rtc_shutdown(device_t *dev) { (void)dev; }
static driver_t rtc_driver = {
    .name = "goldfish-rtc",
    .firmware_ids = firmware_ids,
    .bus = &platform_bus,
    .read_only_probe = 1,   /* user service rtcd owns the device */
    .probe = rtc_probe,
    .remove = rtc_remove,
    .shutdown = rtc_shutdown,
    .class_type = DEV_CLASS_RTC,
    .class_ops = &rtc_class_ops,
};

DRIVER_REGISTER(rtc_driver);
