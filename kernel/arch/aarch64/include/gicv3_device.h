#ifndef _AARCH64_GICV3_DEVICE_H
#define _AARCH64_GICV3_DEVICE_H

#include "drivers/core/driver_core.h"

uint64_t aarch64_gicv3_find_redistributor(uint64_t base, uint64_t size);
extern const irqchip_ops_t aarch64_gicv3_ops;

#endif
