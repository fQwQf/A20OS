#ifndef _PARA_EC_CONTROL_H
#define _PARA_EC_CONTROL_H

#include <stdint.h>

typedef enum para_ec_sku {
    PARA_EC_SKU_LITE_A14_VC    = 0, /* Para Book Lite (Rev.1): Fanless VC RK3588 8..18W, 43.0 C loop */
    PARA_EC_SKU_BOOK_P15_FAN   = 1, /* Para Book: Dual-Blower CIX P1 CD8180 35W, 25 kHz TIM1 PWM */
    PARA_EC_SKU_POCKET_RK3576  = 2, /* Para Pocket: 7" Handheld KVM RK3576 3.5..8.5W, 41.5 C loop */
    PARA_EC_SKU_LITE_RK3576_VC = 3, /* Para Book Lite (Compat): Fanless VC RK3576 6..12W, 42.5 C loop */
    PARA_EC_SKU_LITE_RK3668_VC = 4, /* Para Book Lite (Gen2 Primary): Fanless RK3668 6..12W + 25W/2.5s PL2 */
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
    PARA_EC_BOOT_WATCHDOG_TRIP = 3, /* >= 3 consecutive uncommitted boots -> force ParaInstaller */
} para_ec_boot_latch_t;

typedef enum para_ec_worklight_mode {
    PARA_EC_WL_OFF        = 0,
    PARA_EC_WL_LOW_20LM   = 1,
    PARA_EC_WL_MED_60LM   = 2,
    PARA_EC_WL_HIGH_120LM = 3,
    PARA_EC_WL_SOS_MORSE  = 4,
} para_ec_worklight_mode_t;

/* A20OS cluster Leaf sink RPC opcodes on service "para.ec.ctrl" */
#define PARA_EC_RPC_MAGIC          0x50454331U /* "PEC1" */
#define PARA_EC_OP_SET_PL1_MW      0x01U
#define PARA_EC_OP_SET_FAN_PCT     0x02U
#define PARA_EC_OP_ARM_BOOT_LATCH  0x03U
#define PARA_EC_OP_ACK_PRESENCE    0x04U
#define PARA_EC_OP_HOST_TEMP_MC    0x05U
#define PARA_EC_OP_PING_TELEMETRY  0x06U
#define PARA_EC_OP_SET_POCKET_MODE 0x07U /* arg8: [2:0]=worklight, [3]=clamshell_inhibit, [4]=kvm_ro_airgap, [5]=otg_5v_en, [7]=persist */
#define PARA_EC_OP_SAVE_NVRAM        0x08U /* Persist boot_latch + mode flags to 64-bit ECC Flash Pages 60..61 (0x0801E000) */
#define PARA_EC_OP_TRIGGER_PL2_BURST 0x09U /* 25W / 2.5s Burst-then-Cruise on RK3668 Book Lite when tskin <= 40.5 C */
#define PARA_EC_OP_BOOT_HELLO        0x0AU /* Stage-2.5 A20Boot.efi cold-boot latch & 3-strike watchdog query */
#define PARA_EC_OP_KEXEC_PREPARE     0x0BU /* Hold backlight steady + clamp safe cruise PL1 across EFI/kexec handoff */
#define PARA_EC_OP_OS_COMMIT_OK      0x0CU /* Disarm handoff watchdog, clear boot_strikes & unlock dynamic PL1/PL2 */

typedef struct para_ec_telemetry {
    uint8_t sku;
    uint8_t power_state;
    uint8_t boot_latch;
    uint8_t lid_open;
    uint8_t ac_present;
    uint8_t fan_duty_pct;
    uint8_t fan_manual_override;
    uint8_t presence_confirmed;
    uint8_t worklight_mode;
    uint8_t clamshell_capture_inhibit;
    uint8_t kvm_ro_airgap_en;
    uint8_t otg_5v_en;
    uint16_t worklight_permille;
    uint16_t nvram_seq;
    uint8_t boot_strikes;
    uint8_t os_committed;
    uint8_t backlight_handoff_hold;
    uint8_t handoff_arch_id;
    uint16_t pl2_burst_rem_ms;
    uint16_t pl2_cooldown_ms;
    uint32_t handoff_watchdog_rem_ms;
    int32_t soc_temp_mc;
    int32_t skin_temp_mc;
    uint32_t pl1_budget_mw;
    uint32_t presence_counter;
    uint32_t matrix_scans;
    uint32_t cluster_rpc_rx;
    uint32_t iwdg_kicks;
} para_ec_telemetry_t;

void para_ec_control_early_gpio_init(void);
void para_ec_control_init(void);
void para_ec_control_service_5ms(uint64_t now_ms);
int para_ec_register_cluster_sink(void);
const para_ec_telemetry_t *para_ec_control_telemetry(void);

#endif /* _PARA_EC_CONTROL_H */
