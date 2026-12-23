/* SPDX-License-Identifier: Apache-2.0
 *
 * A20OS x Para Out-of-Band Smart Edge KVM Cluster & Dual-Protocol Wire Contract ("PKV1" + CH9329)
 *
 * Hardware target: Para Hub KVM (32.00 x 46.00 x 10.50 mm, 4L ENIG)
 *   - Video path : MacroSilicon MS2130 (USB 3.2 Gen 1 5 Gbps SuperSpeed -> Uncompressed
 *                  1080p60 YUY2 4:2:2 UVC capture, < 8 ms latency, 100% OS-driverless UVC 1.1)
 *   - Cluster MCU: Artery AT32F405KCU7-4 (QFN-32 4x4 mm, 216 MHz ARMv7E-M Cortex-M4F,
 *                  256 KiB Flash, 96 KiB SRAM, integrated 480 Mbps OTGHS PHY -> J_CONSOLE
 *                  CDC-ACM + integrated 12 Mbps OTGFS1 PHY -> J_HID_OUT Target Server USB)
 *   - Sideband   : TGT_VBUS isolated ADC sense (100k/47k divider, zero backfeed),
 *                  J_HID_OUT SBU1/SBU2 target UART capture + EL357N 3.75 kV opto ATX pulse.
 *
 * Automatic First-Packet Wire Protocol Detection on J_CONSOLE OTGHS (480 Mbps CDC-ACM):
 *   1. Byte 0 == 0xC0                       -> PARA_KVM_PROTO_CLX_SLIP (Native A20OS CLX Leaf)
 *   2. Bytes 0..3 == 0x31 0x56 0x4B 0x50    -> PARA_KVM_PROTO_PKV1_RAW (WebSerial para-kvm.html)
 *   3. Bytes 0..1 == 0x57 0xAB              -> PARA_KVM_PROTO_CH9329   (WCH CH9329 Open-KVM Compat)
 */
#ifndef _UAPI_A20_PARA_KVM_H
#define _UAPI_A20_PARA_KVM_H

#ifdef __KERNEL__
#include "core/types.h"
#else
#include <stddef.h>
#include <stdint.h>
#endif

#define PARA_KVM_SVC_CTRL               "para.kvm.ctrl"
#define PARA_KVM_SVC_HID                "para.kvm.hid"
#define PARA_KVM_SVC_MEDIA              "para.kvm.media"
#define PARA_KVM_SVC_UART               "para.kvm.uart"

#define PARA_KVM_WIRE_MAGIC             0x504B5631U /* "PKV1" little-endian: 0x31 0x56 0x4B 0x50 */
#define PARA_KVM_WIRE_VERSION           1U

/* Compact 16-byte RPC frame for A20OS MCU Leaf Sink & Direct WebSerial PKV1 */
#define PARA_KVM_LEAF_RPC_MAGIC         0x504B5631U /* "PKV1" */
#define PARA_KVM_LEAF_RPC_BYTES         16U

/* Compact 24-byte WebSerial PKVT telemetry reply frame */
#define PARA_KVM_TELEM_REPLY_MAGIC      0x54564B50U /* "PKVT" little-endian: 0x50 0x4B 0x56 0x54 */
#define PARA_KVM_TELEM_REPLY_BYTES      24U

/* Wire protocol auto-detection modes on J_CONSOLE OTGHS */
#define PARA_KVM_PROTO_AUTO_SENSE       0U
#define PARA_KVM_PROTO_CLX_SLIP         1U /* Native A20OS CLX SLIP (0xC0) */
#define PARA_KVM_PROTO_PKV1_RAW         2U /* Direct 16B PKV1 WebSerial (0x31 0x56 0x4B 0x50) */
#define PARA_KVM_PROTO_CH9329           3U /* WCH CH9329 0x57 0xAB Open-KVM compatibility */

/* WCH CH9329 standard wire framing constants (0x57 0xAB + ADDR + CMD + LEN + DATA[LEN] + SUM8) */
#define PARA_KVM_CH9329_HDR0            0x57U
#define PARA_KVM_CH9329_HDR1            0xABU
#define PARA_KVM_CH9329_MAX_DATA        64U
#define PARA_KVM_CH9329_VER_V11         0x31U /* Protocol v1.1 */
#define PARA_KVM_CH9329_USB_CONNECTED   0x01U

