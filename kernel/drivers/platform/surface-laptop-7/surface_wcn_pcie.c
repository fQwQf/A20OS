/* Romulus13 PCIe4 WCN7850 transport. Register layouts follow DesignWare,
 * hamoa.dtsi and the Linux ath12k and MHI drivers. */
#include "core/errno.h"
#include "core/klog.h"
#include "drivers/core/driver_hwapi.h"
#include "surface_wcn.h"
#include "wcn7850_mhi.h"
#include "surface_wcn_pcie.h"
#include "surface_wcn_power.h"
#include "wcn7850_reset.h"

#define PCI_COMMAND_STATUS SURFACE_WCN_PCI_COMMAND
#define PCI_CLASS_REVISION 0x08
#define PCI_HEADER_TYPE    0x0c
#define PCI_BAR0           SURFACE_WCN_PCI_BAR0
#define PCI_BRIDGE_MEM     SURFACE_WCN_PCI_BRIDGE_MEM
#define PCI_CAP_PTR        0x34
#define PCI_STATUS_CAPS    BIT(20)
#define PCI_COMMAND_MEM    BIT(1)
#define PCI_COMMAND_MASTER BIT(2)
#define PCI_COMMAND_INTX_DISABLE BIT(10)
#define PCI_CAP_PM         0x01U
#define PCI_PMCSR          0x04U
#define PCI_PM_STATE_MASK  3U
#define PCI_CAP_MSI        0x05U
#define PCI_MSI_ENABLE     BIT(16)
#define PCI_MSI_MAX_ORDER  (7U << 17)
#define PCI_MSI_ORDER      (7U << 20)
#define PCI_MSI_ADDR_64    BIT(23)
#define PCI_MSI_MASKABLE   BIT(24)
#define WLAN_MSI_MASK      ((1U << (1U << SURFACE_WLAN_MSI_ORDER)) - 1)
#define PCI_CAP_EXP        0x10U
#define PCI_EXP_DEVICE     0x08U
#define PCI_EXP_TRANSACTIONS_PENDING BIT(21)
#define PCI_EXP_LINK       0x10
#define PCI_EXP_ASPM       3U
#define PCI_EXP_RCB        BIT(3)
#define PCI_LINK_DLLLA     BIT(29) /* link status bit 13, in upper half */
#define PCI_LINK_SPEED(value) (((value) >> 16) & 0xfU)
#define PCI_LINK_WIDTH(value) (((value) >> 20) & 0x3fU)
#define PCI_GEN3_CONFIG_WAIT_US 100000U
#define PCI_EXT_CAP_START  0x100U
#define PCI_EXT_CAP_AER    0x01U
#define PCI_EXT_CAP_SECPCI 0x19U
#define PCI_AER_UNCOR_STATUS 0x04U
#define PCI_AER_UNCOR_MASK   0x08U
#define PCI_AER_COR_STATUS   0x10U
#define PCI_AER_HEADER_LOG   0x1cU
#define PCI_SECPCI_LANE_EQ 0x0cU
#define GEN3_RELATED       0x890U
#define GEN3_EQ_CONTROL    0x8a8U
#define GEN3_EQ_FEEDBACK   0x8acU
#define PARF_DEVICE_TYPE   0x1000U
#define PARF_ROOT_COMPLEX  4U
#define PCS_SW_RESET       0x00U
#define PCS_STATUS         0x14U
#define PCS_POWER_DOWN     0x40U
#define PCS_START          0x44U
#define PCS_NOT_READY      BIT(6)
#define PCS_START_BOTH     (BIT(0) | BIT(1))
#define WCN7850_ID          0x110717cbU
#define WCN7850_BAR0_SIZE   0x200000U
#define WCN7850_BAR0_64BIT  0x04U

#define ATU_CTRL1          0x00
#define ATU_CTRL2          0x04
#define ATU_VIEWPORT       0x900
#define ATU_REGION_ENABLE  BIT(31)
#define ATU_INCREASE_REGION_SIZE BIT(13)
#define ATU_CFG_SHIFT_MODE BIT(28)
#define ATU_TYPE_MASK      0x1fU
#define ATU_TYPE_CFG0      4U
#define ATU_TYPE_CFG1      5U
#define ATU_TYPE_MEM       0U
#define MMIO_UNAVAILABLE   0xffffffffU

enum atu_register {
    OB_BASE_LO, OB_BASE_HI, OB_LIMIT_LO, OB_LIMIT_HI,
    OB_TARGET_LO, OB_TARGET_HI, OB_CTRL1, OB_CTRL2,
};

static const unsigned atu_offsets[] = {
    [OB_BASE_LO] = 0x08, [OB_BASE_HI] = 0x0c,
    [OB_LIMIT_LO] = 0x10, [OB_LIMIT_HI] = 0x20,
    [OB_TARGET_LO] = 0x14, [OB_TARGET_HI] = 0x18,
    [OB_CTRL1] = ATU_CTRL1, [OB_CTRL2] = ATU_CTRL2,
};

STATIC_ASSERT(ARRAY_SIZE(atu_offsets) ==
              ARRAY_SIZE(((struct surface_wcn_atu_window *)0)->regs), wcn_atu_window);

static int find_capability(const volatile uint8_t *config, unsigned id,
                           unsigned *offset, uint32_t *value)
{
    uint32_t current;
    int rc = surface_wcn_try_read32(config + PCI_COMMAND_STATUS, &current);
    if (rc || !(current & PCI_STATUS_CAPS))
        return rc ? rc : -ENODEV;
    rc = surface_wcn_try_read32(config + PCI_CAP_PTR, &current);
    if (rc)
        return rc;

    unsigned next = current & 0xffU;
    uint64_t visited = 0;
    while (next >= 0x40 && next <= 0xfc && !(next & 3U)) {
        uint64_t bit = 1ULL << (next / 4);
        if (visited & bit)
            return -EIO;
        visited |= bit;
        rc = surface_wcn_try_read32(config + next, &current);
        if (rc)
            return rc;
        if ((current & 0xffU) == id) {
            *offset = next;
            *value = current;
            return 0;
        }
        next = (current >> 8) & 0xffU;
    }
    return next ? -EIO : -ENODEV;
}

static int link_status(const struct wcn7850_bus *pcie, uint32_t *link)
{
    unsigned cap;
    int rc = find_capability(pcie->dbi, PCI_CAP_EXP, &cap, link);
    if (rc || cap > 0xfc - PCI_EXP_LINK)
        return rc ? rc : -EIO;
    rc = surface_wcn_try_read32(pcie->dbi + cap + PCI_EXP_LINK, link);
    if (rc || *link == MMIO_UNAVAILABLE)
        return rc ? rc : -EIO;
    return (*link & PCI_LINK_DLLLA) ? 0 : -EAGAIN;
}

static int check_link(const struct wcn7850_bus *pcie)
{
    uint32_t link;
    return link_status(pcie, &link);
}

static int configure_gen3_equalization(struct wcn7850_bus *pcie);

