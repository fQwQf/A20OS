# 驱动部署 Profile

A20OS 只有两种驱动部署 profile：`generic` 与 `embedded`。profile 描述制品如何部署，不改变统一的 device/driver、按绑定的协议和 request/queue 生命周期；两者都支持 managed failed-probe 与可失败 execution stop。

## generic

除默认 embedded 的 armv7m/arm32/riscv32 外，活跃 hosted 构建默认使用 `DRIVER_DEPLOYMENT=generic`。可选硬件必须以架构清单实际列出的 `.a20drv` 包部署，由驱动管理器扫描并按描述符 placement 激活：内核模块进入 drvmod；user-service 只能在 Runtime 阶段按白名单 MMIO 和 Native ABI 边界生成，带 `SUPERVISED` 的包只记录并交给外部 supervisor。

generic 有两个 DriverStore 层次：

| 目录 | 目的 | 当前状态 |
|---|---|---|
| `/boot/drivers` | Early DriverStore；构建时把选定 `.a20drv` 以只读 blob 链入 root ramfs，在挂载真实根盘前加载 | 当前由各架构（如 RISC-V64、`x86_64`、`aarch64`、`loongarch64`）`early_drivers.c` 暴露（其中 `x86_64` 与 `aarch64` 统一消费生成的 `early-list.h`），可缺失或为空 |
| `/bin/lib/drivers` | Runtime DriverStore；根文件系统可用后的常规模块与用户服务 | 当前 FAT32 镜像使用 |

Early DriverStore 是解除“模块在根盘上、根盘驱动又是模块”的 bootstrap 循环的唯一允许手段。启动策略可以指定早期加载顺序，但设备 identity、资源和 placement 仍只能出现在 ELF `.a20drv` 描述符中，不能恢复旁车 manifest。

启动生命周期已经分为两个实际入口：`driver_manager_early_init()` 在 `vfs_init()` 之后、`mount_block_devices()` 之前仅扫描 `/boot/drivers` 并只激活内核模块；`driver_manager_init()` 在 `proc_init()` 后注册 runtime board device 并扫描 `/bin/lib/drivers`，此时才允许生成用户服务。这样 early 包无法错误地在进程子系统尚未初始化时启动用户态代码。

generic 只链接驱动核心、总线与 `GENERIC_KERNEL_SERVICE_SRCS` 的显式内核服务： I²C注册表、固件GPIO输入适配、loop/udisk/tun、pty/uart/fbcon、framebuffer/simplefb/ lsdc-boot/gpu_core/DRM、audio_core/ALSA、input_mux和USB core。simplefb及lsdc-boot是保留固件scanout的启动例外，不是把所有显示硬件驱动静态链接的许可。设备包由 `components/drivers.toml` 和 `tools/mk/driver-modules.mk` 按架构列出，不能把`EMBEDDED_DEVICE_DRIVER_SRCS` 自动等同于generic包集合。Early集合按架构不同；Runtime 只接收该架构模块清单扣除Early集合后的包。StarFive/LS2K GMAC、DesignWare I²C与I²C-HID 目前没有generic包；RTW broker 在 `WIFI_RTW89=1` 时作为 `GENERIC_KERNEL_SERVICE_SRCS` 进入 embedded 与 generic 两种 profile，不再是 embedded 专属。新增服务、embedded设备或 generic包必须分别进入对应账本，说明启动依赖和资源所有权。

板级设备通过 `platform_bus` 注册并携带 `hardware_id`，驱动按 platform id 匹配；驱动核心不再允许无总线设备被任意总线无关驱动抢占，无总线驱动必须提供显式 `match()` 才能绑定（UART 串口服务即按设备名匹配）。不得为了移动源文件而在模块中复制 transport、IRQ、DMA 或 class 服务实现。

机器相关的时钟、复位、GPIO 和 pin 配置走 `kernel/drivers/clk`、`kernel/drivers/reset`、`kernel/drivers/gpio`、`kernel/drivers/pinctrl` 的 provider/consumer 接口。provider 由普通 platform driver 注册，consumer 只持有 opaque handle；模块导入表提供通用 `clk_*` / `reset_*` / `gpio_*` / `pinctrl_*` 符号，而不是机器目录的私有导出。Surface 的 GCC、PCIe reset、TLMM 和 Apps SMMU 已按此模型拆分，`surface_drvmod.c` 不再注入 clock/reset/pin/iommu 私有 helper。

