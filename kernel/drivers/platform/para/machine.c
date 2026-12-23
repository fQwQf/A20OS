/* SPDX-License-Identifier: Apache-2.0
 *
 * Runtime machine_profile for the 6-product Para Open Hardware Family:
 *   1. Para Card      (RK3572, 6.80mm quad USB-C + AIC8800D80 SDIO Wi-Fi 6 + C1 SBU UART2)
 *   2. Para Box       (RK3572, Dual RGMII GbE + M.2 NVMe + BQ25798 0ms UPS; self-dev & R3572A DTBs)
 *   3. Para Pocket    (RK3576, 7" 168x106mm Handheld KVM + 128GB UFS 2.0 4K + LT6911UXC CSI0 + STM32G431 EC)
 *   4. Para Book Lite (A14, RK3588 / Phase-2 RK3576, 13.5"/14" eDP + NVMe + ES8388 + I2C-HID + STM32G431 EC)
 *   5. Para Cube      (CIX P1 CD8180 12-core, Dual 2.5GbE + NVMe + ASM1166 1.4s staggered SATA)
 *   6. Para Book      (P15, CIX P1 CD8180 12-core, 15.3" 120Hz + Dual NVMe + STM32G431 EC)
 */
#include "para_machine.h"
#include "boot/context.h"
#include "core/arch.h"
#include "core/bootargs.h"
#include "core/klog.h"
#include "core/smp.h"
#include "core/string.h"
#include "drivers/audio/es8388_i2s.h"
#include "drivers/block/dw_sdio.h"
#include "drivers/block/sdhci.h"
#include "drivers/bus/pci_bus.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_core.h"
#include "drivers/net/dwmac_rk.h"
#include "firmware/acpi.h"
#include "firmware/node.h"
#include "uapi/a20/aic8800.h"
#include "uapi/a20/para_pmu.h"
#include "uapi/a20/para_pocket.h"

extern int arm_smmu_v3_init(void);
extern void pci_enumerate_segment(uint16_t segment, uintptr_t ecam_base,
                                  int bus_start, int bus_end);

static para_variant_t g_para_variant = PARA_VARIANT_UNKNOWN;

const char *para_machine_variant_name(para_variant_t v)
{
    switch (v) {
    case PARA_VARIANT_CARD_RK3572:      return "para-card-rk3572";
    case PARA_VARIANT_BOX_RK3572:       return "para-box-rk3572";
    case PARA_VARIANT_POCKET_RK3576:    return "para-pocket-rk3576";
    case PARA_VARIANT_BOOK_LITE_RK3588: return "para-book-lite-rk3588";
    case PARA_VARIANT_BOOK_LITE_RK3576: return "para-book-lite-rk3576";
    case PARA_VARIANT_BOOK_LITE_RK3668: return "para-book-lite-rk3668";
    case PARA_VARIANT_BOOK_RK3688:      return "para-book-rk3688";
    case PARA_VARIANT_CUBE_CD8180:      return "para-cube-cd8180";
    case PARA_VARIANT_BOOK_CD8180:      return "para-book-cd8180";
    default:                            return "para-generic-aarch64";
    }
}