static int start_link(struct wcn7850_bus *pcie)
{
    int rc = check_link(pcie);
    if (rc != -EAGAIN)
        return rc;
    if (!pcie->parf || !pcie->pcs) {
        klog_event(KLOG_INFO, "SURFACE-WCN",
                   "PCIe4 link down, DMA isolation or PHY/clock prerequisite unavailable\n");
        return -ENODEV;
    }

    uint32_t type, reset, status, power, start;
    if ((rc = surface_wcn_try_read32(pcie->parf + PARF_DEVICE_TYPE, &type)) ||
        (rc = surface_wcn_try_read32(pcie->pcs + PCS_SW_RESET, &reset)) ||
        (rc = surface_wcn_try_read32(pcie->pcs + PCS_STATUS, &status)) ||
        (rc = surface_wcn_try_read32(pcie->pcs + PCS_POWER_DOWN, &power)) ||
        (rc = surface_wcn_try_read32(pcie->pcs + PCS_START, &start)))
        return rc;
    if (type != PARF_ROOT_COMPLEX || (reset & 1U) || (status & PCS_NOT_READY) ||
        !(power & 1U) || (start & PCS_START_BOTH) != PCS_START_BOTH) {
        klog_event(KLOG_INFO, "SURFACE-WCN",
                   "PCIe4 PHY not ready: type=0x%x reset=0x%x status=0x%x power=0x%x start=0x%x\n",
                   type, reset, status, power, start);
        return -ENODEV;
    }

    volatile uint8_t *reg = pcie->parf + SURFACE_WCN_PCIE_LTSSM;
    uint32_t ltssm;
    rc = surface_wcn_try_read32(reg, &ltssm);
    if (rc || ltssm == MMIO_UNAVAILABLE)
        return rc ? rc : -EIO;
    if (ltssm & SURFACE_WCN_PCIE_FLUSH_MODE) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 link training blocked by flush, PARF_LTSSM=0x%x\n", ltssm);
        return -EBUSY;
    }
    if (!(ltssm & SURFACE_WCN_PCIE_LTSSM_ENABLE)) {
        rc = configure_gen3_equalization(pcie);
        if (rc)
            return rc;
        pcie->started_link = true;
        rc = surface_wcn_try_write32(reg, (ltssm & ~SURFACE_WCN_PCIE_CLEAR_FLUSH) |
                                    SURFACE_WCN_PCIE_LTSSM_ENABLE);
        if (rc)
            return rc;
    }

    for (unsigned i = 0; i < 100; i++) {
        udelay(10000);
        rc = check_link(pcie);
        if (!rc) {
            /* PCIe 6.0 §6.6.1 requires 100 ms after link training on
             * Gen3-capable ports before the first endpoint config request.
             * Linux DesignWare applies the same post-training delay. */
            udelay(PCI_GEN3_CONFIG_WAIT_US);
            return check_link(pcie);
        }
        if (rc != -EAGAIN)
            return rc;
    }
    klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe4 link training timed out\n");
    return -ETIMEDOUT;
}

static int write_buses(struct wcn7850_bus *pcie, uint32_t buses)
{
    volatile uint8_t *reg = pcie->dbi + SURFACE_WCN_PCIE_BUS_NUMBERS;
    int rc = surface_wcn_try_write32(reg, buses);
    if (rc)
        return rc;
    uint32_t actual;
    rc = surface_wcn_try_read32(reg, &actual);
    return rc ? rc : actual == buses ? 0 : -EIO;
}

static int write_register(volatile uint8_t *reg, uint32_t value, uint32_t mask)
{
    int rc = surface_wcn_try_write32(reg, value);
    uint32_t actual;
    if (!rc)
        rc = surface_wcn_try_read32(reg, &actual);
    return rc ? rc : (actual & mask) == (value & mask) ? 0 : -EIO;
}

static int update_register(volatile uint8_t *reg, uint32_t mask, uint32_t value)
{
    uint32_t before;
    int rc = surface_wcn_try_read32(reg, &before);
    if (rc || before == MMIO_UNAVAILABLE)
        return rc ? rc : -EIO;
    return write_register(reg, (before & ~mask) | value, mask);
}

static int configure_gen3_equalization(struct wcn7850_bus *pcie)
{
    /* qcom_pcie_common_set_equalization() for the Gen3 rate shadow. */
    int rc = update_register(pcie->dbi + GEN3_RELATED, (3U << 24) | BIT(0), 0);
    if (!rc)
        rc = update_register(pcie->dbi + GEN3_EQ_FEEDBACK, (1U << 18) - 1,
                             (5U << 14) | (5U << 10) | (13U << 5) | 1U);
    if (!rc)
        rc = update_register(pcie->dbi + GEN3_EQ_CONTROL, 0x01ffff1fU, 0);
    return rc;
}

static int find_extended_capability(const volatile uint8_t *config, unsigned bytes,
                                     unsigned id, unsigned *result)
{
    unsigned offset = PCI_EXT_CAP_START;
    /* Extended PCIe capabilities can be absent. Bound malformed chains. */
    for (unsigned count = 0; offset && count < (bytes - PCI_EXT_CAP_START) / 4; count++) {
        if (offset < PCI_EXT_CAP_START || offset >= bytes || (offset & 3U))
            return -EPROTO;
        uint32_t header;
        int rc = surface_wcn_try_read32(config + offset, &header);
        if (rc)
            return rc;
        if (!header || header == MMIO_UNAVAILABLE)
            return -ENODEV;
        if ((header & 0xffffU) == id) {
            *result = offset;
            return 0;
        }
        offset = (header >> 20) & 0xfffU;
    }
    return offset ? -EPROTO : -ENODEV;
}

static int configure_lane_presets(struct wcn7850_bus *pcie)
{
    unsigned offset;
    int rc = find_extended_capability(pcie->dbi, SURFACE_WCN_PCIE_DBI_SIZE,
                                      PCI_EXT_CAP_SECPCI, &offset);
    if (rc)
        return rc == -ENODEV ? 0 : rc;
    if (offset >= 0x700 - PCI_SECPCI_LANE_EQ)
        return -EPROTO;
    /* hamoa PCIe4 eq-presets-8gts specifies 0x5555 per lane. */
    return write_register(pcie->dbi + offset + PCI_SECPCI_LANE_EQ,
                          0x55555555U, 0x7f7f7f7fU);
}

static int write_command(volatile uint8_t *config, uint32_t command)
{
    /* High half is PCI_STATUS, including W1C fields. */
    return write_register(config + PCI_COMMAND_STATUS, command & 0xffffU, 0xffffU);
}

static int disable_inbound_windows(struct wcn7850_bus *pcie)
{
    if (pcie->inbound_owned)
        return -EBUSY;
    for (unsigned i = 0; i < SURFACE_WCN_ATU_WINDOWS; i++) {
        volatile uint8_t *reg = pcie->atu + i * SURFACE_WCN_ATU_STRIDE +
                                SURFACE_WCN_ATU_INBOUND_CTRL2;
        uint32_t control;
        int rc = surface_wcn_try_read32(reg, &control);
        if (rc || control == MMIO_UNAVAILABLE)
            return rc ? rc : -EIO;
        if (!(control & ATU_REGION_ENABLE))
            continue;
        pcie->inbound_saved[i] = control;
        pcie->inbound_owned |= 1U << i;
        rc = write_register(reg, control & ~ATU_REGION_ENABLE, ATU_REGION_ENABLE);
        if (rc)
            return rc;
    }
    klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe4 inherited inbound iATU windows disabled: mask=0x%x\n",
               pcie->inbound_owned);
    return 0;
}

