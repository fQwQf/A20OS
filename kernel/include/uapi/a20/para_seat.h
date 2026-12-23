/* SPDX-License-Identifier: Apache-2.0
 *
 * Para x A20OS CLX Single-Cable Mother-Screen, HID Seat & Compute Fusion UAPI ("PST1").
 *
 * Enables zero-BOM-cost (RMB 0.00 hardware delta, preserving 2-layer 4-bay
 * Para_Shared_USBC_Service_2L symmetry) single-cable seat fusion across the
 * 6-host Para Open Hardware Family over usb-cdc-ncm (192.168.7.1 <-> 192.168.7.2),
 * 2.5GbE, or Wi-Fi 6 — including blank-disk rescue boots directly from the
 * onboard 16 MiB QSPI NOR `a20os_parainstaller_fit` partition:
 *
 *   - "para.seat.ctrl"    : CLX CALL/CALL_REPLY viewport, 15W DRP/OTG & 16 KiB clipboard
 *   - "para.seat.display" : CLX ONEWAY lossless RGB 4:4:4 (XRGB8888 RLE444 / Raw) 64x64 dirty tiles
 *   - "para.seat.hid"     : CLX CALL/ONEWAY batched evdev keyboard/pointer/scroll + focus-release
 *   - "para.seat.work"    : CLX WORK (CW/1) compute slice offload (e.g. RK3576 Book Lite -> CD8180 Cube)
 */
#ifndef A20_UAPI_PARA_SEAT_H
#define A20_UAPI_PARA_SEAT_H

typedef __UINT8_TYPE__  a20_seat_u8;
typedef __UINT16_TYPE__ a20_seat_u16;
typedef __UINT32_TYPE__ a20_seat_u32;
typedef __UINT64_TYPE__ a20_seat_u64;
typedef __INT32_TYPE__  a20_seat_s32;

#define PARA_SEAT_WIRE_MAGIC            0x50535431U /* "PST1" little-endian */
#define PARA_SEAT_WIRE_VERSION          1U
#define PARA_SEAT_DEFAULT_PORT          44021U      /* Paired with CLX UDP 44020 */

/* Canonical A20OS CLX exported service names */
#define PARA_SEAT_SVC_CTRL              "para.seat.ctrl"
#define PARA_SEAT_SVC_DISPLAY           "para.seat.display"
#define PARA_SEAT_SVC_HID               "para.seat.hid"
#define PARA_SEAT_SVC_WORK              "para.seat.work"

/* Seat node roles */
#define PARA_SEAT_ROLE_AUTO             0U
#define PARA_SEAT_ROLE_SINK_MOTHERSCR   1U /* Book Lite (13.5" 3:2), Book (15.3"), Pocket (7.0") */
#define PARA_SEAT_ROLE_SOURCE_HOST      2U /* Card, Box, Cube (or headless rescue target) */

/* Wire message opcodes */
#define PARA_SEAT_MSG_HELLO             1U
#define PARA_SEAT_MSG_WELCOME           2U
#define PARA_SEAT_MSG_TILE_CHUNK        3U
#define PARA_SEAT_MSG_FRAME_SYNC        4U
#define PARA_SEAT_MSG_HID_BATCH         5U
#define PARA_SEAT_MSG_CLIPBOARD         6U
#define PARA_SEAT_MSG_POWER_TELEM       7U
#define PARA_SEAT_MSG_WORK_REQ          8U
#define PARA_SEAT_MSG_WORK_RESP         9U

/* Lossless RGB 4:4:4 tile codecs (strictly zero 4:2:0 chroma subsampling blur) */
#define PARA_SEAT_CODEC_RAW_XRGB8888    0U
#define PARA_SEAT_CODEC_RLE444_XRGB     1U

/* Geometry & MTU invariants:
 * 32B wire hdr + 24B chunk hdr + 1360B payload = 1416B <= 1472B CLX UDP wire MTU */
#define PARA_SEAT_TILE_DIM              64U
#define PARA_SEAT_TILE_PIXELS           (PARA_SEAT_TILE_DIM * PARA_SEAT_TILE_DIM)
#define PARA_SEAT_TILE_RAW_BYTES        (PARA_SEAT_TILE_PIXELS * 4U) /* 16,384 B <= 65,590 B CLX_LOGICAL_MTU */
#define PARA_SEAT_CHUNK_PAYLOAD_MAX     1360U
#define PARA_SEAT_MAX_CHUNKS_PER_TILE   13U /* ceil(16384 / 1360) */
#define PARA_SEAT_MAX_WIDTH             2880U /* BOE NE135A1M-NY1 13.5" 3:2 native */
#define PARA_SEAT_MAX_HEIGHT            1920U
#define PARA_SEAT_CLIPBOARD_MAX_BYTES   16384U
#define PARA_SEAT_HID_BATCH_MAX         16U
#define PARA_SEAT_WORK_MAX_PAYLOAD      1024U
#define PARA_SEAT_OTG_MIN_SOC_PCT       15U

