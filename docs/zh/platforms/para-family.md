# Para 开源模块化硬件家族协同设计规范 (`A20OS × Para`)

本文档记录 `A20OS` (`fQwQf/A20OS`) 与 `Para` 模块化计算家族 (`fQwQf/DATUM`) 的软硬件一体协同开发架构。全系 **6 款计算主机（全部 10 份设备树精确识别 + x86_64 `ACPI PARA0001` 跨架构核心卡）+ 3 款无螺钉拓展坞 + 6 款模块化互连件** 均获得 `A20OS` 原生驱动、用户态无线代理、带 64-bit ECC 掉电状态 NVRAM（`0x0801E000`）与 `PL1` 斜率滤波的异构集群 `STM32G431GBU6` EC、`16 MiB` QSPI NOR 独立救急系统（含 `512 B` eMMC/NVMe/SATA、`4096 B` `UFS 2.0`、`512 B → 4096 B` 跨扇区无损 GPT 转换及尾扇区备份表重定位原子刷机），以及零硬件 BOM 增量的 **`para.seat.*` (`"PST1"`) 单线无损 `RGB 4:4:4` 母屏、键鼠座席与 `CW/1` 算力融合架构**完整支持。

## 1. 全系硬件拓扑与 A20OS 实例映射（10 份 DTB + x86_64 `PARA-COM Gen2` 1:1 精确枚举）

| 产品型号 | 主控 / 协同芯片 | A20OS 实例 (`instances/*.toml`) | 引导路径 | 关键原生驱动与服务 |
| :--- | :--- | :--- | :--- | :--- |
| `Para Card` (`6.80 mm` 四口全 C 计算卡) | `RK3572` (8 核) + `HD3SS460/VL171` (`C3` DP Alt-Mode) + `AIC8800D80` SDIO | `para-card-rescue` | `ParaBoot` Direct-FIT → `BOARD=para-rk` | `aic8800-sdio` + `/bin/aic8800d`、`usb-cdc-ncm` (`192.168.7.1`)、`/bin/paraseatd` (`SOURCE_HOST`)、`sdhci`、`para-pmu-ec` (`SVID 0xFF01` `C3` `4K60` DP Alt-Mode) |
| `Para Box` (双网口迷你主机/软路由，`para,box-rk3572` & `para,box-r3572a`) | `RK3572` + 双千兆/2.5GbE + `BQ25798` `0ms` UPS (`U_DPMUX/U_U3MUX` `DNP` 共板) | `para-box-gateway` | `ParaBoot` Direct-FIT → `BOARD=para-rk` | `dwmac-rk` (双 GMAC) / `r8169`、`nvme`、`es8388-codec`、`para-pmu-ec` (`0ms` UPS)、`/bin/paraseatd` (`SOURCE_HOST`) |
| `Para Pocket` (`168×106 mm` 零摄零麦 `7.0"` 运维掌上终端) | `RK3576` (8 核) + `128GB UFS 2.0` (`4 KiB` LBA) + `LT6911UXC` (`HDMI→MIPI-CSI0`) + `STM32G431GBU6` EC | `para-pocket-kvm` + `para-ec` | `ParaBoot` Direct-FIT → `BOARD=para-rk` + `BOARD=para-ec` | `ufshcd` (`4 KiB` UFS 2.0)、`lt6911uxc-csi` (小于 `3.8 ms` 硬件 KVM)、`tca8418-keypad` (`64` 键拇指盘)、`iqs7211e-tp` (`14×14 mm` 触控板)、`lis2dw12-imu` (机柜磁吸 `180°` 自动翻转)、`/bin/paraseatd` (`SINK_MOTHERSCR` `1920×1200`)、`41.5 °C` 握持壳温闭环 + `Fn+Space/L/K` |
| `Para Cube` (桌面混闪 NAS/微型工作站) | `CIX P1 CD8180` (12 核 ARMv9) + `ASM1166` + `RTL8125BG` | `para-cube-nas` | `ParaBoot` UEFI/GOP → `BOARD=aarch64-efi MACHINE_PROFILE=para` | `ahci` (双 SATA `1.4s` 错峰)、`nvme`、`r8169` (2.5GbE)、`para-pmu-ec`、`/bin/paraseatd` (`SOURCE_HOST` + `12` 核 `CW/1` `para.seat.work`) |
| `Para Book Lite` (`13.5"` 无风扇均热板开发本，`para,book-lite-rk3668` 首发主力 & `rk3588/rk3576` 兼容 + `Para-Core-U18A` x86 选配) | `RK3668` (`32G/64G LPDDR5X`, `0xA142` `6–12W + 25W/2.5s` 脉冲) / `Intel 18A` (`coreboot`) + `STM32G431GBU6` EC | `para-book-lite-rk3668` / `para-book-x86-a20boot` + `para-ec` | `A20Boot` (`BOOTAA64.EFI` `16MiB` / `BOOTX64.EFI` `32MiB +0x1000000`) + `kexec` | `i2c-designware`、`i2c-hid`、`rtw89-pci`、`es8388-codec`、`aarch64+x86_64` `/bin/paraseatd` (`2880×1920` 单线无损母屏 + `72 Wh` `15W` OTG) & `LABEL=PARA_BASE` 只读套件 |
| `Para Book` (`15.3"` `120Hz` 工作站本，`PARA-COM Gen2` `Zen 6 Medusa / RK3688 / CD8180`) | `AMD Zen 6 Medusa` (深圳 IDH 卡) / `RK3688` (`para,book-rk3688`) / `CD8180` + `STM32G431GBU6` EC | `para-book-x86-a20boot` / `para-book-pro` + `para-ec` | `A20Boot` (`BOOTX64.EFI` `32MiB` / `BOOTAA64.EFI` `16MiB`) + `BOARD=para-ec` | `i2c-hid`、`nvme`、`es8388-codec`、`/bin/paraseatd` (`15.3"` `2560×1600@120Hz` 母屏 + `94 Wh` `15W` OTG)、`25 kHz` 双风扇 PWM (`48°C ON / 44°C OFF` `4°C` 迟滞，`35W` PL1) 与 `USART2 SLIP` EC Leaf |
| `Para Hub / Hub Iso / Hub KVM` & `Para Link` 六件套 | `VL822-Q7` (`10G`) + `RTL8156BG` (`2.5GbE`) + `TCAN1044V` (`2.5 kV` CAN-FD) + **`MS2130` (`5Gbps YUY2`) + `AT32F405KCU7-4` (`216MHz` 双 USB PHY)** | `para-kvm` (`BOARD=para-kvm`) + 全系即插即用 | `OTGHS 480Mbps` CLX Leaf + `USB3 UVC` | `para.kvm.{ctrl,hid,media,uart}` (`"PKV1"` BIOS 键鼠 + `480Mbps` 只读虚拟光驱 + `SBU` 光耦 ATX/串口抓包)、`para-pmu-ec`、`xhci`、`usb-cdc-ncm` |