#define PARA_KVM_CH9329_CMD_GET_INFO        0x01U
#define PARA_KVM_CH9329_CMD_SEND_KB_GENERAL 0x02U
#define PARA_KVM_CH9329_CMD_SEND_KB_MEDIA   0x03U
#define PARA_KVM_CH9329_CMD_SEND_MS_ABS     0x04U
#define PARA_KVM_CH9329_CMD_SEND_MS_REL     0x05U
#define PARA_KVM_CH9329_CMD_GET_PARA_CFG    0x08U
#define PARA_KVM_CH9329_CMD_SER_SYNC_RESET  0x0FU

#define PARA_KVM_CH9329_ACK_OK              0x00U
#define PARA_KVM_CH9329_ERR_TIMEOUT         0xE1U
#define PARA_KVM_CH9329_ERR_HEAD            0xE2U
#define PARA_KVM_CH9329_ERR_CHECKSUM        0xE3U
#define PARA_KVM_CH9329_ERR_PARA            0xE4U
#define PARA_KVM_CH9329_ERR_OPERATE         0xE5U

/* Operations on "para.kvm.ctrl" / "para.kvm.hid" / "para.kvm.media" */
#define PARA_KVM_OP_NOP_PING            0x00U
#define PARA_KVM_OP_KBD_BOOT_REPORT     0x01U /* 8B BIOS boot-protocol keyboard report */
#define PARA_KVM_OP_MOUSE_REPORT        0x02U /* buttons, dx/abs_x, dy/abs_y, wheel */
#define PARA_KVM_OP_HID_RELEASE_ALL     0x03U /* Clear all held BIOS keys & mouse buttons */
#define PARA_KVM_OP_SET_RO_AIRGAP       0x04U /* arg8: 1=enforce RO (default), 1=immutable on ISO */
#define PARA_KVM_OP_MOUNT_VIRTUAL_ISO   0x05U /* arg32: total 2048-byte ISO LBAs (0 = eject) */
#define PARA_KVM_OP_ATX_OPTO_PULSE      0x06U /* arg8: para_kvm_atx_pulse_t, arg32: guard token */
#define PARA_KVM_OP_SET_SBU_UART_BAUD   0x07U /* arg32: 9600..1500000 bps */
#define PARA_KVM_OP_SCSI_TEST_CDB       0x08U /* arg8: SCSI CDB opcode -> filter verification */

#define PARA_KVM_ATX_GUARD_TOKEN        0xA20C5AFEUL

typedef enum a20_para_kvm_atx_pulse {
    PARA_KVM_ATX_NONE               = 0,
    PARA_KVM_ATX_POWER_SHORT_250MS  = 1, /* Graceful ACPI power button tap (250 ms) */
    PARA_KVM_ATX_POWER_FORCE_4500MS = 2, /* Hard power-off override (4,500 ms) */
    PARA_KVM_ATX_RESET_PULSE_250MS  = 3, /* Hard cold reset pulse (250 ms) */
} a20_para_kvm_atx_pulse_t;

/* Virtual CD-ROM / ISO-9660 geometry & SCSI Sense constants */
#define PARA_KVM_ISO_SECTOR_BYTES       2048U
#define PARA_KVM_ISO_CHUNK_MAX_BYTES    1024U /* 2 chunks per 2048 B ISO sector over CLX UDP */
#define PARA_KVM_SRAM_CACHE_SLOTS       16U   /* 16 x 2048 B = 32 KiB static cache in 96 KiB SRAM */

#define PARA_KVM_SCSI_SENSE_NONE            0x00U
#define PARA_KVM_SCSI_SENSE_NOT_READY       0x02U
#define PARA_KVM_SCSI_SENSE_ILLEGAL_REQ     0x05U
#define PARA_KVM_SCSI_SENSE_UNIT_ATTENTION  0x06U
#define PARA_KVM_SCSI_SENSE_DATA_PROTECT    0x07U /* Write-protected hardware airgap rejection */
#define PARA_KVM_SCSI_ASC_WRITE_PROTECTED   0x2700U
#define PARA_KVM_SCSI_ASC_MEDIUM_NOT_PRES   0x3A00U

/* BIOS Boot-Protocol Keyboard modifier bitmask (USB HID Usage Page 0x07) */
#define PARA_KVM_MOD_LCTRL              (1U << 0)
#define PARA_KVM_MOD_LSHIFT             (1U << 1)
#define PARA_KVM_MOD_LALT               (1U << 2)
#define PARA_KVM_MOD_LMETA              (1U << 3)
#define PARA_KVM_MOD_RCTRL              (1U << 4)
#define PARA_KVM_MOD_RSHIFT             (1U << 5)
#define PARA_KVM_MOD_RALT               (1U << 6)
#define PARA_KVM_MOD_RMETA              (1U << 7)

