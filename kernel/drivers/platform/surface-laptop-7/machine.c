#include "drivers/platform/machine_profile.h"
#include "boot/context.h"
#include "core/arch.h"
#include "core/bootargs.h"
#include "core/klog.h"
#include "core/smp.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/timer.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_core.h"
#include "firmware/device.h"
#include "firmware/static.h"
#include "firmware.h"
#include "surface_usb.h"
#include "surface_smmu.h"
#include "surface_qspi.h"
#include "surface_wcn_resources.h"
#include "surface_clocks.h"
#include "surface_pinctrl.h"
#include "surface_reset.h"
int surface_drvmod_register(void);
#include "surface_workers.h"
#include "mm/mm.h"
#include "arch/aarch64/boot/uefi/handoff.h"

static unsigned surface_machine_smp_discover(smp_cpu_desc_t *cpus,
                                             unsigned capacity,
                                             uint64_t boot_mpidr)
{
    const char *args = bootargs_get();
    if (args && strstr(args, "a20.surface.smp=off"))
        return 0;
    /* hamoa.dtsi lists 3 clusters of 4 cores, including the fused-off
     * positions on some SKUs. PSCI reports those start failures. */
    static const uint64_t topology[] = {
        0x00000, 0x00100, 0x00200, 0x00300,
        0x10000, 0x10100, 0x10200, 0x10300,
        0x20000, 0x20100, 0x20200, 0x20300,
    };
    unsigned count = 0;
    cpus[count++] = (smp_cpu_desc_t){.hw_id = boot_mpidr};
    for (unsigned i = 0; i < ARRAY_SIZE(topology) && count < capacity; i++)
        if (topology[i] != boot_mpidr)
            cpus[count++] = (smp_cpu_desc_t){.hw_id = topology[i]};
    return count;
}

static bool workers_ready;

bool surface_workers_ready(void)
{
    return workers_ready;
}

/* The fallback tables below exist only for firmware that does not describe a
 * device.  A real DTB/ACPI node with the same compatible/HID is canonical and
 * must be allowed to bind before the board publishes a synthetic copy. */
static bool surface_firmware_has(const char *id)
{
    if (!id)
        return false;
    device_t *dev = device_find_get_by_firmware_id(id);
    if (!dev)
        return false;
    device_put(dev);
    return true;
}

#ifdef CONFIG_SURFACE_GUI
static bool surface_firmware_mmio_has(uint64_t physical)
{
    device_t *dev = device_find_get_by_mmio_bus(physical, &platform_bus);
    if (!dev)
        return false;
    device_put(dev);
    return true;
}
#endif

static resource_t surface_sam_resources[] = {
    {RES_MMIO, 0x00b88000, 0x00b8bfff, 0, "GENI UART2"},
    {RES_MMIO, 0x00bc0000, 0x00bc1fff, 0, "QUP0 wrapper"},
    {RES_MMIO, 0x0f108000, 0x0f10b003, 0, "UART GPIO8..11"},
    {RES_MMIO, 0x00142274, 0x00142343, 0, "GCC QUP0 SE2"},
    {RES_MMIO, 0x00123000, 0x00123007, 0, "GCC QUP0 AHB"},
};

static platform_device_t surface_keyboard = {
    .dev = {
        .name = "surface-keyboard",
        .software_id = "qcom,geni-uart",
        .res = surface_sam_resources,
        .res_count = ARRAY_SIZE(surface_sam_resources),
    },
};

#ifdef CONFIG_SURFACE_DRIVERS
platform_device_t surface_wcn = {
    .dev = {
        .name = "surface-wcn7850",
        .software_id = "a20,romulus13-wcn7850",
        .res = wcn_resources,
        .res_count = ARRAY_SIZE(wcn_resources),
    },
};
#endif

static void surface_machine_firmware_devices(const a64_uefi_handoff_t *handoff)
{
#ifdef CONFIG_SURFACE_DRIVERS
    if (handoff->header_bytes == sizeof(a64_uefi_surface_handoff_t)) {
        const a64_uefi_surface_handoff_t *surface = (const void *)handoff;
        const uint8_t *mac = surface->wifi_mac;
        if (!(mac[0] & 1U) && (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]))
            surface_wcn.dev.plat_data = (void *)mac;
    }