static int restore_inbound_windows(struct wcn7850_bus *pcie)
{
    for (unsigned i = 0; i < SURFACE_WCN_ATU_WINDOWS; i++) {
        if (!(pcie->inbound_owned & (1U << i)))
            continue;
        volatile uint8_t *reg = pcie->atu + i * SURFACE_WCN_ATU_STRIDE +
                                SURFACE_WCN_ATU_INBOUND_CTRL2;
        int rc = write_register(reg, pcie->inbound_saved[i], ATU_REGION_ENABLE);
        if (rc)
            return rc;
        pcie->inbound_owned &= ~(1U << i);
    }
    return 0;
}

int surface_wcn_pcie_setup_root(struct wcn7850_bus *pcie)
{
    uint32_t id, value, readonly;
    int rc = surface_wcn_try_read32(pcie->dbi, &id);
    if (rc || id != 0x011117cbU)
        return rc ? rc : -ENODEV;
    /* Linux DesignWare clears the inbound regions before configuring the
     * host. PCIe4 has no dma-ranges to recreate. Keep that direct path to
     * the SMMU and restore any inherited regions when releasing the port. */
    rc = surface_wcn_try_read32(pcie->dbi + ATU_VIEWPORT, &value);
    if (rc || value != MMIO_UNAVAILABLE)
        return rc ? rc : -EOPNOTSUPP;
    rc = disable_inbound_windows(pcie);
    if (rc)
        return rc;
    unsigned cap;
    rc = find_capability(pcie->dbi, PCI_CAP_EXP, &cap, &value);
    if (rc || cap > 0xfc - 0x30)
        return rc ? rc : -EPROTO;
    /* DesignWare RC setup while PERST# is asserted. Both physical lanes,
     * Gen3 capability, DLL enabled and L0s excluded as cfg_sc8280xp requires.
     * RO-write permission is restored even if any subsequent write fails. */
    rc = surface_wcn_try_read32(pcie->dbi + 0x8bc, &readonly);
    if (rc)
        return rc;
    rc = write_register(pcie->dbi + 0x8bc, readonly | 1U, 1U);
#define ROOT_UPDATE(offset, mask, bits) do { \
    if (!rc) rc = surface_wcn_try_read32(pcie->dbi + (offset), &value); \
    if (!rc) rc = write_register(pcie->dbi + (offset), \
                     (value & ~(mask)) | (bits), (mask)); \
} while (0)
    ROOT_UPDATE(0x710, 0x3f00a0U, (3U << 16) | BIT(5));
    ROOT_UPDATE(0x80c, 0x1f00U, 1U << 8); /* DWC initializes width to x1 */
    ROOT_UPDATE(cap + 0xc, 0x7ffU, (2U << 4) | 3U);
    ROOT_UPDATE(cap + 0x30, 15U, 3U);
    ROOT_UPDATE(8, 0xffff0000U, 0x06040000U);
    if (!rc) rc = write_register(pcie->dbi + PCI_BAR0, 0, 0xfffffff0U);
    if (!rc) rc = write_register(pcie->dbi + PCI_BAR0 + 4, 0, ~0U);
    if (!rc) rc = configure_lane_presets(pcie);
    if (!rc) rc = configure_gen3_equalization(pcie);
    /* SPEED_CHANGE is hardware-cleared: do not require a one-bit readback. */
    if (!rc) rc = surface_wcn_try_read32(pcie->dbi + 0x80c, &value);
    if (!rc) rc = surface_wcn_try_write32(pcie->dbi + 0x80c, value | BIT(17));
#undef ROOT_UPDATE
    int restore = write_register(pcie->dbi + 0x8bc, readonly, 1U);
    return rc ? rc : restore;
}

static int read_window(const volatile uint8_t *reg, struct surface_wcn_atu_window *window)
{
    for (unsigned i = 0; i < ARRAY_SIZE(atu_offsets); i++) {
        int rc = surface_wcn_try_read32(reg + atu_offsets[i], &window->regs[i]);
        if (rc)
            return rc;
    }
    return window->regs[OB_CTRL2] == MMIO_UNAVAILABLE ? -ENODEV : 0;
}

static int write_window(volatile uint8_t *reg, const struct surface_wcn_atu_window *window)
{
    for (unsigned i = 0; i < ARRAY_SIZE(atu_offsets); i++) {
        int rc = surface_wcn_try_write32(reg + atu_offsets[i], window->regs[i]);
        if (rc)
            return rc;
    }

    /* The enable bit is sampled by another clock domain. Read it back
     * before issuing a PCI transaction or reusing the restored window. */
    for (unsigned i = 0; i < 5; i++) {
        uint32_t actual;
        int rc = surface_wcn_try_read32(reg + ATU_CTRL2, &actual);
        if (rc)
            return rc;
        if (actual == window->regs[OB_CTRL2]) {
            struct surface_wcn_atu_window programmed;
            rc = read_window(reg, &programmed);
            if (rc)
                return rc;
            for (unsigned j = 0; j < ARRAY_SIZE(atu_offsets); j++)
                if (programmed.regs[j] != window->regs[j])
                    return -EIO;
            return 0;
        }
        udelay(1000);
    }
    return -ETIMEDOUT;
}

static int restore_window(struct surface_wcn_atu_lease *lease)
{
    volatile uint8_t *reg = lease->reg;
    if (!reg)
        return 0;

    uint32_t ctrl;
    int rc = surface_wcn_try_write32(reg + ATU_CTRL2, 0);
    if (!rc)
        rc = surface_wcn_try_read32(reg + ATU_CTRL2, &ctrl);
    if (!rc && (ctrl & ATU_REGION_ENABLE))
        rc = -EIO;
    if (!rc)
        rc = write_window(reg, &lease->saved);
    if (rc)
        klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 iATU restore failed (%d)\n", rc);
    else
        lease->reg = NULL;
    return rc;
}

static int wait_endpoint_idle(struct wcn7850_bus *pcie)
{
    unsigned cap;
    uint32_t value;
    int rc = find_capability(pcie->config, PCI_CAP_EXP, &cap, &value);
    if (rc || cap > 0xfc - PCI_EXP_DEVICE)
        return rc ? rc : -EPROTO;

    for (unsigned i = 0; i < 100; i++) {
        rc = surface_wcn_try_read32(pcie->config + cap + PCI_EXP_DEVICE, &value);
        if (rc || value == MMIO_UNAVAILABLE)
            return rc ? rc : -EIO;
        if (!(value & PCI_EXP_TRANSACTIONS_PENDING))
            return 0;
        udelay(1000);
    }
    klog_event(KLOG_WARN, "SURFACE-WCN",
               "PCIe4 endpoint transactions did not drain: DEVCTL/DEVSTA=0x%x\n", value);
    return -ETIMEDOUT;
}

static int stop_msi(struct wcn7850_bus *pcie)
{
    if (!pcie->active_msi_cap)
        return 0;
    int rc = update_register(pcie->config + pcie->active_msi_cap,
                             PCI_MSI_ENABLE, 0);
    if (!rc)
        pcie->active_msi_cap = 0;
    return rc;
}

static int acknowledge_msi(struct wcn7850_bus *pcie)
{
    volatile uint8_t *status = pcie->dbi + SURFACE_WCN_PCIE_MSI_STATUS;
    uint32_t pending;
    int rc = surface_wcn_try_read32(status, &pending);
    if (rc)
        return rc;
    if (pending == ~0U)
        return -EIO;
    pending &= WLAN_MSI_MASK;
    if (pcie->active_msi_cap && (pending & ~pcie->observed_msi)) {
        pcie->observed_msi |= pending;
        klog_event(KLOG_INFO, "SURFACE-WCN",
                   "PCIe4 MSI pending=0x%x observed=0x%x\n", pending, pcie->observed_msi);
    }
    return pending ? surface_wcn_try_write32(status, pending) : 0;
}

