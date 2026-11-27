#ifndef A20_SURFACE_WCN_H
#define A20_SURFACE_WCN_H

#include "drivers/bus/platform_bus.h"

#define SURFACE_WCN_PCIE_ATU_SIZE 0x1000UL
#define SURFACE_WCN_ATU_STRIDE 0x200U
#define SURFACE_WCN_ATU_WINDOWS (SURFACE_WCN_PCIE_ATU_SIZE / SURFACE_WCN_ATU_STRIDE)
#define SURFACE_WCN_ATU_INBOUND_CTRL2 0x104U

#ifdef CONFIG_SURFACE_DRIVERS
#define SURFACE_WCN_PCIE_DBI_BASE 0x7c000000UL
#define SURFACE_WCN_PCIE_DBI_SIZE 0x1000UL
#define SURFACE_WCN_PCIE_BUS_NUMBERS 0x18U
#define SURFACE_WCN_PCIE_MSI_ADDR 0x820U
#define SURFACE_WCN_PCIE_MSI_ENABLE 0x828U
#define SURFACE_WCN_PCIE_MSI_MASK 0x82cU
#define SURFACE_WCN_PCIE_MSI_STATUS 0x830U
#define SURFACE_WCN_PCI_COMMAND 0x04U
#define SURFACE_WCN_PCI_BAR0 0x10U
#define SURFACE_WCN_PCI_BRIDGE_MEM 0x20U
#define SURFACE_WCN_PCIE_ATU_BASE 0x7c001000UL
#define SURFACE_WCN_PCIE_CFG_BASE 0x7c100000UL
#define SURFACE_WCN_PCIE_CFG_SIZE 0x1000UL
#define SURFACE_WCN_PCIE_MEM_BASE 0x7c400000UL
#define SURFACE_WCN_PCIE_MEM_END  0x7e000000UL
#define SURFACE_WCN_PCIE_PARF_BASE 0x01c08000UL
#define SURFACE_WCN_PCIE_LTSSM 0x1b0U
#define SURFACE_WCN_PCIE_LTSSM_ENABLE (1U << 8)
#define SURFACE_WCN_PCIE_CLEAR_FLUSH (1U << 10)
#define SURFACE_WCN_PCIE_FLUSH_MODE (1U << 11)
#define SURFACE_WCN_PCIE_PARF_STATUS 0x230U
#define SURFACE_WCN_PCIE_FLUSH_COMPLETED (1U << 8)
#define SURFACE_PCIE_SMMUV3_BASE 0x15400000UL
#define SURFACE_WCN_PCIE_SID 0x40100U
extern platform_device_t surface_wcn;
bool surface_wcn_read_address(uintptr_t address);
bool surface_wcn_write_address(uintptr_t address);
int surface_wcn_try_read32(const volatile void *reg, uint32_t *value);
int surface_wcn_try_write32(volatile void *reg, uint32_t value);
int surface_wcn_try_read64(const volatile void *reg, uint64_t *value);
int surface_wcn_try_write64(volatile void *reg, uint64_t value);
#endif

#endif