#else
    (void)handoff;
#endif
}

#ifdef CONFIG_SURFACE_DRIVERS

static resource_t surface_smmu_resources[] = {
    /* hamoa.dtsi: includes GR0, GR1 and the context banks. */
    {RES_MMIO, SURFACE_APPS_SMMU_BASE, SURFACE_APPS_SMMU_BASE + SURFACE_APPS_SMMU_SIZE - 1,
     0, "Apps SMMU"},
};
static platform_device_t surface_smmu = {
    .dev = {
        .name = "surface-apps-smmu",
        .software_id = "qcom,x1e80100-smmu-500",
        .res = surface_smmu_resources,
        .res_count = ARRAY_SIZE(surface_smmu_resources),
    },
};
static resource_t surface_lid_resources[] = {
    {RES_MMIO, 0x0f102000, 0x0f102007, 0, "Hall GPIO2"},
};
static platform_device_t surface_lid_switch = {
    .dev = {
        .name = "surface-lid",
        .software_id = "gpio-keys",
        .res = surface_lid_resources,
        .res_count = ARRAY_SIZE(surface_lid_resources),
    },
};
/* hamoa.dtsi and the X1E80100 GCC driver. The interrupt numbers include
 * the GIC's 32-ID offset for SPIs. Each controller owns a separate SID. */
#define SURFACE_DWC3_HOST(id, suffix, base, gcc, irq, sid, cfg, phys, window)    \
    static resource_t surface_xhci_##id##_resources[] = {                     \
        {RES_MMIO, base, (base) + 0x7fff, IORESOURCE_MMIO_32BIT, "DWC3 xHCI"},  \
        {RES_IRQ, irq, irq, IORESOURCE_IRQ_LEVEL, "DWC3 host IRQ"},              \
    };                                                                       \
    static struct surface_usb_port surface_usb_##id = {                      \
        .xhci.dev = {                                                        \
            .name = "surface-xhci-" suffix,                                   \
            .software_id = "a20,dwc3-xhci",                                   \
            .res = surface_xhci_##id##_resources,                             \
            .res_count = ARRAY_SIZE(surface_xhci_##id##_resources),           \
        },                                                                   \
        .stream_id = sid,                                                    \
        .cfg_clk_offset = cfg,                                               \
        .clock_window = window,                                              \
        .usb2_phys = phys,                                                   \
    };                                                                       \
    static resource_t surface_dwc3_##id##_resources[] = {                     \
        {RES_MMIO, gcc, (gcc) + (cfg) + 7, 0, "GCC USB30"},                    \
        {RES_MMIO, (base) + SURFACE_USB_GLOBALS, (base) + 0xc6ff, 0,            \
         "DWC3 globals"},                                                     \
    };                                                                       \
    static platform_device_t surface_dwc3_##id = {                            \
        .dev = {                                                             \
            .name = "surface-usb-" suffix,                                    \
            .software_id = "a20,romulus13-dwc3-retained",                     \
            .res = surface_dwc3_##id##_resources,                             \
            .res_count = ARRAY_SIZE(surface_dwc3_##id##_resources),           \
            .plat_data = &surface_usb_##id,                                   \
        },                                                                   \
    }

SURFACE_DWC3_HOST(a,  "a",  SURFACE_USB_A_BASE,  SURFACE_USB_A_GCC,
                 339, 0x1400, SURFACE_USB_MP_CFG_CLK, 2,
                 SURFACE_CLK_WINDOW_USB_A);
SURFACE_DWC3_HOST(c0, "c0", SURFACE_USB_C0_BASE, SURFACE_USB_C0_GCC,
                 387, 0x1420, SURFACE_USB_SS_CFG_CLK, 1,
                 SURFACE_CLK_WINDOW_USB_C0);
