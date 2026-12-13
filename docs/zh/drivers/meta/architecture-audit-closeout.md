# 驱动架构初始审计逐项收尾

本文对初始驱动架构审计清单逐项给出当前完成状态、代码证据和剩余边界。结论以本分支源码为准，不以设计意图代替实现。

- 基线：`main` @ `56fce2781`
- 工作分支：`drivers/complete-architecture`
- 审计日期：2026-11-30
- 状态口径：
  - **完成**：审计项指出的机制已经由通用实现替代，且有可运行验证或源码约束。
  - **部分完成**：主路径已完成，但仍存在明确、已记录的边界。
  - **保留边界**：属于当前 ABI/硬件覆盖范围之外，代码显式失败或拒绝，而不是静默回退。

## 总表

| # | 初始审计项 | 状态 | 当前结论 |
|---|---|---|---|
| 1 | `arm-pc` 作为静态 ARM 板 | 完成 | 构建系统直接拒绝 `BOARD=arm-pc`，改用 `aarch64-efi` + `MACHINE_PROFILE=surface-laptop-7` |
| 2 | `x86_64-pc` 按 QEMU/q35 静态建模 | 完成 | ECAM 来自 ACPI MCFG，INTx 来自 DSDT `_PRT`，命令行来自 multiboot；静态 PS/2 仅在固件缺失时兜底 |
| 3 | `surface-laptop-7` 机型硬编码 | 完成（设计边界） | 单机型 profile 显式选择；固件 DTB/ACPI 节点优先，静态表仅作 fallback；generic aarch64-efi 不链接任何 Surface 源文件，早期 PCIe/SMMU/GPIO 常量只存在于该 profile |
| 4 | 板级策略探测一个设备来决定另一个设备的归属 | 完成 | 所有权按窗口/固件存在性逐项决定，不再通过 `0x10008000` 探测推断 `0x10006000` |
| 5 | `udriver` 硬编码 QEMU EDU | 完成 | EDU 专用数组/ID 已删除，旧 PCI 路径改为通用 vendor/device/requester 查询 |
| 6 | 固定 `UDRIVER_CLAIM_MAX/DMA_MAX/IRQ_MAX=8`、`g_active_device` | 完成 | claim、DMA mapping 均为动态链表；`g_active_device` 不存在；启动策略表也改为动态链表 |
| 7 | `ubd`/`uinputd` 硬编码 MMIO/物理地址 | 完成 | 用户服务通过 device capability 获取 MMIO、DMA/IOVA 和 IRQ，不再写死槽地址 |
| 8 | `udisk` 固定实例数/裸物理地址 | 完成（设计边界） | 实例动态链表/编号与重连；IOMMU IOVA 优先，无 IOMMU 时按 `udisk_dma_select()` 使用私有连续 bounce buffer 的 identity DMA，可用 `a20.udisk.dma=require-iommu` 禁用 |
| 9 | `rtw89_broker` 单例 | 完成 | 全部可变状态移入 `device->drv_priv`，每个 PCI function 一个 broker |
| 10 | PCIe 扁平拓扑、单一全局 BAR 游标 | 完成 | BAR 分配使用可回收、按 segment 命名空间的区间表；桥窗口钩子接收 segment 并通过对应 ECAM 读配置 |
| 11 | 多 PCI segment 的配置空间/设备查找/requester 预留 | 完成 | x86 MCFG 逐 segment 枚举；config、find、location、requester lease 均带 segment |
| 12 | 统一 IOMMU 框架缺失 | 完成 | provider 接口统一；AMD-Vi/VT-d/SMMUv3/RISC-V 均按固件或控制器 segment 路由并传递完整 segment/requester ID |
| 13 | AMD-Vi 仅被动 | 完成 | `amd_vi.c` active provider 已启用；`amd_iommu_owner.c` 仍只读，但已按设备 segment 选择 IVRS 单元 |
| 14 | SMMU 困在 Surface 目录 | 完成 | 通用 `arm_smmu_v3.c` 已存在并接入 `aarch64-efi`；Surface 专用 SMMU 仅保留平台 glue |
| 15 | 用户态非零 PCI segment ABI | 完成 | native `device_open` 的保留字段改为 segment，capability lookup/BME/IOMMU 全程携带 segment |
| 16 | drvmod 模块永久 pinned | 完成（设计边界） | 外部卸载只允许 `A20_DRIVER_FLAG_UNLOADABLE` 的 SDK 模块；内部 ABI 模块明确常驻，`delete_module`/`drvctl unload` 返回 `-EBUSY`，`/proc/modules` 标记为不可卸载 |
| 17 | 内部 ABI v13 破坏性变更 | 完成（设计边界） | 内部 ABI 是构建期契约，布局变更 bump 并要求全部内部包重建；loader 在 relocation/vtable 前 fail-closed 拒绝不匹配 ABI；稳定 SDK v1/v2 独立版本化 |
| 18 | SDK v1 能力缺口 | 完成 | SDK v2 增加 DMA domain/SG、IRQ drain、PCI config/MSI-X、workqueue/fence，v1 保持源码兼容 |
| 19 | 混合导出表 | 完成 | loader 只解析 `drv_export_table`、运行时注册表和 arch 表，不再混用任意内核符号 |
| 20 | 仅启动期驱动扫描 | 完成 | DriverStore 运行期激活、设备热插拔通知和 ACPI PCI notify 都能重新触发绑定/扫描 |
| 21 | 驱动数据路径直接 `va_to_pa` | 完成 | xHCI arena、Surface 页表已迁移；新增源码门禁禁止驱动目录重新引入裸 `va_to_pa` |
| 22 | 全局 `g_driver_core_ops` 覆盖 probe | 完成 | 该锁只保护注册表变更；慢 probe/remove 在 `lifecycle_lock` 下执行，注册表锁在回调前释放 |
| 23 | busy-wait class drain | 完成 | class 调用排水改为 completion 等待；remove 失败保留绑定并可重试，不再进入无界忙等排水 |
| 24 | 固定 class 容量 256 | 完成 | class 注册表为动态链表，minor 使用 `0xfffff` 范围并按需复用 |
| 25 | 静态 DevFS 单例节点 | 完成 | class 名称在发布时原子选择：首个保留旧名，后续使用 `<base>-N`；4 个驱动均已改用 indexed API |

