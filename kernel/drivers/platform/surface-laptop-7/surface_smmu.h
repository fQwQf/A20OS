#ifndef A20_SURFACE_SMMU_H
#define A20_SURFACE_SMMU_H

#include "drivers/core/driver_core.h"
#include "drivers/usb/xhci_platform.h"

#define SURFACE_APPS_SMMU_BASE 0x15000000UL
#define SURFACE_APPS_SMMU_SIZE 0x100000UL
#define SURFACE_SMMU_MAX_BANKS 128U
#define SURFACE_SMMU_MAX_GROUPS 256U

enum surface_smmu_reg {
    SMMU_CTX_CBA2R, SMMU_CTX_CBAR, SMMU_CTX_TCR2, SMMU_CTX_TCR,
    SMMU_CTX_TTBR0, SMMU_CTX_MAIR0, SMMU_CTX_SCTLR, SMMU_CTX_REGS,
};

struct surface_smmu_route {
    struct xhci_platform_dma dma;
    const char *log_prefix;
    void *tables;
    uint64_t dma_pa, tables_pa;
    volatile uint8_t *group0, *group1, *context;
    struct surface_smmu_controller *controller;
    uint32_t saved_smr, saved_s2cr;
    unsigned slot, bank, asid, dirty_context;
    uint16_t sid;
    bool extended, bank_claimed, slot_claimed, stream_modified;
    bool translation_attempted, needs_tlb_sync, firmware_identity, setup_failed;
    bool firmware_bank_held;
};

struct surface_smmu_controller {
    volatile uint8_t *registers;
    size_t size;
    bool banks[SURFACE_SMMU_MAX_BANKS];
    bool slots[SURFACE_SMMU_MAX_GROUPS];
    unsigned firmware_refs[SURFACE_SMMU_MAX_BANKS];
};

int surface_smmu_get(device_t *consumer, device_t *provider,
                     struct surface_smmu_controller **out);
int surface_smmu_prepare(struct surface_smmu_route *route, device_t *dev,
                         struct surface_smmu_controller *smmu, uint16_t sid);
int surface_smmu_activate(struct surface_smmu_route *route);
void surface_smmu_report_fault(const struct surface_smmu_route *route);
int surface_smmu_release(struct surface_smmu_route *route);

int surface_smmu_try_read32(const volatile void *reg, uint32_t *value);
int surface_smmu_try_read64(const volatile void *reg, uint64_t *value);
int surface_smmu_try_write32(volatile void *reg, uint32_t value);
int surface_smmu_try_write64(volatile void *reg, uint64_t value);

#endif
