/*
 * Reference external driver built strictly against A20OS Driver SDK v1.
 * Notice: NO kernel-internal headers (-Ikernel or -Ikernel/include) are used.
 */

#include "a20_drv_sdk.h"

A20_SDK_DRIVER_DESCRIPTOR(
    A20_DRIVER_TYPE_CHAR,
    "sdk-char-probe",
    0,
    A20_DRIVER_FLAG_UNLOADABLE,
    0,
    { 0 }
);

static int sdk_char_probe_dev(a20_sdk_dev_t dev)
{
    (void)dev;
    return 0;
}

static int sdk_char_remove_dev(a20_sdk_dev_t dev)
{
    (void)dev;
    return 0;
}

static int sdk_char_read(a20_sdk_dev_t dev, void *buf, size_t count)
{
    (void)dev;
    (void)buf;
    (void)count;
    return 0;
}

static const a20_sdk_char_ops_v1_t sdk_char_ops = {
    .struct_size = sizeof(sdk_char_ops),
    .read = sdk_char_read,
};

static const a20_sdk_driver_v1_t sdk_char_driver = {
    .struct_size = sizeof(sdk_char_driver),
    .sdk_abi = A20_DRIVER_ABI_SDK_V1,
    .name = "sdk-char-probe",
    .bus = A20_SDK_BUS_NONE,
    .class_type = A20_SDK_CLASS_CHAR,
    .probe = sdk_char_probe_dev,
    .remove = sdk_char_remove_dev,
    .char_ops = &sdk_char_ops,
};

uintptr_t DriverEntry(void)
{
    int rc = drv_sdk_register_v1(&sdk_char_driver);
    if (rc < 0) {
        drv_log("[SDK-CHAR-PROBE] register failed: %d\n", rc);
        return (uintptr_t)rc;
    }
    drv_log("[SDK-CHAR-PROBE] registered via Stable Driver SDK v1\n");
    return 0;
}