## 逐项证据

### 1. `arm-pc` 与静态板模型

- `Makefile:9-10` 对 `BOARD=arm-pc` 直接报错，提示改用 `aarch64-efi` 和 `MACHINE_PROFILE=surface-laptop-7`。`arm_pc_machine_boot.h` 作为 Surface 平台内部头文件名仍存在，但已不再对应一个可选 BOARD。
- `kernel/arch/x86_64/boards/x86_64-pc/board.c:11-55` 明确移除 q35 假设：ECAM 由 MCFG 提供，INTx 由 `_PRT` 提供，启动参数由 multiboot 提供。
- `kernel/arch/x86_64/boards/x86_64-pc/module_devices.c` 只在固件没有发布 `PNP0303` 平台设备时创建 i8042 兜底，不再无条件复制静态设备表。
- `kernel/arch/x86_64/boards/x86_64-pc/board.c:146-163` 与 `:183-206` 展示 MCFG/多 segment 枚举路径。

### 2. `surface-laptop-7` 机型硬编码

- `Makefile` 将 `BOARD=surface-laptop-7` 映射为 `aarch64-efi` + 显式 `MACHINE_PROFILE=surface-laptop-7`；generic 默认值为 `generic`，只在 profile 匹配时把 `SURFACE_PLATFORM_SRCS` 加入 `KERNEL_SRC`。
- `kernel/drivers/platform/surface-laptop-7/machine.c` 的 `machine_profile_builtin()` 只在该对象被链接时生效；generic aarch64-efi 构建没有内建 profile。可用 `make -pn` 对比两种配置的源文件清单。
- 设备发现优先使用固件 DTB/ACPI 节点：`surface_firmware_has()` / `surface_firmware_mmio_has()` 命中时不再注册同名静态设备；静态资源表只是 ACPI-only 或固件缺失时的 fallback。
- 早期启动所需的 PCIe DBI/ATU/CFG/MEM、Apps SMMU、GPIO、时钟等常量无法在固件命名空间建立前稳定发现，因此保留在 `surface-laptop-7` 单机型 profile 内；generic 驱动层和 board 不认识这些常量。这是明确的单机型设计边界。

