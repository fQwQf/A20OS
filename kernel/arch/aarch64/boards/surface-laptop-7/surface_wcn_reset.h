/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_SURFACE_WCN_RESET_H
#define A20_SURFACE_WCN_RESET_H
#include "core/types.h"
struct surface_wcn_pcie;
/* BAR-relative WCN registers, not the host SoC's GCC/PHY registers. */
bool surface_wcn_reset_register_allowed(unsigned offset);
int surface_wcn_chip_reset(struct surface_wcn_pcie *port);
int surface_wcn_chip_reset_finish(struct surface_wcn_pcie *port);
#endif
