# Microsoft Surface Laptop 7（13.8 英寸）

本页适用于 13.8 英寸 Snapdragon X Plus 机型，SMBIOS SKU 为
`Surface_Laptop_7th_Edition_2036`，Linux 设备树标识为
`microsoft,romulus13` / `qcom,x1e80100`。真机已从 USB-C 启动 XFCE，
通过内置 WCN7850 扫描、关联真实接入点并取得 DHCP 租约。用户确认桌面可以上网。

## 板型、平台与无线驱动

四个 Surface 实例都选择 `board = "arm-pc"` 和 `[machine] platform = "surface-laptop-7"`。实例名及镜像名沿用原名。定位实现时可按下表从上往下查。

| 位置（相对仓库根目录） | 负责的工作 |
| --- | --- |
| `kernel/arch/aarch64/boards/arm-pc/` | AArch64 PC 的板入口、GICv3、定时器和 PSCI。从选定的机器配置取得启动内存布局、CPU 拓扑和设备枚举钩子。当前提供 Romulus13 机器配置。 |
| `kernel/drivers/platform/surface-laptop-7/` | Romulus13 的资源表，以及键盘、触控板和 USB 的平台绑定。无线绑定负责 RPMh、时钟、QMP PHY、WLAN_EN、PERST#、PCIe4、MSI 接收及 DMA 映射。PCIe PHY 表和许可在这里，构建仍将表单独打包为 `wcn7850-phy.bin`。 |
| `kernel/drivers/net/wireless/wcn7850/` | 芯片 BAR 软件复位、BHI/BHIE、MHI、QRTR/QMI、板数据选择、WMI/HTT 和收发队列。`wcn7850_runtime.c` 从 IPCR 启动推进到 station 就绪，`wcn7850_bus.h` 声明芯片使用的总线接口。 |
| `user/wifi/` | `wcn7850d.c` 连接内核 transport，处理监管域、事件和射频状态。`station_network.c` 与 Legion 的 `rtw89d.c` 共用，实现控制请求、扫描结果编码、关联复用和 DHCP 生命周期。 |

平台绑定先建立端点可用的 DMA 域，再把启动区的 CPU 指针和设备地址交给 MHI。后续队列通过总线接口取得设备地址与 MSI 消息。Romulus 的 SMMU 由 A20OS 接管时，映射由 `surface_pcie_smmu.c` 建立；由固件持有时，绑定使用实际分配的低地址缓冲区，固件内部页表仍不可见。停止时须先确认端点不再执行 DMA，随后才能释放已发布的缓冲区或开始下一代 station。

部署仍使用两种包。桌面实例把 USB 启动所需模块留在 RAMFS，把平台绑定与芯片代码链接成 `/lib/drivers/surface-wcn7850.a20drv`，由驱动管理器加载。OpenRC 启动独立的 `/lib/drivers/wcn7850-station.a20drv`。另一个平台要接入同一芯片，需提供相应的总线、供电和复位实现，以及该机器的校准数据。

## USB 与输入驱动的复用边界

| 路径 | Romulus13 平台绑定 | 控制器、协议和两机共用的代码 |
| --- | --- | --- |
| USB 启动盘和外接设备 | `surface_usb.c` 检查每个端口的固件时钟和电源状态，准备对应的 SMMU 流，注册带有 MMIO、IRQ 和 DMA 资源的 xHCI 子设备。 | `kernel/drivers/usb/host/dwc3-retained.c` 检查已由固件设置的 DWC3 主机模式，保存和恢复各 USB2 PHY 的配置。Legion 经 PCI 发现 xHCI，Surface 经平台总线发现。两者使用同一 xHCI 实现、USB 枚举、hub、存储和 HID 类驱动。 |
| 内置键盘 | `surface_sam.c` 为 QUP0 SE2 选择 64 MHz 时钟、配置 GPIO8–11，将 GENI UART 收发接给 SAM。 | `kernel/drivers/char/geni-uart.c` 负责 FIFO；`kernel/drivers/input/surface-aggregator/` 负责串口组帧、确认、订阅和 HID 报告。Legion 的 ITE 8910 走 USB。两者经 `kernel/include/drivers/input/hid_keyboard.h` 计算修饰键与普通键的按下/松开，发布相同的 Linux 键码，并向文本控制台送字符。 |
| 内置触控板 | `surface_qspi.c` 配置 QUP2 SE3、时钟、引脚、电源和两条 DMA 流；`surface_touchpad.c` 提供低有效复位、注意信号与启动延时。 | `kernel/drivers/spi/geni-qspi.c` 负责 GENI/GPI 环和传输；`kernel/drivers/hid/hid-spi.c` 重组 HID 分片；`kernel/drivers/hid/ipts/` 处理微软 `045e:0c77` 的特性报告、热图和触点。Legion 的 Synaptics `06cb:ce78` 走 DesignWare I²C 和 I²C-HID。两种触控板经 `kernel/include/drivers/input/mt-slot.h` 发布多点槽位、跟踪 ID、坐标和释放。 |
| 触摸屏 | `surface_geni_i2c.c` 为 QUP1 SE0 提供时钟与板级引脚，控制触摸屏复位。 | `kernel/drivers/i2c/geni-i2c.c` 提供 FIFO I²C 主控。上层的 `kernel/drivers/hid/i2c-hid.c` 与 Legion 触控板共用；它为直接触屏和间接指针分别解码报告、声明设备属性。 |

这些控制器和协议实现按源码复用，当前由现有驱动包链接。Surface 桌面实例在 RAMFS 中带 `surface-keyboard.a20drv`、`surface-usb.a20drv`、`xhci-platform.a20drv` 和启动所需的 USB 类驱动。挂载根分区后从 `/lib/drivers` 加载 `surface-touchpad.a20drv`、`surface-geni-i2c.a20drv` 和 `surface-i2c-hid.a20drv`。接入另一台机器时，由它的绑定提供已探测的资源、供电和 DMA 映射。

从仓库根目录可复跑协议与失败恢复用例。第一组运行 USB HID 报告和 I²C 设备生命周期测试；第二组在 AArch64 用户态 QEMU 中执行生产代码，覆盖 DWC3 部分写入后的回滚、SAM 帧校验、SPI 分片超时恢复、IPTS 热图和多点槽位替换。

```sh
python3 -m unittest tests.tools.tests.test_usb_hid_console tests.tools.tests.test_usb_hid_readiness \
    tests.tools.tests.test_usb_hid_protocol tests.tools.tests.test_usb_keyboard_leds tests.tools.tests.test_i2c_transport_lifetime
aarch64-linux-gnu-gcc -static -O2 -std=gnu99 -Ikernel -Ikernel/include \
    tests/tools/tests/laptop_input_paths.c -o /tmp/laptop_input_paths
qemu-aarch64 /tmp/laptop_input_paths
```

本次整机模拟使用 x86 Q35/OVMF，经 xHCI 上的 USB 存储启动 Legion 配置，向 USB 键盘注入 A 键后，内核记录 `[USB-HID] key event: code=30 value=1`，随后进入 ACPI S5。Surface 配置完成 EFI、驱动包构建和镜像读回。Romulus13 的电气时序与真实触点质量仍以本页的真机记录为依据。

## 构建并连接桌面 Wi-Fi

从仓库根目录运行。将 `fw` 设为包含 `ath12k/WCN7850/hw2.0/` 的
linux-firmware 根目录，将 `board` 设为包含该机型校准项的未压缩板级文件。
基础桌面实例需要显式开启 `WIFI_WCN7850`。构建会生成 2560 MiB 的 XFCE
根分区和整盘镜像，先检查构建卷剩余空间。

```sh
fw=/path/to/linux-firmware
board=/path/to/board-2.bin
tools/a20 check surface-laptop-7-desktop
tools/a20 package surface-laptop-7-desktop -- -j4 GUI_MEDIA= WIFI_WCN7850=1 \
    SURFACE_WCN_FIRMWARE_ROOT="$fw" SURFACE_WCN_BOARD_DATA="$board"
sha256sum -c build/surface-laptop-7/a20os-surface-laptop-7-desktop-touchpad.img.sha256
```

USB-C 启动后，内核加载根分区的 `/lib/drivers/surface-wcn7850.a20drv`，
OpenRC 执行 `/lib/drivers/wcn7850-station.a20drv`。在 XFCE 无线面板选择热点，
或在终端运行以下命令。密码在交互提示中输入，开放热点直接回车。

```sh
wifi scan
wifi connect "热点名称"
wifi status
ip -4 route
```

`wifi status` 给出接口、授权状态、频率和地址。检查默认路由使用同一接口，再用
Firefox 打开外部 HTTPS 页面。实际接口名以当次输出为准。

## 真机与回归记录

| 环境 | 已观察到的结果 |
| --- | --- |
| Surface，启动 ID 前缀 `541f92c3`、`e7b22d83` | 两次均启用 16 路 32 位 MSI，MHI 进入 AMSS/M0，收到 QMI firmware ready、WMI unified-ready 和 HTT 3.151 响应。station MAC 来源为 Surface UEFI。 |
| 同两次启动的 `WIFI.LOG` | 分别扫描到 23 和 34 个结果，在 2437 MHz 和 5260 MHz 关联开放热点，状态为 `authorized=1`，取得 DHCP 租约，均有双向收发计数。 |
| Firefox | 真机日志记录了 Firefox 进程，用户确认联网可用。保留了外部 HTTPS 页面截图及正常证书校验记录的测试使用 AArch64 QEMU、XFCE 和 virtio-net。 |
| 加密热点 | 模拟 AP 验证了 WPA2 四次握手、WPA3 SAE、密钥安装和加密数据收发。上述两次真机连接使用开放热点；实体 AP 的密钥协商仍缺单独记录。 |