static para_variant_t para_detect_variant(void)
{
    if (g_para_variant != PARA_VARIANT_UNKNOWN)
        return g_para_variant;

    const boot_context_t *boot = boot_context_get();
    if (boot && fw_node_valid(&boot->hardware_root)) {
        const fw_node_t *root = &boot->hardware_root;
        if (root->ops && root->ops->match_id) {
            if (root->ops->match_id(root, "para,card-rk3572") == 1)
                return (g_para_variant = PARA_VARIANT_CARD_RK3572);
            if (root->ops->match_id(root, "para,box-rk3572") == 1 ||
                root->ops->match_id(root, "para,box-r3572a") == 1)
                return (g_para_variant = PARA_VARIANT_BOX_RK3572);
            if (root->ops->match_id(root, "para,pocket-rk3576") == 1)
                return (g_para_variant = PARA_VARIANT_POCKET_RK3576);
            if (root->ops->match_id(root, "para,book-lite-rk3668") == 1 ||
                root->ops->match_id(root, "rockchip,rk3668") == 1)
                return (g_para_variant = PARA_VARIANT_BOOK_LITE_RK3668);
            if (root->ops->match_id(root, "para,book-rk3688") == 1 ||
                root->ops->match_id(root, "rockchip,rk3688") == 1)
                return (g_para_variant = PARA_VARIANT_BOOK_RK3688);
            if (root->ops->match_id(root, "para,book-lite-rk3576") == 1)
                return (g_para_variant = PARA_VARIANT_BOOK_LITE_RK3576);
            if (root->ops->match_id(root, "para,book-lite-rk3588") == 1)
                return (g_para_variant = PARA_VARIANT_BOOK_LITE_RK3588);
            if (root->ops->match_id(root, "para,cube-cd8180") == 1)
                return (g_para_variant = PARA_VARIANT_CUBE_CD8180);
            if (root->ops->match_id(root, "para,book-cd8180") == 1)
                return (g_para_variant = PARA_VARIANT_BOOK_CD8180);
            if (root->ops->match_id(root, "rockchip,rk3576") == 1)
                return (g_para_variant = PARA_VARIANT_POCKET_RK3576);
            if (root->ops->match_id(root, "rockchip,rk3572") == 1)
                return (g_para_variant = PARA_VARIANT_CARD_RK3572);
            if (root->ops->match_id(root, "rockchip,rk3588") == 1)
                return (g_para_variant = PARA_VARIANT_BOOK_LITE_RK3588);
            if (root->ops->match_id(root, "cix,sky1-cd8180") == 1)
                return (g_para_variant = PARA_VARIANT_BOOK_CD8180);
        }
    }

    const char *args = bootargs_get();
    if (args) {
        if (strstr(args, "a20.para=card"))
            return (g_para_variant = PARA_VARIANT_CARD_RK3572);
        if (strstr(args, "a20.para=box"))
            return (g_para_variant = PARA_VARIANT_BOX_RK3572);
        if (strstr(args, "a20.para=pocket"))
            return (g_para_variant = PARA_VARIANT_POCKET_RK3576);
        if (strstr(args, "a20.para=book-lite-rk3668") || strstr(args, "a20.para=a14-rk3668"))
            return (g_para_variant = PARA_VARIANT_BOOK_LITE_RK3668);
        if (strstr(args, "a20.para=book-rk3688") || strstr(args, "a20.para=p15-rk3688"))
            return (g_para_variant = PARA_VARIANT_BOOK_RK3688);
        if (strstr(args, "a20.para=book-lite-rk3576") || strstr(args, "a20.para=a14-rk3576"))
            return (g_para_variant = PARA_VARIANT_BOOK_LITE_RK3576);
        if (strstr(args, "a20.para=book-lite") || strstr(args, "a20.para=a14"))
            return (g_para_variant = PARA_VARIANT_BOOK_LITE_RK3588);
        if (strstr(args, "a20.para=cube"))
            return (g_para_variant = PARA_VARIANT_CUBE_CD8180);
        if (strstr(args, "a20.para=book") || strstr(args, "a20.para=p15"))
            return (g_para_variant = PARA_VARIANT_BOOK_CD8180);
    }

    if (arch_acpi_context())
        return (g_para_variant = PARA_VARIANT_BOOK_CD8180);
    return (g_para_variant = PARA_VARIANT_CARD_RK3572);
}

para_variant_t para_machine_detected_variant(void)
{
    return para_detect_variant();
}

static bool para_machine_match(void)
{
    return true;
}