## 2. 16 MiB QSPI NOR Flash 分区与 26 模块 Early DriverStore

每台 `Para` 计算主机板载一颗 `16 MiB` QSPI NOR Flash (`W25Q128JVSIQ` `C97521` / `GD25Q128ESIGR`)，即使目标 eMMC / UFS 2.0 / NVMe / SATA 存储完全空白或分区损坏，也能在 `2.5 秒` 内冷启动进入 `A20OS` 原生 `ParaInstaller` 与 `paraseatd` 单线母屏座席：

- `0x000000 - 0x03FFFF` (`256 KiB`, `WP#` 硬件写保护): `idblock_spl` (SoC BootROM TPL/SPL 与 LPDDR4X/5 训练参数)
- `0x040000 - 0x0BFFFF` (`512 KiB`, `WP#` 硬件写保护): `tfa_optee` (`ARM Trusted Firmware BL31` PSCI SMP 电源管理)
- `0x0C0000 - 0x27FFFF` (`1,792 KiB`, `WP#` 硬件写保护): `paraboot_uefi_uboot` (`ParaBoot U-Boot v2025.10`，含 `Retained-Handoff` 时钟/PHY 保持初始化、`0x0C0000` `"PRBT"` 板型元数据头、`0x0C0200` 嵌入式主线 DTB 与 `Fn+U` `Tow-Boot` USB 大容量存储直通模式)
- `0x280000 - 0xF7FFFF` (`13.00 MiB`): `a20os_parainstaller_fit` (`xz -9` 压缩后的 `A20OS` 内核 + **26 个内置 `.a20drv` Early DriverStore 驱动包** + `/bin/parainstaller` `152,656 B` + `/bin/paraseatd` `149,560 B` + `/bin/aic8800d` `77,544 B`，`para-rk` 实测 **`2,598,368 B`**、`aarch64-efi` 实测 **`2,603,688 B`**，分区内富余 **`10.51 MiB` (`80.8%`)**)
- `0xF80000 - 0xFFFFFF` (`512 KiB`): `nvram_ab_state` (双冗余 CRC32 `A/B` 引导状态槽与物理按键在场授权凭证)

