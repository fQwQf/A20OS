# Para 开源模块化硬件家族协同设计规范 (`A20OS × Para`)

本文档记录 `A20OS` (`fQwQf/A20OS`) 与 `Para` 模块化计算家族 (`fQwQf/DATUM`) 的软硬件一体协同开发架构。所有板载芯片与物理形态（包含 `Para Card` `6.80 mm` 四口零缺口全 `USB-C` 计算卡 `C3` `HD3SS460/VL171` `eDP 1.3 → DP Alt-Mode 4K60` 与 `-Z 0.50 mm` 微槽 `AIC8800D80`、`Para Line HDMI` 同色阳极铝壳 `4K60` 转接尾线、`Para Hub` `RTL8156BG` 2.5GbE、`Para Box` 双网口与 `0ms` UPS、`Para Cube` `ASM1166` 错峰双 SATA 及两款笔记本五板互联架构）均获得 `A20OS` 原生驱动、用户态无线代理、异构集群 MCU EC 与 `16 MiB` QSPI NOR 独立救急系统的完整支持。

## 1. 全系硬件拓扑与 A20OS 实例映射

| 产品型号 | 主控 / 协同芯片 | A20OS 实例 (`instances/*.toml`) | 引导路径 | 关键新增驱动与服务 |
| :--- | :--- | :--- | :--- | :--- |
| `Para Card` (`6.80 mm` 四口全 C 计算卡) | `RK3572` (8 核) + `HD3SS460/VL171` (`C3` DP Alt-Mode) + `AIC8800D80` SDIO | `para-card-rescue` | `ParaBoot` Direct-FIT → `BOARD=para-rk` | `aic8800-sdio` + `/bin/aic8800d`、`usb-cdc-ncm` (`192.168.7.1`)、`sdhci`、`para-pmu-ec` (`SVID 0xFF01` `C3` `4K60` DP Alt-Mode) |
| `Para Box` (双网口迷你主机/软路由) | `RK3572` + 双网口 + `BQ25798` `0ms` UPS (`U_DPMUX/U_U3MUX` `DNP` 共板) | `para-box-gateway` | `ParaBoot` Direct-FIT → `BOARD=para-rk` | `dwmac-rk` / `r8169`、`nvme`、`es8388-codec`、`para-pmu-ec` (`0ms` UPS) |
| `Para Cube` (桌面混闪 NAS/微型工作站) | `CIX P1 CD8180` (12 核 ARMv9) + `ASM1166` + `RTL8125BG` | `para-cube-nas` | `ParaBoot` UEFI/GOP → `BOARD=aarch64-efi MACHINE_PROFILE=para` | `ahci` (双 SATA `1.4s` 错峰)、`nvme`、`r8169` (2.5GbE)、`para-pmu-ec` |
| `Para Book Lite` (`A14` 无风扇均热板轻薄本) | `RK3588` (8 核) + `RTL8852BE` + `STM32G431GBU6` EC | `para-book-lite` + `para-ec` | `ParaBoot` UEFI/GOP + `BOARD=para-ec` | `i2c-designware`、`i2c-hid`、`rtw89-pci`、`es8388-codec`、`43.0°C` 壳温 PL1 闭环 (`para.ec.ctrl`) |
| `Para Book` (`P15` `15.3"` `120Hz` 主力本) | `CIX P1 CD8180` (12 核) + `WCN7850/RTL8852BE` + `STM32G431GBU6` EC | `para-book-pro` + `para-ec` | `ParaBoot` UEFI/GOP + `BOARD=para-ec` | `i2c-hid`、`nvme`、`es8388-codec`、`25 kHz` 双风扇 PWM 与 `USART2 SLIP` EC Leaf |
| `Para Hub` (`68×42×13 mm` 纯轴向对称坞) & `Para Line HDMI` | `VL822-Q7` (`10G`) + `RTL8156BG` (`2.5GbE`) + `VL103R` / `CS5265AN` (`GSV2201D`) `DP→HDMI 2.0b` | 全系即插即用 | USB-C Alt-Mode / Host 枚举 | `para-pmu-ec` (`Pin C` 4-Lane `4K60` / `Pin D` `2L DP + 5G USB3`)、`xhci`、`usb-cdc-ncm` |

## 2. 16 MiB QSPI NOR Flash 分区与自包含 Early DriverStore

每台 `Para` 计算主机板载一颗 `16 MiB` QSPI NOR Flash (`W25Q128JVSIQ` `C97521` / `GD25Q128ESIGR`)，即使目标 eMMC / NVMe / SATA 固态硬盘完全空白或分区损坏，也能在 `2.5 秒` 内冷启动进入 `A20OS` 原生 `ParaInstaller`：