### 3. 板级所有权策略

- `kernel/drivers/udriver/udriver_policy.c` 的启动策略表只描述窗口：`a20.driver.window=<base>,<size>,<user|kernel>[,probe]`。
- `kernel/arch/riscv64/boards/qemu-virt-riscv64/module_devices.c:40-54` 逐窗口调用 `board_firmware_user_owned()`，参数来自该窗口自身的 `udriver_mmio_user_owned()`；不再读取 `0x10008000` 的 virtio-gpu 来推断 `0x10006000`。
- `kernel/arch/aarch64/boards/qemu-virt-aarch64/module_devices.c:14-24` 同样按槽位自身策略发布用户所有权。
- `kernel/drvmod/probes/vinput_probe.c` 的 descriptor 已改为 `A20_DRIVER_BUS_VIRTIO` + `VIRTIO_ID_INPUT`，与用户版 `uinputd` 使用同一通用身份；不再列出任何板级 MMIO 槽地址。板级策略负责解析用户拥有的 virtio-mmio 窗口，模块再按 `"virtio,mmio"` 固件身份绑定对应平台设备。

### 4. `udriver`、DMA 配额与 `udisk`/`rtw89`

- `kernel/drivers/udriver/udriver.c` 中已无 EDU 专用路径，也搜索不到 `UDRIVER_CLAIM_MAX`、`UDRIVER_DMA_MAX`、`UDRIVER_IRQ_MAX` 或 `g_active_device`。
- `kernel/drivers/udriver/udriver.c` 的 window claim 与 PCI claim 使用链表（`udriver_window_claim`/`udriver_pci_claim`）；DMA mapping 也按 claim 挂链表，不再有 8 项固定数组。
- 启动策略窗口表已移到 `kernel/drivers/udriver/udriver_policy.c`，使用 append-only 链表和按需 snapshot；不再有 `UDRIVER_POLICY_MAX` 固定项数。`udriver_policy_add_window()` 与 `a20.driver.window=` 解析共用同一表，结点分配失败只拒绝该窗口。
- `user/svc/ubd.c:172-199` 先尝试 `a20_device_map_dma()` 得到 capability IOVA，失败才使用 `a20_device_vmo_phys()` 的显式 identity 地址；用户服务不再写死槽物理地址。
- `kernel/drivers/block/udisk.c` 支持按容量重连既有实例，新实例由 `g_udisk_instance_seq` 动态编号；`udisk_dma_select()` 在 IOMMU 路由存在时使用 `device_cap_map_dma()`，否则按显式策略使用私有连续 bounce buffer 的 identity 地址。首次 identity 路径输出一次告警，`a20.udisk.dma=require-iommu` 可使其 fail-closed。
- `kernel/drivers/net/rtw89_broker.c:49-72` 明确每个 PCI function 一个 `wifi_priv`，全部可变状态位于 `device->drv_priv`，不再有文件作用域单例。

### 5. PCIe 拓扑、BAR 与 segment

