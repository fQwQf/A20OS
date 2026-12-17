#ifndef _PARA_EC_CONTROL_H
#define _PARA_EC_CONTROL_H

#include <stdint.h>

typedef enum para_ec_sku {
    PARA_EC_SKU_LITE_A14_VC   = 0, /* A14 Para Book Lite: Fanless VC RK3588 8-18W */
    PARA_EC_SKU_BOOK_P15_FAN  = 1, /* P15 Para Book: Dual-Blower CIX P1 CD8180 35W */
} para_ec_sku_t;

typedef enum para_ec_power_state {
    PARA_EC_PWR_S5_OFF        = 0,
    PARA_EC_PWR_S5_TO_S0_SEQ  = 1,
    PARA_EC_PWR_S0_ACTIVE     = 2,
    PARA_EC_PWR_S3_SLEEP      = 3,
    PARA_EC_PWR_THERMAL_TRIP  = 4,
    PARA_EC_PWR_RAIL_FAULT    = 5,
} para_ec_power_state_t;

typedef enum para_ec_boot_latch {
    PARA_EC_BOOT_NORMAL       = 0,
    PARA_EC_BOOT_RESCUE_A20OS = 1, /* Fn + R held during cold boot */
    PARA_EC_BOOT_UMS_EXPOSE   = 2, /* Fn + U held during cold boot */
} para_ec_boot_latch_t;

/* A20OS cluster Leaf sink RPC opcodes on service "para.ec.ctrl" */
#define PARA_EC_RPC_MAGIC         0x50454331U /* "PEC1" */
#define PARA_EC_OP_SET_PL1_MW     0x01U
#define PARA_EC_OP_SET_FAN_PCT    0x02U
#define PARA_EC_OP_ARM_BOOT_LATCH 0x03U
#define PARA_EC_OP_ACK_PRESENCE   0x04U
#define PARA_EC_OP_HOST_TEMP_MC   0x05U

typedef struct para_ec_telemetry {
    uint8_t sku;
    uint8_t power_state;
    uint8_t boot_latch;
    uint8_t lid_open;
    uint8_t ac_present;
    uint8_t fan_duty_pct;
    uint8_t fan_manual_override;
    uint8_t presence_confirmed;
    int32_t soc_temp_mc;
    int32_t skin_temp_mc;
    uint32_t pl1_budget_mw;
    uint32_t presence_counter;
    uint32_t matrix_scans;
    uint32_t cluster_rpc_rx;
} para_ec_telemetry_t;

void para_ec_control_early_gpio_init(void);
void para_ec_control_init(void);
void para_ec_control_service_5ms(uint64_t now_ms);
int para_ec_register_cluster_sink(void);
const para_ec_telemetry_t *para_ec_control_telemetry(void);

#endif /* _PARA_EC_CONTROL_H */