static unsigned para_machine_smp_discover(smp_cpu_desc_t *cpus,
                                          unsigned capacity,
                                          uint64_t boot_mpidr)
{
    if (!capacity)
        return 0;
    const char *args = bootargs_get();
    if (args && strstr(args, "a20.para.smp=off")) {
        cpus[0] = (smp_cpu_desc_t){ .hw_id = boot_mpidr };
        return 1;
    }

    /* CIX P1 CD8180: 12 ARMv9 cores; RK3588/RK3576/RK3572: 8 DynamIQ cores */
    static const uint64_t rk_mpidrs[] = {
        0x000ULL, 0x100ULL, 0x200ULL, 0x300ULL,
        0x400ULL, 0x500ULL, 0x600ULL, 0x700ULL,
    };
    static const uint64_t cd8180_mpidrs[] = {
        0x000ULL, 0x100ULL, 0x200ULL, 0x300ULL,
        0x400ULL, 0x500ULL, 0x600ULL, 0x700ULL,
        0x800ULL, 0x900ULL, 0xA00ULL, 0xB00ULL,
    };

    para_variant_t v = para_detect_variant();
    const uint64_t *table = rk_mpidrs;
    size_t table_len = ARRAY_SIZE(rk_mpidrs);
    if (v == PARA_VARIANT_CUBE_CD8180 || v == PARA_VARIANT_BOOK_CD8180 || v == PARA_VARIANT_BOOK_RK3688) {
        table = cd8180_mpidrs;
        table_len = ARRAY_SIZE(cd8180_mpidrs);
    }

    unsigned count = 0;
    cpus[count++] = (smp_cpu_desc_t){ .hw_id = boot_mpidr, .platform_cookie = boot_mpidr };
    for (size_t i = 0; i < table_len && count < capacity; i++) {
        if (table[i] != boot_mpidr) {
            cpus[count] = (smp_cpu_desc_t){
                .hw_id = table[i], .platform_cookie = table[i]
            };
            count++;
        }
    }
    return count;
}

static bool para_mmio_present(uint64_t phys)
{
    device_t *dev = device_find_get_by_mmio_bus(phys, &platform_bus);
    if (!dev)
        return false;
    device_put(dev);
    return true;
}

static resource_t para_emmc_res[] = {
    { RES_MMIO, 0xfe2e0000ULL, 0xfe2effffULL, 0, "rk-sdhci-emmc" },
};
static const sdhci_platform_data_t para_emmc_pdata = {
    .input_hz     = 200000000U,
    .max_hz       = 50000000U,
    .spec_version = 2U,
};
static const device_id_t para_emmc_hwid = { 0x1D87U, 0xFE2EU, VENDOR_ANY, DEVICE_ANY, 0 };
static platform_device_t para_emmc_dev = {
    .dev = {
        .name        = "para-emmc0",
        .software_id = "rockchip,rk3588-dwcmshc",
        .hardware_id = &para_emmc_hwid,
        .plat_data   = (void *)&para_emmc_pdata,
        .res         = para_emmc_res,
        .res_count   = ARRAY_SIZE(para_emmc_res),
    },
};

static resource_t para_ufs_res[] = {
    { RES_MMIO, 0xfe2f0000ULL, 0xfe2fffffULL, 0, "rk3576-ufshc0" },
};
static const device_id_t para_ufs_hwid = {
    PARA_UFSHCD_PLATFORM_VENDOR, PARA_UFSHCD_PLATFORM_DEVICE, VENDOR_ANY, DEVICE_ANY, 0
};
static platform_device_t para_ufs_dev = {
    .dev = {
        .name        = "para-ufs0",
        .software_id = "rockchip,rk3576-ufshc",
        .hardware_id = &para_ufs_hwid,
        .res         = para_ufs_res,
        .res_count   = ARRAY_SIZE(para_ufs_res),
    },
};

static resource_t para_lt6911_res[] = {
    { RES_MMIO, 0xfdcb0000ULL, 0xfdcb3fffULL, 0, "rk3576-mipi-csi0-dphy" },
};
static const device_id_t para_lt6911_hwid = {
    PARA_LT6911_PLATFORM_VENDOR, PARA_LT6911_PLATFORM_DEVICE, VENDOR_ANY, DEVICE_ANY, 0
};
static platform_device_t para_lt6911_dev = {
    .dev = {
        .name        = "para-lt6911-kvm",
        .software_id = "lontium,lt6911uxc",
        .hardware_id = &para_lt6911_hwid,
        .res         = para_lt6911_res,
        .res_count   = ARRAY_SIZE(para_lt6911_res),
    },
};