int wcn7850_bus_poll_msi(struct wcn7850_bus *pcie)
{
    if (!pcie->active_msi_cap)
        return 0;
    return acknowledge_msi(pcie);
}

static int restore_msi_receiver(struct wcn7850_bus *pcie)
{
    if (!pcie->msi_receiver_owned)
        return 0;
    volatile uint8_t *dbi = pcie->dbi;
    int rc = write_register(dbi + SURFACE_WCN_PCIE_MSI_ENABLE, 0, ~0U);
    if (!rc)
        rc = acknowledge_msi(pcie);
    if (!rc)
        rc = write_register(dbi + SURFACE_WCN_PCIE_MSI_ADDR, pcie->saved_msi_addr[0], ~0U);
    if (!rc)
        rc = write_register(dbi + SURFACE_WCN_PCIE_MSI_ADDR + 4, pcie->saved_msi_addr[1], ~0U);
    if (!rc)
        rc = write_register(dbi + SURFACE_WCN_PCIE_MSI_ENABLE, pcie->saved_msi_enable, ~0U);
    if (!rc)
        rc = write_register(dbi + SURFACE_WCN_PCIE_MSI_MASK, pcie->saved_msi_mask, ~0U);
    if (!rc)
        pcie->msi_receiver_owned = false;
    return rc;
}

static int stop_endpoint(struct wcn7850_bus *pcie)
{
    int rc = wcn7850_chip_reset_finish(pcie, &pcie->reset);
    if (!rc)
        rc = stop_msi(pcie);
    if (rc)
        return rc;
    if (pcie->mhi_dma_published) {
        rc = wcn7850_mhi_reset(pcie->bar);
        if (!rc)
            pcie->mhi_dma_published = false;
    }
    uint32_t saved_command = pcie->endpoint_command;
    /* A prior firmware BME setting is no longer valid after we reset MHI
     * and replace its DMA contexts. Keep mastering and interrupts disabled. */
    if (pcie->dma.arena_dma)
        saved_command = (saved_command | PCI_COMMAND_INTX_DISABLE) & ~PCI_COMMAND_MASTER;
    if (pcie->command_changed) {
        uint32_t command = saved_command;
        if (pcie->bar_changed)
            command &= ~PCI_COMMAND_MEM;
        int stopped = write_command(pcie->config, command);
        if (!stopped)
            stopped = wait_endpoint_idle(pcie);
        if (!rc)
            rc = stopped;
        if (!rc && !pcie->bar_changed)
            pcie->command_changed = false;
    }
    if (rc)
        return rc;
    if (pcie->bar_changed) {
        rc = write_register(pcie->config + PCI_BAR0, pcie->endpoint_bar_lo, 0xfffffff0U);
        if (!rc)
            rc = write_register(pcie->config + PCI_BAR0 + 4, pcie->endpoint_bar_hi, ~0U);
        if (!rc)
            rc = write_command(pcie->config, saved_command);
        if (rc)
            return rc;
        pcie->bar_changed = false;
        pcie->command_changed = false;
    }
    if (pcie->endpoint_link_offset) {
        rc = write_register(pcie->config + pcie->endpoint_link_offset,
                            pcie->endpoint_link_control, PCI_EXP_ASPM | PCI_EXP_RCB);
        if (rc)
            return rc;
        pcie->endpoint_link_offset = 0;
    }
    return 0;
}

static int restore_root(struct wcn7850_bus *pcie)
{
    int rc = restore_msi_receiver(pcie);
    if (!rc)
        rc = surface_pcie_smmu_stop(&pcie->dma);
    if (!rc)
        rc = restore_window(&pcie->mem_window);
    if (!rc)
        rc = restore_window(&pcie->config_window);
    if (!rc && pcie->bridge_changed) {
        rc = write_register(pcie->dbi + PCI_BRIDGE_MEM, pcie->bridge_mem, 0xfff0fff0U);
        if (!rc)
            rc = write_command(pcie->dbi, pcie->bridge_command);
        if (!rc)
            pcie->bridge_changed = false;
    }
    if (!rc && pcie->assigned_bus) {
        rc = write_buses(pcie, pcie->saved_buses);
        if (rc)
            klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 bus-number restore failed (%d)\n", rc);
        else
            pcie->assigned_bus = false;
    }
    if (!rc)
        pcie->bar = NULL;
    if (rc)
        return rc;
    if (!pcie->started_link)
        return restore_inbound_windows(pcie);

    volatile uint8_t *reg = pcie->parf + SURFACE_WCN_PCIE_LTSSM;
    uint32_t ltssm;
    rc = surface_wcn_try_read32(reg, &ltssm);
    if (!rc && ltssm == MMIO_UNAVAILABLE)
        rc = -EIO;
    if (!rc && (ltssm & SURFACE_WCN_PCIE_LTSSM_ENABLE)) {
        rc = surface_wcn_try_write32(reg, ltssm & ~(SURFACE_WCN_PCIE_LTSSM_ENABLE |
                                                   SURFACE_WCN_PCIE_CLEAR_FLUSH));
        if (!rc)
            rc = surface_wcn_try_read32(reg, &ltssm);
        if (!rc && (ltssm & SURFACE_WCN_PCIE_LTSSM_ENABLE))
            rc = -EIO;
    }
    if (rc)
        klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 could not restore link training state (%d)\n", rc);
    else
        pcie->started_link = false;
    return rc ? rc : restore_inbound_windows(pcie);
}

int surface_wcn_pcie_restore(struct wcn7850_bus *pcie)
{
    if (pcie->draining_after_perst)
        return surface_wcn_pcie_restore_after_perst(pcie);
    int rc = stop_endpoint(pcie);
    return rc ? rc : restore_root(pcie);
}

int surface_wcn_pcie_restore_after_perst(struct wcn7850_bus *pcie)
{
    if (!pcie->parf || !pcie->dbi)
        return -ENODEV;
    pcie->draining_after_perst = true;
    uint32_t ltssm = 0, status = 0;
    for (unsigned retry = 0; retry < 100; retry++) {
        int link = check_link(pcie);
        if (link && link != -EAGAIN)
            return link;
        int rc = surface_wcn_try_read32(pcie->parf + SURFACE_WCN_PCIE_LTSSM, &ltssm);
        if (!rc)
            rc = surface_wcn_try_read32(pcie->parf + SURFACE_WCN_PCIE_PARF_STATUS, &status);
        if (rc || ltssm == MMIO_UNAVAILABLE || status == MMIO_UNAVAILABLE)
            return rc ? rc : -EIO;
        /* Use Qualcomm's controller-level drain. BME or MHI reset alone
         * cannot prove that posted transactions no longer target our DMA. */
        if (link == -EAGAIN && (ltssm & SURFACE_WCN_PCIE_FLUSH_MODE) &&
            (status & SURFACE_WCN_PCIE_FLUSH_COMPLETED)) {
            pcie->mhi_dma_published = false;
            pcie->draining_after_perst = false;
            pcie->reset.asserted = false;
            pcie->command_changed = false;
            pcie->bar_changed = false;
            pcie->endpoint_link_offset = 0;
            pcie->active_msi_cap = 0;
            pcie->cold_endpoint = false;
            klog_event(KLOG_INFO, "SURFACE-WCN",
                       "PCIe4 endpoint held in PERST#, link down and transactions drained\n");
            return restore_root(pcie);
        }
        udelay(1000);
    }
    klog_event(KLOG_WARN, "SURFACE-WCN",
               "PCIe4 reset drain unconfirmed: LTSSM=0x%x STATUS=0x%x\n", ltssm, status);
    return -ETIMEDOUT;
}