目录重构后的回归使用临时镜像。Surface 桌面配置构建出 AArch64 EFI、内核模块和 station 包，并在小型 ext4 根分区逐项读回无线包及固件。QEMU SMMUv3/PCIe EDU 验证 DMA；独立的 CE 测试替换了 MSI 地址、消息数据及 DMA 地址。AArch64 QEMU 的模拟 AP 测试覆盖 WPA2、WPA3 和帧收发。表中的真实热点、DHCP 和桌面上网记录均来自重构前的 Surface 启动。

排障时在 `A20OSLOG` 上按 `CURRENT` 和启动 ID 选取内核记录，再查
`WIFI.LOG` 中同一 `service starting boot=…` 段。从 MSI、AMSS/M0、
QMI/WMI ready 和 HTT 版本响应查到 station ready，再检查扫描完成、关联、
`authorized=1` 和 DHCP。这样能区分固件启动失败、监管信道列表错误和租约问题。
若要核对 MAC，查看内核的 `station MAC=… source=Surface UEFI`；固件的
`WMI unified-ready` 行记录的是另一个阶段。EFI 从
`MacAddressEmulationAddress` 的低 24 位减二取得本机的 Wi-Fi 地址。

启动 `541f92c3` 的关机故障发生在 ext4。序号 4923 的 JBD2 元数据登记返回
`-28`，序号 7170 记录文件系统同步失败 `-117`，系统拒绝关机。修复后的
写入器按日志和缓存容量决定批量，一笔事务可以使用多个描述符。AArch64 QEMU
覆盖了两种日志大小、运行时调节和四个断电点；七个场景均通过文件内容验证和
`e2fsck` 检查。调节方法与复现命令见[文件系统测试说明](../../../tools/fs/README.md)。

## 构建与试启动

```sh
tools/a20 check surface-laptop-7-shell
tools/a20 package surface-laptop-7-shell -- -j8
sha256sum -c build/surface-laptop-7/a20os-surface-laptop-7-shell.img.sha256
```

产物是 `build/surface-laptop-7/a20os-surface-laptop-7-shell.img`，包含一个 FAT32 ESP。
也可以从镜像提取独立的 EFI 程序，把它放到已准备好的 FAT32 USB 启动介质的
`EFI/BOOT/BOOTAA64.EFI`。例如，以下命令把 EFI 文件提取到构建目录：

```sh
mcopy -o -i build/surface-laptop-7/a20os-surface-laptop-7-shell.img@@1048576 \
    ::/EFI/BOOT/BOOTAA64.EFI build/surface-laptop-7/BOOTAA64.EFI
```