/* 16-byte MCU Leaf & WebSerial command packet */
typedef struct a20_para_kvm_leaf_cmd {
    uint32_t magic;       /* PARA_KVM_LEAF_RPC_MAGIC ("PKV1") */
    uint8_t  opcode;      /* PARA_KVM_OP_* */
    uint8_t  arg8;        /* modifiers / pulse / flags */
    uint16_t crc16;       /* CRC-16-CCITT with crc16 field zeroed */
    union {
        uint32_t arg32[2];
        uint8_t  bytes[8]; /* e.g. [key0..key5, led_mask, rsvd] for BIOS boot kbd */
    } u;
} a20_para_kvm_leaf_cmd_t;

/* 24-byte WebSerial telemetry reply packet ("PKVT") */
typedef struct a20_para_kvm_telem_reply {
    uint32_t magic;           /* PARA_KVM_TELEM_REPLY_MAGIC ("PKVT") */
    uint8_t  opcode_ack;      /* Echoed PARA_KVM_OP_* */
    uint8_t  status;          /* 0 = OK, non-zero = rejected/blocked */
    uint8_t  active_proto;    /* PARA_KVM_PROTO_* */
    uint8_t  state_flags;     /* bit0=S0, bit1=HDMI_LOCK, bit2=RO_AIRGAP, bit3=ISO_MOUNTED */
    uint16_t target_vbus_mv;  /* Isolated 100k/47k VBUS mV */
    uint8_t  kbd_leds;        /* BIOS Num/Caps/Scroll LEDs */
    uint8_t  last_sense_key;  /* Latest SCSI Sense Key (0x07 when write blocked) */
    uint32_t pkv1_frames_ok;
    uint32_t ch9329_frames_ok;
    uint16_t atx_pulses_done;
    uint16_t crc16;           /* CRC-16-CCITT over bytes 0..21 */
} a20_para_kvm_telem_reply_t;

/* Live telemetry snapshot maintained by BOARD=para-kvm & exposed to paraseatd */
typedef struct a20_para_kvm_telemetry {
    uint32_t target_vbus_mv;        /* Isolated 100k/47k ADC sense (0 mV = S5/G3, ~5000 mV = S0) */
    uint8_t  target_power_s0;       /* 1 when target_vbus_mv >= 4100 mV */
    uint8_t  hdmi_signal_locked;    /* 1 when MS2130 HDMI TMDS clock locked */
    uint8_t  ro_airgap_enforced;    /* 1 = hardware read-only CD-ROM airgap active */
    uint8_t  iso_mounted;           /* 1 when virtual ISO total_lbas > 0 */
    uint32_t iso_total_lbas;        /* Total 2048-byte LBAs in mounted rescue/install ISO */
    uint32_t iso_reads_served;      /* Count of READ(10)/READ(12) commands served */
    uint32_t iso_writes_blocked;    /* Count of mutating SCSI CDBs blocked by airgap */
    uint8_t  kbd_modifiers;         /* Active BIOS Boot-Protocol modifier mask */
    uint8_t  kbd_keys[6];           /* Active 6KRO BIOS Boot-Protocol HID keycodes */
    uint8_t  kbd_leds;              /* Target host BIOS/OS NumLock/CapsLock/ScrollLock state */
    uint8_t  atx_active_pulse;      /* Currently active opto pulse (a20_para_kvm_atx_pulse_t) */
    uint16_t atx_remaining_ms;      /* Remaining opto pulse hold duration in ms */
    uint32_t atx_pulses_completed;  /* Completed ATX recovery pulses */
    uint32_t sbu_uart_baud;         /* Target SBU1/SBU2 UART baud (default 115200) */
    uint32_t sbu_uart_rx_bytes;     /* Total panic/console bytes captured from target SBU */
    uint8_t  last_scsi_sense_key;   /* Sense key from latest SCSI CDB evaluation */
    uint16_t last_scsi_asc;         /* Additional Sense Code from latest SCSI evaluation */
    uint8_t  active_wire_proto;     /* PARA_KVM_PROTO_AUTO_SENSE / CLX_SLIP / PKV1_RAW / CH9329 */
    uint32_t pkv1_frames_ok;        /* Validated PKV1 frames executed */
    uint32_t ch9329_frames_ok;      /* Validated CH9329 (0x57 0xAB) frames executed */
    uint32_t proto_crc_errors;      /* Rejected frames due to CRC16 or CH9329 SUM8 mismatch */
} a20_para_kvm_telemetry_t;