static uint64_t window_address(const struct surface_wcn_atu_window *window,
                               enum atu_register low, enum atu_register high)
{
    return ((uint64_t)window->regs[high] << 32) | window->regs[low];
}

static int claim_window(struct wcn7850_bus *pcie, struct surface_wcn_atu_lease *lease,
                        unsigned type, uint32_t cpu, uint32_t pci, uint32_t length,
                        bool boot)
{
    volatile uint8_t *free_window = NULL;
    volatile uint8_t *overlap = NULL;
    struct surface_wcn_atu_window saved, inherited;
    bool matching = false;
    uint64_t last = (uint64_t)cpu + length - 1;
    for (unsigned i = 0; i < SURFACE_WCN_ATU_WINDOWS; i++) {
        volatile uint8_t *reg = pcie->atu + i * SURFACE_WCN_ATU_STRIDE;
        struct surface_wcn_atu_window current;
        int rc = read_window(reg, &current);
        if (rc)
            return rc;
        uint32_t ctrl = current.regs[OB_CTRL2];
        if (!(ctrl & ATU_REGION_ENABLE)) {
            if (!free_window) {
                free_window = reg;
                saved = current;
            }
            continue;
        }

        uint64_t start = window_address(&current, OB_BASE_LO, OB_BASE_HI);
        uint64_t limit = current.regs[OB_CTRL1] & ATU_INCREASE_REGION_SIZE ?
                         window_address(&current, OB_LIMIT_LO, OB_LIMIT_HI) :
                         (start & ~0xffffffffULL) | current.regs[OB_LIMIT_LO];
        if (cpu > limit || last < start)
            continue;
        uint64_t target = window_address(&current, OB_TARGET_LO, OB_TARGET_HI);
        unsigned current_type = current.regs[OB_CTRL1] & ATU_TYPE_MASK;
        if (overlap || matching) {
            klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 iATU %u has multiple routes for CPU address 0x%x\n",
                       i, cpu);
            return -EBUSY;
        }
        if (cpu >= start && last <= limit && current_type == type &&
            ctrl == ATU_REGION_ENABLE && target <= pci && pci - target == cpu - start) {
            matching = true;
            continue;
        }
        klog_event(KLOG_WARN, "SURFACE-WCN",
                   "PCIe4 inherited iATU %u: CPU 0x%llx..0x%llx target 0x%llx CTRL1=0x%x CTRL2=0x%x\n",
                   i, (unsigned long long)start, (unsigned long long)limit,
                   (unsigned long long)target, current.regs[OB_CTRL1], ctrl);
        /* This dedicated root port is idle after PERST#. Replace a legacy
         * firmware route to the same aperture, preserving it for teardown. */
        if (!boot || (current_type != type &&
                     !(type == ATU_TYPE_CFG0 && current_type == ATU_TYPE_CFG1)))
            return -EBUSY;
        if (type == ATU_TYPE_CFG0 && !(ctrl & ATU_CFG_SHIFT_MODE) && cpu != start)
            return -EBUSY;
        overlap = reg;
        inherited = current;
    }
    if (matching)
        return 0;
    if (!overlap && !free_window)
        return -ENOSPC;

    const struct surface_wcn_atu_window next = {.regs = {
        [OB_BASE_LO] = cpu, [OB_LIMIT_LO] = last, [OB_TARGET_LO] = pci,
        [OB_CTRL1] = type, [OB_CTRL2] = ATU_REGION_ENABLE,
    }};
    volatile uint8_t *reg = overlap ? overlap : free_window;
    lease->reg = reg;
    lease->saved = overlap ? inherited : saved;
    int rc = overlap ? write_register(reg + ATU_CTRL2, 0, ATU_REGION_ENABLE) : 0;
    if (!rc)
        rc = write_window(reg, &next);
    if (rc) {
        int cleanup = restore_window(lease);
        if (cleanup)
            return cleanup;
    }
    return rc;
}

int surface_wcn_pcie_inspect_mhi(volatile uint8_t *bar, uint32_t *environment)
{
    uint32_t length, version, status, bhi, ee;
    int rc = surface_wcn_try_read32(bar, &length);       /* MHIREGLEN */
    if (!rc)
        rc = surface_wcn_try_read32(bar + 0x08, &version); /* MHIVER */
    if (!rc)
        rc = surface_wcn_try_read32(bar + 0x48, &status);  /* MHISTATUS */
    if (!rc)
        rc = surface_wcn_try_read32(bar + 0x28, &bhi);     /* BHIOFF */
    if (rc)
        return rc;
    if (!version || version == MMIO_UNAVAILABLE || status == MMIO_UNAVAILABLE ||
        bhi < 0x100 || bhi > WCN7850_MHI_MMIO_BYTES - 0x2c || (bhi & 3U)) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "invalid MHI registers: len=0x%x ver=0x%x status=0x%x BHI=0x%x\n",
                   length, version, status, bhi);
        return -EIO;
    }
    rc = surface_wcn_try_read32(bar + bhi + 0x28, &ee);
    if (rc)
        return rc;
    if (ee == MMIO_UNAVAILABLE)
        return -EIO;

    klog_event(KLOG_INFO, "SURFACE-WCN", "MHI len=0x%x ver=0x%x status=0x%x BHI=0x%x EE=%u\n",
               length, version, status, bhi, ee);
    if (environment)
        *environment = ee;
    return 0;
}

static int assign_bar(struct wcn7850_bus *pcie, uint32_t *bar)
{
    volatile uint8_t *cfg = pcie->config;
    uint32_t lo, hi;
    int rc = write_command(cfg, (pcie->endpoint_command | PCI_COMMAND_INTX_DISABLE) &
                                 ~(PCI_COMMAND_MEM | PCI_COMMAND_MASTER));
    if (rc)
        return rc;
    pcie->bar_changed = true;
    if ((rc = surface_wcn_try_write32(cfg + PCI_BAR0, ~0U)) ||
        (rc = surface_wcn_try_write32(cfg + PCI_BAR0 + 4, ~0U)) ||
        (rc = surface_wcn_try_read32(cfg + PCI_BAR0, &lo)) ||
        (rc = surface_wcn_try_read32(cfg + PCI_BAR0 + 4, &hi)))
        return rc;
    if (lo != (~(WCN7850_BAR0_SIZE - 1U) | WCN7850_BAR0_64BIT) || hi != ~0U)
        return -EOPNOTSUPP;
    *bar = SURFACE_WCN_PCIE_MEM_BASE;
    rc = write_register(cfg + PCI_BAR0, *bar, 0xfffffff0U);
    return rc ? rc : write_register(cfg + PCI_BAR0 + 4, 0, ~0U);
}

static int disable_endpoint_dma(struct wcn7850_bus *pcie, unsigned msi_cap, uint32_t msi)
{
    pcie->command_changed = true;
    int rc = write_command(pcie->config, (pcie->endpoint_command | PCI_COMMAND_INTX_DISABLE) &
                                        ~PCI_COMMAND_MASTER);
    if (!rc && (msi & PCI_MSI_ENABLE))
        rc = write_register(pcie->config + msi_cap, msi & ~PCI_MSI_ENABLE, PCI_MSI_ENABLE);
    return rc;
}