SURFACE_DWC3_HOST(c1, "c1", SURFACE_USB_C1_BASE, SURFACE_USB_C1_GCC,
                 389, 0x1460, SURFACE_USB_SS_CFG_CLK, 1,
                 SURFACE_CLK_WINDOW_USB_C1);

static platform_device_t *const surface_dwc3_hosts[] = {
    &surface_dwc3_a, &surface_dwc3_c0, &surface_dwc3_c1,
};
#undef SURFACE_DWC3_HOST
#endif

#ifdef CONFIG_SURFACE_TOUCHPAD
/* hamoa.dtsi and x1e80100-microsoft-romulus13.dts. */
static resource_t surface_touchpad_resources[] = {
    [SURFACE_QSPI_SE] = {RES_MMIO, 0x0088c000, 0x0088ffff, 0, "GENI QUP2 SE3"},
    [SURFACE_QSPI_QUP] = {RES_MMIO, 0x008c0000, 0x008c1fff, 0, "QUP2 wrapper"},
    [SURFACE_QSPI_GPI] = {RES_MMIO, 0x00800000, 0x0085ffff, 0, "GPI DMA2"},
    [SURFACE_QSPI_SE_CLOCK] = {RES_MMIO, 0x0011e3b4, 0x0011e40b, 0, "GCC QUP2 SE3"},
    [SURFACE_QSPI_AHB_CLOCK] = {RES_MMIO, 0x001232a0, 0x001232ab, 0, "GCC QUP2 AHB/core"},
    [SURFACE_QSPI_GPIO_65] = {RES_MMIO, 0x0f141000, 0x0f143007, 0, "5 V and QSPI GPIO65..67"},
    [SURFACE_QSPI_GPIO_76] = {RES_MMIO, 0x0f14c000, 0x0f14f007, 0, "QSPI GPIO76..79"},
    [SURFACE_QSPI_GPIO_ATTN] = {RES_MMIO, 0x0f103000, 0x0f103007, 0, "Touchpad GPIO3"},
    [SURFACE_QSPI_GPIO_RESET] = {RES_MMIO, 0x0f178000, 0x0f178007, 0, "Touchpad GPIO120"},
};
static platform_device_t surface_touchpad = {
    .dev = {
        .name = "surface-touchpad",
        .software_id = "hid-over-spi",
        .res = surface_touchpad_resources,
        .res_count = ARRAY_SIZE(surface_touchpad_resources),
    },
};
#endif

#ifdef CONFIG_SURFACE_GUI
static const char geni_i2c_compatible[] = "qcom,geni-i2c";
static const char touchscreen_compatible[] = "a20,romulus13-hid-touchscreen";
static const uint32_t touchscreen_address = 0x34;
static const uint32_t touchscreen_descriptor = 0;
static const fw_static_property_t geni_i2c_properties[] = {
    {"compatible", {geni_i2c_compatible, sizeof(geni_i2c_compatible), FW_ORDER_NATIVE}},
};
static const fw_static_property_t touchscreen_properties[] = {
    {"compatible", {touchscreen_compatible, sizeof(touchscreen_compatible), FW_ORDER_NATIVE}},
    {"reg", {&touchscreen_address, sizeof(touchscreen_address), FW_ORDER_NATIVE}},
    {"hid-descr-addr", {&touchscreen_descriptor, sizeof(touchscreen_descriptor), FW_ORDER_NATIVE}},
};
static const fw_resource_t geni_i2c_resources[] = {
    {FW_RESOURCE_MEMORY, 0x00a80000, 0x4000, 0, "GENI QUP1 SE0"},
    {FW_RESOURCE_MEMORY, 0x00ac0000, 0x2000, 0, "QUP1 wrapper"},
    {FW_RESOURCE_MEMORY, 0x00118004, 0xc0, 0, "GCC QUP1 SE0"},
    {FW_RESOURCE_MEMORY, 0x00123150, 8, 0, "GCC QUP1 AHB"},
    {FW_RESOURCE_MEMORY, 0x0f120000, 0x1004, 0, "I2C GPIO32..33"},
    {FW_RESOURCE_MEMORY, 0x0f11f000, 8, 0, "Touchscreen reset GPIO31"},
    {FW_RESOURCE_MEMORY, 0x0f126000, 4, 0, "Touchscreen attention GPIO38 control"},
};
static const fw_resource_t touchscreen_resources[] = {
    {FW_RESOURCE_MEMORY, 0x0f126004, 4, 0, "Touchscreen attention GPIO38 level"},
};
static const fw_static_node_t touch_nodes[] = {
    {.name = "surface-peripherals", .parent = SIZE_MAX},
    {.name = "surface-geni-i2c", .parent = 0,
     .properties = geni_i2c_properties, .property_count = ARRAY_SIZE(geni_i2c_properties),
     .resources = geni_i2c_resources, .resource_count = ARRAY_SIZE(geni_i2c_resources)},
    {.name = "surface-touchscreen", .parent = 1,
     .properties = touchscreen_properties, .property_count = ARRAY_SIZE(touchscreen_properties),
     .resources = touchscreen_resources, .resource_count = ARRAY_SIZE(touchscreen_resources)},
};
static const fw_static_tree_t touch_tree = {touch_nodes, ARRAY_SIZE(touch_nodes)};
#endif