- `kernel/drivers/bus/pci_bus.c` 用可回收、按 segment 命名空间的区间表替代旧的单调 BAR 游标；`pci_allocate_mmio()` 和 `arch_pci_mmio_window_for_bus()` 均接收 `(segment, bus)`，同地址范围可在不同 segment 独立分配。
- 桥窗口扫描移入通用 `pci_bridge_mmio_window()`，由平台传入 segment-aware config reader。x86 传入 `arch_pci_config_read32_segment()`，因此非零 segment 读取对应 ECAM，不再用 segment-zero HAL 解码；同时修正 bridge memory/prefetchable base/limit 寄存器的 `[31:20] <- [15:4]` 位移和 64 位类型位判断。主机 aperture 仍作为最终可达性边界。
- `kernel/drivers/bus/pci_bus.c:97-125` 为非零 segment 提供弱 config 钩子；没有平台实现时失败关闭，不会别名到 segment 0。
- `kernel/arch/x86_64/platform/pci_host.c:18-56` 维护最多 16 个 ECAM segment；`:149-180` 的读写路径按 segment 查表（`kernel/arch/aarch64/platform/pci_host.c:28-100` 同理支持多段 ECAM）。
- `kernel/arch/x86_64/boards/x86_64-pc/board.c:183-206` 与 `qemu-virt-x86_64/board.c` 都遍历 MCFG 条目并调用 `pci_enumerate_segment()`。
- `kernel/drivers/bus/pci_bus.c:229-295` 的 `pci_requester_reserve_segment()` 以 `(segment, requester)` 为命名空间做重叠检查；`:339-351` 的 `pci_device_location_segment()` 返回真实 segment；`:357-376` 的 `pci_device_find_get()` 按 segment 查找。
- `kernel/drivers/iommu/amd_iommu_owner.c:539` 已改用 `pci_requester_reserve_segment()`；`kernel/drivers/udriver/device_cap.c:52`、`:72-86` 记录 capability 的真实 segment。

**非零 segment 的完成边界**：

1. PCI 核心的枚举、config、查找、location、requester lease 已支持非零 segment。
2. IOMMU 核心的键包含 segment（`kernel/include/drivers/iommu.h:18-21`）。SMMUv3 的 IORT 路由按 segment 匹配（`kernel/drivers/iommu/arm_smmu_v3.c:123`、`:325-332`）。
3. AMD-Vi、VT-d、RISC-V IOMMU 的 `routes()` 不再硬编码 segment 0：
   - AMD-Vi 从首个 IVHD 单元读取 firmware segment；
   - VT-d 从首个 DMAR DRHD 读取 segment；
   - RISC-V provider 记录其 PCI IOMMU function 所在 segment。

   attach/map/unmap/fault 先校验完整 `(segment, requester)` 与 provider segment 匹配，再对单硬件单元使用 16 位 requester。每个 provider 当前初始化一个固件/控制器单元；多个不同 segment 的 IOMMU 单元同时存在时只路由已初始化的单元。

4. `kernel/drivers/iommu/amd_iommu_owner.c` 仍声明 passive binding，但已使用设备所在 segment 选择 IVRS 单元，`acpi_ivrs_route()`/`acpi_ivrs_requesters()` 和 requester lease 均携带 segment。
5. 用户态 capability ABI 已携带 segment：`a20_device_open_args_t` 的原保留字段改为 `segment`（布局和 version 1 不变），native syscall 校验 16 位范围后调用 `device_cap_open_pci(segment, ...)`。capability 使用 segment-aware lookup，并把同一 segment 用于 bus-master 控制、IOMMU provider 路由和 map/unmap；用户库提供 `a20_device_open_pci_segment()`。

### 6. IOMMU provider 与 AMD-Vi/SMMU

- `kernel/drivers/iommu/core.c:8-16` 注册内建 RISC-V provider；`:47-70` 支持最多 8 个运行时 provider；`:39-43` 用 segment+requester 匹配。
- `kernel/drivers/iommu/amd_vi.c:652-849` 分配 DTE/命令/事件缓冲、实现 `amd_domain_alloc()` 并置 `AMD_CONTROL_IOMMU_EN`，随后注册 `amd_vi_ops`；不再是纯被动观察。
- `kernel/drivers/iommu/intel_vtd.c:629-841` 建立 root/context/identity 表、实现 `vtd_domain_alloc()` 并尝试启用 VT-d；若固件已启用翻译单元则拒绝接管。x86 两个板都在初始化时调用 `amd_vi_init()` 与 `intel_vtd_init()`（`kernel/arch/x86_64/boards/x86_64-pc/board.c:185-190`、`qemu-virt-x86_64/board.c:141-146`）。
- `kernel/drivers/iommu/arm_smmu_v3.c:875-1264` 从 IORT 建立 SMMUv3 路由、实现 `smmu_domain_alloc()` 并注册 provider；`kernel/arch/aarch64/boards/aarch64-efi/board.c:190-200` 调用初始化。
- Surface 专用 SMMU 代码仍提供机型特定的 bank/ASID/路由 glue，但通用 SMMUv3 provider 已独立存在，不再被 Surface 目录独占。

