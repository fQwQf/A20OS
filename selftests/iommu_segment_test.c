/* Host test for the provider segment/requester routing identity.
 *
 * AMD-Vi, VT-d and the RISC-V IOMMU each own one firmware/controller
 * segment; they must accept that segment and reject a matching requester
 * from another domain instead of masking the high half to zero.
 */
#include "drivers/iommu.h"

#include <assert.h>

int main(void)
{
    uint32_t id = iommu_pci_id(7, 0x1234);
    assert(id == 0x00071234U);
    assert(iommu_pci_id_matches_segment(7, id));
    assert(!iommu_pci_id_matches_segment(0, id));
    assert(!iommu_pci_id_matches_segment(8, id));
    assert(iommu_pci_id_requester(id) == 0x1234);

    uint32_t segment_zero = iommu_pci_id(0, 0xabcd);
    assert(segment_zero == 0x0000abcdU);
    assert(iommu_pci_id_matches_segment(0, segment_zero));
    assert(!iommu_pci_id_matches_segment(1, segment_zero));

    printf("IOMMU_SEGMENT_TEST: PASS\n");
    return 0;
}
