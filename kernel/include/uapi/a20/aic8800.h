/* SPDX-License-Identifier: Apache-2.0
 * Userspace SDIO transport & Ethernet frame broker contract for AIC8800D80
 * (Para Card 6.80mm micro-slot SDIO1 @ 0xfe2d0000, VID:PID 0xc8a1:0x0082).
 */
#ifndef A20_UAPI_AIC8800_H
#define A20_UAPI_AIC8800_H

typedef __UINT8_TYPE__  a20_aic_u8;
typedef __UINT16_TYPE__ a20_aic_u16;
typedef __UINT32_TYPE__ a20_aic_u32;
typedef __UINT64_TYPE__ a20_aic_u64;

#define A20_AIC8800_ABI             1U
#define A20_AIC8800_VENDOR_ID       0xC8A1U
#define A20_AIC8800_PRODUCT_D80     0x0082U
#define A20_AIC8800_PRODUCT_BOOTROM 0xC080U

#define A20_AIC8800_MODE_OFF        0U
#define A20_AIC8800_MODE_STA        1U
#define A20_AIC8800_MODE_AP_SETUP   2U

#define A20_AIC8800_IOCTL_INFO      0x418801UL
#define A20_AIC8800_IOCTL_CMD52     0x418802UL
#define A20_AIC8800_IOCTL_LINK      0x418803UL
#define A20_AIC8800_IOCTL_HWADDR    0x418804UL
#define A20_AIC8800_IOCTL_TX_POP    0x418805UL
#define A20_AIC8800_IOCTL_RX_PUSH   0x418806UL

typedef struct a20_aic8800_info {
    a20_aic_u32 abi_version;
    a20_aic_u16 sdio_vendor;
    a20_aic_u16 sdio_device;
    a20_aic_u32 mmio_base_lo;
    a20_aic_u32 mode;
    a20_aic_u8  mac[6];
    a20_aic_u8  carrier;
    a20_aic_u8  fw_loaded;
} a20_aic8800_info_t;

typedef struct a20_aic8800_cmd52 {
    a20_aic_u8  func;
    a20_aic_u8  write;
    a20_aic_u8  data;
    a20_aic_u8  status;
    a20_aic_u32 reg_addr;
} a20_aic8800_cmd52_t;

typedef struct a20_aic8800_link {
    a20_aic_u32 mode;
    a20_aic_u32 carrier;
    char        ssid[33];
    a20_aic_u8  reserved[3];
} a20_aic8800_link_t;

typedef struct a20_aic8800_frame {
    a20_aic_u16 len;
    a20_aic_u16 flags;
    a20_aic_u8  data[1536];
} a20_aic8800_frame_t;

#endif