static void surface_machine_enumerate_devices(void) {
    (void)surface_drvmod_register();
    int clock_status = 0;
    if (!surface_firmware_has("qcom,x1e80100-gcc"))
        clock_status = platform_device_register(&surface_clocks);
    if (clock_status) {
        kwarn("[SURFACE] shared clock enumeration failed (%d)\n", clock_status);
        return;
    }
    int tlmm_status = 0;
    if (!surface_firmware_has("qcom,x1e80100-tlmm"))
        tlmm_status = platform_device_register(&surface_tlmm);
    if (tlmm_status)
        kwarn("[SURFACE] TLMM enumeration failed (%d)\n", tlmm_status);
#ifdef CONFIG_SURFACE_DRIVERS
    int reset_status = platform_device_register(&surface_pcie_resets);
    if (reset_status)
        kwarn("[SURFACE] PCIe reset enumeration failed (%d)\n", reset_status);
#endif
    const char *args = bootargs_get();
    if (!args || !strstr(args, "a20.surface.keyboard=off")) {
        int rc = platform_device_register(&surface_keyboard);
        if (rc)
            kwarn("[SURFACE] keyboard enumeration failed (%d)\n", rc);
    }
#ifdef CONFIG_SURFACE_GUI
    if ((!args || !strstr(args, "a20.surface.touchscreen=off")) &&
        !surface_firmware_mmio_has(0x00a80000)) {
        fw_node_t root;
        int rc = fw_static_init(&touch_tree, &root);
        if (!rc)
            rc = firmware_device_enumerate(&root);
        if (rc < 0)
            kwarn("[SURFACE] touchscreen enumeration failed (%d)\n", rc);
    }
#endif
#ifdef CONFIG_SURFACE_DRIVERS
    int lid = 0;
    if (!surface_firmware_has("gpio-keys"))
        lid = platform_device_register(&surface_lid_switch);
    if (lid)
        kwarn("[SURFACE] lid enumeration failed (%d)\n", lid);
    if (!args || !strstr(args, "a20.surface.radio=off")) {
        int rc = platform_device_register(&surface_wcn);
        if (rc)
            kwarn("[SURFACE] WCN7850 enumeration failed (%d)\n", rc);
    }
    bool usb = !args || !strstr(args, "a20.surface.usb=off");
    bool touchpad = false;
#ifdef CONFIG_SURFACE_TOUCHPAD
    touchpad = !args || !strstr(args, "a20.surface.touchpad=off");
#endif
    if ((usb || touchpad) &&
        !surface_firmware_has("qcom,x1e80100-smmu-500")) {
        int rc = platform_device_register(&surface_smmu);
        if (rc)
            kwarn("[SURFACE] Apps SMMU enumeration failed (%d)\n", rc);
    }
    if (usb) {
        for (unsigned i = 0; i < ARRAY_SIZE(surface_dwc3_hosts); i++) {
            platform_device_t *host = surface_dwc3_hosts[i];
            int rc = platform_device_register(host);
            if (rc)
                kwarn("[SURFACE] %s enumeration failed (%d)\n", host->dev.name, rc);
        }
    }
#ifdef CONFIG_SURFACE_TOUCHPAD
    if (touchpad) {
        int rc = platform_device_register(&surface_touchpad);
        if (rc)
            kwarn("[SURFACE] touchpad enumeration failed (%d)\n", rc);
    }
#endif
#endif
}