static resource_t para_tca8418_res[] = {
    { RES_MMIO, 0xfead1000ULL, 0xfead10ffULL, 0, "para-pocket-tca8418" },
};
static const device_id_t para_tca8418_hwid = {
    PARA_TCA8418_PLATFORM_VENDOR, PARA_TCA8418_PLATFORM_DEVICE, VENDOR_ANY, DEVICE_ANY, 0
};
static platform_device_t para_tca8418_dev = {
    .dev = {
        .name        = "para-tca8418-kbd",
        .software_id = "ti,tca8418",
        .hardware_id = &para_tca8418_hwid,
        .res         = para_tca8418_res,
        .res_count   = ARRAY_SIZE(para_tca8418_res),
    },
};

static resource_t para_iqs7211_res[] = {
    { RES_MMIO, 0xfead1100ULL, 0xfead11ffULL, 0, "para-pocket-iqs7211e" },
};
static const device_id_t para_iqs7211_hwid = {
    PARA_IQS7211_PLATFORM_VENDOR, PARA_IQS7211_PLATFORM_DEVICE, VENDOR_ANY, DEVICE_ANY, 0
};
static platform_device_t para_iqs7211_dev = {
    .dev = {
        .name        = "para-iqs7211e-tp",
        .software_id = "azoteq,iqs7211e",
        .hardware_id = &para_iqs7211_hwid,
        .res         = para_iqs7211_res,
        .res_count   = ARRAY_SIZE(para_iqs7211_res),
    },
};

static resource_t para_lis2dw12_res[] = {
    { RES_MMIO, 0xfead1200ULL, 0xfead12ffULL, 0, "para-pocket-lis2dw12" },
};
static const device_id_t para_lis2dw12_hwid = {
    PARA_LIS2DW12_PLATFORM_VENDOR, PARA_LIS2DW12_PLATFORM_DEVICE, VENDOR_ANY, DEVICE_ANY, 0
};
static platform_device_t para_lis2dw12_dev = {
    .dev = {
        .name        = "para-lis2dw12-imu",
        .software_id = "st,lis2dw12",
        .hardware_id = &para_lis2dw12_hwid,
        .res         = para_lis2dw12_res,
        .res_count   = ARRAY_SIZE(para_lis2dw12_res),
    },
};

static resource_t para_sdmmc_res[] = {
    { RES_MMIO, 0xfe2c0000ULL, 0xfe2c3fffULL, 0, "rk-dw-sdmmc0" },
};
static const dw_sdio_platform_data_t para_sdmmc_pdata = {
    .input_hz   = 50000000U,
    .max_hz     = 25000000U,
    .fifo_depth = 256U,
};
static const device_id_t para_sdmmc_hwid = {
    DW_SDIO_PLATFORM_VENDOR, DW_SDIO_PLATFORM_DEVICE, VENDOR_ANY, DEVICE_ANY, 0
};
static platform_device_t para_sdmmc_dev = {
    .dev = {
        .name        = "para-sdmmc0",
        .software_id = "rockchip,rk3568-dw-mshc",
        .hardware_id = &para_sdmmc_hwid,
        .plat_data   = (void *)&para_sdmmc_pdata,
        .res         = para_sdmmc_res,
        .res_count   = ARRAY_SIZE(para_sdmmc_res),
    },
};

static resource_t para_aic8800_res[] = {
    { RES_MMIO, 0xfe2d0000ULL, 0xfe2d3fffULL, 0, "para-card-aic8800-sdio1" },
};
static const device_id_t para_aic8800_hwid = {
    A20_AIC8800_VENDOR_ID, A20_AIC8800_PRODUCT_D80, VENDOR_ANY, DEVICE_ANY, 0
};
static platform_device_t para_aic8800_dev = {
    .dev = {
        .name        = "para-aic8800-wlan",
        .software_id = "aicsemi,aic8800d80-sdio",
        .hardware_id = &para_aic8800_hwid,
        .res         = para_aic8800_res,
        .res_count   = ARRAY_SIZE(para_aic8800_res),
    },
};