这版 EFI 程序未签名。关机后插入试启动介质，按住音量减并短按电源，从 USB
启动。看到 `[SURFACE] Romulus13`、`[INIT] System ready` 和
`A20OS BusyBox RAMFS` 后，可用内置键盘输入 `uname -m`。收到第一组按键时会
显示 `[SURFACE-SAM] first keyboard input delivered`。拔下试启动介质后即可按原有方式引导 Linux。
[微软 Surface USB 启动说明](https://support.microsoft.com/en-us/surface/drivers-firmware/boot-surface-from-a-usb-device)

## 图形驱动试启动

`surface-laptop-7-gui` 仍从 RAMFS 进入 BusyBox，并带有 `gui-test`。它使用
与 Legion 桌面相同的 simplefb 和 `/dev/dri/card0` 路径，由 CPU 绘制 KMS
dumb buffer，再提交到固件 GOP 扫描区。图形测试镜像单独输出，可保留已验证的
shell 镜像作为恢复入口。

```sh
tools/a20 check surface-laptop-7-gui
tools/a20 package surface-laptop-7-gui -- -j8
sha256sum -c build/surface-laptop-7/a20os-surface-laptop-7-gui.img.sha256
```

从镜像的 ESP 提取 `EFI/BOOT/BOOTAA64.EFI` 后，按照上面的 FAT32 USB 方式启动。
在 shell 运行 `gui-test`，检查红、绿、蓝色条，触摸屏幕移动白色标记，方向键
也可移动标记。Enter 循环切换色条顺序，Esc 退出并恢复控制台。

触摸屏由 QUP1 SE0 上的 GENI I²C 控制器和公用 I²C-HID 输入驱动接入。驱动从
固件节点取得总线地址、描述符寄存器和注意信号，检查 `1FD2:3001` 和报告布局
后发布绝对坐标及十个触点槽位。控制器使用 400 kHz 有界 FIFO 传输，触摸工作队列
轮询 GPIO38 的低电平注意信号。GENI 必须已有 I²C 微码且可用 FIFO。若驱动未就绪，
启动日志会记录 `[SURFACE-I2C]` 或 `[I2C-HID]` 的失败阶段。可在 EFI LoadOptions
使用 `a20.surface.touchscreen=off` 跳过这条链路。

## 板级资源

| 功能 | 来源与实现 |
| --- | --- |
| 机型 | EFI 从 SMBIOS 3.x Type 1 读取 SKU，匹配后才加载板级内核。 |
| 内存 | EFI 在 `0xa0200000` 申请内核映像覆盖的整段物理页，向内核提供最终 EFI 内存图。首轮分配窗口到 `0xc0000000` 截止，避开 Linux 记录的低位 carveout。分配器保留内核、交接数据、GOP 和 EFI 标为不可回收的页。 |
| 中断和时钟 | GICv3 distributor `0x17000000`，首个 redistributor `0x17080000`。采用 ARM 虚拟定时器 PPI 27，从 `CNTFRQ_EL0` 读取频率。本机 Linux 记录为 19.2 MHz。shell 实例启用一个 CPU，桌面实例配置最多 12 个启动位置。 |
| 显示 | EFI 交接当前 GOP 模式，支持 32 位 RGB、BGR 或可描述的像素掩码。真机扫描区 `0xe4800000` 所在窗口只映射 GOP 分配，使用 AArch64 Normal Non-cacheable 属性。控制台比较两次呈现的字符网格，只写入变化的字符。 |
| 内置键盘 | GENI UART2 启用 FIFO 和 4 Mbaud RTS/CTS，Surface SAM 驱动校验 HID 描述符，订阅键盘事件并发布输入设备。文本控制台通过现有 TTY 输入路径收键。探测依赖引导时已加载的 GENI UART 固件。 |
| 关机和重启 | 采用设备树所描述的 PSCI SMC 调用约定，热图版已通过重启真机验收。 |
| 日志 | EFI 写入启动介质上的 `/A20OS/boot.log`。内核日志在 RAM 中保留，屏幕启动报告在检测到错误时自动输出。 |

板级资源对照 `~/sl7-linux/linux-upstream/arch/arm64/boot/dts/qcom/hamoa.dtsi`、
同目录下的 `x1e80100-microsoft-romulus.dtsi`、`x1e80100-microsoft-romulus13.dts`，
以及本机 Linux 的设备树和启动日志。固件接口参照
[UEFI GOP](https://uefi.org/specs/UEFI/2.10/12_Protocols_Console_Support.html) 和
[SMBIOS Type 1](https://www.dmtf.org/sites/default/files/standards/documents/DSP0134_3.0.0d.pdf)。

## 外设与桌面验收镜像

```sh
tools/a20 package surface-laptop-7-drivers -- -j8
tools/a20 package surface-laptop-7-desktop -- -j8 GUI_MEDIA=
```

`surface-laptop-7-drivers` 从 RAMFS 自动进入外设验收界面。界面以只读方式检查
USB-A 存储首扇区。按 `D` 查看主控接管、端口状态、枚举和存储日志，按 `R`
重新检查。按 `T` 查看触控板的时钟、DMA 和 HID 握手日志。合盖后再开盖，
查看 `Lid` 的状态变化计数。
UTC 行显示当前时间，只有内核日志确认采用了硬件时钟时才显示
`Hardware RTC adopted`。按 `Esc` 返回 BusyBox，可用 `gui-test --drivers` 重开界面。
合盖开关使用 `EV_SW / SW_LID` 和 `EVIOCGSW`，轮询间隔 15 ms，去抖时间 30 ms。

触控板候选镜像单独构建。

```sh
tools/a20 package surface-laptop-7-drivers -- -j8 SURFACE_TOUCHPAD=1
```

该命令输出 `a20os-surface-laptop-7-drivers-touchpad.img`。在图形验收界面，
单指滑动应移动白色标记，按下触控板应切换色条。触摸屏仍根据触点的屏幕位置
移动标记。在 EFI LoadOptions 中可用 `a20.surface.touchpad=off` 跳过触控板。

触控板 `045e:0c77` 走 QUP2 SE3 的四线 SPI。驱动对照 Linux 的
`spi-geni-qcom.c`、`dma/qcom/gpi.c` 和 `spi-hid-core.c` 启动控制器、
读取 HID 描述符。描述符中的 Scan Time 和 Gesture Data 用于识别 IPTS 输入报告，
驱动读取传感器尺寸与坐标方向，再通过 Feature `0x05` 启用多点热图模式。
GPI DMA 的描述符和事件使用流
`0x436`，QUP 的实际数据使用流 `0x423`。两条流与 USB-A 共用 Apps SMMU
平台设备，各自持有独立的 DMA 区。输入驱动轮询低电平注意信号，通过 evdev
发布五个触点槽位和左键。驱动的工作线程从有界热图提取加权触点，
按相邻帧的位置维持触点编号，并单独处理触觉按键。收到首个热图前也能消费
现有的 HID 坐标报告。热图只在驱动内部用于识别触点，避免 libinput 将热图强度
当作压力、把普通手指滤为手掌。日志以 `[SURFACE-QSPI]` 标记传输初始化，
以 `[SURFACE-TOUCHPAD]` 标记 HID 握手和首个触点报告。
控制器依赖固件提供 GENI 协议 9 微码和 SoC 互连电源状态。

`surface-laptop-7-desktop` 是整盘镜像，包含 ESP、Alpine XFCE world 的
ext4 分区和用于保存真机启动日志的 `A20OS log` 分区。默认编入已验收的 IPTS
触控板和 SMMU 重启修复。内核找到唯一的 `A20OS distro` GPT 分区后，
挂载到 `/extra` 并启动其 init。找不到桌面分区时进入 RAMFS shell。
桌面实例将分配器扩展到固件内存图确认可用的 `0xc0000000..0xffffffff` 和
`0x880000000..0xbffffffff` 页面，避开 GOP 帧缓冲区和固件保留区。
桌面实例最多配置 12 个 PSCI 启动位置，启动时记录每个位置及在线核心总数。
本机 Linux 显示 10 个在线核心，CPU7 和 CPU11 的 PSCI 启动失败。
可通过 EFI LoadOptions 传入 `a20.surface.smp=off` 使用单核。
单独替换 FAT32 上的 EFI 只能更新内核和引导程序，XFCE 需要镜像中的 ext4 分区。
桌面配置为 Surface 触摸屏启用 labwc 的鼠标兼容模式，允许触摸操作 XFCE 顶栏菜单。

USB-A 启动路径使用固件留下的 DWC3 主机和 PHY 状态。板级驱动检查 GCC
供电与时钟、DWC3 主机模式以及 Apps SMMU 对流 `0x1400` 的地址路由，
随后将 xHCI 和 INTID 339 交给通用 USB 驱动。如果固件状态不满足条件，
驱动记录 `[SURFACE-USB]` 并返回。可用 `a20.surface.usb=off` 跳过。
AXI 分支在启用自动门控并且保留开启请求时可以处于空闲状态。真机 USB 诊断
记录 `ID0=0x4c017e75 CR0=0x2b0406`，固件启用了对未匹配流的故障策略。
本机 Linux `hamoa.dtsi` 声明 Apps SMMU 窗口为 `0x15000000..0x150fffff`。
`arm_smmu_device_cfg_probe` 从 ID1 计算寄存器步长和上下文银行起点。按实机
`ID1=0x6000004a ID2=0x5222`，步长为 4 KiB，74 个上下文银行从偏移
`0x80000` 起。A20OS 映射完整窗口，并参照 Linux 使用 64 位 TTBR 访问和
Qualcomm 的非零 TLB 同步写入值。
在需要新映射时，驱动使用空闲的 SMMU 上下文为 USB-A 建立独立的一级映射，
只覆盖 xHCI 专用的 2 MiB DMA 区。真机还报告已有精确路由 `SMR=0x80001400`
与 `S2CR=0x3`。遇到这类路由，驱动在 xHCI 停止并复位后才切换上下文选择，
卸载时恢复原选择。固件原有上下文、全局策略和其他流保持原有配置。
[Arm SMMUv2 架构规范](https://documentation-service.arm.com/static/5f900d34f86e16515cdc08fb)

### 与本机 Linux 的接管流程对照

以下流程对应本机 `sl7-linux/linux-upstream` 的 `ced9abcc73`。同机历史日志
`sl7-linux/test-results/test1-recheck-20260911-150238/before/kernel-log.txt`
记录了 EL1、117 个流组、74 个上下文银行、40 位输入和输出，以及最终出现的
`045e:0c77 Touchpad`。同一内核的另一轮 EL1 启动在 HID 初始化时报 `-EPROTO`。
当前 EL2 启动报告 154 个流组、95 个上下文银行，同样注册了触控板。EL1 的成功记录
证明了这套 SMMU 几何能够支持触控板 DMA，HID 握手仍是独立的验收阶段。
该 EL1 启动记录的默认域类型为 `Translated`，命令行包含 `clk_ignore_unused` 和
`pd_ignore_unused`，对照 QUP 时钟和电源状态时需要保留这个条件。

1. **固件交接和设备发布。** 机器上的 Linux 启动项由 GRUB 提供 Romulus13 DTB。
   EFI stub 取得内存图后调用 `ExitBootServices`，ARM64 入口记录启动异常级别，
   `setup_arch` 建立内存映射并展开设备树，`of_platform_default_populate_init`
   发布 SoC 平台设备。板级 DTS 为 QUP2 SE3 配置 Quad SPI、GPI DMA2 的 TX/RX、
   20 MHz 上限和两端四线，触控板子节点声明电源、低有效复位和 GPIO3 中断。
   A20OS 由自有 EFI 加载器交接内存图和 GOP，再由板级资源发布这些设备与依赖。
2. **SMMU provider 接管。** `arm_smmu_device_cfg_probe` 根据 ID 寄存器计算流组、
   上下文银行和页表能力。`qcom_smmu_cfg_probe` 导入有效 SMR，并探测 Qualcomm
   固件对 BYPASS/FAULT 写入的特殊处理。有需要时，Linux 用一个禁用翻译的银行
   表达恒等路由。然后 `arm_smmu_device_reset` 初始化流组，禁用未分配银行，清故障，
   同步 TLB 并建立全局控制。A20OS 采用保留固件路由和全局配置的接管方式，按流引用、
   `SCTLR.M` 和可读性选择未被占用的银行。`SCTLR` 里可有残留标志，旧逻辑按整个
   寄存器是否为零判空，曾把可用银行误排除并返回 `-ENOSPC`。
3. **consumer 获得 DMA 域。** Linux 的 `really_probe` 在平台驱动的 `probe` 之前
   调用 `platform_dma_configure`。`of_dma_configure_id` 解析 `iommus`，IOMMU 核心
   建立默认域，`arm_smmu_init_domain_context` 从软件位图分配银行并准备 LPAE 页表。
   `arm_smmu_write_context_bank` 依次写 CBA2R、CBAR、TCR2、TCR、TTBR、MAIR 和
   SCTLR，随后 `arm_smmu_master_install_s2crs` 将流指向已启用的银行。Linux 的
   `0x436`、`0x423`、`0x1400` 各有独立的设备 DMA 域。对实测 `ID2=0x5222`，
   Linux 的非安全 AArch64 一级配置请求 `TCR2=0x38012`。Linux 直接写入 TCR2，
   A20OS 基于相同的值保留原有的 TBI 位，并校验 32 位 DMA 所需的字段。
   Linux 的 40 位输入域由 DMA API 分配 IOVA，
   ASID 使用银行编号。A20OS 采用高位 ASID 和只覆盖专属 DMA 缓冲区的 32 位输入域。
4. **USB 主机和存储。** Linux 的 `dwc3_qcom_probe` 建立 GCC 时钟、复位、互连与
   电源，DWC3 核心配置 PHY 和主机模式，`dwc3_host_init` 发布 xHCI 子设备。xHCI
   使用父设备的 DMA 域。A20OS 接续 UEFI 已启动的 DWC3，多端口控制器使用 SID
   `0x1400`。若固件给该 SID 的路由已被确认是恒等映射，xHCI 复位后重新确认再沿用。
   两边都处理 DWC3 的 ERSTBA 高字先写特例。主控绑定之后仍须看到端口连接、设备枚举
   和扇区读成功，才能确认 USB-A 通路。`PORTSC=0x2a0` 的连接位为 0。
5. **GENI QSPI 与 GPI DMA。** `gpi_alloc_ring` 以 GPI DMA2 设备分配描述符环和
   事件环，经 `0x436` 访问。`spi_geni_probe` 把 QUP2 父设备设为 `dma_map_dev`，
   `geni_qspi_alloc_dma` 以它映射有效载荷，经 `0x423` 访问。GENI 的运行时电源管理
   配置时钟、引脚、功耗级别和互连，`spi_geni_init` 检查协议微码并先准备 SE DMA。
   GPI 以 SE3 为 TX/RX 选择同一实例，DT 的 QSPI selector 和硬件 scratch 中的协议
   `9` 由 GPI 驱动转换。一次读操作先给 RX 队列数据区，再启动 TX 请求，用同一个
   截止时间等两端的完成事件。A20OS 同样先取得两个流的 DMA 路由，再启动 GPI；
   本板移植直接使用 GCC 时钟投票，QUP 互连电源仍依赖固件状态。
6. **SPI-HID 到用户态。** Linux `spi_hid_of` 提供电源和复位操作，`spi_hid_core_probe`
   注册 GPIO 线程中断，随后等待 reset response、读取设备及报告描述符，HID 输入层再
   注册 `045e:0c77`。IPTSD 消费传感器报告并发布虚拟触控板。A20OS 的工作线程
   轮询注意信号，把热图转换成现有输入接口的触点和按键。真机已通过两条 DMA 路由、
   GPI 启动和 HID 握手。后续热图版的真机结果见下文的触控板验收记录。
7. **错误和卸载。** Linux 的 `geni_qspi_abort` 先请求停止 SE 命令，随后终止并重置
   GPI 通道。`geni_qspi_terminate` 在无法确认设备停稳时保留 DMA 映射和时钟。
   A20OS 的框架先停止触控板 worker，`surface_qspi_close` 根据所有权状态停止 GPI、
   回收 DMA 路由，再恢复引脚和时钟。独立流仍可能共享固件原来的银行，驱动在切换后
   保留对该银行的引用，完成原路由恢复后再释放引用。

`[INIT] entering scheduler` 由内核在 `sched()` 前打印。此时触控板的延迟探测才有
条件继续，失败由 `device_probe_use_remove` 路径交给 `touchpad_remove`，当时尚未加载
`/bin/init`。按实际 EFI 的内核符号，`surface_qspi_close+0x70` 是释放 GPI 环的调用
返回地址。模糊的 `surface_smmu_release` 偏移不足以确定触发地址异常的指令。

真机记录的 `TCR2` 写入值 `0x38012` 与读回值 `0x38072` 相差 `0x60`，对应
Arm IHI 0062D 第 16.5.39 节的 TBI0/TBI1，控制带标签地址的最高字节是否参与地址匹配。
`ID2=0x5222` 报告 40 位上游总线。A20OS 的 DMA 缓冲区限制在 4 GiB 以下，
GPI 描述符和环地址的高 32 位为零，SMMU 配置仅启用 32 位 TTBR0 地址范围。
因此 TBI 写入值沿用寄存器原值，允许仅这两位读回不同，仍校验 SEP、AS、PASize
及其它参与转换的字段。读回日志本身不足以判定 TBI 由硬件还是固件强制。
未发现现有 `0x436` 匹配时，驱动在上下文就绪后先写空闲组的 S2CR，再用有效 SMR
发布精确匹配。这与 Linux 在未启用扩展 ID 时的写入顺序一致。

上下文配置失败且尚未发布流时，驱动隔离受影响的银行，清理过程跳过该银行的寄存器。在尝试写入
TTBR0 前失败时，清理释放 DMA 内存和软件流组占用。若硬件可能已获得页表指针，清理返回
错误并保留资源。已发布的路由卸载时先恢复原流选择，再停用本系统分配的上下文并同步
TLB，然后回收 DMA 内存。上下文银行在分配时没有现有流引用，卸载后保持 S1 配置且
翻译关闭。这样回收过程无需回写固件留下的 CBAR 类型，下一次分配会配置新页表。

## 验证与排障

- 构建成功，核对了 ELF 物理入口、GPT/ESP 和 ESP 中的 ARM64 EFI 程序。
- QEMU/AAVMF 在默认机型上拒绝该 EFI。在模拟 SKU 2036 时，原镜像完成
  GOP 交接和 ExitBootServices，内核通过 GOP 显示启动横幅。QEMU 的 GICv3
  地址不同，原镜像随后报告 GIC 超时。
- 使用 QEMU GIC 基址、PL011 串口和 QEMU PSCI 约定的测试构建进入了
  BusyBox，运行 `uname -m` 返回 `aarch64`，并完成 `sleep 1`。
- 首次真机启动在屏幕上出现 kernel oops 和 panic，随后重启。EFI 日志记录
  GOP 扫描区从 `0xe4800000` 开始，大小为 `0xd80000` 字节。
- 诊断版在 panic 后停机以保留屏幕，并在地址异常中输出 `ESR_EL1`。
  第二轮真机屏显记录的故障地址 `0x8017000184` 对应 `GICD_ICENABLER1`。
  对应内核在 `0x80a0633de0` 发出了 `str w2, [x0], #4`。带地址回写的
  指令会让 EL2 缺少二阶段 MMIO 仿真所需的指令综合信息。GICv3 初始化和
  IRQ 操作现统一使用不回写地址的单寄存器读写指令。
  [Arm ESR_EL2 说明](https://documentation-service.arm.com/static/649ae5b238511951cb799288)
- 使用 QEMU GIC 地址和 PL011 串口的测试构建在本机 KVM 和 QEMU TCG 中均完成
  GIC 初始化、进入 BusyBox 并完成 `sleep 1`。仅恢复 `GICD_ICENABLER` 的写回
  指令后，KVM 在 QEMU 的对应寄存器地址 `0x8008000184` 重现 Oops。
- 第三轮真机启动运行到 BusyBox RAMFS，屏幕启动报告显示留存记录中错误为 0。
  当时的构建缺少键盘驱动，整屏重画导致滚动慢。
- 后续构建在本机 KVM 和 QEMU TCG 的高地址 GOP 扫描区验证了 90 行滚动。
  模拟 GENI FIFO 的协议测试覆盖了 CRC、HID 描述符、订阅、重复帧和 TTY 按键。
  该构建随后通过内置键盘和滚动的真机测试。
- 使用 QEMU 的 GIC、PL011 和 VirtIO 输入资源，在 KVM 和 TCG 中均验证了
  GOP 扫描输出、键盘和鼠标移动、切换颜色以及退出后恢复 BusyBox。
- GUI 测试使用本机 Linux 导出的触摸屏报告描述符，覆盖触点槽位、重排和抬起、
  损坏报告及队列溢出。GENI FIFO 模拟覆盖 repeated START、838 字节读取、NACK
  和超时中止。用户随后在 Surface 上完成 `gui-test` 验收。
- 模拟 SMMU 和 GPIO 寄存器验证了 USB 直通路由识别、冲突拒绝、合盖去抖和
  evdev 事件。模拟 SAM UART 验证了 RTC 读取和原键盘协议。用 QEMU xHCI
  寄存器窗口分别在 KVM 和 TCG 验证了平台绑定、USB HID 枚举和 BOT 扇区读写。
  KVM 中也验证了原 PCI xHCI 路径，以及 AArch64 内嵌 PCI NVMe 驱动的扇区读写。
  KVM 以模拟板级资源验证了 xHCI 中断、EFI 映射 2 GiB 高位内存、USB 上的
  ext4 挂载，以及完整 XFCE 镜像经 GOP/KMS 输出桌面。模拟 USB 键鼠打开并聚焦
  桌面终端，成功输入并执行了命令。
- KVM 和 TCG 验证了外设界面自动启动、USB 首扇区读取、模拟合盖和开盖的计数、
  模拟 RTC 的来源与时间显示，以及按 `Esc` 回到可用的 BusyBox。
- Surface 真机验收中，用户反馈合盖和 RTC 正常，USB-A 读盘未通过。
- 使用真机报告的 SMMU 标识和控制值测试了独立路由、寄存器拒写和撤销失败时
  保留 DMA 内存。KVM 和 TCG 在模拟寄存器和 xHCI 条件下验证了 USB 键盘与
  存储读写。固件是否接受这条新路由仍需 Surface 真机确认。
- 使用真机报告的精确路由测试了上下文切换和恢复。模拟中检查了共享旧上下文、
  拒绝有通配或重叠的匹配，以及拒绝在准备期间发生变化的路由。
- 真机错误 `-19` 源于板级资源仍只声明了 4 KiB。回归测试复现了窗口不足，并用
  正式板级资源和真机寄存器值跑过 DWC3/SMMU 探测、USB 键盘和 BOT 读写。
- 真机随后报告 USB xHCI 主控绑定以及触控板 SID `0x436` 的 CB4 TCR2 读回失败。
  KVM 和 TCG 分别注入了相同阶段的拒写，验证清理期间没有后续 SMMU 读写、系统
  继续加载 `/bin/init`、D/T 诊断页可用、模拟 USB BOT 仍能读写。主机侧测试另验证了
  TCR2 保留位差异可以通过、拒写银行隔离、TTBR0 写入未确认时保留 DMA 存储，以及
  已切换流的原始银行在第二个流配置和独立卸载期间受到保护。
  两种模拟器的成功对照中，GPI 环使用银行 4，QUP 有效载荷使用银行 5，
  SPI-HID 描述符、多指报告及按键通过模拟设备测试。
- 下一轮真机确认 USB-A 工作，触控板报告 `0x436` 无既有匹配，且 CB4 TCR2
  读回 `0x38072`。主机回归覆盖该读回值下的新建路由和卸载，并验证 AS、PASize
  或 SEP 同时读回错误时仍拒绝发布流。KVM 和 TCG 注入该读回值，按驱动新建的
  路由和页表访问 GPI 环与 QUP 有效载荷，均通过模拟触控板描述符、多指报告、点击
  及 USB BOT 读写。
- TCR2 修正版在真机建立了两条 DMA 路由并读到了 `045e:0c77` 的 HID 描述符。
  重启异常的地址 `0x815001014` 落在 Apps SMMU 上下文银行 5 的 CBAR，回溯
  落在有效载荷路由的上下文恢复路径。主机回归覆盖 CBAR 回写拒绝和 TLB 同步失败，
  后者保留 DMA 存储供重试。热图输入回归使用本机 HID 描述符及合成的 IPTS 报告，
  覆盖分片、方向元数据、坐标、触点追踪、按下后抬指和松开按键。
  KVM 和 TCG 均完成了 GUI 光标移动、模拟 USB BOT 读写、路由撤销及系统复位。
  用户随后确认 Surface 真机的触控板和重启均正常。
- 更新后的桌面镜像在 KVM 中从 USB 的 ext4 分区进入 XFCE，并从专用日志分区启动
  持久日志。合成热图经过 Surface SPI-HID 驱动到达 labwc，XFCE 终端接收 USB
  键盘输入并执行命令。无线探测另行验证了冷态时跳过控制器和已上电时读取状态。
- 真机黑屏时，从试启动介质读取 `/A20OS/boot.log`，记录最后一条
  `STAGE` 或 `FAIL`。遇到 `[PANIC] halted` 时保留完整屏幕照片，尤其是
  异常前最后一行、`ESR_EL1`、故障地址和程序计数器。

## WCN7850 无线移植

Surface Laptop 7 的两条无线通路共用 WCN7850 电源。板级设备树用 GPIO214
开启 3.3 V 上游电源，固定 0.95 V 和 1.9 V 支路接在它之后，1.8 V I/O
来自 PMIC 的常开 L15B。GPIO117 和 GPIO116 分别开启 WLAN 和蓝牙。
Linux 的 `pwrseq-qcom-wcn` 管理共用供电及独立开启线，并在开启后等待 50 ms。
[Linux WCN 电源时序](https://github.com/torvalds/linux/blob/master/drivers/power/sequencing/pwrseq-qcom-wcn.c)

- **Wi-Fi。** 本机 Linux 枚举 `0004:01:00.0` 为 `17cb:1107`，协商 Gen3 ×2，
  分配 2 MiB 的 64-bit BAR0 和 16 个 MSI。普通 EL1 启动由固件管理 PCIe DMA，
  Linux 使用设备可访问的物理地址。Linux 的 EL2 设备树才启用 `0x15400000`
  的 PCIe SMMUv3，并把该端点映射到 Stream ID `0x40100`。
  板载 USB-A 和触控板使用独立的 Apps SMMU。
- **蓝牙。** 本机使用 QUP1 SE6 的 GENI UART14，GPIO56–59 承载 CTS、RTS、
  TX 和 RX。Linux 查询 SoC 版本后切换到最多 3.2 Mbaud，加载 `qca/hmtbtfw20.tlv`
  和 `qca/hmtnv20.bin`，然后启用 HCI 和带内休眠握手。A20OS 目前检查 UART14
  时钟、微码协议及 FIFO 能力。配对和连接需要随后实现 HCI 传输及上层接口。

本机 Linux 的 Wi-Fi 初始化顺序如下。

1. `pcie-qcom` 拉低 PERST#，开启 GCC 及 RPMh 供电、时钟和互连票，初始化
   PARF 根端口及两通道 QMP PHY。`pwrseq-qcom-wcn` 开启共用供电和 WLAN_EN。
   解除 PERST# 后启动 LTSSM，以 PCIe capability 的 DLLLA 确认数据链路。
2. DesignWare 以 CFG0 iATU 窗口发现端点，PCI 层分配桥窗口、BAR0 和 MSI。
   Linux EL2 配置由 PCIe SMMUv3 提供 DMA 翻译；EL1 成功启动记录用于对照 MSI 数量和固件状态。
3. `ath12k` 根据硬件修订选择 WCN7850 hw2.0，复位无线芯片，下载固件时暂停 ASPM。
   MHI 通过 BHI 下载前 512 KiB，随后以 BHIE 传输完整 `amss.bin`，建立命令、事件
   和数据环。QRTR/QMI 协商内存、板级校准数据及 `m3.bin`。运行记录中的固件
   build ID 以 `WLAN.HMT.1.1.c7-00108` 开头。
4. CE/HTC/WMI 接入无线控制面，DP 接入帧收发，mac80211 才能发起扫描、关联和密钥
   安装。本机 Linux 针对 Romulus13 跳过了持续断言的板载硬件 rfkill 输入。

A20OS 默认读取 `[SURFACE-WCN]` 电源、复位和 PCIe4 交接状态。电源、PHY 和
PIPE 时钟可用时，驱动通过 CFG0 验证设备身份、类型、MSI capability 和 BAR0，
读取 MHI/BHI 执行环境。它复用匹配的 iATU 窗口，或短时借用禁用窗口并逐项读回。
可用 `a20.surface.radio=off` 跳过探测。

Surface 使用 `generic` 驱动部署。启动盘所需的 USB-A、xHCI、USB 类驱动和
恢复键盘通过 `/boot/drivers` 加载。桌面镜像从根分区的 `/lib/drivers`
加载触控板、触摸屏、合盖开关和 WCN7850。UEFI GOP 帧缓冲、共享时钟和
启动盘 DMA 所需的 Apps SMMU 服务保留在内核中。

`WIFI_WCN7850=1`（实例中为 `kernel.wifi_wcn7850=true`）启用无线固件启动。
OpenRC 从 `/lib/drivers/wcn7850-station.a20drv` 执行用户态连接服务。
`a20.surface.wifi=off` 可跳过无线固件启动，`a20.surface.radio=off` 可跳过
无线设备探测。驱动先从桌面分区 `/lib/firmware/ath12k/WCN7850/hw2.0/`
读取 AMSS、M3、板级数据及 PHY 表，再开始供电和 MHI 启动。
构建完整桌面镜像时用 `SURFACE_WCN_FIRMWARE_ROOT` 指定 linux-firmware
检出目录，并在需要时用 `SURFACE_WCN_BOARD_DATA` 指定含 Surface 校准条目的
`board-2.bin`。

PCIe SMMUv3 的 ID 寄存器可访问时，驱动接管控制器，
为 `0x40100` 建立独立 8 MiB DMA 区。若首次读取 ID 时固件拒绝访问，则按
固件管理 DMA 的路径分配低于 4 GiB 的连续页，并将分配器返回的物理地址用作设备总线地址。
此路径没有安装或读回该 SID 的页表。EL1 真机已通过 BHI、BHIE 和双向 QMI，
这些结果验证了该次传输；固件对其他页的翻译仍需按实际 DMA 操作核实。
两种路径都将各自的 DMA 基址传给 MHI 及其事件和传输环。
在 PCIe4 根端口由平台初始化的条件下，它执行网卡端的
GPIO 供电及 PERST# 时序，按需训练链路、分配总线和 64 位 BAR0，以 BHI 和
BHIE 下载固件，然后等待 AMSS/M0。随后以命令完成事件启动 MHI 通道 20 和 21，
以 64 项传输环承载 IPCR。单个 workqueue 串行轮询控制及数据事件，发送保持一个
在途报文，接收缓冲区在消费者返回后重新投递。事件和传输描述符均验证地址、长度和
完成码。设备唤醒 doorbell 在此阶段保持断言。

启动路径在 PERST# 保持有效期间处理根端口残留的链路 flush。控制器报告事务已
清空后才清除 flush。每次接管都在解除 PERST# 前重新初始化根端口和 PHY，并按
设备树给两条 Gen3 通道下发
均衡 preset，启动链路训练前设置 Qualcomm 的 Gen3 均衡参数。读取网卡 PCI 配置
空间后，先停用继承的 bus mastering 和 MSI，等待未完成请求结束并确认网卡进入
D0，再配置桥窗口和 BAR0。经过 PERST# 且处于 PBL 的冷启动端点在芯片复位前启用
bus mastering。MHI 复位后，驱动启用端点的 16 条 MSI。A20OS 使用 DesignWare 根端口的
内部 MSI 接收器，并屏蔽向 CPU 的中断投递，MHI 仍轮询事件环。
若该接收器不可用，驱动会先撤销已设置的 MSI，再通过事件环轮询继续启动。
退出时先停用端点 MSI，再确认事务结束并释放 DMA。
驱动可改配这个独占根端口的一条同类 iATU 路由，退出时恢复原窗口，网卡的
bus mastering 和中断保持关闭。固件管理 DMA 和 A20OS 配置 SMMUv3 两种启动
路径均使用同一套芯片复位及 CE/DP 寄存器访问。

MHI 在进入 M0 时保持设备唤醒。设备进入 M1/M2 后，驱动按 MHI 状态机唤醒设备，
恢复 M0 时重新通知仍有待处理工作的队列。普通带宽通知保持当前 PCIe 协商结果，
固件崩溃事件触发驱动恢复。

BHIE 保留 doorbell 的控制位，并等待与发送前不同的完成状态。MHI 软复位超时后，
驱动可拉低 PERST#，等待 PCIe 链路断开和 Qualcomm 根端口确认事务已清空，再释放
DMA 和恢复根端口配置。缺少这些硬件确认时保留 DMA。

QRTR 处理 v1、v2 报头、HELLO、服务广播、删除及确认接收的流控响应。它向发送
HELLO 的相邻路由器单独回复，并丢弃无法解析的数据报。发现 WLFW
v1 instance 1 时记录远端 node/port。控制报文通过有界队列等待 MHI 发送完成，
允许事件消费与发送进度独立推进。WLFW 服务出现后，QMI 查询 PHY 能力并注册
固件通知。响应按事务编号、消息编号和对端地址匹配，发送背压保留原事务，超时
从实际发送时刻计算。PHY 查询按 Linux 的行为允许回退为两个 radio，通知注册
失败则停止启动。内存请求支持最多 52 个段、每段最多两个配置，完整解析成功后
才发布请求。收到请求后，为 Linux 支持的 DDR、M3 dump、校准、分页和 LPASS 内存
分配独立 DMA 区，以 QMI `RESPOND_MEM` 回传精确长度和地址。接管 SMMUv3 时，
物理块通过独立 IOVA 拼接，新增映射完成 TLB 失效后才对固件发布。
固件管理 DMA 时，每段分配一块物理连续内存。未支持的内存类型按 Linux
行为回传空地址和原请求长度。超过 2 MiB 的内存段因分配失败时，驱动撤销本次尚未
公布的分配，并通过空的 RESPOND_MEM 请求让固件改用较小的内存段。若无法确认
SMMU 失效操作完成，则保留底层内存并停止启动。

通知注册完成后，从相同固件目录加载 `board-2.bin` 和 `m3.bin`。M3 镜像复制到
新增的独立 DMA 区，随后发送主机能力请求。当前使用内存模式 0，声明板级数据及
M3 下载能力，关闭 MLO 和动态 DDR。收到内存就绪通知后查询 target capability，
用 PCI 子系统 ID、芯片 ID 和固件板号精确选择 `board-2.bin` 项，并选择
`bus=pci` 监管数据。容器解析检查两层 IE 长度及四字节填充，输出借用已保留的
固件文件。先下载监管数据，再下载板级数据，每段均等待 QMI 成功响应后推进，
最后以 M3_INFO 发送镜像的 DMA 地址和实际长度，记录固件就绪通知。

收到固件就绪通知且 M3_INFO 成功后，为主机 CE 队列分配一块独立的 2 MiB DMA
映射。WCN7850 的 CE0/3/4 使用 16/32/2048 项发送环，CE1/2 使用 512/64 项
缓冲区环及完成环。实际队列及数据占用 1,850,048 字节。七个 CE 指针与二十一个 DP 指针
作为 shadow-v3 配置发送给固件；目标端九条 CE 管道与十四条服务映射按本机
Linux `wifi7/ce.c` 编码，CE9–11 保留给 MHI。QMI 依次发送 WLAN_INI、WLAN_CFG
和 NORMAL 模式请求，每一步等待成功响应后推进。

随后初始化主机 CE 寄存器并轮询完成指针。WCN7850 使用 BAR0 `0x310c` 选择的
动态窗口，保留已有静态窗口位；不使用 QCN9274 的静态窗口布局。队列检查设备
返回的指针范围、步长、完成数量及包长，发送描述符携带 HTC endpoint 元数据。
接收缓冲区按实际投递顺序复用，完成项由硬件单独写入，CPU 通过推进尾指针消费，
避免非一致缓存上清空单项时覆盖同缓存行的其它设备更新。CE/DP 保持设备唤醒，
通过串行 workqueue 轮询队列，不向固件发布 CE/DP 的 MSI 地址。

HTC 等待 READY，连接 HTT 与单个 WMI 控制服务，最后发送 SETUP_COMPLETE_EX。
WMI 发送按固件返回的 credit size 扣减信用，接收 trailer 后返还；HTT 按 Linux
连接标志关闭信用流控。接收检查 endpoint、服务对应的 CE、控制响应身份及 trailer
长度，不协商报文合并。

WMI 控制面解析 SERVICE_AVAILABLE、SERVICE_READY、SERVICE_READY_EXT 和 EXT2。
基础服务位图按每个 LE32 四个有效位展开，扩展服务位图按完整 LE32 展开。扩展能力
保留最多八个硬件模式、十六条 PHY 能力和四条监管硬件能力，校验模式与 PHY 对应
关系、监管 PHY 身份及嵌套 TLV 边界。整条事件解析成功后才更新状态。固件声明
EXT2 时，必须收到 EXT2 才能完成能力阶段。

INIT 编码按 Linux WCN7850 单 pdev 配置：四个 vdev、十六个 peer、三十二个 TID，
无 WMI host-memory chunks，无 INIT 内的硬件模式切换数组。metadata 版本根据
服务位和 EXT2 能力选择；服务 281 存在时声明 REG_CC_EXT，用户态同时支持
旧版及扩展监管事件；尚未实现的 WDS NULL 主机能力不对固件声明。发送受 HTC 信用背压约束，成功后才开始等待统一 READY 的十秒超时。统一
READY 检查固件状态并取得卡的永久 MAC，不生成随机替代地址。

QMI target capability 的设备内存 TLV 按四项固定数组解析，检查地址加长度溢出。
CMEM 只授权主 cookie 表所需的 4 KiB 设备地址范围，不把固件返回值作为主机物理
地址使用。按 Linux 默认模式准备 280 个 secondary-table 页面，容纳 131,072 个
TX 和 12,288 个 RX 描述符编号。驱动在发布主机 DP 队列前记录 REO/WBM 转换位，
只写入并读回这 280 个页面对应的 primary-table 项。表中发布带类型、
编号和 generation 的不透明 token，完成处理不得直接解引用设备返回的内核指针，
还必须核对主机保存的在途状态。REO/WBM cookie 转换在 WMI 能力阶段完成后开启。

DP 初始化准备二十一个 common/REO 队列、32,768 个 128 字节 link descriptor，
以及后续由 HTT 配置的 PMAC RX 队列。两次真机启动的日志均记录 DP DMA 为
9,655,424 字节。驱动在建立环时一并预留 557,056 字节的 REO peer 队列，避免
关联时再申请连续 DMA 内存。A20OS 接管 SMMUv3 时用 IOVA 拼接物理块，固件管理 DMA 时
分配连续物理页，两条路径均在端点停止后释放内存。队列启动还设置 REO
路由/超时和三十二张完整 DSCP-TID 表。完成队列与 cookie 资源准备后，运行路径
会发送 WMI INIT 并等待统一 READY。随后按 Linux 顺序设置 DBS 模式、协商 HTT
版本并交接四个 PMAC 队列和两组 WCN7850 RX filter。RX pool 提供 12,288 个
2 KiB 缓冲区，完成后核对 cookie、generation、实际 IOVA 和在途状态，再回收。
TCL native-WiFi 发送与 WMI 管理帧发送共用 512 个受控缓冲区，并分别处理 WBM
和 WMI 完成通知。

HTT peer-map 后设置默认路由，从预留区取得队列空间并向固件提交十七条 REO 接收队列，完成后才通知
连接服务 peer-ready。重新出现的 peer 使用新队列内存；UNMAP 不作为 REO cache
已停止访问旧队列的证明，旧 backing 保留到 PCIe/domain 退出。此初始配置遵循
Linux 的 BA window=1。协商聚合后的窗口更新及完成通知见下文，PN 重放检查由用户态连接层执行。

`/dev/wcn7850` 是初始命名空间 CAP_SYS_RAWIO 所有者独占的复制接口，提供 WMI、
无线帧、发送完成和 Ethernet 报文队列，不导出 DMA 或 MMIO 映射。只有固件/HTT/TX
初始化完成才开放它；网络 carrier 由认证完成后的连接服务提交。数据队列保留控制
事件空间，可靠事件溢出时撤下 carrier。服务异常退出后不允许新进程继承旧 peer/key
状态，当前需重启无线硬件才能重新打开。只查询 INFO、没有提交固件命令的所有者
退出后可以重新打开。启动阶段各 PHY 的监管事件保留到服务打开设备，避免丢失
先于用户态启动到达的信道规则。

连接层复用 Legion 已固定的 AirPort_RTW89 station/crypto 实现，避免重新编写
WPA2/WPA3 协议。`tools/drivers/build_wifi_station.py` 可将该实现的通用
cfg80211/mac80211、MLME、数据封装及认证算法编译为 AArch64 用户态 archive，
不编译 Realtek PCI/PHY 驱动，不把 GPL 对象链接进内核。该 archive 已用本项目
AArch64 musl 构建；增加 `--radio wcn7850` 会链接独立的 `wcn7850d`。WCN 适配层
提供 ieee80211_ops，管理接口/信道、peer、密钥、发送队列和固件确认。它保留
Legion 的 MLME/WPA2/WPA3 实现和软件 PN 检查，通过同一桌面控制协议和 DHCP
脚本接入系统。数据发送与收包不阻塞固件事件线程，WMI 提交结果与空中 ACK
分别处理；firmware key-complete 确认成功后才允许认证流程继续。

当前适配层从固件选定 DBS 模式读取各频段能力，支持单流 HT、VHT 和 HE，
以及 20、40、80 MHz 信道和旧式热点回退。扫描信道按固件旧版/扩展监管
事件生成，保留功率、被动扫描和 DFS 限制。WMI 扫描列表每批最多 58 个信道，
后续批次追加；列表采用半 dB 功率和天线增益单位，DFS 信道强制被动扫描。
扩展规则按接入点的室内、标准功率、甚低功率类型保留对应的默认客户端限值，
包括有符号的功率谱密度。6 GHz 信道同时受选定 PHY 的频率范围和固件监管限制，
扫描保持被动，并标记首选扫描信道。当前连接支持室内低功率热点的 20、40、80 MHz
HE、WPA3 SAE H2E 和必选 PMF。启动 vdev 后、发送认证帧前，驱动将热点的发射功率
通告与固件规则合并，通过 WMI 对每个 20 MHz 段下发功率谱密度和总 EIRP 上限，或在
只有 EIRP 限制时按带宽下发。模拟测试覆盖功率命令顺序、三种带宽及双向收发，
标准功率和甚低功率 AP、真机 6 GHz 收发仍待完成或验收。
运行中规则改变会撤下 carrier 并退出服务；驱动等待旧服务关闭，再停止 DMA、
重置网卡并重新建立连接代次。
运行中直接更新监管规则仍待实现。AArch64 虚拟机使用同一 native 网络栈
运行 BusyBox DHCP 和 Wi-Fi 租约脚本，已获取地址、安装默认路由并完成 DNS
解析和带证书校验的 HTTPS 请求。测试同时验证等待中的 AF_PACKET poll
能被 DHCP 应答唤醒。

无线服务退出或可靠事件队列溢出后，旧连接的 peer、密钥及未完成发送不交给
新进程。驱动先复位 MHI、关闭 bus mastering、撤销 SMMU DMA，再撤回时钟和
恢复 GPIO；完整停止成功且旧文件关闭后，清空旧监管缓存、事件及协议状态，
重新执行芯片复位与固件加载。停止失败会保留资源并拒绝重用；启动错误最多
自动重试三次，达到可用状态后重置计数。固件文件引用跨重启复用，避免泄漏。
`tools/drivers/test_wcn7850_service.py` 对实际 broker 执行 ASan/UBSan 测试，
覆盖只读打开后重开、脏连接关闭、旧 owner 错误隔离、队列溢出以及监管缓存
更新；物理网卡的自动恢复仍需真机验收。

扫描达到 22 秒主机期限后，通过 WMI `STOP_SCAN` 取消当前 scan ID，最多等待
3 秒的对应完成事件。只收到命令提交确认不代表扫描引擎已经停止；缺失完成
事件或传输错误会将适配器置为错误状态，撤下 carrier 并退出服务，交由驱动
重新加载固件。连接热点和关闭服务前也会取消仍在运行的扫描。普通认证错误
保留重试能力，不触发硬件重置。新增模拟用例执行真实 station adapter，覆盖
取消后重扫、取消确认缺失、WPA2 GTK 换槽与同槽替换、组播 PN 重放过滤以及
重新关联后的 PN 序列重置；publisher 用例直接执行实际服务函数，检查错误后
退出与 carrier 撤回。这些检查不验证实体射频或硬件 CCMP 运算。

传输层只在单次设备写入时持有锁。控制队列满时，提交线程释放锁后重试，
已完成认证的 Ethernet 收包可以独立写回内核。模拟 AP 测试在控制命令持续
遭遇队列拥塞时验证了双向数据路径。

WPA3 的 SAE hunting-and-pecking 与 hash-to-element 均增加了实际 station/MLME
集成用例，模拟 AP 使用独立 SAE 会话并验证 PMK 派生后的 AES-CMAC EAPOL
握手、PTK/GTK、收发、密钥轮换与重新连接。WPA2 required-PMF 也执行相同的
管理帧用例。WCN WMI 受保护管理帧在 status 成功时已经由硬件解密；适配层
将其标记为 decrypted，并保留 IV/MIC 供 Legion 检查 PN。非零 status（包括
CRC、decrypt、MIC 错误）仍直接丢弃，不能用 Protected 位绕过错误检查。

Legion 的 robust management TX 已在软件完成 CCMP，而 WCN 的 WMI TX 需要
明文、生成的 IV 和 MIC 尾部空间。适配层用当前 PTK 验证并还原自己的 CCMP
帧、保留 IV/PN、清零 MIC 空间，再交给固件执行一次加密，避免重复加密。
测试验证了固件已解密的 SA Query、重复 PN、失败 status，以及未保护 deauth
触发受保护 SA Query 的双向流程。修改前用例因收不到 SA Query 响应失败，
修改后 WPA2-PMF、WPA3-SAE、WPA3-H2E 均通过。真机固件加密和热点
兼容性仍需验证。

组播管理帧通过 BIP-CMAC-128 验证。管理密钥从通过 EAPOL MIC 检查并解包的
Key Data 提取，在 PTK/GTK 之后通过 WMI AES-CMAC 安装。用户态保留两个
IGTK 槽及独立 IPN，重复安装同一密钥时不降低 IPN。收到完整 MMIE 后核对
来源、MIC 和 IPN，通过后才交给 MLME 处理。也支持只更新管理密钥的握手，
断开时删除固件密钥并擦除内存中的密钥。WCN 构建从固定 Legion 版本生成
自己的 MLME 编译副本，加入上述连接和清理调用。原有 Legion 构建仍使用
固定上游源码。

测试覆盖了 WPA3 缺少 IGTK 时拒绝连接，WMI 管理密钥安装和删除，管理密钥
轮换及重复更新，旧序号和错误 MIC 的拒绝，以及通过认证的组播断开帧。
BIP-CMAC 单元测试使用独立计算的向量，并检查重复安装不能重置 IPN。

RX BlockAck 的控制链路新增 copy-only `A20_WCN_REORDER`：请求只含 peer ID、
代次、TID、BA window 和 SSN，内核从已公布 peer 的私有 REO 队列推导 DMA
地址。64/256 窗口复用启动时预留的 512 字节 QoS queue descriptor，通过
Linux wifi7 HAL 的 TLV64 `UPDATE_RX_QUEUE` 修改缓存中的窗口，禁止直接重写
正在被硬件使用的 descriptor。STOP 将 QoS window 编码恢复为二且不更新 SSN。

broker 在对应 REO status 成功前不向用户态返回完成。错误 status、未知/重复
命令编号或两秒内没有确认会撤下设备并保留停止前的 DMA 资源；旧 peer 代次、
超出 256 的窗口和命令编号耗尽会被拒绝。用户态同步 transport 与 ampdu RX
start/stop callback 已接入该命令；TX 聚合如 Linux 一样留给固件。硬件模型
直接执行实际 REO 模块，验证 TLV 布局、状态关联、背压、超时与旧队列保留；
broker 模型验证确认前不发 RESULT，实际 AArch64 transport 模型验证异步结果
与 ESTALE 错误传递。HT20 集成用例验证了固件信道模式、单流 MCS、关联、ADDBA
确认、加密以太网收发和退出时撤销 BA 窗口。真实 REO 重排与空中速率仍需真机验证。

WCN 将 A-MSDU 拆成多个 RX 描述符，Legion 的数据路径则对每个 MPDU 执行一次
CCMP 序号检查。内核把 REO 的起止标记和逐队列序号传给用户态，用户态核对描述符
连续性、对端、连接代次、帧序号和 CCMP PN，完整收齐后重新组装为一个 A-MSDU。
测试使用实际 Legion 接收代码验证两个子帧分别交付、重复 PN 被丢弃，以及缺失
描述符或旧连接尾帧无法完成聚合。跨两个 DMA 缓冲区的 MSDU 从首缓冲区取
MPDU_START，从尾缓冲区取 MSDU_END。接收测试覆盖重组、首缓冲区复用、
长度上限及跨队列或跨对端的片段拒绝。

选择带宽前检查固件监管规则覆盖整段频谱，并合并各子信道的功率、天线和
DFS 限制。连接库使用按这些规则缩窄后的操作信息，扫描缓存保留热点原始
信息。模拟热点测试了 VHT、HE 在 20、40、80 MHz 的信道及关联编码，
包括 VHT 收发速率方向、HE MCS/PPE、聚合确认、密钥更新和重连。更宽
带宽、多空间流和 Wi‑Fi 7 超出这些用例的范围。6 GHz HE 单独使用模拟 AP 验证。

用户态 WMI 编码模块已提供接口创建、信道列表、扫描、peer 创建/参数、vdev
启动/停止及 CCMP/管理密钥配置，已由上述服务调用。帧适配模块
将 WCN native-WiFi 格式转换成 Legion 接收代码要求的 QoS/CCMP PN/MIC/FCS
布局；MIC/FCS 预留空间仅代表硬件已验证并移除的字段，不冒充软件验签。当前数据
解密适配支持 CCMP128，保留 Legion 的软件 PN 检查，未声明硬件已验证 PN。

启动出错或退出时先复位 MHI，关闭 PCI bus mastering，再停止 SMMUv3 并恢复
桥、BAR、iATU 和 GPIO。无法确认退出时保留资源供驱动核心重试。停用 PCIe SMMUv3
后继续拦截未经转换的 DMA。原生 PCIe 消费者启动前，板级 transport 先按 Linux
复位流程接管 UEFI 的 PCIe SMMUv3：设置 GBPA ABORT、停用旧中断并同步 CR0ACK，
再替换旧表和队列；普通 domain attach 仍拒绝已启用的控制器。

冷启动路径现包含 APPS RSC DRV2 的有界 active TCS 请求、AOP command DB
查询、PHY 供电及其父电源、CX nominal/XO 票、GCC GDSC/RCG/branch、TCSR
参考时钟和 gen3x2 QMP 两条 lane 初始化。已初始化且状态正常的 PHY 保留配置。
PHY 设置以独立许可的数据文件 `wcn7850-phy.bin` 安装到桌面根分区的固件目录，由内核
校验寄存器范围后读取；GPL 表及版权声明不作为内核 C 对象链接。共享电源票
按 boot scope 保留，不实现系统 suspend 的 sleep/wake 票更新。冷根端口设置
双 lane、Gen3、DLL 和桥类型，BAR 校验排除固定属性位。

PID1 在进入 distro 前同时支持 WCN 和 Legion 的服务复制，OpenRC 选择已安装的
服务。`tools/drivers/package_surface_wifi.py` 为脱离挂载的 ext4 镜像补齐 amss、m3、
board-2、版权声明和启动服务，并逐个读回比对。

### 硬件模型和协议回归

QEMU PCIe DMA 测试验证 SMMUv3 映射与拒绝策略，MHI 模型测试验证寄存器时序。
IPCR 模型测试覆盖 300 次双向报文、传输环和事件环回绕、接收背压、命令完成以及
非法事件指针。QRTR 模型测试覆盖两版报头、服务身份、流控、控制队列回绕和溢出。
QMI 模型测试覆盖 PHY 和通知注册请求、匹配响应、发送背压、超时、服务重启后的
过期响应、重复 TLV、截断报文及内存请求的失败原子性。
QMI DMA 集成测试将实际响应中的 IOVA 交给 QEMU PCIe EDU 执行双向 DMA，验证
精确长度和地址、跨物理块映射、命令队列回绕、分配失败和失效操作失败时保留内存。
校准模型测试用本机 `board-2.bin` 验证精确身份选择、148 个下载段的逐字节内容、
失败响应不推进下载、M3_INFO 和固件就绪通知。本机 M3 镜像还通过了实际 QEMU
PCIe DMA 读取测试。
CE 模型测试覆盖动态窗口回读、七条环的寄存器布局、400 次发送、1,400 次接收、
缓冲区复用、背压，以及指针或 MMIO 错误后拒绝继续运行。HTC 模型测试覆盖完整
控制握手、错误响应不推进、信用返还与发送回滚、接收通路和 trailer 边界、等待
超时；两组测试通过 AddressSanitizer/UndefinedBehaviorSanitizer。新增 CPU DMA
读取接口通过 QEMU EDU 的实际写入及跨物理块读取验证。
WMI 模型从本机 Linux 原始头文件生成独立 ABI fixture，并直接编译 Linux 的
WCN7850 资源初始化和复制函数，验证十六组 RF-chain/metadata 配置的完整资源 TLV
逐字节一致。测试覆盖服务位图、模式/PHY/监管能力、EXT2 门限、INIT 背压与等待、
READY 状态和 MAC。AddressSanitizer/UndefinedBehaviorSanitizer 下的两万条变异
能力报文验证解析边界和错误时不发布部分状态；这些是协议模型证据，不是联网证据。
Cookie/DP 模型验证固定 QMI 设备内存数组、CMEM 边界、primary/secondary 表布局、
token 类型与编号检查、二十一个 SRNG、四个 PMAC 资源、idle link list、REO command
编号、全部 DSCP 表及部分启动失败后的资源保留。模型尚未模拟 WCN7850 实体 DMA
引擎，也不作为实际热点扫描或联网证据。
HTT/RX/TX/REO 模型进一步覆盖版本超时和背压、缓冲区投递及回收、真实发送
描述符、管理帧完成、重复完成拒绝、peer 重映射及十七条队列配置。common SRNG
操作验证六百次发送和两千五百次接收的回绕。另一个 AArch64 musl 程序在 QEMU
用户态中把 WCN native-WiFi 报文送入未修改的 Legion station archive，验证输出
Ethernet 内容完整、CCMP PN 保留、重放被拒绝、新 PN 被接受及解密失败被丢弃。
该程序不使用网卡，不代表已完成真实认证或网络收发。

`tools/drivers/test_wcn7850_station.py` 可复现用户态集成测试，输入为带
`--radio wcn7850` 的构建目录。它核对实际链接对象和 archive 的哈希，用同一组
AArch64 对象在 QEMU 用户态运行扫描/开放网关联、WPA2 四次握手、双向 Ethernet
和退出流程。模拟 AP 独立核对 EAPOL MIC、PTK/GTK 及固件密钥完成通知，另测
PN 重放和监管报文截断/边界；这些验证的是实际连接服务与库的配合，不是实体
WCN7850 的射频、CCMP 硬件运算或 Internet 访问。

### 复现平台初始化检查

在主机上运行平台回归：

```sh
python3 tools/drivers/test_wcn7850_platform.py \
  --linux-source ~/sl7-linux/linux-upstream \
  --out build/evidence/surface-laptop-7/wifi-runtime/platform-regressions
```

该测试核对 Linux gen3x2 的 109 次寄存器写入、UEFI 交接后重建 PHY 及部分初始化退出；
还在真实 QEMU SMMUv3 上验证启用状态的固件交接、双向 DMA、请求者隔离和范围限制。
PID1 验证直接执行实际复制函数，分别检查 WCN 和 Legion 的服务及桌面工具，
宿主 mount/chroot/exec/reboot 均被替换为测试边界。

WCN 上电前还执行芯片内的启动复位，顺序与 Linux `ath12k_pci_sw_reset()` 对齐：
恢复 endpoint LTSSM、启用 hot-reset 路径、清除遗留中断和四个 vector 寄存器，
清除 Q6 warm entry 后触发 SoC global reset，最后恢复动态 BAR 窗口。
这些地址是 WCN BAR 中的寄存器，不是 Surface 主机的 GCC 寄存器。全局复位写入
后即使读回失败，也尝试降低复位位；不能确认降低时保留状态供退出重试。

PERST# 在接管 PCIe SMMUv3 前保持有效。SoC 复位阶段启用 endpoint memory decode，
PBL 确认后启用 BME，再按 Linux 顺序请求 MHI 复位并进入 BHI 下载。正常 PBL 的
复位完成在 BHI 后检查，SYS_ERR 在 BHI 前单独处理。退出路径从首次敲响 BHI
doorbell 起跟踪 MHI 对 DMA 的所有权。MHI 启动采用 Linux ath12k 的 90 秒
预算，BHI、READY/SBL、BHIE、AMSS/M0 共享有界等待；execution stop 设置关闭标记
可中断下载等待，清理复位不受该标记阻止。用户态首次等待 transport 最长 180 秒，
覆盖固件启动和 QMI/WMI 就绪阶段。

已有 XFCE 根分区时，可用 `package_surface_wifi.py --bundle` 生成配套更新包。
`--efi` 指定本次构建的引导文件，`--module` 为每个桌面驱动包重复指定一次，
其中必须包含 `surface-wcn7850.a20drv`。用 `--station` 指定
`wcn7850-station.a20drv`，并用 `--phy`、`--station-notices` 指定同次
构建的 `wcn7850-phy.bin` 和 `wcn7850-notices`。传入
`--firmware-root`、`--board-data` 和 `--manifest` 后，工具会校验固件和
生成的归档。更新包包含 EFI 和 `rootfs/` 文件，安装时分别写入 EFI 分区
与根分区，再读回校验。整盘部署使用 Surface 桌面镜像目标。

本机 Linux 正在使用的 `board-2.bin` 含有 `17cb:1107` 子系统、QMI chip 2、
board 255 的校准项。通用固件副本若缺少该精确条目，工具会在打包前报错。
每个包使用驱动的实际解析函数检查校准数据和 `bus=pci` 监管数据库，并记录
两者的散列值。

共享时钟由独立 `surface-clocks` provider 独占映射 GCC 投票字和 GPLL0 状态。
键盘 SAM、GENI I2C、触控板 QSPI 与 WCN 不再分别声明这些重叠 MMIO 资源；
各 consumer 建立 driver dependency，并通过 native protocol 取得非可复制的
client。provider 按 bit 计数，保留最初的固件置位状态，释放一个 client 不会
撤下其他 client 的时钟。写入读回失败时保留待释放所有权供 stop 重试。

```sh
python3 tools/drivers/test_surface_clocks.py \
  --out build/evidence/surface-laptop-7/wifi-runtime/shared-clock-regressions
```

该检查包括资源声明不重叠、真实 provider 协议调用和引用配对、共享 PLL/投票字、
保留固件票、失败退出重试以及两个 client 的 20000 次并发申请/释放。
平台验证还包括芯片遗留固件复位、延迟 BHI/BHIE、下载取消与控制复位，以及
按 4 KiB 对齐的 MHI 上下文。ASan/UBSan 检出错误会令验证失败。

## 其它外设

Surface SAM 键盘可通过 EFI LoadOptions 传入 `a20.surface.keyboard=off` 跳过探测。
内置 NVMe 需要 Qualcomm PCIe host 和 PCIe SMMUv3。SoundWire 音频、
Type-C 管理、电池、摄像头及 Adreno 硬件渲染待接入。
驱动接入沿用 [A20OS 驱动开发流程](../drivers/guide/getting-started.md)。
