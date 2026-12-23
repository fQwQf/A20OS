/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_DRIVERS_PLATFORM_PARA_MACHINE_H
#define A20_DRIVERS_PLATFORM_PARA_MACHINE_H

#include "drivers/platform/machine_profile.h"

typedef enum para_variant {
    PARA_VARIANT_UNKNOWN = 0,
    PARA_VARIANT_CARD_RK3572,
    PARA_VARIANT_BOX_RK3572,
    PARA_VARIANT_POCKET_RK3576,
    PARA_VARIANT_BOOK_LITE_RK3588,
    PARA_VARIANT_BOOK_LITE_RK3576,
    PARA_VARIANT_BOOK_LITE_RK3668,
    PARA_VARIANT_CUBE_CD8180,
    PARA_VARIANT_BOOK_CD8180,
    PARA_VARIANT_BOOK_RK3688,
} para_variant_t;

para_variant_t para_machine_detected_variant(void);
const char *para_machine_variant_name(para_variant_t v);
const struct machine_profile *para_machine_profile_get(void);

#endif