## 3. 异构集群全系 EC：`STM32G431GBU6` (`BOARD=para-ec`)、64-Bit ECC 状态 NVRAM 与 `"PEC1"` SLIP 协议

`Para Pocket`、`Para Book Lite` 与 `Para Book` 共享 `170 MHz` `ARMv7E-M` Cortex-M4F **`STM32G431GBU6`** (`UFQFPN-28 4×4 mm`, `128 KiB` ECC Flash / `32 KiB` SRAM, 立创 `C529463`)：

1. **同一操作系统代码库与双 4 KiB ECC Flash 账本**：EC 直接运行 `A20OS PROFILE=mcu` (`ARCH=armv7m BOARD=para-ec`，实测 `68,204 B`，支持 `"PEC1"` v1.1 `0x0A BOOT_HELLO / 0x0B KEXEC_PREPARE / 0x0C OS_COMMIT_OK` 与 3 振超时自救看门狗)，在 `Pages 60..61` (`0x0801E000..0x0801EFFF`) 实现 `256` 槽 `"NVP1"` 64-bit 双字 ECC 磨损均衡掉电状态 NVRAM（持久化稳态检修灯亮度、`Fn+L` 合盖抓包、`Fn+K` 只读锁与冷启锁存），与 `Pages 62..63` (`0x0801F000..0x0801FFFF`) 集群纪元账本 (`cluster_identity.c`) 正交共存。
2. **线级兼容 `"PEC1"` 12 字节 `RFC 1055 SLIP + CRC-16-CCITT` 协议与 `PL1` 防抖斜率滤波**：通过 `USART2` (`115200 8N1`) 与主控交换 `12 B` 二进制帧（`magic=0x50454331`，支持 `0x08=SAVE_NVRAM`），配合 `100 mW` 噪声死区与 `-1.5 W / +0.5 W` 非对称斜率滤波（`75°C / 98°C` 紧急过温瞬时直降 `2.5 W`）统一管控 4 类板型：`0x0702`、`0xA140`、`0xA141` 与 `0xF150`。

## 4. `ParaInstaller` 双几何 (`512 B` + `4096 B` UFS 2.0) 与跨扇区无损转换契约

- **自动识别逻辑块几何与 `512 B → 4096 B` 无损转换**：通过块设备 `BLKSSZGET`（或 `--target-sector-size 4096`）自动适配 `512 B` (`eMMC / NVMe / SATA`) 与 **`4096 B`** (`Para Pocket` `128GB UFS 2.0`)；当刷入标准 `512 B` 发行版镜像至 `4096 B` UFS 时，自动校验全部分区 `4 KiB` 对齐并无损重算 `4 KiB` LBA 主备 GPT 头与分区数组（`24 KiB` 之后分区载荷 1:1 零改动落盘）。
- **盘尾备份 GPT 自动重定位与最后一步原子提交**：先失效目标盘头 `LBA 0..1`，待系统分区流式落盘校验并在目标盘物理末端 `target_total_lbas - 1` 重建备份 GPT 后，最后一步原子写入主 `LBA 1` (`"EFI PART"`) 与 `LBA 0`，支持 `--preserve-data` 无损保留 `PARA_DATA`。

## 5. `A20OS CLX` 单线母屏、键鼠座席与 `CW/1` 算力融合 (`para.seat.*` / `"PST1"`)

在不增加独立 SKU、保持 `¥0.00` 硬件 BOM 增量且 100% 维持 `Para Book Lite` / `Para Book` 左右 4 仓 `Para_Shared_USBC_Service_2L` 双层对称快拆板通用性的前提下，`A20OS` 原生实现了基于 `CLX` 集群通道与 `usb-cdc-ncm` (`192.168.7.1 ↔ 192.168.7.2`) / `2.5GbE` / `Wi-Fi 6` 的单线融合协议 `"PST1"` (`uapi/a20/para_seat.h` + `user/liba20rt/a20_para_seat.h` + `/bin/paraseatd` `149,416 B`)：