### 7. drvmod、ABI、SDK 与导出表

- `kernel/drvmod/loader.c:472-474` 只允许声明 `A20_DRIVER_FLAG_UNLOADABLE` 的模块使用 SDK v1/v2 ABI；`:601-612` 要求可卸载模块的每个外部符号都有受管卸载契约。
- `kernel/drvmod/loader.c:1017-1064` 的卸载路径先撤回注册和驱动，再恢复模块页为 RW+NX 并释放镜像；`:1094-1117` 暴露按 id/name 卸载。
- 外部 `drvmod_unload()`/`drvmod_unload_by_name()` 经过 `drvmod_user_unload_policy()`：只有 `unloadable` SDK 模块允许；内部 ABI 模块返回 `-EBUSY`。loader 自己的失败入口回滚仍走 `drvmod_unload_locked()`，用于回收未完成初始化的镜像。`/proc/modules` 对内部模块固定输出 `-1`。
- 内部 ABI 13 是构建期契约，不是稳定二进制接口：布局变化必须 bump `A20_DRIVER_ABI` 并重建全部内部包。`a20_driver_abi_supported()` 只接受当前内部 ABI 与稳定 SDK v1/v2；loader 在重定位和 vtable 使用前 reject 不匹配包。稳定外部包使用独立版本化的 SDK opaque handle，不暴露 driver_t 布局。
- SDK v2 的能力范围见 `kernel/include/driver-sdk/a20_drv_sdk_v2.h:1-30`：DMA domain/SG、对齐 DMA buffer、IRQ drain、PCI config/MSI-X、workqueue/fence。
- `kernel/drvmod/framework.c:5` 声明模块符号只来自 `drv_export_table`；`:898-970` 展示内建表、运行时注册表和 arch 表的统一解析顺序。`kernel/drvmod/loader.c:193-203` 只调用该解析器。
- descriptor 的 4 项内联匹配保持 v2 112 字节布局不变；新增可选 `.a20drvm` 数值匹配扩展表（112 字节，最多 8 项）。driver manager 读取并与 `desc.match` 合并，用于启动 presence 检查和 user-service 匹配；xhci 包把 QEMU q35 ID 放入扩展表，基础表保留四个主 ID，不再需要在 AMD 与 QEMU 之间取舍。

### 8. 发现、probe 锁、class 与 DevFS