static resource_t para_gmac0_res[] = {
    { RES_MMIO, 0xfe1b0000ULL, 0xfe1bffffULL, 0, "rk-eqos-gmac0" },
};
static resource_t para_gmac1_res[] = {
    { RES_MMIO, 0xfe1c0000ULL, 0xfe1cffffULL, 0, "rk-eqos-gmac1" },
};
static const device_id_t para_gmac_hwid = {
    DWMAC_RK_PLATFORM_VENDOR, DWMAC_RK_PLATFORM_DEVICE, VENDOR_ANY, DEVICE_ANY, 0
};
static platform_device_t para_gmac0_dev = {
    .dev = {
        .name        = "para-gmac0",
        .software_id = "rockchip,rk3572-gmac",
        .hardware_id = &para_gmac_hwid,
        .res         = para_gmac0_res,
        .res_count   = ARRAY_SIZE(para_gmac0_res),
    },
};
static platform_device_t para_gmac1_dev = {
    .dev = {
        .name        = "para-gmac1",
        .software_id = "rockchip,rk3572-gmac",
        .hardware_id = &para_gmac_hwid,
        .res         = para_gmac1_res,
        .res_count   = ARRAY_SIZE(para_gmac1_res),
    },
};

static resource_t para_xhci0_res[] = {
    { RES_MMIO, 0xfc000000ULL, 0xfc3fffffULL, 0, "dwc3-xhci-otg0" },
};
static resource_t para_xhci1_res[] = {
    { RES_MMIO, 0xfc400000ULL, 0xfc7fffffULL, 0, "dwc3-xhci-host1" },
};
static platform_device_t para_xhci0_dev = {
    .dev = {
        .name        = "para-xhci0",
        .software_id = "generic-xhci",
        .res         = para_xhci0_res,
        .res_count   = ARRAY_SIZE(para_xhci0_res),
    },
};
static platform_device_t para_xhci1_dev = {
    .dev = {
        .name        = "para-xhci1",
        .software_id = "generic-xhci",
        .res         = para_xhci1_res,
        .res_count   = ARRAY_SIZE(para_xhci1_res),
    },
};

static resource_t para_i2c0_res[] = {
    { RES_MMIO, 0xfead0000ULL, 0xfead0fffULL, 0, "dw-apb-i2c-pmu" },
};
static platform_device_t para_i2c0_dev = {
    .dev = {
        .name        = "para-i2c0",
        .software_id = "snps,designware-i2c",
        .res         = para_i2c0_res,
        .res_count   = ARRAY_SIZE(para_i2c0_res),
    },
};

static resource_t para_es8388_res[] = {
    { RES_MMIO, 0xfe470000ULL, 0xfe473fffULL, 0, "para-i2s0-tdm" },
};
static const es8388_platform_data_t para_es8388_pdata = {
    .i2c_bus  = 0,
    .i2c_addr = ES8388_I2C_DEFAULT_ADDR,
    .mclk_hz  = 12288000U,
};
static const device_id_t para_es8388_hwid = {
    ES8388_PLATFORM_VENDOR, ES8388_PLATFORM_DEVICE, VENDOR_ANY, DEVICE_ANY, 0
};
static platform_device_t para_es8388_dev = {
    .dev = {
        .name        = "para-es8388",
        .software_id = "everest,es8388",
        .hardware_id = &para_es8388_hwid,
        .plat_data   = (void *)&para_es8388_pdata,
        .res         = para_es8388_res,
        .res_count   = ARRAY_SIZE(para_es8388_res),
    },
};

static resource_t para_pmu_res[] = {
    { RES_MMIO, 0xfec20000ULL, 0xfec20fffULL, 0, "para-pmu-gpio0" },
};
static const device_id_t para_pmu_hwid = {
    PARA_PMU_PLATFORM_VENDOR, PARA_PMU_PLATFORM_DEVICE, VENDOR_ANY, DEVICE_ANY, 0
};
static platform_device_t para_pmu_dev = {
    .dev = {
        .name        = "para-pmu-ec0",
        .software_id = "para,pmu-ec",
        .hardware_id = &para_pmu_hwid,
        .res         = para_pmu_res,
        .res_count   = ARRAY_SIZE(para_pmu_res),
    },
};

