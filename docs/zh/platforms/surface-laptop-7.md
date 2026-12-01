# Microsoft Surface Laptop 7（13.8 英寸）

本页适用于 13.8 英寸 Snapdragon X Plus 机型（SMBIOS SKU：`Surface_Laptop_7th_Edition_2036`，设备树标识：`microsoft,romulus13` / `qcom,x1e80100`）。真机已实现从 USB-C 启动 XFCE Wayland 桌面，并通过内置 WCN7850 扫描、关联开放热点、取得 DHCP 租约及联网。

## 架构与源码定位

四个 Surface 实例均使用通用 `board = "aarch64-efi"`、`[machine] platform = "surface-laptop-7"`，并通过各实例 `[rootfs]` 的 `early_drivers`/`drivers` 显式声明早期与运行时 `.a20drv` 模块（实例名与 `build/surface-laptop-7/` 输出路径沿用既有命名）。Early DriverStore 与 `x86_64` 一致，由 `kernel/arch/aarch64/platform/early_drivers.c` 消费构建生成的 `early-list.h`，不再通过 `SURFACE_GUI`/`SURFACE_DRIVERS`/`SURFACE_TOUCHPAD` 等机型衍生开关或 `#ifdef` 选择模块与测试前端（测试前端改用通用的 `ramfs_gui_test` / `ramfs_driver_test`）。`machine_profile` 注入 X1E80100 的内存布局、CPU 拓扑与 ACPI-only 机器的 board fallback；GCC、TLMM、GENI I2C、Apps SMMU 与合盖节点先按 mainline DTB compatible（`qcom,x1e80100-gcc`、`qcom,x1e80100-tlmm`、`qcom,geni-i2c`、`qcom,x1e80100-smmu-500`、`gpio-keys`）匹配 firmware 设备，缺失时才发布静态资源。Apps SMMUv2 通用硬件逻辑已抽离至 `kernel/drivers/iommu/arm_smmu_v2.c`（`kernel/include/drivers/iommu/arm_smmu_v2.h`），`surface_smmu.c` 只保留 EL2 访问器与平台绑定。通用 `MACHINE_PROFILE=generic` 构建不链接本目录任何源文件；早期 PCIe/SMMU/GPIO/时钟常量只属于这一显式单机型 profile，这是明确的设计边界：

| 位置（相对仓库根目录） | 职责 |
| --- | --- |
| `kernel/arch/aarch64/boards/aarch64-efi/` | 通用 UEFI 板级入口；按 `MACHINE_PROFILE` 选择 Surface 启动布局，GICv3/ACPI/PSCI 与机器 profile 钩子 |
| `kernel/drivers/platform/surface-laptop-7/machine.c` | 运行时 `machine_profile`：平台设备、资源表、SMP 拓扑与设备枚举 |
| `kernel/drivers/platform/surface-laptop-7/` | Romulus13 静态资源表、共享时钟（`surface-clocks`）、Apps/PCIe SMMU 接管，以及 USB、键盘、触控板、触摸屏、合盖与 WCN7850 的平台绑定；含 PCIe QMP PHY 表（打包为 `wcn7850-phy.bin`） |
| `kernel/drivers/net/wireless/wcn7850/` | WCN7850 芯片驱动：BAR 软件复位、BHI/BHIE、MHI、QRTR/QMI、板数据选择、CE/HTC/WMI/HTT 与 REO/DP 收发队列；`wcn7850_bus.h` 定义总线抽象 |
| `user/wifi/` | 用户态 `wcn7850d.c` 连接 `/dev/wcn7850`，处理监管域与射频状态；控制请求、扫描编码与 DHCP 生命周期通过 `station_network.c` 与联想拯救者 `rtw89d.c` 共用 |

### USB 与输入驱动的复用边界

Surface 与联想拯救者（Lenovo 83EG）在通用控制器协议、USB 类驱动及输入抽象上共用源码，仅平台资源绑定各自独立：

| 通路 | Surface 平台绑定（`platform/surface-laptop-7/`） | 共用控制器、协议与抽象层 |
| --- | --- | --- |
| USB 启动盘与外设 | `surface_usb.c` 检查端口时钟/电源与 Apps SMMU 流 `0x1400`，注册 xHCI 平台设备 | `kernel/drivers/usb/host/dwc3-retained.c`（保留固件 DWC3 主机模式）、`xhci.c` 及 `usb_core.c`、`usb_hub.c`、`usb_storage.c`、`usb_hid.c` |
| 内置键盘 | `surface_sam.c` 配置 QUP0 SE2 时钟与 GPIO8–11 | `kernel/drivers/char/geni-uart.c`（GENI FIFO）、`kernel/drivers/input/surface-aggregator/`（SAM 串口组帧与 HID），经 `kernel/include/drivers/input/hid_keyboard.h` 发布键码与控制台字符 |
| 内置触控板 | `surface_qspi.c` 与 `surface_touchpad.c` 配置 QUP2 SE3、引脚、复位、注意信号及 GPI DMA 流 `0x436`/`0x423` | `kernel/drivers/spi/geni-qspi.c`、`kernel/drivers/hid/hid-spi.c`、`kernel/drivers/hid/ipts/`（处理 `045e:0c77` 热图与触点），经 `kernel/include/drivers/input/mt-slot.h` 发布多点槽位 |
| 触摸屏 | `surface_geni_i2c.c` 配置 QUP1 SE0 时钟、引脚与复位 | `kernel/drivers/i2c/geni-i2c.c`（400 kHz FIFO I²C 主控）与 `kernel/drivers/hid/i2c-hid.c`（与 Legion 触控板共用，适配 `1FD2:3001`） |