- `kernel/drivers/core/driver_manager.c:1-19` 说明 DriverStore 是唯一可选驱动发现/激活入口；`:770-795` 区分 early/runtime 扫描；`kernel/abi/linux/sys_a20_bridge.c:102-118` 提供运行期 `SYS_a20_driver_activate`。非 generic 的嵌入式部署把 DriverStore 扫描裁掉，该 syscall 返回 `-EOPNOTSUPP`；这是部署裁剪，不影响已内建设备的热插拔路径。
- `kernel/drivers/bus/pci_bus.c:2053-2069` 的 `pci_rescan()` 支持运行期增删，`acpi_pci_hotplug_event()` 直接复用它；`kernel/firmware/acpi/uacpi_host.c:778-833` 将 ACPI notify 接到该钩子。
- `kernel/drivers/core/driver_core.c:58` 的 `g_driver_core_ops` 已收窄为注册表互斥；`:175-190` 明确说明慢 probe/remove 在释放该锁后执行，并用 per-CPU progress mirror 避免调度路径阻塞。
- `kernel/drivers/core/driver_core.c:1090-1125` 的 remove 路径先停执行、再排水、再调用 `quiesce`/`remove`；失败保留绑定以便重试，注册表锁在慢回调前释放。
- `kernel/drivers/core/driver_protocol.c:187-193` 的 class 调用排水使用 completion 等待，不是忙等。
- `kernel/drivers/core/driver_class.c:13-30` 的 class 注册表为链表；`:69-96` 在 `DEVNUM_MAX_MINOR`（`kernel/include/fs/devnum.h:10`，`0xfffff`）范围内分配并复用 minor，不再有 256 项固定数组。
- DevFS 名称由驱动在 probe 内选择。新增 `device_set_devfs_name_indexed()`：首个发布实例保留裸名（`/dev/hwrng`、`/dev/vport0` 等），后续实例由 `class_device_publish()` 在 class 锁内选择第一个空闲的 `<base>-N`。选择与发布在同一临界区完成，因此并行 probe 不会竞争同一节点；实例移除后其名称可被下一次发布复用。每次绑定新驱动前都会清空上一绑定的 `devfs_name`，避免未重新命名时继承旧节点。
- `virtio_rng.c`、`virtio_console.c`、`surface_wcn.c`、`rtw89_broker.c` 均已改用 `drv_device_set_devfs_name_indexed()`。RNG/console 仍保留各自的单实例绑定策略，但命名已不再依赖“全局唯一固定字符串”；rtw89/WCN 本身按设备实例保存状态。
- 新增 class 主机测试覆盖：发布三个 indexed 设备得到 `testdev`、`testdev-1`、`testdev-2`，删除首个后新设备重新获得 `testdev`；同时验证 `class_device_get_by_name("testdev")` 仍解析到首个实例。

### 9. DMA 地址迁移与门禁

- xHCI 平台 arena 不再从内核虚拟地址推导 DMA 地址：`kernel/include/drivers/usb/xhci_platform.h:8-17` 增加 `base_pa`；通用 MMU-500/SMMUv2 逻辑已抽离至 `kernel/drivers/iommu/arm_smmu_v2.c:585` 记录 arena 物理基址（`kernel/drivers/platform/surface-laptop-7/surface_smmu.c` 只保留 EL2 访问器与平台绑定）；`kernel/drivers/usb/host/xhci.c:2051-2068` 用该基址做范围检查并设置 `dma_base`。
- Surface 页表构造改用体系结构助手：`kernel/arch/aarch64/include/page_table.h:118-120` 的 `arch_page_table_pa()` 只用于页表页物理地址，不用于设备描述符；`kernel/drivers/platform/surface-laptop-7/machine.c:335-340` 已替换原来的 `va_to_pa()`。
- `tools/check/check_driver_dma_paths.py` 扫描 `kernel/drivers/**/*.c` 中的裸 `va_to_pa()`，只允许 `kernel/drivers/core/driver_hwapi.c` 的直接分配器；`Makefile:3941-3944` 提供 `make check-driver-dma-paths`。当前输出：`DRIVER_DMA_PATH_GATE: PASS files=155 framework_exceptions=1`。
- `kernel/drivers/core/driver_hwapi.c:491` 是框架 direct provider 的唯一剩余调用；其余命中仅为注释。

## 保留边界清单

当前没有未收敛的保留边界。无 IOMMU 的 identity-DMA 已收敛为 `udisk` 的显式策略：IOMMU IOVA 永远优先；没有 IOMMU 时只对 udisk 私有的连续 bounce buffer 使用 identity DMA，且 `a20.udisk.dma=require-iommu` 可让该路径 fail-closed。它不是新的 `va_to_pa` 派生，也不暴露 VFS 页或任意内核指针。

## 本轮验证

以下为当时的验证记录。现已移除 Surface 专项测试，IOMMU 断言并入 `pci_segment_test`，模块卸载与磁盘 DMA 策略断言并入 `udriver_policy_test`。