static void surface_machine_prepare_scheduler(void)
{
    workers_ready = true;
    (void)driver_retry_deferred();
}

#ifdef CONFIG_SURFACE_DRIVERS
static void surface_map_wcn_pcie(void)
{
    static uint64_t l2[ARCH_PT_ENTRIES] ALIGNED(PAGE_SIZE);
    static uint64_t l3[ARCH_PT_ENTRIES] ALIGNED(PAGE_SIZE);
    const uint64_t pa = SURFACE_WCN_PCIE_DBI_BASE;
    uint64_t *l1 = arch_pte_to_ptr(boot_pgdir[1]);
    uint64_t *slot = &l1[arch_pt_vpn(pa, 2)];
    if (*slot) {
        kwarn("[SURFACE-WCN] PCIe4 aperture slot already mapped\n");
        return;
    }

    /* DBI, unrolled iATU and the CFG0 page share the first 2 MiB slot.
     * BAR0 needs 2 MiB alignment and belongs to the separate MEM aperture. */
    const uint64_t flags = PTE_R | PTE_W | PTE_LEAF;
    l3[arch_pt_vpn(pa, 0)] = arch_pte_leaf(pa, flags);
    l3[arch_pt_vpn(SURFACE_WCN_PCIE_ATU_BASE, 0)] =
        arch_pte_leaf(SURFACE_WCN_PCIE_ATU_BASE, flags);
    l3[arch_pt_vpn(SURFACE_WCN_PCIE_CFG_BASE, 0)] =
        arch_pte_leaf(SURFACE_WCN_PCIE_CFG_BASE, flags);
    l2[arch_pt_vpn(pa, 1)] = arch_pte_from_pa(arch_page_table_pa(l3)) | PTE_DIR;
    for (uint64_t bar = SURFACE_WCN_PCIE_MEM_BASE;
         bar < SURFACE_WCN_PCIE_MEM_END; bar += PMD_SIZE)
        l2[arch_pt_vpn(bar, 1)] = arch_pte_block(bar, flags);
    arch_wmb();
    *slot = arch_pte_from_pa(arch_page_table_pa(l2)) | PTE_DIR;
    arch_tlb_flush();
}
#endif

static void surface_machine_early_init(void) {
#ifdef CONFIG_SURFACE_DRIVERS
    const char *args = boot_context_get()->command_line;
    if (!args || !strstr(args, "a20.surface.radio=off"))
        surface_map_wcn_pcie();
#endif
    printf("[SURFACE] Romulus13, virtual timer at %lu Hz\n",
           (unsigned long)aarch64_timer_freq());
}

/* This object is linked only into a MACHINE_PROFILE=surface-laptop-7 build;
 * the profile therefore names the machine selected by the instance, while
 * the generic aarch64-efi build has no builtin profile at all. */
static bool surface_machine_match(void)
{
    return true;
}

static const struct machine_profile surface_laptop_7_profile = {
    .name = "surface-laptop-7",
    .priority = 100,
    .match = surface_machine_match,
    .smp_discover = surface_machine_smp_discover,
    .firmware_devices = surface_machine_firmware_devices,
    .early_init = surface_machine_early_init,
    .enumerate_devices = surface_machine_enumerate_devices,
    .prepare_scheduler = surface_machine_prepare_scheduler,
};

const struct machine_profile *machine_profile_builtin(void)
{
    return &surface_laptop_7_profile;
}
