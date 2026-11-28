/* SPDX-License-Identifier: Apache-2.0 */
#include "drivers/iommu.h"

extern const struct iommu_ops riscv_iommu_pci_ops;

static const struct iommu_ops *const pci_providers[] = {
#ifdef CONFIG_RISCV64
    &riscv_iommu_pci_ops,
#endif
    NULL,
};

const struct iommu_ops *iommu_pci_provider(uint16_t segment, uint16_t requester)
{
    const struct iommu_ops *matched = NULL;
    for (size_t i = 0; pci_providers[i]; i++) {
        if (!pci_providers[i]->routes(iommu_pci_id(segment, requester)))
            continue;
        if (matched)
            return NULL;
        matched = pci_providers[i];
    }
    return matched;
}