| 项目 | 结果 |
|---|---|
| `make ARCH=x86_64 NET_STACK=lwip -j8 kernel-only` | 通过，0 error / 0 warning |
| `make ARCH=riscv64 NET_STACK=lwip -j8 kernel-only` | 通过，0 error / 0 warning |
| `make ARCH=aarch64 NET_STACK=lwip -j8 kernel-only` | 通过，0 error / 0 warning |
| `make -s test` | 通过，包含 `pci_segment_test` 与 Surface profile 边界测试 |
| `python3 -m unittest selftests.test_surface_profile_boundary` | 4 tests PASS：generic `KERNEL_SRC` 无 Surface 源文件，显式 profile 链接 machine/SMMU，静态表只在 firmware fallback 路径使用 |
| `build/tmp/unit/pci_segment_test` | `PCI_SEGMENT_TEST: PASS`：ABI 字段/范围校验、segment-aware lookup/BME 谓词、`device_cap_open_pci()` 向 lookup/requester 传递同一 segment |
| `build/tmp/driver-host/pci_mmio_segment_test` | `PCI_MMIO_SEGMENT_TEST: PASS`：同一 MMIO 地址可被不同 segment 独立分配、同 segment 顺延、释放后按 segment 回收；桥窗口扫描按 segment 返回不同窗口并正确解码 base/limit |
| `build/tmp/unit/udriver_policy_test` | `UDRIVER_POLICY_TEST: PASS`：bootarg + 100 个板级窗口无固定上限，查找/包含匹配/标志与 snapshot 内容正确 |
| `历史记录：iommu_segment_test` | `IOMMU_SEGMENT_TEST: PASS`：完整 segment/requester ID 的组合、匹配与拒绝规则正确 |
| `历史记录：drvmod_unload_policy_test` | `DRVMOD_UNLOAD_POLICY_TEST: PASS`：SDK managed 模块可卸载，内部 ABI 模块明确返回 `-EBUSY` |
| `历史记录：udisk_dma_policy_test` | `UDISK_DMA_POLICY_TEST: PASS`：IOMMU 优先，无 IOMMU 时 identity 由策略允许，require-iommu 时失败关闭 |
| `NET_STACK=lwip python3 tests/tools/smoke.py smoke-native-ubd` | PASS；无 IOMMU 的 RISC-V 运行走 identity 路径，日志出现 `udisk: no IOMMU route; using private identity-DMA bounce buffer` |
| `build/tmp/driver-host/driver_descriptor_test` | 通过；含 `.a20drvm` 112 字节布局、base+extension 合并迭代、以及 `a20_driver_descriptor_sane()` 拒绝 `A20_DRIVER_ABI+1` 的 fail-closed 断言 |
| `readelf -SW build/user/x86_64/xhci.a20drv` | `.a20drv` 112 字节（4 项基础匹配）与 `.a20drvm` 112 字节（QEMU ID）并存 |
| QEMU xHCI 启动日志 | `[DRVMOD] loaded 'xhci.a20drv'` 且绑定 `pci-1b36:000d`，说明 manager 通过扩展表激活了 QEMU ID |
| QEMU `-device intel-iommu` / `-device amd-iommu` | 内核日志出现 `VT-d: DMA remapping` / `AMD-Vi: DMA remapping`，segment 0 初始化无回归 |
| QEMU RISC-V `-device riscv-iommu-pci` | `[IOMMU] enabled` 与 `translation domain verified`，segment 0 初始化无回归 |
| `make ARCH=x86_64 BOARD=qemu-virt-x86_64 ABI=both BRINGUP=0 NET_STACK=lwip DRIVER_DEPLOYMENT=generic -j8 dev-build` | 通过，用户库 `a20_device_open_pci_segment()` 随 user 构建编译 |
| `python3 tests/tools/tests/test_class_binding.py` | `class binding lifetime: PASS`，含 `testdev` / `testdev-1` / `testdev-2` 多实例发布与名称复用断言 |
| `python3 tests/tools/tests/test_virtio_rng_lifecycle.py` | 通过 |
| `python3 tests/tools/tests/test_virtio_console_lifecycle.py` | 通过 |
| `NET_STACK=lwip make smoke-virtio-rng` | PASS，仍从 `/dev/hwrng` 读到熵 |
| `NET_STACK=lwip make smoke-virtio-console` | PASS，仍通过 `/dev/vport0` 双向传输 |
| `make ... aarch64 MACHINE_PROFILE=surface-laptop-7 ... surface-wcn7850.a20drv` | 通过，模块引用 `drv_device_set_devfs_name_indexed` |
| `make ... vinput-probe.a20drv`（riscv64/aarch64） | 通过；`.a20drv` 解码为 `bus=VIRTIO(4)`、`vendor=VIRTIO_ID_INPUT(18)`、`device=0`，无槽位地址 |
| `NET_STACK=lwip python3 tests/tools/smoke.py smoke-dual-input` | PASS；内核探针与 `uinputd` 同时识别 QEMU virtio keyboard |
| `make check-driver-dma-paths` | `DRIVER_DMA_PATH_GATE: PASS files=155 framework_exceptions=1` |
| `make check-acpi-hotplug` | `ACPI hotplug gate: PASS notify=2 hot_add=1 hot_remove=1 crs_changed=1 firmware_rebind=1` |