## 驱动部署与 BootArgs

Surface 实例采用 `driver_deployment = "generic"`：

- **早期 RAMFS（`/boot/drivers/`）**：`surface-keyboard.a20drv`、`surface-usb.a20drv`、`xhci-platform.a20drv` 及启动所需的 USB 类驱动。
- **桌面根分区（`/lib/drivers/`）**：`surface-touchpad.a20drv`、`surface-geni-i2c.a20drv`、`surface-i2c-hid.a20drv`、`surface-wcn7850.a20drv`，以及 OpenRC 拉起的用户态无线服务 `wcn7850-station.a20drv`。

可在 EFI `LoadOptions` 中传入以下参数跳过特定外设链路用于排障：

- `a20.surface.usb=off`：跳过 USB-A 控制器接管
- `a20.surface.touchpad=off`：跳过 QSPI IPTS 触控板
- `a20.surface.touchscreen=off`：跳过 I²C 触摸屏
- `a20.surface.smp=off`：限制为单核启动
- `a20.surface.radio=off`：跳过 WCN7850 PCIe 探测
- `a20.surface.wifi=off`：跳过 WCN7850 固件加载

## 构建与启动

### 1. 完整桌面镜像（含 WCN7850 无线）

需提前准备包含 `ath12k/WCN7850/hw2.0/` 的 `linux-firmware` 目录，以及包含该机型校准条目（`17cb:1107`、QMI chip 2、board 255）的未压缩 `board-2.bin`。桌面镜像会生成约 2560 MiB 的 XFCE 分区。

```sh
fw=/path/to/linux-firmware
board=/path/to/board-2.bin
tools/a20 check surface-laptop-7-desktop
tools/a20 package surface-laptop-7-desktop -- -j4 GUI_MEDIA= WIFI_WCN7850=1 \
    SURFACE_WCN_FIRMWARE_ROOT="$fw" SURFACE_WCN_BOARD_DATA="$board"
sha256sum -c build/surface-laptop-7/a20os-surface-laptop-7-desktop-touchpad.img.sha256
```

启动进入 XFCE 后，可通过桌面无线面板或终端连接网络（开放热点直接回车）：

```sh
wifi scan
wifi connect "热点名称"
wifi status
ip -4 route
```

### 2. 轻量诊断与试启动镜像

| 实例 | 用途 | 构建命令 |
| --- | --- | --- |
| `surface-laptop-7-shell` | 仅 RAMFS BusyBox + 内置键盘 | `tools/a20 package surface-laptop-7-shell -- -j8` |
| `surface-laptop-7-gui` | RAMFS + `gui-test`（GOP/DRM 色条与触摸屏/键盘测试） | `tools/a20 package surface-laptop-7-gui -- -j8` |
| `surface-laptop-7-drivers` | RAMFS 外设验收界面（USB 存储只读、触控板、合盖、RTC） | `tools/a20 package surface-laptop-7-drivers -- -j8` |

若仅更新 FAT32 U 盘上的引导程序，可从对应 `.img` 提取 `BOOTAA64.EFI` 放到 U 盘 `EFI/BOOT/BOOTAA64.EFI`：

```sh
mcopy -o -i build/surface-laptop-7/a20os-surface-laptop-7-shell.img@@1048576 \
    ::/EFI/BOOT/BOOTAA64.EFI build/surface-laptop-7/BOOTAA64.EFI
```

> 该 EFI 未签名。插上试启动 U 盘后，关机状态下按住**音量减**并短按电源键从 USB 启动；拔掉 U 盘即可恢复原系统引导。

## 板级资源与关键硬件机制