static void para_register_if_absent(platform_device_t *pdev)
{
    if (!pdev || !pdev->dev.res || pdev->dev.res_count < 1)
        return;
    if (para_mmio_present(pdev->dev.res[0].start))
        return;
    (void)platform_device_register(pdev);
}

static void para_acpi_pcie_enumerate(void)
{
    const acpi_context_t *acpi = arch_acpi_context();
    if (!acpi)
        return;
    (void)arm_smmu_v3_init();
    acpi_table_t table;
    if (acpi_table_find(acpi, "MCFG", 0, &table) != ACPI_OK)
        return;
    size_t count = 0;
    if (acpi_mcfg_count(&table, &count) == ACPI_OK) {
        (void)acpi_pci_register_mmio_apertures();
        for (size_t i = 0; i < count; i++) {
            acpi_mcfg_entry_t entry;
            if (acpi_mcfg_get(&table, i, &entry) != ACPI_OK)
                continue;
            pci_enumerate_segment(entry.segment,
                                  (uintptr_t)(entry.base + PAGE_OFFSET),
                                  entry.start_bus, (int)entry.end_bus + 1);
        }
    }
    acpi_table_release(acpi, &table);
}

static void para_machine_early_init(void)
{
    para_variant_t v = para_detect_variant();
    klog_event(KLOG_INFO, "PARA-PROFILE",
               "hardware co-design profile active: variant=%s\n",
               para_machine_variant_name(v));
}

static void para_machine_enumerate_devices(void)
{
    para_variant_t v = para_detect_variant();
    const bool is_book_lite = (v == PARA_VARIANT_BOOK_LITE_RK3588 ||
                               v == PARA_VARIANT_BOOK_LITE_RK3576 ||
                               v == PARA_VARIANT_BOOK_LITE_RK3668);

    if (arch_acpi_context())
        para_acpi_pcie_enumerate();

    if (v == PARA_VARIANT_CARD_RK3572 || v == PARA_VARIANT_BOX_RK3572 ||
        v == PARA_VARIANT_POCKET_RK3576 || is_book_lite) {
        para_register_if_absent(&para_sdmmc_dev);
        para_register_if_absent(&para_xhci0_dev);
        para_register_if_absent(&para_xhci1_dev);
        para_register_if_absent(&para_i2c0_dev);
    }
    if (v == PARA_VARIANT_CARD_RK3572 || v == PARA_VARIANT_BOX_RK3572 || is_book_lite) {
        para_register_if_absent(&para_emmc_dev);
    }
    if (v == PARA_VARIANT_CARD_RK3572 || v == PARA_VARIANT_POCKET_RK3576) {
        para_register_if_absent(&para_aic8800_dev);
    }
    if (v == PARA_VARIANT_BOX_RK3572 || v == PARA_VARIANT_POCKET_RK3576) {
        para_register_if_absent(&para_gmac0_dev);
        if (v == PARA_VARIANT_BOX_RK3572)
            para_register_if_absent(&para_gmac1_dev);
    }
    if (v == PARA_VARIANT_POCKET_RK3576) {
        para_register_if_absent(&para_ufs_dev);
        para_register_if_absent(&para_lt6911_dev);
        para_register_if_absent(&para_tca8418_dev);
        para_register_if_absent(&para_iqs7211_dev);
        para_register_if_absent(&para_lis2dw12_dev);
        para_register_if_absent(&para_es8388_dev);
    }
    if (is_book_lite || v == PARA_VARIANT_BOOK_CD8180 || v == PARA_VARIANT_BOOK_RK3688) {
        para_register_if_absent(&para_es8388_dev);
    }
    para_register_if_absent(&para_pmu_dev);
}

static const struct machine_profile g_para_profile = {
    .name              = "para",
    .priority          = 100,
    .match             = para_machine_match,
    .smp_discover      = para_machine_smp_discover,
    .early_init        = para_machine_early_init,
    .enumerate_devices = para_machine_enumerate_devices,
};

const struct machine_profile *para_machine_profile_get(void)
{
    return &g_para_profile;
}

const struct machine_profile *machine_profile_builtin(void)
{
    return &g_para_profile;
}