这些结果覆盖 xHCI arena、Surface 页表助手、segment lease/location、实例化 DevFS 命名、vinput 通用 virtio 身份匹配、用户态非零 PCI segment ABI、IOMMU provider segment 路由、descriptor 数值匹配扩展和 DMA 源码门禁。IOMMU provider 当前每个实例管理一个固件/控制器单元；多个不同 segment 的单元同时存在时只路由已初始化的单元，未做真实多单元硬件验证。

`smoke-usb-x86_64` 整体未通过：该镜像中的 USB-HID 包没有加载，枚举停在 `usb-iface`。xHCI 的扩展匹配本身已由 `[DRVMOD] loaded 'xhci.a20drv'` 和 `pci-1b36:000d` 绑定日志验证，不把该 smoke 记为通过。

## 后续合入修复补充（2026-12-01）

- **AArch64 平台统一与构建修复**：去除 `kernel/arch/aarch64/platform/gicv3_device.c` 与 `trap/irqchip.c` 之间冲突的 `aarch64_gicv3_ops` 重复定义，将 `trap/irqchip.c` 改为运行时解析板级 `GICD_BASE`/`GICR_BASE`/`GICR_SIZE`（修复 `rock5b` 与 `quartz64-zero` 编译报错）；当时为 `surface-laptop-7/machine.c` 的 `surface_firmware_mmio_has()` 补充了 `#ifdef CONFIG_SURFACE_GUI` 守卫（后续 `surface-laptop-7` 统一为 `aarch64-efi` 实例时已移除 `SURFACE_GUI`/`SURFACE_DRIVERS`/`SURFACE_TOUCHPAD` 构建衍生宏，由 `[rootfs]` 清单显式选择模块）；在 `kernel/arch/aarch64/platform/pci_host.c` 补齐多段 ECAM 支持。
- **跨段 PCI / MSI-X / IOMMU / SDK v2 / `device_cap` 完善**：`pci_bridge_mmio_window()` 改用 4 字节对齐读取、Type-1 `0x1U` 64 位判定并在 prefetchable 越界时继续评估 `0x20` 窗口；`pci_msix.c` 改为动态链表取消 32 设备限制；`arm_smmu_v3.c` 补全 `smmu_domain_alloc()`，`amd_vi.c` 与 `intel_vtd.c` 传递 32 位 `segment:requester`；`sdk_v2.c` 改用 `pci_device_location_segment()` 与 `phys_to_pfn()`（宿主测试 `tests/tools/driver-host/sdk_v2_dma_test.c`）；`device_cap` 补齐 `cap->lock` 互斥、`owner_pid` 检查、`unmap_dma` 失败保留与 `eventq` 独立引用计数；`driver_manager.c` 与 `sysfs.c` 消除无锁写并支持跨段查找。
