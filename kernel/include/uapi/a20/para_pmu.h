/* SPDX-License-Identifier: Apache-2.0
 * Para family power/UPS, staggered SATA, Hall lid, Type-C DP Alt-Mode,
 * Physical Presence & CLX Single-Cable Seat HID/OTG UAPI.
 */
#ifndef A20_UAPI_PARA_PMU_H
#define A20_UAPI_PARA_PMU_H

typedef __UINT8_TYPE__  a20_para_u8;
typedef __UINT16_TYPE__ a20_para_u16;
typedef __UINT32_TYPE__ a20_para_u32;
typedef __INT32_TYPE__  a20_para_s32;

#define PARA_PMU_PLATFORM_VENDOR        0x5041U /* "PA" */
#define PARA_PMU_PLATFORM_DEVICE        0x5241U /* "RA" */

#define PARA_PMU_IOCTL_GET_TELEMETRY    0x504101UL
#define PARA_PMU_IOCTL_WAIT_PRESENCE    0x504102UL
#define PARA_PMU_IOCTL_SIM_PRESENCE     0x504103UL
#define PARA_PMU_IOCTL_SET_DP_ALTMODE   0x504104UL
#define PARA_PMU_IOCTL_INJECT_SEAT_HID  0x504105UL
#define PARA_PMU_IOCTL_SET_SEAT_OTG     0x504106UL

#define PARA_UPS_STATE_AC_ONLINE        1U
#define PARA_UPS_STATE_BATTERY_HOLD     2U

/* VESA DisplayPort Alt-Mode on USB Type-C (SVID 0xFF01, TI HD3SS460 / VIA VL171 on C3) */
#define PARA_USB_PD_SVID_DISPLAYPORT    0xFF01U
#define PARA_DP_ALTMODE_USB3_ONLY       0U /* 2-Lane 5Gbps USB3_DRD1, DP Hi-Z */
#define PARA_DP_ALTMODE_PIN_D_2L_USB3   1U /* 2-Lane DP HBR2 + 2-Lane 5Gbps USB3 (Para Hub) */
#define PARA_DP_ALTMODE_PIN_C_4L_DP     2U /* 4-Lane DP HBR2 4K@60Hz (Para Line HDMI / USB-C Monitor) */

/* CLX Single-Cable Seat operating modes & OTG reserve threshold */
#define PARA_SEAT_MODE_LOCAL            0U
#define PARA_SEAT_MODE_SINK_MOTHERSCR   1U
#define PARA_SEAT_MODE_SOURCE_HOST      2U
#define PARA_PMU_OTG_RESERVE_SOC_PCT    15U
#define PARA_PMU_HID_INJECT_MAX         16U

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
    a20_para_u8  otg_5v_sourcing;    /* 1 if C1 sourcing 5V/3A (15W) to attached Para Card */
    a20_para_u8  seat_mode_active;   /* PARA_SEAT_MODE_* */
    a20_para_u16 seat_hid_injected;  /* Count of remote CLX seat HID events delivered */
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

typedef struct a20_para_seat_hid_ev {
    a20_para_u16 type;               /* EV_KEY or EV_REL */
    a20_para_u16 code;               /* Keycode or REL_X/REL_Y/REL_WHEEL */
    a20_para_s32 value;              /* Key state or relative delta */
} a20_para_seat_hid_ev_t;

typedef struct a20_para_seat_hid_inject {
    a20_para_u8  count;              /* 0 .. PARA_PMU_HID_INJECT_MAX */
    a20_para_u8  focus_release;      /* 1 = auto-release all held remote keys */
    a20_para_u16 reserved;
    a20_para_seat_hid_ev_t events[PARA_PMU_HID_INJECT_MAX];
} a20_para_seat_hid_inject_t;

typedef struct a20_para_seat_otg_cfg {
    a20_para_u8  enable_otg_5v;      /* Request 5V/3A (15W) reverse feed on C1 */
    a20_para_u8  seat_mode;          /* PARA_SEAT_MODE_* */
    a20_para_u8  granted;            /* Out: 1 if enabled, 0 if blocked/disabled */
    a20_para_u8  low_soc_cutoff;     /* Out: 1 if blocked due to SoC <= 15% without AC */
} a20_para_seat_otg_cfg_t;

#endif
