/* Fixed resources and the EL1 synchronous MMIO-abort allowlist. */
#include "board_boot.h"
#include "drivers/core/driver_hwapi.h"
#include "surface_wcn_resources.h"
#include "surface_wcn_mhi.h"
#include "surface_wcn_platform.h"
#include "surface_wcn_phy_regs.h"
#include "surface_pcie_smmu.h"
#include "surface_pcie_smmu_regs.h"

#ifdef CONFIG_SURFACE_DRIVERS

resource_t wcn_resources[WCN_REGION_COUNT] = {
    [WCN_RAIL]    = {RES_MMIO, 0x0f1d6000, 0x0f1d6007, 0, "WCN 3.3V enable GPIO214"},
    [WCN_ENABLES] = {RES_MMIO, 0x0f174000, 0x0f175007, 0, "BT/WLAN enable GPIO116/117"},
    [WCN_PERST]   = {RES_MMIO, 0x0f192000, 0x0f192007, 0, "PCIe4 reset GPIO146"},
    [PCIE_GCC]    = {RES_MMIO, 0x0016b000, 0x0016b09f, 0, "GCC PCIe4"},
    [PCIE_DBI]    = {RES_MMIO, SURFACE_WCN_PCIE_DBI_BASE,
                    SURFACE_WCN_PCIE_DBI_BASE + SURFACE_WCN_PCIE_DBI_SIZE - 1,
                    0, "PCIe4 root port DBI"},
    [PCIE_ATU]    = {RES_MMIO, SURFACE_WCN_PCIE_ATU_BASE,
                    SURFACE_WCN_PCIE_ATU_BASE + SURFACE_WCN_PCIE_ATU_SIZE - 1,
                    0, "PCIe4 address translation"},
    [PCIE_CFG]    = {RES_MMIO, SURFACE_WCN_PCIE_CFG_BASE,
                    SURFACE_WCN_PCIE_CFG_BASE + SURFACE_WCN_PCIE_CFG_SIZE - 1,
                    0, "PCIe4 CFG0"},
    [PCIE_MEM]    = {RES_MMIO, SURFACE_WCN_PCIE_MEM_BASE,
                    SURFACE_WCN_PCIE_MEM_END - 1, 0, "PCIe4 memory aperture"},
    [PCIE_SMMU]   = {RES_MMIO, SURFACE_PCIE_SMMUV3_BASE,
                    SURFACE_PCIE_SMMUV3_BASE + 0xfff, 0, "PCIe SMMUv3 registers"},
    [PCIE_PARF]   = {RES_MMIO, SURFACE_WCN_PCIE_PARF_BASE,
                    SURFACE_WCN_PCIE_PARF_BASE + 0x2fff, 0, "PCIe4 PARF"},
    [PCIE_PCS]    = {RES_MMIO, 0x01c0e000, 0x01c0ffff, 0, "PCIe4 gen3x2 PHY"},
    [PCIE_PHY_GCC] = {RES_MMIO, 0x0016c000, 0x0016c007, 0, "GCC PCIe4 PHY GDSC"},
    [PCIE_RESETS] = {RES_MMIO, 0x001b3014, 0x001b3023, 0, "GCC PCIe4 resets"},
    [PCIE_NOC]    = {RES_MMIO, 0x00110014, 0x0011002f, 0, "GCC PCIe north status"},
    [PCIE_REF]    = {RES_MMIO, 0x01fd5100, 0x01fd5103, 0, "TCSR PCIe4 reference"},
    [PCIE_RSC]    = {RES_MMIO, 0x17520000, 0x1752ffff, 0, "APPS RPMh DRV2"},
    [PCIE_RSC_IRQ] = {RES_IRQ, 37, 37, IORESOURCE_IRQ_LEVEL, "APPS RPMh DRV2 completion"},
    [PCIE_CMD_DB] = {RES_MMIO, SURFACE_AOP_CMD_DB_BASE,
                    SURFACE_AOP_CMD_DB_BASE + SURFACE_AOP_CMD_DB_SIZE - 1,
                    IORESOURCE_MMIO_FIRMWARE_RO, "AOP command database"},
    [UART_GCC]    = {RES_MMIO, 0x00118764, 0x00118767, 0, "GCC QUP1 SE6 clock"},
    [UART_SE]     = {RES_MMIO, 0x00a98000, 0x00a9806b, 0, "GENI UART14"},
};