/* CLX Virtual ISO Sector Request / Chunk Response between Para Hub KVM & paraseatd */
typedef struct a20_para_kvm_iso_req {
    uint32_t magic;       /* PARA_KVM_WIRE_MAGIC ("PKV1") */
    uint32_t req_seq;
    uint32_t lba_2048;    /* 2048-byte ISO-9660 / UDF logical block address */
    uint16_t byte_offset; /* 0 or 1024 */
    uint16_t byte_count;  /* <= 1024 (fits inside 1472 B CLX UDP MTU) */
} a20_para_kvm_iso_req_t;

typedef struct a20_para_kvm_iso_resp {
    uint32_t magic;       /* PARA_KVM_WIRE_MAGIC ("PKV1") */
    uint32_t req_seq;
    uint32_t lba_2048;
    uint16_t byte_offset;
    uint16_t byte_count;
    uint32_t data_crc32;
    uint8_t  status;      /* 0 = OK, EROFS/EIO on error */
    uint8_t  ro_airgap;   /* Always 1 (read-only optical media) */
    uint16_t reserved;
    uint8_t  data[PARA_KVM_ISO_CHUNK_MAX_BYTES];
} a20_para_kvm_iso_resp_t;

/* Standard WCH CH9329 8-bit cumulative checksum over [0x57, 0xAB, ADDR, CMD, LEN, DATA...] */
static inline uint8_t a20_para_kvm_ch9329_sum(const uint8_t *buf, size_t len)
{
    uint32_t acc = 0U;
    for (size_t i = 0U; i < len; i++)
        acc += (uint32_t)buf[i];
    return (uint8_t)(acc & 0xFFU);
}

/* Returns 1 if SCSI CDB opcode attempts to mutate/format/unmap media, 0 if read-only safe */
static inline int a20_para_kvm_scsi_is_write_op(uint8_t cdb_op)
{
    switch (cdb_op) {
    case 0x04U: /* FORMAT UNIT */
    case 0x0AU: /* WRITE(6) */
    case 0x15U: /* MODE SELECT(6) */
    case 0x2AU: /* WRITE(10) */
    case 0x2EU: /* WRITE AND VERIFY(10) */
    case 0x41U: /* WRITE SAME(10) */
    case 0x42U: /* UNMAP */
    case 0x55U: /* MODE SELECT(10) */
    case 0x8AU: /* WRITE(16) */
    case 0x8EU: /* WRITE AND VERIFY(16) */
    case 0x93U: /* WRITE SAME(16) */
    case 0xAAU: /* WRITE(12) */
    case 0xAEU: /* WRITE AND VERIFY(12) */
        return 1;
    default:
        return 0;
    }
}

/* Converts one MacroSilicon MS2130 packed YUY2 (4:2:2) macropixel [Y0, U, Y1, V]
 * into two BT.709 full-range 0xFFRRGGBB pixels for PST1 RLE444 Mother-Screen streaming. */
static inline void a20_para_kvm_yuy2_pair_to_xrgb(const uint8_t yuyv[4],
                                                  uint32_t *px0,
                                                  uint32_t *px1)
{
    int32_t y0 = (int32_t)yuyv[0];
    int32_t u  = (int32_t)yuyv[1] - 128;
    int32_t y1 = (int32_t)yuyv[2];
    int32_t v  = (int32_t)yuyv[3] - 128;

    int32_t dr = (403 * v) >> 8;               /* 1.5748 * V (BT.709) */
    int32_t dg = -((48 * u + 120 * v) >> 8);   /* -0.1873 * U - 0.4681 * V */
    int32_t db = (475 * u) >> 8;               /* 1.8556 * U */

    int32_t r0 = y0 + dr, g0 = y0 + dg, b0 = y0 + db;
    int32_t r1 = y1 + dr, g1 = y1 + dg, b1 = y1 + db;

    if (r0 < 0) r0 = 0; else if (r0 > 255) r0 = 255;
    if (g0 < 0) g0 = 0; else if (g0 > 255) g0 = 255;
    if (b0 < 0) b0 = 0; else if (b0 > 255) b0 = 255;

    if (r1 < 0) r1 = 0; else if (r1 > 255) r1 = 255;
    if (g1 < 0) g1 = 0; else if (g1 > 255) g1 = 255;
    if (b1 < 0) b1 = 0; else if (b1 > 255) b1 = 255;

    *px0 = 0xFF000000U | ((uint32_t)r0 << 16) | ((uint32_t)g0 << 8) | (uint32_t)b0;
    *px1 = 0xFF000000U | ((uint32_t)r1 << 16) | ((uint32_t)g1 << 8) | (uint32_t)b1;
}

#endif /* _UAPI_A20_PARA_KVM_H */
