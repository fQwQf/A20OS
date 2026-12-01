/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _DRIVERS_IOMMU_ARM_SMMU_V2_H
#define _DRIVERS_IOMMU_ARM_SMMU_V2_H

#include "core/sync.h"
#include "core/types.h"

#define ARM_SMMU_V2_MAX_BANKS  128U
#define ARM_SMMU_V2_MAX_GROUPS 256U

struct device;

/*
 * Optional platform-guarded register accessors (for example EL2-trapped
 * firmware-restricted MMIO on Qualcomm platforms). When NULL, standard
 * direct MMIO helpers are used.
 */
struct arm_smmu_v2_mmio_ops {
    int (*read32)(const volatile void *reg, uint32_t *value);
    int (*read64)(const volatile void *reg, uint64_t *value);
    int (*write32)(volatile void *reg, uint32_t value);
    int (*write64)(volatile void *reg, uint64_t value);
};

struct arm_smmu_v2_controller {
    const char *provider_name;
    const char *log_prefix;
    const struct arm_smmu_v2_mmio_ops *mmio;
    volatile uint8_t *registers;
    size_t size;
    mutex_t lock;
    bool banks[ARM_SMMU_V2_MAX_BANKS];
    bool slots[ARM_SMMU_V2_MAX_GROUPS];
    unsigned firmware_refs[ARM_SMMU_V2_MAX_BANKS];
};

int arm_smmu_v2_probe_with_mmio(struct device *dev, const char *provider_name,
                                const char *log_prefix,
                                const struct arm_smmu_v2_mmio_ops *mmio);
int arm_smmu_v2_remove(struct device *dev);

#endif