const struct surface_wcn_register wcn_registers[WCN_REGISTER_COUNT] = {
    [RAIL_LEVEL]     = {WCN_RAIL, 4},
    [BT_LEVEL]       = {WCN_ENABLES, 4},
    [WLAN_LEVEL]     = {WCN_ENABLES, 0x1004},
    [PERST_LEVEL]    = {WCN_PERST, 4},
    [PCIE_RESET]     = {PCIE_GCC, 0},
    [PCIE_POWER]     = {PCIE_GCC, 8},
    [PCIE_CFG_AHB]   = {PCIE_GCC, 0x34},
    [PCIE_ROOT_ID]   = {PCIE_DBI, 0},
    [PCIE_LINK]      = {PCIE_DBI, 0x72c},
    [PCIE_BUS_NUMBERS] = {PCIE_DBI, SURFACE_WCN_PCIE_BUS_NUMBERS},
    [PCIE_SMMU_IDR0]  = {PCIE_SMMU, 0x00},
    [PCIE_SMMU_IDR1]  = {PCIE_SMMU, 0x04},
    [PCIE_SMMU_CR0ACK] = {PCIE_SMMU, 0x24},
    [PCIE_SMMU_GBPA]  = {PCIE_SMMU, 0x44},
    [PCIE_SMMU_STRTAB_CFG] = {PCIE_SMMU, 0x88},
    [PCIE_PHY_POWER] = {PCIE_PHY_GCC, 4},
    [PCIE_PIPE_CLOCK] = {PCIE_GCC, 0x44},
    [UART_CLOCK]     = {UART_GCC, 0},
    [UART_INTERFACE] = {UART_SE, 0x64},
    [UART_PROTOCOL]  = {UART_SE, 0x68},
};

#include "surface_wcn_power_regs.h"
bool surface_wcn_power_address(uintptr_t physical, bool write)
{
    if (physical & 3U) return false;
    if (!write && physical >= DB_BASE && physical <= DB_BASE + DB_SIZE - 4) return true;
    if (physical < RSC_BASE || physical >= RSC_BASE + 0x10000) return false;
    unsigned off = physical - RSC_BASE;
    if (!write && (off == 0 || off == 0xc)) return true;
    if (off < TCS_BASE) return false;
    off -= TCS_BASE;
    if (off == 0 || off == 8) return true; /* global IRQ enable / W1C */
    if (!write && off == 4) return true;
    if (off / TCS_STRIDE >= ACTIVE_COUNT) return false;
    off %= TCS_STRIDE;
    for (unsigned n = 0; n < ARRAY_SIZE(layouts); n++) {
        const struct tcs_layout *l = &layouts[n];
        if (off == l->wait || off == l->control || off == l->enable ||
            off == l->message || off == l->address || off == l->data) return true;
        if (!write && (off == l->status || off == l->response)) return true;
    }
    return false;
}

struct region {uintptr_t start; unsigned bytes;};
static const struct region regions[WCN_PLAT_COUNT] = {
    [WCN_PLAT_GCC]={0x16b000,0xa0}, [WCN_PLAT_PHY_GCC]={0x16c000,8},
    [WCN_PLAT_VOTES]={0x152000,0x34}, [WCN_PLAT_RESETS]={0x1b3014,0x10},
    [WCN_PLAT_NOC]={0x110014,0x1c}, [WCN_PLAT_PLL]={0x100000,0x1c},
    [WCN_PLAT_PHY]={0x1c0e000,0x2000}, [WCN_PLAT_REF]={0x1fd5100,4},
    [WCN_PLAT_PARF]={SURFACE_WCN_PCIE_PARF_BASE,0x3000},
};
static const unsigned parf_offsets[]={0,0x20,0x40,0x174,0x1a8,0x350,0x354,0x358,0x35c,0x634,0x638,0x1000};

bool surface_wcn_platform_address(uintptr_t address, bool write)
{
    if (surface_wcn_power_address(address,write)) return true;
    if (address&3U) return false;
    for (unsigned i=0;i<WCN_PLAT_COUNT;i++) {
        const struct region *r=&regions[i];
        if (address<r->start || address-r->start>=r->bytes) continue;
        unsigned off=address-r->start;
        switch(i) {
        case WCN_PLAT_GCC:
            if (off==0 || off==4 || off==0x7c || off==0x64 || off==0x68 ||
                off==0x80 || off==0x84) return true;
            return !write && (off==8 || off==0x18 || off==0x1c || off==0x28 ||
                   off==0x34 || off==0x38 || off==0x44 || off==0x50 || off==0x54);
        case WCN_PLAT_PHY_GCC: return off==0 || (!write && off==4);
        case WCN_PLAT_VOTES: return off==0 || off==8 || off==0x10 || off==0x28 || off==0x30;
        case WCN_PLAT_RESETS: return off==0 || off==8 || off==12;
        case WCN_PLAT_NOC: return !write && (off==0 || off==0x18);
        case WCN_PLAT_PLL: return !write && (off==0 || off==0x10 || off==0x14 || off==0x18);
        case WCN_PLAT_REF: return true;
        case WCN_PLAT_PARF:
            for (unsigned n=0;n<ARRAY_SIZE(parf_offsets);n++) if(off==parf_offsets[n]) return true;
            return off == SURFACE_WCN_PCIE_LTSSM || (!write && off == SURFACE_WCN_PCIE_PARF_STATUS);
        case WCN_PLAT_PHY:
            if (off==0x200 || off==0x240 || off==0x244) return true;
            if (!write && off==0x214) return true;
            for (unsigned n=0;n<ARRAY_SIZE(wcn_phy_config_offsets);n++) if(off==wcn_phy_config_offsets[n]) return true;
            return false;
        }
    }
    return false;
}
bool surface_pcie_smmu_write_address(uintptr_t off, unsigned width)
{
    if (width == 8)
        return off == STRTAB_BASE || off == CMDQ_BASE;
    return width == 4 && (off == CR0 || off == CR1 || off == CR2 || off == GBPA || off == IRQ_CTRL ||
                          off == GERRORN ||
                          off == STRTAB_CFG || off == CMDQ_PROD || off == CMDQ_CONS);
}

