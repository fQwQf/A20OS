# x86_64 笔记本 / 无 COM1 的 UEFI 整机

本页覆盖 `ARCH=x86_64 BOARD=x86_64-pc` 的无串口笔记本配置，以联想拯救者 R7000 APH9（Lenovo `83EG`，AMD Ryzen 7 7840H Phoenix，UEFI `PJCN07WW`）为主要实机参考平台，发布范围见 [§2.4](../releases/v1.0.md#24-功能强化移出-10)。

| 实例 | 启动结果 | 用途 |
| --- | --- | --- |
| `x86_64-laptop-uefi`（默认） | UEFI → XFCE Wayland 桌面 | 裸机日常使用；桌面用户态来自 Alpine `xfce` world |
| `x86_64-laptop-shell` | UEFI → GOP 文本 shell | 内核/驱动排障；不依赖桌面镜像 |

两者均以可丢弃 U 盘作为启动介质，不改动内置硬盘。默认镜像的 U 盘包含 ESP、`A20OS distro`（ext4）和 `"A20OS log"`（FAT32）三个分区；`shell` 实例不含桌面 rootfs。

## 启动链与驱动部署

```text
固件 (UEFI, Secure Boot 关闭)
  └─ ESP: EFI/BOOT/BOOTX64.EFI        A20OS UEFI loader
       ├─ 保存 ACPI RSDP 与当前 GOP 模式
       └─ 复制内核到 32 MiB，交接启动信息
            └─ A20OS kernel
                 ├─ fbcon: 早期启动日志渲染到 GOP 扫描区
                 ├─ RAMFS /boot/drivers/: xHCI + usb-storage 重新枚举启动 U 盘
                 ├─ 挂载 GPT 分区 "A20OS distro" 到 /extra，chroot 执行 /sbin/init
                 ├─ /lib/drivers/: 加载桌面、输入与无线驱动模块
                 ├─ "A20OS log" (FAT32) 或内置 ESP A20LOG/ 持续写 JSONL
                 └─ labwc 通过 /dev/dri/card0 接管扫描区
```

实例采用 `driver_deployment = "generic"`，ACPI、PCI 总线、USB 核心与模块加载器由内核提供，设备驱动以 `.a20drv` 分阶段加载：
- **早期 RAMFS（`/boot/drivers/`）**：`usb-storage`、`usb-hub`、`usb-hid`、`xhci`、`nvme`、`cmos-rtc`（`x86_64-laptop-shell` 额外将 `ps2` 放入早期目录）。
- **发行版目录（`/lib/drivers/`）**：`ps2`、`i2c-designware`、`i2c-hid`、`hda`、`r8169`、`rtw89-pci`，以及由 OpenRC `a20-wifi` 拉起的用户态无线服务 `rtw89-station.a20drv`。

## 平台能力与硬件适配

| 能力 | 实现与实机硬件（Lenovo 83EG） | 行为与边界 |
| --- | --- | --- |
| 屏幕文本控制台 | `kernel/drivers/char/fbcon.c` | 渲染到 UEFI GOP 扫描区；首个 DRM present 后让出，panic 时收回显示 |
| 无 COM1 启动 | `kernel/arch/x86_64/platform/console.c` | 探测 16550；无串口时跳过初始化、IRQ 与轮询 |
| 多核与时间源 | `smp = 16` + 共享 32 位 HPET（`0xFED00000`） | 实机 16 核上线、40 GiB 内存可用；因跨核 TSC epoch 漂移，SMP 改用共享 HPET32 并停用原始 TSC vDSO |
| 键盘 | `usb-hid`（ITE 8910 `048d:c102`，xHCI 端口 4）+ `ps2` | ITE 保持 Report Protocol 并合并键值数组与位图；GSI1 强制 edge/active-high 路由到 IOAPIC |
| 触控板 | `i2c-designware.c`（`AMDI0010`）+ `i2c-hid.c`（Synaptics `06cb:ce78`，`0x2c`）+ `firmware_input.c` | 通过 `AMDI0030` GPIO9 门控读取；overlay 对 I²C-HID 触控板跳过阻塞的 `libinput-fuzz-extract` 规则；支持 5 指多点触控 |
| 内部磁盘 | `nvme.a20drv` | 电平触发 INTx 先屏蔽向量再摘除 completion，避免中断风暴；当前仅保留作测试，默认 distro 仍在 U 盘 |
| USB 存储 | `xhci.a20drv`、`usb-hub.a20drv`、`usb-storage.a20drv` | 适配 `CSZ=1`（64 字节上下文，Slot/EP0 偏移 64/128）与 `PORTSC.PED`；支持 RTS5411 hub 下游设备路由 |
| 显示 | `simplefb.c` + `drm.c` | 保留 GOP 扫描区为 `/dev/dri/card0`，dumb buffer + Pixman 软件渲染；无 Radeon 硬件加速 |
| 高于 4 GiB MMIO | `kernel/arch/x86_64/platform/device_mmio.c` | 64 位 PCI BAR 按需建立 2 MiB 非缓存别名 |
| 无线网卡 | `rtw89_broker.c`（`rtw89-pci.a20drv`）+ `user/wifi/rtw89d.c` | 适配 RTL8852BE（`10ec:b852`）；内核通过 `/dev/rtw89` 仅做 PCI/BAR/DMA 受控传输，协议与固件位于独立进程，详见 [RTL8852BE 无线网卡](../drivers/classes/rtl8852be-wifi.md) |
| 有线网卡 | `r8169.a20drv`（`10ec:8168`） | 仅完成启动自检，QEMU 无对应硬件模型，实机尚未验收 |

Lenovo 83EG 与 Surface Laptop 7 在 xHCI、USB 类驱动、键盘按键变化、evdev 多点槽位以及用户态 `station_network.c` 控制/DHCP 逻辑上共用源码。两机各层的源码边界见 [USB 与输入驱动的复用边界](surface-laptop-7.md#usb-与输入驱动的复用边界)。

## 构建与写入 U 盘

### 1. 构建镜像

```sh
# 默认桌面镜像：复用已有 4 GB 桌面 rootfs（推荐，避免每次重跑 apk）
tools/a20 package x86_64-laptop-uefi -- PREBUILT_WORLD=1

# 或从仓库重建完整 world（需网络）
tools/a20 package x86_64-laptop-uefi

# 文本 shell 排障镜像（含内置 fastfetch）
git submodule update --init user/external/apps/fastfetch
tools/a20 package x86_64-laptop-shell
```

产物位于 `build/x86_64-pc/a20os-laptop-uefi.img` 与 `build/x86_64-pc/a20os-laptop-shell.img`。

### 2. 写入 U 盘与启动

需准备容量 ≥ 5 GB 的**整盘**设备（不能选分区），该步骤会覆盖 U 盘现有内容：

```sh
lsblk -o NAME,SIZE,MODEL,SERIAL,MOUNTPOINTS
tools/a20 deploy x86_64-laptop-uefi \
  --media-device /dev/disk/by-id/实际USB整盘设备 --dry-run --no-console
tools/a20 deploy x86_64-laptop-uefi \
  --media-device /dev/disk/by-id/实际USB整盘设备 --no-console
```

关闭固件 Secure Boot 后从 USB 启动。正常流程将先显示 `A20OS: UEFI: loading kernel` 与早期控制台，随后进入 XFCE 桌面；关机/重启走 ACPI S5 / FADT reset（`0xB0`/`0xFB`）。

## 自动验证与实机边界

```sh
make smoke-laptop-gui     # OVMF/q35 模拟 USB 启动至 XFCE 桌面并截图断言
make smoke-laptop-shell   # 文本 shell、PS/2 输入与 NVMe nvstress 回归
make smoke-laptop-esp-log # 模拟无专用日志分区 + 强制断电后的 ESP 日志落盘
```

- **已实机验证（Lenovo 83EG）**：UEFI 无串口启动、16 核与 40 GiB 内存映射、ITE 键盘、Synaptics I²C-HID 触控板、XFCE 桌面、内置 ESP 持久化日志，以及 RTL8852BE 扫描、开放热点（`WHU-WLAN`）关联与 DHCP。
- **已知限制与未验收项**：
  1. **U 盘关机慢写回**：实机从请求重启到系统调用完成耗时约 101–119 s，其中根分区 `sync` / JBD2 `ordered` 阶段占约 88–105 s。
  2. **图形与部分应用阻塞**：`simplefb` 软件渲染在 1080p 及以上分辨率较卡顿；实机曾出现 `libinput` 跳点限流、Firefox IBus 按键超时、LibreOffice 异常退出（`SIGABRT`）及 `udev` `ethtool` 辅助脚本超时。
  3. **无线与硬件缺口**：RTL8852BE 的网页门户实机登录与实体 WPA2/WPA3 加密 AP 尚未完成完整真机验收（协议模拟覆盖见 [Surface 无线回归](surface-laptop-7.md#硬件模型和协议回归)）；Caps/Num 键盘物理指示灯未亮；R8169 有线网卡与 Radeon 硬件加速未支持。

## 持久日志与排障

### 持久日志位置
- 优先写入 U 盘 64 MiB `"A20OS log"` 分区（`early-<bootcount>.jsonl` 与 `boot-<id>.jsonl`）及 ESP `/A20OS/boot.log`。
- 若无专用日志分区（或 `LOG_MODE=esp`），`mode=auto` 会跳过 USB 设备，在内置 NVMe/AHCI 的 ESP 根目录写入 `A20LOG/`，可在 Linux 下查看：

```sh
ls -la /boot/efi/A20LOG
cat /boot/efi/A20LOG/CURRENT
tools/a20log show --dir /boot/efi/A20LOG --level warn
```

### 屏幕诊断模式（Boot Report）
无键盘或无法滚动时，可在打包时开启屏幕启动报告，或通过 bootargs 传入 `a20.log.report=always`；进入 shell 后可执行 `cat /proc/a20/boot_report` 查看：

```sh
tools/a20 package x86_64-laptop-shell -- LOG_REPORT=always
```

### 常见故障定位

| 现象 | 检查 |
| --- | --- |
| 固件菜单看不到 U 盘 | 检查写盘完整性、USB 启动项与 Secure Boot 状态 |
| 屏幕完全不亮 | 读取 ESP `/A20OS/boot.log` 最后一条 `STAGE`，以及日志分区的 `early-*.jsonl` |
| 停在 `A20OS: UEFI: loading kernel` | 32 MiB 目标区被固件保留；查看屏幕 destination descriptor 与 `boot.log` 的 `FAIL` |
| 早期黑屏但随后突然出桌面 | WC alias 就绪前仅更新内存网格不刷屏，属正常现象；持续黑屏查 `[DRM] present` 或 panic |
| 文本 shell 出现但无桌面 | 检查 `/extra/etc/a20-distro` 是否存在、U 盘第二分区名称是否为 `A20OS distro` |
| 有桌面但键盘无输入 | 检查日志中 `[PS2]` 的 IRQ1 路由（确认是否为 `ioapic`），以及 `048d:c102` 的 `[USB-HID]` 绑定与按键事件 |
| `[ERR] [XHCI] ...` | `wanted=32` 为 Transfer Event 超时，`wanted=33` 为 Command Completion 超时；`cc=17` 结合 Slot/EP0 上下文字段定位 |
| `poweroff` 不断电 | 记录主板型号、固件版本与最后一行日志，属 S5 验收缺口 |
