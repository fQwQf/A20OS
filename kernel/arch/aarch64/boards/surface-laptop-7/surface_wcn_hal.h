/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_SURFACE_WCN_HAL_H
#define A20_SURFACE_WCN_HAL_H
#include "core/types.h"
struct surface_wcn_pcie;
int surface_wcn_reg_read32(struct surface_wcn_pcie *, unsigned offset, uint32_t *value);
int surface_wcn_reg_write32(struct surface_wcn_pcie *, unsigned offset, uint32_t value);
/* Claims only the 4 KiB primary cookie table within firmware-reported CMEM.
 * Does not write any hardware. The PCIe domain owns this lease. */
int surface_wcn_cmem_claim(struct surface_wcn_pcie *, uint64_t start, uint64_t size);
#endif
