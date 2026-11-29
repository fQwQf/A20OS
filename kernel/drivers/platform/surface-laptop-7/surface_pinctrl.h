/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_SURFACE_PINCTRL_H
#define A20_SURFACE_PINCTRL_H

#include "drivers/bus/platform_bus.h"

#define SURFACE_PINCTRL_PROVIDER "surface-tlmm"
#define SURFACE_GPIO_PROVIDER    "surface-gpio"

extern platform_device_t surface_tlmm;

#endif
