/* SPDX-License-Identifier: Apache-2.0
 * Para Pocket (7" 168x106mm RK3576 Handheld Portable Hardware KVM)
 * Co-designed platform & peripheral hardware IDs and UAPI structures:
 *   1. ufshcd         : JEDEC UFSHCI v2.1 128 GB UFS 2.0 (4096-byte native LBA)
 *   2. lt6911uxc-csi  : Lontium LT6911UXC HDMI 1.4b -> 4-Lane MIPI-CSI0 (< 3.8 ms KVM capture)
 *   3. tca8418-keypad : TI TCA8418RTWR I2C (0x34) 8x10 62-key backlit QWERTY thumb keyboard
 *   4. iqs7211e-tp    : Azoteq IQS7211E I2C (0x56) 16x16mm optical/capacitive thumb trackpad
 *   5. lis2dw12-imu   : ST LIS2DW12TR I2C (0x19) 3-axis accelerometer (180-deg rack flip)
 */
#ifndef A20_UAPI_PARA_POCKET_H
#define A20_UAPI_PARA_POCKET_H

typedef __UINT8_TYPE__  a20_pkt_u8;
typedef __UINT16_TYPE__ a20_pkt_u16;
typedef __UINT32_TYPE__ a20_pkt_u32;
typedef __INT16_TYPE__  a20_pkt_s16;

#define PARA_UFSHCD_PLATFORM_VENDOR     0x1D87U
#define PARA_UFSHCD_PLATFORM_DEVICE     0x3576U

#define PARA_LT6911_PLATFORM_VENDOR     0x4C54U /* "LT" */
#define PARA_LT6911_PLATFORM_DEVICE     0x6911U

#define PARA_TCA8418_PLATFORM_VENDOR    0x5449U /* "TI" */
#define PARA_TCA8418_PLATFORM_DEVICE    0x8418U

#define PARA_IQS7211_PLATFORM_VENDOR    0x415AU /* "AZ" */
#define PARA_IQS7211_PLATFORM_DEVICE    0x7211U

#define PARA_LIS2DW12_PLATFORM_VENDOR   0x5354U /* "ST" */
#define PARA_LIS2DW12_PLATFORM_DEVICE   0x2D12U

#define PARA_LT6911_I2C_ADDR            0x2BU
#define PARA_TCA8418_I2C_ADDR           0x34U
#define PARA_IQS7211_I2C_ADDR           0x56U
#define PARA_LIS2DW12_I2C_ADDR          0x19U

#define PARA_KVM_CSI_IOCTL_GET_TIMING   0x504B01UL

typedef struct a20_para_kvm_csi_timing {
    a20_pkt_u16 hactive;
    a20_pkt_u16 vactive;
    a20_pkt_u8  fps;
    a20_pkt_u8  mipi_lanes;
    a20_pkt_u8  hdmi_5v_present;
    a20_pkt_u8  ro_airgap_locked;
    a20_pkt_u32 pipeline_latency_us;
} a20_para_kvm_csi_timing_t;

#endif /* A20_UAPI_PARA_POCKET_H */