static int endpoint_power_d0(struct wcn7850_bus *pcie)
{
    unsigned cap;
    uint32_t value;
    int rc = find_capability(pcie->config, PCI_CAP_PM, &cap, &value);
    if (rc == -ENODEV)
        return 0;
    if (rc || cap > 0xfc - PCI_PMCSR)
        return rc ? rc : -EPROTO;
    volatile uint8_t *pmcsr = pcie->config + cap + PCI_PMCSR;
    rc = surface_wcn_try_read32(pmcsr, &value);
    if (rc || value == MMIO_UNAVAILABLE)
        return rc ? rc : -EIO;
    unsigned previous = value & PCI_PM_STATE_MASK;
    if (!previous)
        return 0;

    /* Like pci_power_up(), clear PME Enable and set D0. Write zero to
     * the W1C PME status bit, preserving the adjacent config bytes. */
    rc = surface_wcn_try_write32(pmcsr, value & 0xffff0000U);
    if (rc)
        return rc;
    udelay(previous == 3 ? 10000 : 200);
    for (unsigned i = 0; i < 100; i++) {
        rc = surface_wcn_try_read32(pmcsr, &value);
        if (rc)
            return rc;
        if (value != MMIO_UNAVAILABLE && !(value & PCI_PM_STATE_MASK)) {
            klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe4 endpoint transitioned from D%u to D0\n", previous);
            return 1;
        }
        udelay(1000);
    }
    klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 endpoint did not enter D0\n");
    return -ETIMEDOUT;
}

static int inspect_endpoint(struct wcn7850_bus *pcie, unsigned bus,
                            uint32_t *bar, bool boot)
{
    uint32_t id, class, header, command, low, high, msi;
    unsigned msi_cap;
    int rc = surface_wcn_try_read32(pcie->config, &id);
    if (rc)
        return rc;
    if (id != WCN7850_ID) {
        klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe4 %u:00.0 vendor/device=0x%08x\n", bus, id);
        return -ENODEV;
    }
    if ((rc = surface_wcn_try_read32(pcie->config + PCI_CLASS_REVISION, &class)) ||
        (rc = surface_wcn_try_read32(pcie->config + PCI_HEADER_TYPE, &header)) ||
        (rc = surface_wcn_try_read32(pcie->config + PCI_COMMAND_STATUS, &command)) ||
        (rc = surface_wcn_try_read32(pcie->config + PCI_BAR0, &low)) ||
        (rc = surface_wcn_try_read32(pcie->config + PCI_BAR0 + 4, &high)))
        return rc;
    if ((class >> 16) != 0x0280 || ((header >> 16) & 0x7fU))
        return -ENODEV;
    rc = find_capability(pcie->config, PCI_CAP_MSI, &msi_cap, &msi);
    if (rc)
        return rc;

    *bar = low & ~0xfU;
    klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe4 %u:00.0 WCN7850 17cb:1107 rev=%u BAR0=%x:%08x MSI@0x%x\n",
               bus, class & 0xffU, high, *bar, msi_cap);
    pcie->endpoint_command = command & 0xffffU;
    pcie->endpoint_bar_lo = low;
    pcie->endpoint_bar_hi = high;
    if (boot) {
        uint32_t subsystem;
        rc = surface_wcn_try_read32(pcie->config + 0x2c, &subsystem);
        if (rc || subsystem == MMIO_UNAVAILABLE)
            return rc ? rc : -EIO;
        pcie->subvendor = subsystem;
        pcie->subdevice = subsystem >> 16;
        if ((command & PCI_COMMAND_MASTER) || (msi & PCI_MSI_ENABLE))
            klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe4 quiescing inherited endpoint, command=0x%x MSI=0x%x\n",
                       pcie->endpoint_command, msi >> 16);
        /* Like PCI enable in Linux, reach D0 before using device status.
         * Block DMA before the transition and recheck BME/MSI if it reset
         * the endpoint's config space. Only then wait for old requests. */
        rc = disable_endpoint_dma(pcie, msi_cap, msi);
        if (!rc)
            rc = endpoint_power_d0(pcie);
        if (rc > 0) {
            rc = surface_wcn_try_read32(pcie->config + msi_cap, &msi);
            if (!rc)
                rc = disable_endpoint_dma(pcie, msi_cap, msi);
        }
        if (!rc)
            rc = wait_endpoint_idle(pcie);
        if (!rc)
            rc = surface_wcn_try_read32(pcie->config + PCI_BAR0, &low);
        if (!rc)
            rc = surface_wcn_try_read32(pcie->config + PCI_BAR0 + 4, &high);
        if (rc)
            return rc;
        *bar = low & ~0xfU;
    }

    if ((low & 0xfU) != WCN7850_BAR0_64BIT)
        return -EOPNOTSUPP;
    if (high || *bar < SURFACE_WCN_PCIE_MEM_BASE ||
        *bar > SURFACE_WCN_PCIE_MEM_END - WCN7850_BAR0_SIZE ||
        (*bar & (WCN7850_BAR0_SIZE - 1)))
        return boot ? assign_bar(pcie, bar) : -ENXIO;
    if (!boot && !(command & PCI_COMMAND_MEM))
        return -ENXIO;
    return 0;
}

static int setup_bridge(struct wcn7850_bus *pcie, uint32_t bar, bool boot)
{
    uint32_t command, mem;
    int rc = surface_wcn_try_read32(pcie->dbi + PCI_COMMAND_STATUS, &command);
    if (!rc)
        rc = surface_wcn_try_read32(pcie->dbi + PCI_BRIDGE_MEM, &mem);
    if (rc)
        return rc;
    uint32_t base = (mem & 0xfff0U) << 16;
    uint32_t limit = (mem & 0xfff00000U) | 0xfffffU;
    uint32_t last = bar + WCN7850_BAR0_SIZE - 1;
    bool covers = bar >= base && last <= limit;
    if (!boot)
        return covers && (command & PCI_COMMAND_MEM) ? 0 : -ENXIO;
    pcie->bridge_command = command & 0xffffU;
    pcie->bridge_mem = mem;
    pcie->bridge_changed = !covers || !(command & PCI_COMMAND_MEM) || !(command & PCI_COMMAND_MASTER);
    if (!covers) {
        uint32_t window = ((bar >> 16) & 0xfff0U) | (last & 0xfff00000U);
        rc = write_command(pcie->dbi, command & ~PCI_COMMAND_MEM);
        if (!rc)
            rc = write_register(pcie->dbi + PCI_BRIDGE_MEM, window, 0xfff0fff0U);
    }
    if (!rc && pcie->bridge_changed)
        rc = write_command(pcie->dbi, command | PCI_COMMAND_MEM | PCI_COMMAND_MASTER);
    return rc;
}

