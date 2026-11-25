#ifndef A20_SURFACE_WCN_RESOURCES_H
#define A20_SURFACE_WCN_RESOURCES_H

#include "surface_wcn.h"
#include "drivers/core/driver_core.h"

enum wcn_region {
    WCN_RAIL, WCN_ENABLES, WCN_PERST, PCIE_GCC, PCIE_DBI, PCIE_ATU,
    PCIE_CFG, PCIE_MEM, PCIE_SMMU, PCIE_PARF, PCIE_PCS, PCIE_PHY_GCC,
    UART_GCC, UART_SE, PCIE_RESETS, PCIE_NOC, PCIE_REF,
    PCIE_RSC, PCIE_CMD_DB, PCIE_RSC_IRQ, WCN_REGION_COUNT,
};

enum wcn_register {
    RAIL_LEVEL, BT_LEVEL, WLAN_LEVEL, PERST_LEVEL, PCIE_RESET, PCIE_POWER,
    PCIE_CFG_AHB, PCIE_ROOT_ID, PCIE_LINK, PCIE_BUS_NUMBERS,
    PCIE_SMMU_IDR0, PCIE_SMMU_IDR1, PCIE_SMMU_CR0ACK, PCIE_SMMU_GBPA, PCIE_SMMU_STRTAB_CFG,
    PCIE_PHY_POWER, PCIE_PIPE_CLOCK,
    UART_CLOCK, UART_INTERFACE, UART_PROTOCOL, WCN_REGISTER_COUNT,
};

struct surface_wcn_register {
    enum wcn_region region;
    unsigned offset;
};

extern const struct surface_wcn_register wcn_registers[WCN_REGISTER_COUNT];
extern resource_t wcn_resources[WCN_REGION_COUNT];

#endif
