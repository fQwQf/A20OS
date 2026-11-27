/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_WCN7850_RESET_H
#define A20_WCN7850_RESET_H
#include "core/types.h"
struct wcn7850_bus;
struct wcn7850_reset { uint32_t saved_value; bool asserted; };
/* BAR-relative WCN registers, not the host SoC's GCC/PHY registers. */
bool wcn7850_reset_register_allowed(unsigned offset);
int wcn7850_chip_reset(struct wcn7850_bus *port, struct wcn7850_reset *reset);
int wcn7850_chip_reset_finish(struct wcn7850_bus *port, struct wcn7850_reset *reset);
#endif
