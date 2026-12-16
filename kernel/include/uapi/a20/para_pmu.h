/* SPDX-License-Identifier: Apache-2.0
 * Para family power/UPS, staggered SATA, Hall lid & Physical Presence UAPI.
 */
#ifndef A20_UAPI_PARA_PMU_H
#define A20_UAPI_PARA_PMU_H

typedef __UINT8_TYPE__  a20_para_u8;
typedef __UINT16_TYPE__ a20_para_u16;
typedef __UINT32_TYPE__ a20_para_u32;

#define PARA_PMU_PLATFORM_VENDOR        0x5041U /* "PA" */
#define PARA_PMU_PLATFORM_DEVICE        0x5241U /* "RA" */

#define PARA_PMU_IOCTL_GET_TELEMETRY    0x504101UL
#define PARA_PMU_IOCTL_WAIT_PRESENCE    0x504102UL
#define PARA_PMU_IOCTL_SIM_PRESENCE     0x504103UL

#define PARA_UPS_STATE_AC_ONLINE        1U
#define PARA_UPS_STATE_BATTERY_HOLD     2U

typedef struct a20_para_pmu_telemetry {
    a20_para_u32 pd_mv;              /* FUSB302B negotiated VBUS (e.g. 20000 mV) */
    a20_para_u32 pd_ma;              /* FUSB302B negotiated current (e.g. 3250/5000 mA) */
    a20_para_u32 vbat_mv;            /* BQ25798 battery stack voltage */
    a20_para_u32 vsys_mv;            /* BQ25798 0ms UPS system rail */
    a20_para_u32 board_temp_mc;      /* TMP1075 / EC skin temp in milli-Celsius */
    a20_para_u8  ups_state;          /* PARA_UPS_STATE_* */
    a20_para_u8  battery_soc_pct;    /* 0..100 */
    a20_para_u8  lid_closed;         /* AH1806 Hall switch */
    a20_para_u8  pwron_pressed;      /* SW_PWRON momentary physical button */
    a20_para_u16 sata_stagger_ms;    /* TPS25940L Bay0->Bay1 stagger (1400 ms on Cube) */
    a20_para_u8  sata_bay_pg_mask;   /* Bit0: Bay0 PG, Bit1: Bay1 PG */
    a20_para_u8  ec_leaf_online;     /* STM32G431 A20OS MCU leaf SLIP heartbeat */
} a20_para_pmu_telemetry_t;

typedef struct a20_para_presence_req {
    a20_para_u32 timeout_ms;         /* e.g. 30000 ms for remote LAN/Wi-Fi flash */
    a20_para_u32 confirmed;          /* 1 if physical SW_PWRON tap observed */
    a20_para_u32 token_nonce;        /* hardware monotonic tick receipt */
} a20_para_presence_req_t;

#endif
