#ifndef A20_SURFACE_WCN_PCIE_H
#define A20_SURFACE_WCN_PCIE_H

#include "core/types.h"
#include "surface_pcie_smmu.h"
#include "wcn7850_reset.h"
#include "surface_wcn.h"

#define SURFACE_WLAN_MSI_ORDER 4U

struct surface_wcn_atu_window {
    uint32_t regs[8];
};

struct surface_wcn_atu_lease {
    volatile uint8_t *reg;
    struct surface_wcn_atu_window saved;
};

struct wcn7850_bus {
    uint16_t subvendor, subdevice;
    struct wcn7850_cmem cmem;
    volatile uint8_t *dbi;
    volatile uint8_t *atu;
    volatile uint8_t *config;
    volatile uint8_t *mem;
    volatile uint8_t *parf;
    volatile uint8_t *pcs;
    volatile uint8_t *smmu_regs;
    volatile uint8_t *bar;
    struct surface_wcn_atu_lease config_window, mem_window;
    uint32_t inbound_saved[SURFACE_WCN_ATU_WINDOWS];
    unsigned inbound_owned;
    struct wcn7850_dma dma;
    uint32_t saved_buses;
    uint32_t endpoint_command;
    uint32_t endpoint_bar_lo, endpoint_bar_hi;
    uint32_t bridge_command, bridge_mem;
    uint32_t endpoint_link_control;
    unsigned endpoint_link_offset;
    uint32_t saved_msi_addr[2], saved_msi_enable, saved_msi_mask;
    unsigned active_msi_cap;
    uint32_t observed_msi;
    bool assigned_bus;
    bool started_link;
    bool cold_endpoint, msi_receiver_owned;
    bool command_changed, bar_changed, bridge_changed;
    const bool *closing;
    bool mhi_dma_published;
    bool draining_after_perst;
    struct wcn7850_reset reset;
};

int surface_wcn_pcie_inspect_mhi(volatile uint8_t *bar, uint32_t *environment);
int surface_wcn_pcie_probe(struct wcn7850_bus *pcie);
int surface_wcn_pcie_setup_root(struct wcn7850_bus *pcie);
struct surface_wcn_power;
int surface_wcn_pcie_boot(struct wcn7850_bus *pcie, struct surface_wcn_power *power,
                           const void *firmware, size_t length);
int wcn7850_bus_poll_msi(struct wcn7850_bus *pcie);
int surface_wcn_pcie_restore(struct wcn7850_bus *pcie);
/* Caller holds physical PERST# asserted. Keeps DMA if the root cannot
 * confirm link-down and completion of outstanding transactions. */
int surface_wcn_pcie_restore_after_perst(struct wcn7850_bus *pcie);

#endif