/* CW/1-aligned compute slice operator IDs on "para.seat.work" */
#define PARA_SEAT_WORK_OP_CRC32_SLICE   1U
#define PARA_SEAT_WORK_OP_FNV64_DIGEST  2U
#define PARA_SEAT_WORK_OP_RLE444_BENCH  3U

/* 32-byte common PST1 wire frame header */
typedef struct a20_para_seat_hdr {
    a20_seat_u32 magic;        /* PARA_SEAT_WIRE_MAGIC ("PST1") */
    a20_seat_u16 version;      /* PARA_SEAT_WIRE_VERSION (1) */
    a20_seat_u16 msg_type;     /* PARA_SEAT_MSG_* */
    a20_seat_u32 payload_len;  /* Bytes following this 32-byte header */
    a20_seat_u32 seq;          /* Monotonic packet sequence */
    a20_seat_u64 boot_epoch;   /* Sender A20OS CLX monotonic boot epoch */
    a20_seat_u32 node_hash;    /* FNV-1a 32-bit node ID hash (matches a20_node_hash) */
    a20_seat_u32 body_crc32;   /* IEEE 802.3 CRC-32 of payload bytes */
} a20_para_seat_hdr_t;

/* Session & capability handshake (PARA_SEAT_MSG_HELLO / WELCOME, 64 bytes) */
typedef struct a20_para_seat_hello {
    a20_seat_u8  role;              /* PARA_SEAT_ROLE_* */
    a20_seat_u8  variant_id;        /* para_variant_t (1..7) */
    a20_seat_u8  otg_15w_capable;   /* 1 if C1 can source/sink 5V/3A (15W) */
    a20_seat_u8  otg_15w_active;    /* 1 if 5V/3A reverse feed is currently enabled */
    a20_seat_u8  battery_soc_pct;   /* 0..100 (255 = AC-only desktop/card) */
    a20_seat_u8  ac_online;         /* 1 if external USB-PD charger is present */
    a20_seat_u8  cw1_workers;       /* Exported CPU worker threads (e.g. 12 on CD8180 Cube) */
    a20_seat_u8  codecs_mask;       /* Bitmask of PARA_SEAT_CODEC_* */
    a20_seat_u16 panel_width;       /* e.g. 2880 (Book Lite), 2560 (Book), 1920 (Pocket) */
    a20_seat_u16 panel_height;      /* e.g. 1920 (Book Lite), 1600 (Book), 1200 (Pocket) */
    a20_seat_u16 refresh_hz;        /* 60 or 120 */
    a20_seat_u16 tile_dim;          /* 64 */
    a20_seat_u32 pl1_budget_mw;     /* e.g. 12000 (Book Lite RK3576), 78400 (Cube CD8180) */
    a20_seat_u32 battery_wh_mwh;    /* e.g. 72000 (Book Lite), 94000 (Book), 30800 (Pocket) */
    a20_seat_u32 clx_service_mask;  /* Bit0:ctrl, Bit1:display, Bit2:hid, Bit3:work */
    a20_seat_u32 reserved;
    char         board_name[32];    /* Null-terminated e.g. "para-book-lite-rk3576" */
} a20_para_seat_hello_t;

/* 24-byte chunk header preceding <= 1,360 bytes of encoded 64x64 tile payload */
typedef struct a20_para_seat_tile_chunk {
    a20_seat_u32 frame_seq;
    a20_seat_u16 tile_x;            /* Pixel X origin (multiple of 64) */
    a20_seat_u16 tile_y;            /* Pixel Y origin (multiple of 64) */
    a20_seat_u16 tile_w;            /* 1..64 */
    a20_seat_u16 tile_h;            /* 1..64 */
    a20_seat_u8  codec;             /* PARA_SEAT_CODEC_RAW_XRGB8888 or RLE444_XRGB */
    a20_seat_u8  chunk_idx;         /* 0 .. chunk_cnt-1 */
    a20_seat_u8  chunk_cnt;         /* 1 .. 13 */
    a20_seat_u8  flags;             /* Bit0: cursor overlay present */
    a20_seat_u16 total_encoded_len; /* 1 .. 16384 */
    a20_seat_u16 chunk_len;         /* 1 .. 1360 */
    a20_seat_u32 raw_tile_crc32;    /* CRC-32 of uncompressed XRGB8888 pixels (alpha=0xFF) */
} a20_para_seat_tile_chunk_t;

