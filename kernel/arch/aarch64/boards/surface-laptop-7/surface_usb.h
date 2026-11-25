#ifndef A20_SURFACE_USB_H
#define A20_SURFACE_USB_H

#include "drivers/bus/platform_bus.h"

#define SURFACE_USB_A_BASE   0x0a400000UL
#define SURFACE_USB_C0_BASE  0x0a600000UL
#define SURFACE_USB_C1_BASE  0x0a800000UL
#define SURFACE_USB_A_GCC    0x00117000UL
#define SURFACE_USB_C0_GCC   0x00139000UL
#define SURFACE_USB_C1_GCC   0x001a1000UL

#define SURFACE_USB_GCC_RESET      0x000U
#define SURFACE_USB_GCC_POWER      0x008U
#define SURFACE_USB_GCC_MASTER_CLK 0x018U
#define SURFACE_USB_MP_CFG_CLK     0x3ccU
#define SURFACE_USB_SS_CFG_CLK     0x08cU
#define SURFACE_USB_GLOBALS        0xc100U
#define SURFACE_USB_GCTL           0x010U
#define SURFACE_USB_GSNPSID        0x020U
#define SURFACE_USB_PHYCFG(port)   (0x100U + (port) * 4U)

/* Board description of the DWC3 host window and the DMA route it uses. */
struct surface_usb_port {
    platform_device_t xhci;
    device_t *smmu;
    uint16_t stream_id;
    uint16_t cfg_clk_offset;
    uint8_t usb2_phys;
};

int surface_usb_try_read32(const volatile void *reg, uint32_t *value);
int surface_usb_try_write32(volatile void *reg, uint32_t value);

#endif