static void report_aer(const volatile uint8_t *config, unsigned bytes, const char *port)
{
    unsigned offset;
    int rc = find_extended_capability(config, bytes, PCI_EXT_CAP_AER, &offset);
    if (rc || offset > bytes - (PCI_AER_HEADER_LOG + 16)) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 %s AER unavailable (%d)\n", port, rc ? rc : -ERANGE);
        return;
    }
    uint32_t unc = ~0U, mask = ~0U, cor = ~0U;
    uint32_t tlp[4] = {~0U, ~0U, ~0U, ~0U};
    (void)surface_wcn_try_read32(config + offset + PCI_AER_UNCOR_STATUS, &unc);
    (void)surface_wcn_try_read32(config + offset + PCI_AER_UNCOR_MASK, &mask);
    (void)surface_wcn_try_read32(config + offset + PCI_AER_COR_STATUS, &cor);
    for (unsigned i = 0; i < ARRAY_SIZE(tlp); i++)
        (void)surface_wcn_try_read32(config + offset + PCI_AER_HEADER_LOG + i * 4, &tlp[i]);
    /* AER status is sticky/W1C. Preserve it for the firmware handoff. */
    klog_event(KLOG_WARN, "SURFACE-WCN",
               "PCIe4 %s AER: uncorrectable=%08x mask=%08x correctable=%08x TLP=%08x/%08x/%08x/%08x\n",
               port, unc, mask, cor, tlp[0], tlp[1], tlp[2], tlp[3]);
}

static int start_msi(struct wcn7850_bus *pcie)
{
    unsigned cap;
    uint32_t control;
    int rc = find_capability(pcie->config, PCI_CAP_MSI, &cap, &control);
    if (rc)
        return rc;
    /* The Romulus endpoint advertises 32-bit MSI even though BAR0 is
     * 64-bit. The address format determines the position of every field
     * following the low address. */
    bool wide = control & PCI_MSI_ADDR_64;
    unsigned data_offset = wide ? 12 : 8;
    unsigned mask_offset = data_offset + 4;
    if ((control & PCI_MSI_ENABLE) ||
        ((control & PCI_MSI_MAX_ORDER) >> 17) < SURFACE_WLAN_MSI_ORDER ||
        cap > 0xfc - ((control & PCI_MSI_MASKABLE) ? mask_offset + 4 : data_offset))
        return -EOPNOTSUPP;

    /* The Linux DesignWare internal receiver consumes these writes before
     * they reach AXI. Use its CFG0 address convention and mask CPU delivery,
     * since the A20OS MHI worker drains the event rings by polling. */
    volatile uint8_t *dbi = pcie->dbi;
    rc = surface_wcn_try_read32(dbi + SURFACE_WCN_PCIE_MSI_ADDR, &pcie->saved_msi_addr[0]);
    if (!rc)
        rc = surface_wcn_try_read32(dbi + SURFACE_WCN_PCIE_MSI_ADDR + 4, &pcie->saved_msi_addr[1]);
    if (!rc)
        rc = surface_wcn_try_read32(dbi + SURFACE_WCN_PCIE_MSI_ENABLE, &pcie->saved_msi_enable);
    if (!rc)
        rc = surface_wcn_try_read32(dbi + SURFACE_WCN_PCIE_MSI_MASK, &pcie->saved_msi_mask);
    if (rc)
        return rc;
    /* An absent DBI register bank can return all ones without aborting. */
    if (pcie->saved_msi_addr[0] == MMIO_UNAVAILABLE &&
        pcie->saved_msi_addr[1] == MMIO_UNAVAILABLE &&
        pcie->saved_msi_enable == MMIO_UNAVAILABLE &&
        pcie->saved_msi_mask == MMIO_UNAVAILABLE)
        return -ENODEV;
    pcie->msi_receiver_owned = true;
    rc = write_register(dbi + SURFACE_WCN_PCIE_MSI_MASK, ~0U, ~0U);
    if (!rc)
        rc = write_register(dbi + SURFACE_WCN_PCIE_MSI_ENABLE, 0, ~0U);
    if (!rc)
        rc = write_register(dbi + SURFACE_WCN_PCIE_MSI_ADDR, SURFACE_WCN_PCIE_CFG_BASE, ~0U);
    if (!rc)
        rc = write_register(dbi + SURFACE_WCN_PCIE_MSI_ADDR + 4, 0, ~0U);
    if (!rc)
        rc = acknowledge_msi(pcie);
    if (!rc)
        rc = write_register(dbi + SURFACE_WCN_PCIE_MSI_ENABLE, WLAN_MSI_MASK, ~0U);
    if (rc)
        return rc;

    volatile uint8_t *msi = pcie->config + cap;
    rc = write_register(msi + 4, SURFACE_WCN_PCIE_CFG_BASE, ~0U);
    if (!rc && wide)
        rc = write_register(msi + 8, 0, ~0U);
    if (!rc)
        rc = update_register(msi + data_offset, 0xffffU, 0);
    if (!rc && (control & PCI_MSI_MASKABLE)) {
        uint32_t mask;
        rc = surface_wcn_try_read32(msi + mask_offset, &mask);
        if (!rc)
            rc = write_register(msi + mask_offset, mask & ~WLAN_MSI_MASK, WLAN_MSI_MASK);
    }
    if (rc)
        return rc;

    /* Record ownership before enabling the endpoint to cover failed readback. */
    pcie->active_msi_cap = cap;
    rc = write_register(msi, (control & ~PCI_MSI_ORDER) |
                          (SURFACE_WLAN_MSI_ORDER << 20) | PCI_MSI_ENABLE,
                          PCI_MSI_ORDER | PCI_MSI_ENABLE);
    if (!rc)
        klog_event(KLOG_INFO, "SURFACE-WCN", "PCIe4 MSI enabled: 16 messages, %u-bit target\n", wide ? 64U : 32U);
    return rc;
}

static int configure_endpoint_link(struct wcn7850_bus *pcie, unsigned offset)
{
    uint32_t root, endpoint;
    int rc = link_status(pcie, &root);
    if (!rc)
        rc = surface_wcn_try_read32(pcie->config + offset, &endpoint);
    if (rc || endpoint == MMIO_UNAVAILABLE)
        return rc ? rc : -EIO;

    /* Match the Root Port's Read Completion Boundary as Linux enumeration
     * does before allowing the WLAN requester to fetch firmware. Keep ASPM
     * disabled during the transfer, as required by ath12k. */
    const uint32_t mask = PCI_EXP_RCB | PCI_EXP_ASPM;
    const uint32_t control = (endpoint & 0xffffU & ~mask) | (root & PCI_EXP_RCB);
    if (!((endpoint ^ control) & mask))
        return 0;
    if (!pcie->endpoint_link_offset) {
        pcie->endpoint_link_offset = offset;
        pcie->endpoint_link_control = endpoint & 0xffffU;
    }
    return write_register(pcie->config + offset, control, mask);
}

