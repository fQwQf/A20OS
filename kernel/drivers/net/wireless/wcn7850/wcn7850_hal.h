/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_WCN7850_HAL_H
#define A20_WCN7850_HAL_H
#include "core/types.h"
struct wcn7850_bus;
int wcn7850_reg_read32(struct wcn7850_bus *, unsigned offset, uint32_t *value);
int wcn7850_reg_write32(struct wcn7850_bus *, unsigned offset, uint32_t value);
/* Claims only the 4 KiB primary cookie table within firmware-reported CMEM.
 * Does not write any hardware. The PCIe domain owns this lease. */
int wcn7850_cmem_claim(struct wcn7850_bus *, uint64_t start, uint64_t size);
#endif
