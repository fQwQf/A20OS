/* Surface Apps SMMUv2 platform binding: delegates generic MMU-500/SMMUv2 logic
 * to drivers/iommu/arm_smmu_v2.c with EL2 fault-guarded MMIO callbacks. */
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_register.h"
#include "drivers/iommu/arm_smmu_v2.h"
#include "surface_smmu.h"

static const struct arm_smmu_v2_mmio_ops surface_smmu_mmio_ops = {
    .read32  = surface_smmu_try_read32,
    .read64  = surface_smmu_try_read64,
    .write32 = surface_smmu_try_write32,
    .write64 = surface_smmu_try_write64,
};

static int surface_smmu_probe(device_t *dev)
{
    return arm_smmu_v2_probe_with_mmio(dev, SURFACE_SMMU_PROVIDER,
                                       "[SURFACE-IOMMU]",
                                       &surface_smmu_mmio_ops);
}

static int surface_smmu_remove(device_t *dev)
{
    return arm_smmu_v2_remove(dev);
}

static const firmware_device_id_t smmu_ids[] = {
    {.id = "qcom,x1e80100-smmu-500"},
    {.id = "qcom,smmu-500"},
    {.id = "a20,romulus13-apps-smmu"},
    {0},
};

static const driver_t surface_smmu_driver = {
    .name = SURFACE_SMMU_PROVIDER,
    .bus = &platform_bus,
    .firmware_ids = smmu_ids,
    .probe = surface_smmu_probe,
    .remove = surface_smmu_remove,
};

DRIVER_REGISTER(surface_smmu_driver);
