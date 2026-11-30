/*
 * Reference external driver built strictly against A20OS Driver SDK v2.
 *
 * It binds QEMU's pci-testdev (1b36:0005), exercises the v2 primitives, and
 * advertises A20_DRIVER_ABI_SDK_V2.  DriverEntry creates a workqueue and a
 * fence; probe/remove are real driver-core bind/unbind callbacks.  The module
 * is UNLOADABLE, so drvctl install -> activate -> unload covers SDK v2
 * registration, driver_unregister, device unbind and module page reclaim.
 *
 * No kernel-internal headers are available in this build; every symbol below
 * comes from kernel/include/driver-sdk.
 */

#include "a20_drv_sdk.h"
#include "a20_drv_sdk_v2.h"

A20_SDK_DRIVER_DESCRIPTOR_V2(
    A20_DRIVER_TYPE_CHAR,
    "sdk-v2-probe",
    A20_DRIVER_RES_MMIO,
    A20_DRIVER_FLAG_UNLOADABLE,
    1,
    A20_DRIVER_MATCH(A20_DRIVER_BUS_PCI, 0x1b36, 0x0005)
);

/* QEMU pci-testdev.  The device is only used to exercise the real bind and
 * unbind path; the probe does not touch BAR contents. */
static const a20_sdk_match_v1_t sdk_v2_ids[] = {
    { .vendor = 0x1b36, .device = 0x0005 },
    { 0 },
};

static volatile int sdk_v2_work_ran;

static void sdk_v2_work_callback(void *context)
{
    (void)context;
    sdk_v2_work_ran = 1;
}

static int sdk_v2_probe_dev(a20_sdk_dev_t dev)
{
    a20_sdk_resource_t resource;
    int has_mmio = drv_sdk_dev_get_resource(dev, A20_SDK_RES_MMIO, 0,
                                            &resource) == 0;
    drv_log("[SDK-V2-PROBE] probe dev=%s mmio=%d\n",
            drv_sdk_dev_name(dev), has_mmio);
    /* The range is owned by the PCI core.  remove deliberately does not free
     * it: device_unbind()/pci_bus_cleanup() must reclaim it after remove. */
    uint32_t base = 0;
    int vectors = drv_sdk_v2_pci_msix_vectors_alloc(dev, 2, &base);
    if (!vectors)
        drv_log("[SDK-V2-PROBE] vectors base=%u count=2\n", base);
    else
        drv_log("[SDK-V2-PROBE] vectors unavailable=%d\n", vectors);
    return 0;
}

static int sdk_v2_remove_dev(a20_sdk_dev_t dev)
{
    drv_log("[SDK-V2-PROBE] remove dev=%s\n", drv_sdk_dev_name(dev));
    return 0;
}

static int sdk_v2_read(a20_sdk_dev_t dev, void *buf, size_t count)
{
    (void)dev;
    (void)buf;
    (void)count;
    return 0;
}

static const a20_sdk_char_ops_v1_t sdk_v2_char_ops = {
    .struct_size = sizeof(sdk_v2_char_ops),
    .read = sdk_v2_read,
};

static const a20_sdk_driver_v1_t sdk_v2_driver = {
    .struct_size = sizeof(sdk_v2_driver),
    .sdk_abi = A20_DRIVER_ABI_SDK_V2,
    .name = "sdk-v2-probe",
    .bus = A20_SDK_BUS_PCI,
    .class_type = A20_SDK_CLASS_CHAR,
    .id_table = sdk_v2_ids,
    .probe = sdk_v2_probe_dev,
    .remove = sdk_v2_remove_dev,
    .char_ops = &sdk_v2_char_ops,
};

uintptr_t DriverEntry(void)
{
    a20_sdk_workqueue_t queue = drv_sdk_v2_workqueue_create();
    if (!queue) {
        drv_log("[SDK-V2-PROBE] workqueue create failed\n");
        return (uintptr_t)-1;
    }
    a20_sdk_work_t work = drv_sdk_v2_work_create(queue, sdk_v2_work_callback, NULL);
    if (!work) {
        drv_log("[SDK-V2-PROBE] work create failed\n");
        (void)drv_sdk_v2_workqueue_destroy(&queue, 0);
        return (uintptr_t)-1;
    }
    int rc = drv_sdk_v2_work_schedule(work, 0);
    if (!rc)
        rc = drv_sdk_v2_workqueue_flush(queue, 0);
    drv_sdk_v2_work_put(work);
    (void)drv_sdk_v2_workqueue_destroy(&queue, 0);

    a20_sdk_fence_t fence = drv_sdk_v2_fence_create();
    if (!fence) {
        drv_log("[SDK-V2-PROBE] fence create failed\n");
        return (uintptr_t)-1;
    }
    if (!rc)
        rc = drv_sdk_v2_fence_signal(fence, 0);
    if (!rc)
        rc = drv_sdk_v2_fence_wait(fence, 0, 0);
    if (!rc)
        rc = drv_sdk_v2_fence_status(fence);
    drv_sdk_v2_fence_put(fence);
    if (rc < 0) {
        drv_log("[SDK-V2-PROBE] work/fence smoke failed: %d\n", rc);
        return (uintptr_t)rc;
    }

    rc = drv_sdk_register_v2(&sdk_v2_driver);
    if (rc < 0) {
        drv_log("[SDK-V2-PROBE] register failed: %d\n", rc);
        return (uintptr_t)rc;
    }
    drv_log("[SDK-V2-PROBE] registered via Stable Driver SDK v2 work=%d\n",
            sdk_v2_work_ran);
    return 0;
}
