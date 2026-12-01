/*
 * Fixture-only driver for the ACPI _CRS refresh gate.
 *
 * The QEMU SSDT in tools/probes/fixtures registers AXXC0DE, a present device
 * whose _CRS changes when DIMM slot 0 becomes present.  This driver makes the
 * firmware-device rebind observable: remove() and probe() bracket the resource
 * replacement performed by firmware_device_refresh().  It is built only when
 * CONFIG_ACPI_CRS_TEST=y and no shipping board publishes that HID.
 */
#include "drivers/core/driver_core.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_register.h"
#include "core/stdio.h"
#include "core/string.h"

#ifdef CONFIG_ACPI_CRS_TEST

static void crs_test_log(device_t *dev, const char *phase) {
    resource_t *resource = device_get_resource(dev, RES_IOPORT, 0);
    if (!resource)
        resource = device_get_resource(dev, RES_MMIO, 0);
    if (resource)
        printf("[ACPI-CRS-TEST] %s %s type=%d range=0x%lx..0x%lx\n", phase,
               dev->name, (int)resource->type,
               (unsigned long)resource->start,
               (unsigned long)resource->end);
    else
        printf("[ACPI-CRS-TEST] %s %s range=none\n", phase, dev->name);
}

static int acpi_crs_test_probe(device_t *dev) {
    crs_test_log(dev, "probe");
    return 0;
}

static int acpi_crs_test_remove(device_t *dev) {
    crs_test_log(dev, "remove");
    return 0;
}

static int acpi_crs_test_match(device_t *dev) {
    /* PNP0C0F is shared with the DSDT PCI interrupt-link devices; only the
     * fixture node named TST0 belongs to this gate. */
    return dev && dev->name && !strcmp(dev->name, "TST0") &&
           fw_node_match_id(&dev->firmware_node, "PNP0C0F") > 0;
}

static const firmware_device_id_t acpi_crs_test_ids[] = {
    {.id = "PNP0C0F"},
    {0},
};

static driver_t acpi_crs_test_driver = {
    .name = "acpi-crs-test",
    .bus = &platform_bus,
    .firmware_ids = acpi_crs_test_ids,
    .match = acpi_crs_test_match,
    .probe = acpi_crs_test_probe,
    .remove = acpi_crs_test_remove,
    .class_type = DEV_CLASS_NONE,
};

DRIVER_REGISTER(acpi_crs_test_driver);

#endif