1. **像素级无损 `RGB 4:4:4` 脏块母屏显示 (`"para.seat.display"`, `A20_CLUSTER_EXPORT_ONEWAY`)**：拒绝 `4:2:0` 色度抽样造成的终端字体彩边发虚；将帧缓冲划分为 `64×64` 瓦片并以 `64-bit FNV-1a` 过滤静止区域（静止块 `0 B/s`），活动块采用剥离冗余 `X` 字节的无损 `RLE444` 编码（`64×64` 纯色块仅 `128 B`、高密度双笔画终端文字块 `2,648 B` `6.19×` 无损压缩、白噪声上界 `12,320 B` 严格小于原始 `16,384 B`），按 `32 B` `PST1` 头 + `24 B` 分片头 + 不超过 `1,360 B` 载荷（单包不超过 `1,416 B`，严格小于 `1,472 B` `CLX` UDP Wire MTU）零 IP 分片直投 `Para Book Lite` (`2880×1920` `3:2`)、`Para Book` (`2560×1600@120Hz`) 或 `Para Pocket` (`1920×1200`)。
2. **内核级 `evdev` 键鼠座席注入与防卡键焦点切换 (`"para.seat.hid"` + `PARA_PMU_IOCTL_INJECT_SEAT_HID`)**：在既有 `para-pmu-ec` 驱动内部注册 `input_mux` 远端座席输入源（维持 `26` 个 Early DriverStore 模块总数不变），支持 `16` 事件微批注入与 `RightCtrl + RightShift` 本机/母屏瞬时切屏；切回本机焦点时置位 `focus_release=1`，内核自动遍历 `held_keys[16]` 合成抬键事件杜绝修饰键卡死。
3. **`C1` `15W` (`5V/3A`) 反向供电与 `15%` 电量红线保护 (`PARA_PMU_IOCTL_SET_SEAT_OTG`)**：二期 `RK3576` `Para Book Lite` 凭借 `72 Wh` 电池通过单根 USB-C 线直接点亮无电池 `Para Card` (`2.6 W` 典型负载联合续航 `481 分钟` / `5.8 W` 满载 `330 分钟`)，并在电量低于或等于 `15%`（且无 `C2` `65W` 外接 PD 供电）时在 `para_pmu_work()` `25 ms` 周期任务中硬切断对外 `5V` OTG。
4. **剪贴板同步 (`"para.seat.ctrl"`) 与 `CW/1` 算力卸载 (`"para.seat.work"`, `A20_CLUSTER_EXPORT_WORK`)**：内置 `16 KiB` IEEE CRC-32 校验 UTF-8 双向剪贴板同步，并支持移动母屏将计算切片卸载至桌面 `12` 核 `CIX P1 CD8180` `Para Cube`。

## 6. `Para Hub KVM` 异构集群带外智能边缘 KVM (`BOARD=para-kvm` / `"PKV1"`)

在精简退役低频专用的 `Para Line KVM-Y` 2-to-2 合束线（`Para Link` 收敛为纯粹六件套，用户直接使用任意市售标准 `HDMI` 线 + `USB-C` 线）后，`Para Hub KVM`（`32.00 × 46.00 × 10.50 mm`，共用 `32.0 × 10.5 mm` 铝挤压模并将尾端双口中心距拉宽至 `16.40 mm` 消除独立双线插头干涉）全面升级为 4 层沉金受控阻抗板与 `A20OS` 原生异构集群边缘节点 (`uapi/a20/para_kvm.h` + `ARCH=armv7m BOARD=para-kvm`)：

