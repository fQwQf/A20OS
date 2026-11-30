#ifndef A20_BOARD_MODULE_DEVICES_H
#define A20_BOARD_MODULE_DEVICES_H
#include "firmware/static.h"
#include "firmware/device.h"
#include "drivers/core/driver_core.h"
#include "drivers/bus/platform_bus.h"
#include "core/panic.h"
#include "core/bootargs.h"
#include "core/string.h"

/* PC-AT fixed I/O nodes (i8042, PIT/speaker, CMOS RTC) are firmware devices
 * on every ACPI machine that has them.  A board may still publish synthetic
 * copies as an explicit debug escape hatch, but never by default: the old
 * unconditional injection made a generic PC look like a board description. */
static inline int board_legacy_fallback_enabled(void) {
#ifdef CONFIG_BOARD_QEMU_VIRT_X86_64
    /* QEMU's virtual board is a fixed test fixture; its synthetic PS/2,
     * PIT/speaker and CMOS nodes are part of the fixture, not a claim about
     * generic PC hardware. */
    return 1;
#else
    const char *args = bootargs_get();
    return args && strstr(args, "a20.x86.legacy=1") != NULL;
#endif
}

/* Deployment policy acts on the canonical firmware device. A user-owned
 * virtio window may already have a transport child sharing its MMIO base, so
 * lookups for board policy explicitly select the platform bus. A compile-time
 * fallback is admitted only when firmware did not describe that hardware. */
static inline int board_firmware_device_exists(uint64_t physical,
                                               const char *id) {
    device_t *device = physical
        ? device_find_get_by_mmio_bus(physical, &platform_bus) : NULL;
    if (!device && id)
        device = device_find_get_by_firmware_id(id);
    if (!device)
        return 0;
    device_put(device);
    return 1;
}
static inline void board_firmware_user_owned(uint64_t physical, const char *id,
                                             int owned) {
    device_t *device = physical
        ? device_find_get_by_mmio_bus(physical, &platform_bus) : NULL;
    if (!device && id)
        device = device_find_get_by_firmware_id(id);
    if (device) {
        device->user_owned = owned;
        device_put(device);
    }
}
static inline void
board_firmware_static_enumerate(const fw_static_tree_t *tree) {
    fw_node_t root;
    if (fw_static_init(tree, &root) || firmware_device_enumerate(&root) < 0)
        panic("board: invalid static device description");
}
#endif