static int boot_mhi(struct wcn7850_bus *pcie, const void *image, size_t length)
{
    unsigned cap;
    uint32_t value, ee;
    uint32_t command = pcie->endpoint_command | PCI_COMMAND_MEM |
                       PCI_COMMAND_INTX_DISABLE;
    /* Linux enables bus mastering before resetting the chip. Mirror that
     * only after this driver has physically reset the endpoint and confirmed
     * PBL. A warm firmware-owned AMSS stays isolated until global reset. */
    pcie->command_changed = true;
    int rc = write_command(pcie->config, command & ~PCI_COMMAND_MASTER);
    if (!rc)
        rc = find_capability(pcie->config, PCI_CAP_EXP, &cap, &value);
    if (rc || cap > 0xfc - PCI_EXP_LINK)
        return rc ? rc : -EIO;
    const unsigned off = cap + PCI_EXP_LINK;
    if (pcie->cold_endpoint) {
        rc = surface_wcn_pcie_inspect_mhi(pcie->bar, &ee);
        if (!rc && ee == 0) {
            rc = configure_endpoint_link(pcie, off);
            if (!rc)
                rc = write_command(pcie->config, command | PCI_COMMAND_MASTER);
        }
    }
    if (rc)
        return rc;
    rc = wcn7850_chip_reset(pcie, &pcie->reset);
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "WCN7850 global reset failed (%d)\n", rc);
        return rc;
    }
    rc = surface_wcn_pcie_inspect_mhi(pcie->bar, &ee);
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "WCN7850 MHI BAR0 unreadable after global reset (%d)\n", rc);
        return rc;
    }
    if (ee != 0) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 global reset did not return MHI to PBL (EE=%u)\n", ee);
        return -EPROTO;
    }
    rc = wcn7850_mhi_reset_for_boot(pcie->bar);
    if (rc)
        return rc;
    rc = configure_endpoint_link(pcie, off);
    if (!rc)
        rc = write_command(pcie->config, command | PCI_COMMAND_MASTER);
    if (rc)
        return rc;
    rc = start_msi(pcie);
    if (rc) {
        /* An unavailable internal receiver does not change the MHI register
         * and event-ring protocol. Poll only after quiescing any partial
         * MSI setup, including writes whose acknowledgement was lost. */
        int setup_error = rc;
        rc = stop_msi(pcie);
        if (!rc)
            rc = restore_msi_receiver(pcie);
        if (rc) {
            klog_event(KLOG_WARN, "SURFACE-WCN",
                       "PCIe4 MSI setup failed (%d), rollback failed (%d)\n", setup_error, rc);
            return rc;
        }
        klog_event(KLOG_WARN, "SURFACE-WCN",
                   "PCIe4 MSI unavailable (%d); polling MHI without MSI\n", setup_error);
    }
    rc = wcn7850_mhi_boot(pcie->bar, driver_dma_buffer_data(pcie->dma.arena),
                              pcie->dma.arena_dma, image, length, pcie->closing,
                              &pcie->mhi_dma_published);
    if (rc && rc != -ESHUTDOWN) {
        uint32_t command = ~0U, device = ~0U, link = ~0U, root_link = ~0U, msi = ~0U;
        (void)surface_wcn_try_read32(pcie->config + PCI_COMMAND_STATUS, &command);
        (void)surface_wcn_try_read32(pcie->config + cap + PCI_EXP_DEVICE, &device);
        (void)surface_wcn_try_read32(pcie->config + off, &link);
        (void)link_status(pcie, &root_link);
        klog_event(KLOG_WARN, "SURFACE-WCN",
                   "PCIe4 at MHI failure: CMD/STS=0x%x DEVCTL/STS=0x%x LNKCTL/STS endpoint=0x%x root=0x%x\n",
                   command, device, link, root_link);
        report_aer(pcie->dbi, SURFACE_WCN_PCIE_DBI_SIZE, "root");
        report_aer(pcie->config, SURFACE_WCN_PCIE_CFG_SIZE, "endpoint");
        (void)surface_wcn_try_read32(pcie->dbi + SURFACE_WCN_PCIE_MSI_STATUS, &msi);
        klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 MSI receiver status at MHI failure: 0x%x\n", msi);
    }
    return rc;
}

static int inspect_pcie(struct wcn7850_bus *pcie, struct surface_wcn_power *power,
                        const void *image, size_t length)
{
    bool boot = image != NULL;
    uint32_t buses, bar, viewport;
    int rc = start_link(pcie);
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 link unavailable (%d)\n", rc);
        return rc;
    }
    if (boot) {
        uint32_t link;
        rc = link_status(pcie, &link);
        if (!rc)
            rc = surface_wcn_power_vote_link(power, PCI_LINK_SPEED(link), PCI_LINK_WIDTH(link));
        if (rc) {
            klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 link bandwidth setup failed (%d)\n", rc);
            return rc;
        }
    }
    rc = surface_wcn_try_read32(pcie->dbi + ATU_VIEWPORT, &viewport);
    if (rc || viewport != MMIO_UNAVAILABLE)
        return rc ? rc : -EOPNOTSUPP;
    rc = surface_wcn_try_read32(pcie->dbi + SURFACE_WCN_PCIE_BUS_NUMBERS, &buses);
    if (rc)
        return rc;
    if (!(buses & 0xffffffU)) {
        /* hamoa assigns this root port downstream buses starting at 1. */
        pcie->saved_buses = buses;
        pcie->assigned_bus = true;
        buses |= 0x010100U;
        rc = write_buses(pcie, buses);
        if (rc)
            return rc;
    }
    unsigned bus = (buses >> 8) & 0xffU;
    if ((buses & 0xffU) || !bus || bus > ((buses >> 16) & 0xffU))
        return -ENXIO;
    if (boot && bus != 1)
        return -EOPNOTSUPP;

    /* The board has one endpoint directly below the root port. Keep the
     * CFG0 transaction narrow, and only use an unoccupied iATU window. */
    rc = claim_window(pcie, &pcie->config_window, ATU_TYPE_CFG0, SURFACE_WCN_PCIE_CFG_BASE,
                      bus << 24, SURFACE_WCN_PCIE_CFG_SIZE, boot);
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 CFG0 iATU unavailable (%d)\n", rc);
        return rc;
    }
    rc = check_link(pcie);
    if (!rc)
        rc = inspect_endpoint(pcie, bus, &bar, boot);
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 endpoint setup failed (%d)\n", rc);
        return rc;
    }
    if (!boot)
        rc = restore_window(&pcie->config_window);
    if (!rc)
        rc = setup_bridge(pcie, bar, boot);
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 bridge memory setup failed (%d)\n", rc);
        return rc;
    }
    rc = claim_window(pcie, &pcie->mem_window, ATU_TYPE_MEM, bar, bar, WCN7850_BAR0_SIZE, boot);
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "PCIe4 BAR0 iATU unavailable (%d)\n", rc);
        return rc;
    }
    rc = check_link(pcie);
    if (rc)
        return rc;
    pcie->bar = pcie->mem + (bar - SURFACE_WCN_PCIE_MEM_BASE);
    return boot ? boot_mhi(pcie, image, length) : surface_wcn_pcie_inspect_mhi(pcie->bar, NULL);
}

static bool busy(const struct wcn7850_bus *pcie)
{
    return pcie->config_window.reg || pcie->mem_window.reg || pcie->started_link ||
           pcie->assigned_bus || pcie->bridge_changed || pcie->command_changed ||
           pcie->endpoint_link_offset || pcie->msi_receiver_owned || pcie->active_msi_cap;
}

int surface_wcn_pcie_probe(struct wcn7850_bus *pcie)
{
    if (busy(pcie) || pcie->dma.arena)
        return -EBUSY;
    int rc = inspect_pcie(pcie, NULL, NULL, 0);
    int cleanup = surface_wcn_pcie_restore(pcie);
    return cleanup ? cleanup : rc;
}

int surface_wcn_pcie_boot(struct wcn7850_bus *pcie, struct surface_wcn_power *power,
                           const void *firmware, size_t length)
{
    if (!firmware || !power || !surface_pcie_dma_ready(&pcie->dma))
        return -EINVAL;
    if (busy(pcie))
        return -EBUSY;
    return inspect_pcie(pcie, power, firmware, length);
}
