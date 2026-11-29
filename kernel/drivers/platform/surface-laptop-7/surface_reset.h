/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_SURFACE_RESET_H
#define A20_SURFACE_RESET_H

#include "core/types.h"
#include "drivers/bus/platform_bus.h"

extern platform_device_t surface_pcie_resets;

#define SURFACE_RESET_PROVIDER "surface-pcie-resets"
#define SURFACE_RESET_WINDOW_PCIE   0U
#define SURFACE_RESET_LINE(window, offset, bit) \
    (((uint32_t)(window) << 24) | ((uint32_t)(offset) << 5) | ((uint32_t)(bit) & 31U))

#endif