1. **双总线物理分流（彻底移除 USB Hub 芯片并修复 `CH9329` 接口失配）**：前端 `24P` `J_CONSOLE` 的 `5 Gbps` SuperSpeed 通道直连 **`MacroSilicon MS2130`**（无压缩 `1080p60 YUY2 4:2:2`，采集延迟小于 `8 ms`），独立的 `480 Mbps` `USB 2.0 D+/D-` 直连片内自带高速 `OTGHS PHY` + 全速 `OTGFS1 PHY` 的 **`Artery AT32F405KCU7-4`**（`216 MHz` Cortex-M4F，`256 KiB` Flash / `96 KiB` SRAM，实测固件 **`66,324 B`**，内置 `CLX SLIP 0xC0 / PKV1 / CH9329 0x57AB` 首包自动兼容），视频流与 BIOS 键鼠/虚拟光驱流物理隔离零争用。
2. **`"PKV1"` 四大集群服务与零本地闪存只读虚拟光驱 (`para.kvm.{ctrl,hid,media,uart}`)**：`AT32F405` 通过 `OTGFS1` 向被控服务器同时枚举 **BIOS Boot-Protocol 6KRO 键盘 + 绝对/相对双模鼠标 + 硬件只读虚拟 CD-ROM 光驱**；`2048 B` ISO 扇区经 `OTGHS 480 Mbps` 由 `Para Book Lite`、`Para Pocket` 或 `Para Cube` NAS 实时流式按需拉取（片内 `32 KiB` SRAM 扇区缓存，直接引导 `8 GB+` 装机镜像），并在硬件层无条件拦截 `SCSI WRITE/FORMAT/UNMAP`（返回 `SENSE_DATA_PROTECT 0x07 / ASC 0x2700`）。
3. **`TGT_VBUS` 零倒灌隔离采样、`SBU1/SBU2` 串口抓包与 `3.75 kV` 光耦 ATX 硬重启**：尾端 `TGT_VBUS` 与控制端供电完全物理断开，仅经 `100 kΩ / 47 kΩ` 高阻分压接入 `PA0 (ADC1_IN0)` 感知被控服务器 `S0/S5` 电源态；`J_HID_OUT` 的 `SBU1/SBU2` 集成 `USART2` 崩溃日志环存抓包与 `EL357N-G` 光耦开集 ATX 开关/硬重启脉冲。配合 `Para Bit` 刚性直插 `Para Card` 与 `/bin/paraseatd` (`MS2130 YUY2 → PST1 RLE444`)，即刻化身为无摄像头涉密级全铝带外 IP-KVM。

## 7. `A20Boot`（Stage-2.5 UEFI / `kexec`）与 `para-base` 跨架构同构套件

- **同构 `16 MiB`（ARM64 `base = 0x0`）与 `32 MiB`（x86_64 `PARA-COM Gen2` `base = +0x1000000`）8 分区 SPI NOR**：低 24 位偏移 100% 对齐（`+0x000000 idblock_spl`、`+0x040000 tfa_optee`、`+0x0C0000 silicon_efi_trampoline` 含 `+0x0C0040 "PRET"` 与 `+0x0C0200 .dtb / PARA0001.aml`、`+0x280000 a20boot_stage25_a` `4.0 MiB`、`+0x680000 a20boot_stage25_b` `4.0 MiB`、`+0xA80000 para_base_ro` `4.0 MiB`、`+0xE80000 para_diag_pstore` `1.0 MiB`、`+0xF80000 nvram_ab_state` `512 KiB`）。
- **单文件 PE32+ Stage-2.5 镜像（`LLVM_SUFFIX=-19 build-uefi-llvm.py`）**：`BOOTAA64.EFI`（`Machine=0xAA64`，`9,594,368 B` / `xz -9e` `2,606,024 B`）与 `BOOTX64.EFI`（`Machine=0x8664`，`10,040,832 B` / `xz -9e` `3,013,888 B`），同时支持 `Pre-EBS` 原生 UEFI `StartImage` 链式引导与 `Post-EBS` 内嵌 `A20OS` `ParaInstaller` + 四架构 `kexec` 零黑屏热切。
- **`"PEC1"` v1.1 引导闭环握手与 `LABEL=PARA_BASE` 只读套件**：`STM32G431GBU6` EC 新增 `0x0A BOOT_HELLO`（一次性热键锁存与 45s 移交看门狗）、`0x0B KEXEC_PREPARE`（锁定 `PA8` 背光不断电并钳位安全 `PL1`）、`0x0C OS_COMMIT_OK`（零日常 NVRAM 磨损清零 `boot_strikes`，连续 3 次超时自动拉起 `ParaInstaller`，无守护进程第三方系统温和降级至安全巡航档）；`para_base_ro.erofs`（`1,871,872 B`，`0xE0F5E1E2`）内置 `aarch64 + x86_64` 静态 `para-board-daemon`、`paractl`、`paraseatd`、`parainstaller` 与一键激活脚本 `activate-linux.sh`。
