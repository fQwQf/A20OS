/* SPDX-License-Identifier: Apache-2.0
 * Para family power/UPS, staggered SATA, Hall lid, Type-C DP Alt-Mode & Physical Presence UAPI.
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
#define PARA_PMU_IOCTL_SET_DP_ALTMODE   0x504104UL

#define PARA_UPS_STATE_AC_ONLINE        1U
#define PARA_UPS_STATE_BATTERY_HOLD     2U

/* VESA DisplayPort Alt-Mode on USB Type-C (SVID 0xFF01, TI HD3SS460 / VIA VL171 on C3) */
#define PARA_USB_PD_SVID_DISPLAYPORT    0xFF01U
#define PARA_DP_ALTMODE_USB3_ONLY       0U /* 2-Lane 5Gbps USB3_DRD1, DP Hi-Z */
#define PARA_DP_ALTMODE_PIN_D_2L_USB3   1U /* 2-Lane DP HBR2 + 2-Lane 5Gbps USB3 (Para Hub) */
#define PARA_DP_ALTMODE_PIN_C_4L_DP     2U /* 4-Lane DP HBR2 4K@60Hz (Para Line HDMI / USB-C Monitor) */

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
    a20_para_u8  c3_dp_altmode;      /* PARA_DP_ALTMODE_* active on C3 crosspoint mux */
    a20_para_u8  c3_cc_flipped;      /* 0: CC1 (0 deg), 1: CC2 (180 deg) -> HD3SS460 POL */
    a20_para_u16 c3_partner_svid;    /* Negotiated VDM SVID (0xFF01 for Para Line HDMI / DP) */
} a20_para_pmu_telemetry_t;

typedef struct a20_para_presence_req {
    a20_para_u32 timeout_ms;         /* e.g. 30000 ms for remote LAN/Wi-Fi flash */
    a20_para_u32 confirmed;          /* 1 if physical SW_PWRON tap observed */
    a20_para_u32 token_nonce;        /* hardware monotonic tick receipt */
} a20_para_presence_req_t;

typedef struct a20_para_dp_altmode_cfg {
    a20_para_u8  pin_mode;           /* PARA_DP_ALTMODE_* */
    a20_para_u8  cc_flipped;         /* 0 or 1 */
    a20_para_u16 svid;               /* 0xFF01 for VESA DisplayPort Alt-Mode */
} a20_para_dp_altmode_cfg_t;

#endif