bool surface_pcie_smmu_read_address(uintptr_t off, unsigned width)
{
    return surface_pcie_smmu_write_address(off, width) ||
           (width == 4 && (off == IDR0 || off == IDR1 || off == IDR5 ||
                           off == CR0ACK || off == IRQ_CTRLACK || off == GERROR || off == GERRORN));
}

static bool in_mmio_region(uintptr_t addr, enum wcn_region region)
{
    return addr >= PAGE_OFFSET + wcn_resources[region].start &&
           addr <= PAGE_OFFSET + wcn_resources[region].end - 3 && !(addr & 3U);
}

bool surface_wcn_write_address(uintptr_t address)
{
    if (address >= PAGE_OFFSET && surface_wcn_platform_address(address - PAGE_OFFSET, true))
        return true;
    if (in_mmio_region(address, PCIE_SMMU))
        return surface_pcie_smmu_write_address(address - PAGE_OFFSET - SURFACE_PCIE_SMMUV3_BASE, 4);
    if (address == PAGE_OFFSET + SURFACE_WCN_PCIE_DBI_BASE + SURFACE_WCN_PCIE_BUS_NUMBERS)
        return true;
    if (in_mmio_region(address, PCIE_DBI)) {
        unsigned off = address - PAGE_OFFSET - SURFACE_WCN_PCIE_DBI_BASE;
        return off == SURFACE_WCN_PCI_COMMAND || off == SURFACE_WCN_PCI_BRIDGE_MEM ||
               off == 8 || off == 0x10 || off == 0x14 || off == 0x710 ||
               off == 0x80c || off == SURFACE_WCN_PCIE_MSI_ADDR ||
               off == SURFACE_WCN_PCIE_MSI_ADDR + 4 ||
               off == SURFACE_WCN_PCIE_MSI_ENABLE || off == SURFACE_WCN_PCIE_MSI_MASK ||
               off == SURFACE_WCN_PCIE_MSI_STATUS ||
               off == 0x890 || off == 0x8a8 || off == 0x8ac ||
               off == 0x8bc || (off >= 0x40 && off <= 0xfc) ||
               (off >= 0x10c && off < 0x700); /* validated Secondary PCIe capability */
    }
    if (in_mmio_region(address, PCIE_CFG)) {
        unsigned off = address - PAGE_OFFSET - SURFACE_WCN_PCIE_CFG_BASE;
        return off == SURFACE_WCN_PCI_COMMAND || off == SURFACE_WCN_PCI_BAR0 ||
               off == SURFACE_WCN_PCI_BAR0 + 4 || (off >= 0x40 && off <= 0xfc);
    }
    if (in_mmio_region(address, PCIE_MEM)) {
        unsigned off = address & (0x200000U - 1);
        return off < SURFACE_WCN_MHI_MMIO_BYTES || (off >= 0x80000 && off < 0x100000);
    }
    if (in_mmio_region(address, WCN_RAIL) || in_mmio_region(address, WCN_PERST))
        return true;
    if (in_mmio_region(address, WCN_ENABLES))
        return address >= PAGE_OFFSET + wcn_resources[WCN_ENABLES].start + 0x1000;
    if (!in_mmio_region(address, PCIE_ATU))
        return false;
    /* The outbound region is programmable. Only enable/disable the existing
     * inbound region, without programming any inbound range or target. */
    const unsigned offset = (address - PAGE_OFFSET - SURFACE_WCN_PCIE_ATU_BASE) % SURFACE_WCN_ATU_STRIDE;
    return offset <= 0x18 || offset == 0x20 || offset == SURFACE_WCN_ATU_INBOUND_CTRL2;
}

bool surface_wcn_read_address(uintptr_t address)
{
    if (address >= PAGE_OFFSET && surface_wcn_platform_address(address - PAGE_OFFSET, false))
        return true;
    if (in_mmio_region(address, PCIE_SMMU))
        return surface_pcie_smmu_read_address(address - PAGE_OFFSET - SURFACE_PCIE_SMMUV3_BASE, 4);
    if (in_mmio_region(address, PCIE_DBI) || surface_wcn_write_address(address) ||
        in_mmio_region(address, PCIE_CFG) || in_mmio_region(address, PCIE_PARF) ||
        in_mmio_region(address, PCIE_PCS))
        return true;
    for (unsigned i = 0; i < ARRAY_SIZE(wcn_registers); i++) {
        const typeof(*wcn_registers) *reg = &wcn_registers[i];
        if (address == PAGE_OFFSET + wcn_resources[reg->region].start + reg->offset)
            return true;
    }
    return false;
}

#endif