- `0x000000 - 0x03FFFF` (`256 KiB`, `WP#` 硬件写保护): `idblock_spl` (SoC BootROM TPL/SPL 与 LPDDR4X/5 训练参数)
- `0x040000 - 0x0BFFFF` (`512 KiB`, `WP#` 硬件写保护): `tfa_optee` (`ARM Trusted Firmware BL31` PSCI SMP 电源管理)
- `0x0C0000 - 0x27FFFF` (`1,792 KiB`, `WP#` 硬件写保护): `paraboot_uefi_uboot` (`ParaBoot U-Boot v2025.10`，含 `Retained-Handoff` 时钟/PHY 保持初始化、`EFI_DTB_FIXUP` 与 `Fn+U` / 长按 `Tow-Boot` USB 大容量存储直通模式)
- `0x280000 - 0xF7FFFF` (`13.00 MiB`): `a20os_parainstaller_fit` (`xz -9` 压缩后的 `A20OS` 内核 + 21 个内置 `.a20drv` Early DriverStore 驱动包 + `/bin/parainstaller` + `/bin/aic8800d`，总占用 `3.96 MiB`，富余 `9.04 MiB` A/B 热更新余量)
- `0xF80000 - 0xFFFFFF` (`512 KiB`): `nvram_ab_state` (双冗余 CRC32 `A/B` 引导状态槽与物理按键在场授权凭证)

## 3. 零改板同封装升级：`STM32G431GBU6` 异构集群笔记本 EC (`BOARD=para-ec`)

在不改变 `Para_A14_Perimeter_Host_4L` 与 `Para_P15_Perimeter_Host_6L` 任何一根 PCB 走线与封装焊盘 (`UFQFPN-28 4×4 mm`, `Para_Lib:QFN28_4x4mm_P0p4_EP`)、且单价保持 `~¥5.80`（千片约 `¥5.50`，立创 `C529463`）零成本变化的前提下，两款笔记本的 `U_EC` 由 `STM32G071GBU6N` 原位升级为 `170 MHz` `ARMv7E-M` Cortex-M4F **`STM32G431GBU6`** (`128 KiB` ECC Flash / `32 KiB` SRAM)：

1. **同一操作系统代码库**：笔记本 EC 直接运行 `A20OS PROFILE=mcu` (`ARCH=armv7m BOARD=para-ec`)，复用 `A20OS` Rust EEVDF 调度器、定时堆与双页 `2 × 2 KiB` 64-bit ECC Flash 纪元账本 (`cluster_identity.c`)。
2. **原生 `UART SLIP` 集群节点**：通过 `USART2` (`115200 8N1`) 与主控 `RK3588` / `CIX P1` 建立带帧校验与纪元防重放的 `A20OS` 集群连接，暴露静态服务槽 `"para.ec.ctrl"`，统一管理 S5→S0 上电时序、`A14` (`Para Book Lite`) `43.0°C` 均热板壳温 `8–18W` PL1 动态限幅、`P15` (`Para Book`) `25 kHz` 双涡轮风扇曲线 (`35W` PL1)、`Fn+R` / `Fn+U` 救急热键锁存以及 `SW_PWRON` 30 秒在场物理确认，以及两款笔记本零凹槽直边前缘 `AH1806` + `100 nF` RC 硬件滤波霍尔合盖睡眠/唤醒事件上报。

## 4. `ParaInstaller` 刷机安全契约

- **零内存爆炸流式解压**：自动识别 `raw`、`gzip` (`1F 8B`)、`xz` (`FD 37 7A 58 5A 00`) 与 `zstd` (`28 B5 2F FD`) 魔数头，以 `256 KiB` 块流式写入 NVMe / SATA / eMMC。
- **Last-LBA1 原子 GPT 提交**：刷机开始前先抹除目标盘 `LBA 1` 主 GPT 签名并将新镜像的 `LBA 0..33` 暂存于内存；待全部系统分区块写完、`fsync()` 落盘并完成回读 `CRC32` 校验后，最后一步原子写入 `LBA 1` (`"EFI PART"`) 与 `LBA 0`。任何中途断电均不会产生“半截可引导坏盘”。
- **保留数据重装 (`--preserve-data`)**：自动解析现有 GPT 分区表并跳过 `PARA_DATA` / `userdata` 分区 LBA 区间，实现重装系统不丢个人数据。