| 子系统 | 实现要点 |
| --- | --- |
| **机型与内存** | EFI 校验 SMBIOS Type 1 SKU 后加载内核至 `0xa0200000`；首轮避开 `0xc0000000` 以下低位 carveout，桌面实例扩展使用 `0xc0000000..0xffffffff` 与 `0x880000000..0xbffffffff` 可用页 |
| **中断、时钟与多核** | GICv3 distributor `0x17000000`、redistributor `0x17080000`（初始化及 IRQ 禁用地址回写指令以兼容 EL2 仿真）；ARM 虚拟定时器 PPI 27（`CNTFRQ_EL0` 19.2 MHz）；PSCI SMC 关机/重启；桌面实例配置最多 12 个启动位置（实机 10 核在线） |
| **显示** | 接管 UEFI GOP 扫描区（实机 `0xe4800000`），映射为 Normal Non-cacheable；`simplefb` + `drm.c` 提供 `/dev/dri/card0`，labwc 启用鼠标兼容模式以支持触摸操作面板 |
| **SMMU 与 DMA** | USB-A（`0x1400`）与触控板 GPI/QUP（`0x436`/`0x423`）共用 Apps SMMU（`0x15000000`，保留固件原有流路由并按需分配空闲上下文银行）；WCN7850 优先接管 PCIe SMMUv3（`0x15400000`，流 `0x40100`），若固件拒绝访问则回退至低 4 GiB 物理连续内存 |
| **WCN7850 链路** | 按 `pwrseq-qcom-wcn` 时序上电并加载 `wcn7850-phy.bin`，经 PCIe4 CFG0/iATU、16 路 MSI、BHI/BHIE 下载 `amss.bin`/`m3.bin`/`board-2.bin`，通过 MHI + QRTR/QMI + CE/HTC/WMI/HTT 初始化收发环；station MAC 从 UEFI `MacAddressEmulationAddress` 低 24 位减二获取 |
| **输入与合盖** | SAM 串口键盘使用 4 Mbaud RTS/CTS；IPTS 触控板在驱动内将热图转换为 5 指槽位（避免 libinput 误判手掌）；合盖开关通过 `EV_SW / SW_LID` 轮询（15 ms / 30 ms 去抖） |

## 验证范围、已知限制与回归测试

### 实机 vs 模拟覆盖边界

- **已真机验收**：USB-C 启动桌面、内置 SAM 键盘、IPTS 触控板、触摸屏、合盖开关、USB-A 读写、PSCI 重启，以及 WCN7850（16 路 MSI、AMSS/M0、QMI/WMI/HTT 就绪、开放热点扫描/关联/DHCP 与浏览网页）。
- **仅模拟验证 / 待真机复测**：
  - **加密热点**：WPA2 四次握手、WPA3 SAE/H2E、BIP-CMAC 与加密收发目前仅在 AArch64 用户态 QEMU 模拟 AP 下通过，实体加密 AP 仍缺真机记录。
  - **硬件特性缺口**：蓝牙（QUP1 SE6 UART14 仅检查能力，未实现 HCI 栈）、6 GHz 真机收发、标准功率/甚低功率 AP 功率控制以及系统休眠唤醒（suspend/resume）尚未实现或验收。
  - **重构后回归**：迁移到 `aarch64-efi` + `machine_profile` 并拆分驱动目录后，已通过镜像读回、QEMU SMMUv3/EDU DMA、CE/MHI/QMI/WMI/REO 模型及模拟 AP 回归；部分物理时序与热图手感以上一次真机记录为基准。

### 硬件模型和协议回归

从仓库根目录可复跑输入路径与 WCN7850 协议/平台回归（均为宿主或 QEMU 模拟，不代表实体射频）：

```sh
# USB HID 与 I2C 生命周期测试
python3 -m unittest tests.tools.tests.test_usb_hid_console tests.tools.tests.test_usb_hid_readiness \
    tests.tools.tests.test_usb_hid_protocol tests.tools.tests.test_usb_keyboard_leds tests.tools.tests.test_i2c_transport_lifetime

# AArch64 用户态输入与热图路径回归
aarch64-linux-gnu-gcc -static -O2 -std=gnu99 -Ikernel -Ikernel/include \
    tests/tools/tests/laptop_input_paths.c -o /tmp/laptop_input_paths
qemu-aarch64 /tmp/laptop_input_paths

# WCN7850 平台、服务与共享时钟回归（其中 test_wcn7850_service 与 test_surface_clocks 已接入 make test）
python3 selftests/drivers/test_wcn7850_platform.py \
  --linux-source ~/sl7-linux/linux-upstream \
  --out build/evidence/surface-laptop-7/wifi-runtime/platform-regressions
python3 selftests/drivers/test_wcn7850_service.py
python3 selftests/drivers/test_surface_clocks.py \
  --out build/evidence/surface-laptop-7/wifi-runtime/shared-clock-regressions
```

用户态连接服务集成测试（`selftests/drivers/test_wcn7850_station.py`）可配合 `--radio wcn7850` 构建目录运行。

## 排障定位

- **早期黑屏或 panic**：读取试启动介质上的 `/A20OS/boot.log` 查看最后一条 `STAGE` / `FAIL`；若屏幕出现 `[PANIC] halted`，保留 `ESR_EL1`、故障地址与 PC 截图。
- **外设未就绪**：检查启动日志中对应前缀 `[SURFACE-USB]`、`[SURFACE-SAM]`、`[SURFACE-QSPI]`、`[SURFACE-TOUCHPAD]`、`[SURFACE-I2C]`、`[SURFACE-WCN]`。
- **Wi-Fi 失败**：在 `A20OSLOG` 分区按 `CURRENT` 对应的启动 ID 查看内核日志，再对照 `WIFI.LOG` 中同一 `service starting boot=…` 段落，从 MSI → AMSS/M0 → QMI/WMI → HTT → 扫描/关联/`authorized=1`/DHCP 逐段定位。