/* End-of-frame commit marker (PARA_SEAT_MSG_FRAME_SYNC, 16 bytes) */
typedef struct a20_para_seat_frame_sync {
    a20_seat_u32 frame_seq;
    a20_seat_u16 source_width;
    a20_seat_u16 source_height;
    a20_seat_u16 dirty_tiles;
    a20_seat_u16 skipped_clean_tiles;
    a20_seat_u32 wire_bytes_sent;
} a20_para_seat_frame_sync_t;

/* Single evdev triple inside a seat HID batch (8 bytes) */
typedef struct a20_para_seat_hid_item {
    a20_seat_u16 type;              /* EV_KEY (0x01) or EV_REL (0x02) */
    a20_seat_u16 code;              /* Linux/A20OS input keycode or REL_X/Y/WHEEL */
    a20_seat_s32 value;             /* 0=up, 1=down, 2=repeat, or signed delta */
} a20_para_seat_hid_item_t;

/* Batched HID packet (PARA_SEAT_MSG_HID_BATCH) */
typedef struct a20_para_seat_hid_wire {
    a20_seat_u8  count;             /* 0 .. PARA_SEAT_HID_BATCH_MAX */
    a20_seat_u8  focus_release;     /* 1 = Mother-Screen switched focus to local; auto-release held keys */
    a20_seat_u16 modifiers_mask;    /* Active modifier state bitmap */
    a20_seat_u32 client_seq;
    a20_para_seat_hid_item_t items[PARA_SEAT_HID_BATCH_MAX];
} a20_para_seat_hid_wire_t;

/* UTF-8 Clipboard synchronization header (PARA_SEAT_MSG_CLIPBOARD, followed by utf8 bytes) */
typedef struct a20_para_seat_clipboard_hdr {
    a20_seat_u32 utf8_len;          /* 0 .. PARA_SEAT_CLIPBOARD_MAX_BYTES */
    a20_seat_u32 utf8_crc32;
    a20_seat_u32 clip_generation;
    a20_seat_u32 reserved;
} a20_para_seat_clipboard_hdr_t;

/* Dynamic C1 15W DRP/OTG power & thermal budget message (PARA_SEAT_MSG_POWER_TELEM) */
typedef struct a20_para_seat_power_telem {
    a20_seat_u8  sink_soc_pct;      /* Mother-screen battery SoC (0..100) */
    a20_seat_u8  sink_ac_online;    /* 1 if C2 65W/100W PD charger plugged into laptop */
    a20_seat_u8  otg_5v_enabled;    /* 1 if sourcing 5V/3A (15W) to attached Para Card */
    a20_seat_u8  low_soc_cutoff;    /* 1 if OTG inhibited due to SoC <= 15% */
    a20_seat_u32 sourced_mw;        /* e.g. 5800 mW peak for Para Card */
    a20_seat_u32 est_runtime_min;   /* Combined remaining runtime in minutes */
} a20_para_seat_power_telem_t;

/* CW/1 compute slice offload request & response ("para.seat.work") */
typedef struct a20_para_seat_work_req {
    a20_seat_u32 job_id;
    a20_seat_u16 slice_idx;
    a20_seat_u16 operator_id;       /* PARA_SEAT_WORK_OP_* */
    a20_seat_u32 data_len;          /* 0 .. PARA_SEAT_WORK_MAX_PAYLOAD */
    a20_seat_u32 seed;
    a20_seat_u8  data[PARA_SEAT_WORK_MAX_PAYLOAD];
} a20_para_seat_work_req_t;

typedef struct a20_para_seat_work_resp {
    a20_seat_u32 job_id;
    a20_seat_u16 slice_idx;
    a20_seat_u16 status;            /* 0 = OK */
    a20_seat_u32 worker_node_hash;
    a20_seat_u32 worker_cores;
    a20_seat_u64 result_u64;
    a20_seat_u32 exec_time_us;
    a20_seat_u32 out_len;
} a20_para_seat_work_resp_t;

#endif /* A20_UAPI_PARA_SEAT_H */
