/*
 * AArch64 Early DriverStore overlay.  See
 * kernel/arch/riscv64/platform/early_drivers.c for the layout contract.
 */

#include "fs/rootfs_overlay.h"

#ifdef CONFIG_DRIVER_DEPLOYMENT_GENERIC

#define EARLY_MODULE(name, sym) \
    extern const unsigned char _binary_##sym##_a20drv_start[], _binary_##sym##_a20drv_end[];
#include "early-list.h"
#undef EARLY_MODULE

rootfs_overlay_entry_t g_rootfs_driver_overlay[] = {
#define EARLY_MODULE(name, sym) \
    { "/boot/drivers/" name, _binary_##sym##_a20drv_start, \
      (size_t)(uintptr_t)_binary_##sym##_a20drv_end, 0644 },
#include "early-list.h"
#undef EARLY_MODULE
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