IOMMU 属于内核 DMA 隔离基础设施：RISC-V provider、x86_64 的 Intel VT-d / AMD-Vi provider 与 AArch64 的 SMMUv3 provider 随 `kernel/drivers/iommu/*.c` 编入，并统一注册到 `iommu_ops`。VT-d 使用 ACPI DMAR root/context table 与四级 IOVA 页表；AMD-Vi 使用 IVRS、device table、命令/事件环和四级页表；SMMUv3 使用 ACPI IORT 路由、二级 stream table、context descriptor 和四级页表。三者都保留未 attach 设备的 bypass/恒等路径，只有显式 attach 的 requester 进入翻译，避免启用翻译时静默破坏无关 DMA。被动 IVRS 绑定、checked aperture 占用与 DMA 安全关闭的基础设施仍保留，不能按普通外设模块的回收规则提前释放 provider 资源；具体契约见 [原生驱动运行时](native-runtime.md#原生-dma-domain-与页映射)。

## embedded

full profile 的 `DRIVER_DEPLOYMENT=embedded` 将 `EMBEDDED_DEVICE_DRIVER_SRCS` 与内核服务静态链接到内核，过滤掉 `driver_manager.c`，不构建 `.a20drv` 包，也不填充或扫描 DriverStore。该静态账本不是 generic 包的精确全集：`abi-probe`、`audio-pcm-test` 与 `vinput-probe` 等位于 `kernel/drvmod/probes/` 的探针模块只由 generic/测试构建；此前仅存在于模块目录的 `goldfish_rtc.c`、`cmos_rtc.c`、`pc_speaker.c`、`hda.c`、`virtio_input.c` 与 `tpm.c` 已抽离至 `kernel/drivers/` 成为共享实现，供 `kernel/drvmod/modules/` 包装与适用架构的 `EMBEDDED_DEVICE_DRIVER_SRCS` 共同复用。

MCU profile 是构建图例外：`armv7m` 强制 `PROFILE=mcu`，直接通配 `BOARD_DRIVER_DIR`（当前为 `kernel/arch/armv7m/boards/stm32f103/drivers/*.c`）和板级平台源码，不消费 full profile 的 `DRIVER_KERNEL_SRCS`。armv7m、arm32、riscv32 默认 embedded；实际源码选择还须区分 MCU 和 full-profile 分支。`ppc64le` 与 `loongarch32` 已退休并从源码树移除，不再列入支持矩阵。其他架构可显式选择 embedded，但必须按实际构建分支核对所需能力。

模块包装通常通过包含 `kernel/drivers/` 下的共享实现并改写 `DRIVER_REGISTER` 来复用同一协议源码；只有在 `tools/mk/driver-modules.mk` 明确提供包装和架构清单项时，这种双部署才成立。embedded 不是第二个驱动模型，也不应产生只适用于 STM32 的部署 API。

## 构建检查

```sh
make ARCH=riscv64 print-driver-deployment
make ARCH=armv7m print-driver-deployment
make ARCH=x86_64 DRIVER_DEPLOYMENT=embedded kernel-only
```

输出同时给出该 profile 的模块数和 `EMBEDDED_DEVICE_DRIVER_SRCS` 账本项数；对 MCU profile，后者不是实际 `BOARD_DRIVER_DIR` 源码数。内核对象目录按架构、板型、ABI 与配置键隔离；不要手工依赖历史的 -embedded 后缀。使用 tools/a20 show-vars 或 Make 输出确认本次制品位置，部署不同 profile 时重建对应模块与镜像。

构建规则按职责拆分：顶层 `Makefile` 保留全局变量、核心编译图和聚合入口；`tools/mk/driver-deployment.mk` 定义 profile，`tools/mk/driver-sources.mk` 维护驱动源账本，`tools/mk/driver-modules.mk` 维护驱动包与 smoke，`tools/mk/stm32.mk` 维护 STM32 专用入口，`tools/mk/run-targets.mk` 维护运行、镜像和调试入口。
