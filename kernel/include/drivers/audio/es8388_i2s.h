/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_DRIVERS_AUDIO_ES8388_I2S_H
#define A20_DRIVERS_AUDIO_ES8388_I2S_H

#include "core/types.h"

#define ES8388_PLATFORM_VENDOR  0x8388U
#define ES8388_PLATFORM_DEVICE  0x0011U
#define ES8388_I2C_DEFAULT_ADDR 0x11U

typedef struct es8388_platform_data {
    int      i2c_bus;
    uint16_t i2c_addr;
    uint32_t mclk_hz;
} es8388_platform_data_t;

#endif
