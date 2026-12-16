/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_DRIVERS_NET_DWMAC_RK_H
#define A20_DRIVERS_NET_DWMAC_RK_H

#include "core/types.h"

#define DWMAC_RK_PLATFORM_VENDOR 0x1D87U
#define DWMAC_RK_PLATFORM_DEVICE 0x3572U

typedef struct dwmac_rk_platform_data {
    uint8_t  mac[6];
    uint8_t  tx_delay;
    uint8_t  rx_delay;
    uint32_t csr_clk_hz;
    int      phy_addr;
} dwmac_rk_platform_data_t;

#endif
