/*
 * AArch64 Early DriverStore overlay.  See
 * kernel/arch/riscv64/platform/early_drivers.c for the layout contract.
 */

#include "fs/rootfs_overlay.h"

#ifdef CONFIG_DRIVER_DEPLOYMENT_GENERIC

extern const unsigned char _binary_rtc_a20drv_start[], _binary_rtc_a20drv_end[];
extern const unsigned char _binary_virtio_blk_a20drv_start[], _binary_virtio_blk_a20drv_end[];
extern const unsigned char _binary_virtio_scsi_a20drv_start[], _binary_virtio_scsi_a20drv_end[];

#define EARLY_DRIVER_ENTRY(path_, sym_) \
    { path_, _binary_##sym_##_a20drv_start, \
      (size_t)(uintptr_t)_binary_##sym_##_a20drv_end, 0644 }

#define EARLY_DRIVER_DECLARE(sym_) \
    extern const unsigned char _binary_##sym_##_a20drv_start[], _binary_##sym_##_a20drv_end[]

#ifdef CONFIG_BOARD_SURFACE_LAPTOP_7
EARLY_DRIVER_DECLARE(surface_keyboard);
#ifdef CONFIG_SURFACE_DRIVERS
EARLY_DRIVER_DECLARE(usb_storage);
EARLY_DRIVER_DECLARE(usb_hub);
EARLY_DRIVER_DECLARE(usb_hid);
EARLY_DRIVER_DECLARE(xhci_platform);
EARLY_DRIVER_DECLARE(surface_usb);
#ifndef CONFIG_RAMFS_DISTRO
EARLY_DRIVER_DECLARE(surface_lid);
#endif
#endif
#if defined(CONFIG_SURFACE_GUI) && !defined(CONFIG_RAMFS_DISTRO)
EARLY_DRIVER_DECLARE(surface_geni_i2c);
EARLY_DRIVER_DECLARE(surface_i2c_hid);
#endif
#if defined(CONFIG_SURFACE_TOUCHPAD) && !defined(CONFIG_RAMFS_DISTRO)
EARLY_DRIVER_DECLARE(surface_touchpad);
#endif
#endif

rootfs_overlay_entry_t g_rootfs_driver_overlay[] = {
    EARLY_DRIVER_ENTRY("/boot/drivers/rtc.a20drv", rtc),
    EARLY_DRIVER_ENTRY("/boot/drivers/virtio-blk.a20drv", virtio_blk),
    EARLY_DRIVER_ENTRY("/boot/drivers/virtio-scsi.a20drv", virtio_scsi),
#ifdef CONFIG_BOARD_SURFACE_LAPTOP_7
    EARLY_DRIVER_ENTRY("/boot/drivers/surface-keyboard.a20drv", surface_keyboard),
#ifdef CONFIG_SURFACE_DRIVERS
    EARLY_DRIVER_ENTRY("/boot/drivers/usb-storage.a20drv", usb_storage),
    EARLY_DRIVER_ENTRY("/boot/drivers/usb-hub.a20drv", usb_hub),
    EARLY_DRIVER_ENTRY("/boot/drivers/usb-hid.a20drv", usb_hid),
    EARLY_DRIVER_ENTRY("/boot/drivers/xhci-platform.a20drv", xhci_platform),
    EARLY_DRIVER_ENTRY("/boot/drivers/surface-usb.a20drv", surface_usb),
#ifndef CONFIG_RAMFS_DISTRO
    EARLY_DRIVER_ENTRY("/boot/drivers/surface-lid.a20drv", surface_lid),
#endif
#endif
#if defined(CONFIG_SURFACE_GUI) && !defined(CONFIG_RAMFS_DISTRO)
    EARLY_DRIVER_ENTRY("/boot/drivers/surface-geni-i2c.a20drv", surface_geni_i2c),
    EARLY_DRIVER_ENTRY("/boot/drivers/surface-i2c-hid.a20drv", surface_i2c_hid),
#endif
#if defined(CONFIG_SURFACE_TOUCHPAD) && !defined(CONFIG_RAMFS_DISTRO)
    EARLY_DRIVER_ENTRY("/boot/drivers/surface-touchpad.a20drv", surface_touchpad),
#endif
#endif
};

const size_t g_rootfs_driver_overlay_count =
    sizeof(g_rootfs_driver_overlay) / sizeof(g_rootfs_driver_overlay[0]);

void rootfs_driver_overlay_init(void)
{
    for (unsigned i = 0; i < g_rootfs_driver_overlay_count; i++) {
        rootfs_overlay_entry_t *e = &g_rootfs_driver_overlay[i];
        e->size = e->size - (uintptr_t)e->content;
    }
}

#else

rootfs_overlay_entry_t g_rootfs_driver_overlay[] = {};
const size_t g_rootfs_driver_overlay_count = 0;
void rootfs_driver_overlay_init(void) {}

#endif /* CONFIG_DRIVER_DEPLOYMENT_GENERIC */
