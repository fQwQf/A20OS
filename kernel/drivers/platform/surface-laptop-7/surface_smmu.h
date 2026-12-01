#ifndef A20_SURFACE_SMMU_H
#define A20_SURFACE_SMMU_H

#include "core/types.h"

#define SURFACE_SMMU_PROVIDER  "surface-apps-smmu"
#define SURFACE_APPS_SMMU_BASE 0x15000000UL
#define SURFACE_APPS_SMMU_SIZE 0x100000UL

int surface_smmu_try_read32(const volatile void *reg, uint32_t *value);
int surface_smmu_try_read64(const volatile void *reg, uint64_t *value);
int surface_smmu_try_write32(volatile void *reg, uint32_t value);
int surface_smmu_try_write64(volatile void *reg, uint64_t value);

#endif
