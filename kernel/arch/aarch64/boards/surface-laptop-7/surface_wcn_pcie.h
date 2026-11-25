#ifndef A20_SURFACE_WCN_PCIE_H
#define A20_SURFACE_WCN_PCIE_H

#include "core/types.h"
#include "surface_pcie_smmu.h"
#include "surface_wcn.h"

struct surface_wcn_atu_window {
    uint32_t regs[8];
};

struct surface_wcn_atu_lease {
    volatile uint8_t *reg;
    struct surface_wcn_atu_window saved;
};

struct surface_wcn_pcie {
    uint16_t subvendor, subdevice;
    uint32_t cmem_base, cmem_bytes;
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
    struct surface_pcie_smmu dma;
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
    uint32_t chip_reset_value;
    bool chip_reset_asserted;
};

int surface_wcn_pcie_inspect_mhi(volatile uint8_t *bar, uint32_t *environment);
int surface_wcn_pcie_probe(struct surface_wcn_pcie *pcie);
int surface_wcn_pcie_setup_root(struct surface_wcn_pcie *pcie);
struct surface_wcn_power;
int surface_wcn_pcie_boot(struct surface_wcn_pcie *pcie, struct surface_wcn_power *power,
                           const void *firmware, size_t length);
int surface_wcn_pcie_poll_msi(struct surface_wcn_pcie *pcie);
int surface_wcn_pcie_restore(struct surface_wcn_pcie *pcie);
/* Caller holds physical PERST# asserted. Keeps DMA if the root cannot
 * confirm link-down and completion of outstanding transactions. */
int surface_wcn_pcie_restore_after_perst(struct surface_wcn_pcie *pcie);

#endif
