# 混合内核改造计划：以 Native ABI 为本体的架构演进

1.0 范围以 [发布计划](../releases/v1.0.md) 为准。现有 DMA 隔离与 IDL 按承诺契约验收；同源双态保留为长期架构目标，Native Linux 人格层深化按 [发布范围 §2.4](../releases/v1.0.md#24-功能强化移出-10) 属于后续版本。本页保留其设计，不把后续增强计为 1.0 缺口。下面的历史通过记录保留原提交范围，Rust 重写后需重新验证。

本文档定义 A20OS 混合内核分阶段重构演进计划与各阶段验收准则。当前形态见 [00-design.md](00-design.md)，主流对齐见 [02-mainstream-plan.md](02-mainstream-plan.md)。本文回答的核心问题是：沿着已确立的研发定位，架构应按什么顺序演进、每一步如何严谨验收。

## 定位前提

改造基于三个明确前提（取代此前隐含的"Linux 兼容优先"假设）：

1. Native ABI 是架构探索的本体，不是旁路。channel/EventQ/句柄/VMO 这组原语的表达力、正确性和性能是研究对象本身；
2. 短期不追求生产级稳定，但追求“可论证的正确”：每个原语有显式契约，契约有测试，测试可复现；
3. 多设备通用性是核心约束：设备形态（嵌入式到桌面）和设备种类的多样性，决定了驱动与服务的边界必须是正式设计，而非部署时的临时决定。

推论：Linux ABI 降级为运行在混合内核之上的**兼容人格层**。它同时承担“Native ABI 表达力验证器”的角色；若能仅用 Native 原语完整支撑 Linux 语义（VMO→mmap、channel→pipe/socket、EventQ→epoll、句柄→fd），则 Native ABI 的完备性得到自证。当前 Linux ABI 直通内核主路径是务实的过渡形态，长期方向参照 Fuchsia starnix：兼容层是 Native 底座上的一个负载。

## 边界划分原则

混合内核的边界不是折中，而是由两条判据推导出的**正式设计**：

1. **数据面/控制面分离**：高频、延迟敏感的数据面留在内核；低频的策略、管理、控制面可外迁。性能损失几乎都来自数据面跨越边界，控制面跨边界的开销可忽略。这与 [00-design.md](00-design.md) 的“10k 次/秒”经验规则一致，但把它从“规则”升级为“平面划分”：同一子系统的数据面与控制面可以分置两侧（例：块层数据面在内核、驱动生命周期控制在用户态）。
2. **隔离价值**：不可信、第三方、硬件多样性强、崩溃频率高的组件外迁。此判据服务于多设备通用性，与性能判据相互独立；两条判据冲突时，由“可移动边界”机制（见下）化解，而不是固定牺牲一方。

### 组件放置表（目标形态）

| 子系统 | 目标位置 | 当前位置 | 理由 |
|--------|----------|----------|------|
| 调度、VM/VMO、缺页快路径、句柄表 | 内核 | 内核 | 不可下放的基础机制 |
| channel/EventQ 快路径 | 内核 | 内核 | 所有外迁组件的地板，本身必须最快 |
| 页缓存 + 块缓存 + 主存储栈 | 内核 | 内核 | 编译类负载是缺页/read 风暴，存储数据面外迁不可接受 |
| VFS 核心 + ext4 | 内核 | 内核 | 与页缓存同址是缺页快路径前提 |
| TCP/IP 数据面 | 内核（短期）→ 可选外迁 | 内核 | lwIP 已在内核；长期参照 gVisor 双实现重估 |
| 次要文件系统（FAT32/NTFS/exFAT） | 用户态 | 内核 | 低频、多样性高，经内核 VFS 挂点（FUSE 式）接入 |
| 核心受信驱动（virtio-blk/net、启动中断控制器） | 内核 | 内核 | 启动路径与数据面关键 |
| 多样性/第三方驱动（USB 外设、GPU、WiFi、传感器、RTC） | 用户态 | 仅 RTC/scratch 盘 | 多设备通用性的核心：种类爆炸的驱动不可能全内核化 |
| 服务监管、组件管理、命名/注册 | 用户态 | 用户态（已实现） | 纯控制面 |
| DMA 隔离 | 动态 per-device IOMMU 强制 | RISC-V IOMMU 动态 per-device domain + fault 消费已在 QEMU 落地（edu/uedud 样板）；覆盖面仅限 PCI 单设备，其他设备的用户 DMA 仍是信任模型 | 用户态驱动“真隔离”的前提，见阶段三 |

## 可移动边界：同一源码，双态部署

改造的核心机制创新点：**驱动只写一份**，按部署决策编译为内核模块或用户态驱动进程。可信且性能关键的设备部署在内核态；同一驱动换到不可信或多样性设备上则部署在用户态。边界由此成为**部署选择而非设计分叉**，这比 NT/XNU 的固定边界更适合研究型内核，也是“混合”二字在 A20OS 的实质内容。

成立条件（缺一则退化为现状的装饰性混合）：

- 统一驱动接口抽象：驱动面向的 MMIO/IRQ/DMA 接口在内核态与用户态语义一致（现有 udriver 框架的 MMIO 白名单 + IRQ→EventQ + DMA VMO 契约是雏形，需要推广为驱动编写的唯一接口）；
- 零拷贝兜底：channel 支持 VMO 引用传递 + 共享环形缓冲，批量投递摊销陷入成本。没有这条，外迁即死；
- 双态语义一致且可测：同一驱动两种部署下行为一致，这本身构成 A20OS 的测试资产（同一契约测试套件分别在两种部署下运行）。

## 必须避免的陷阱

- **数据面不得跨边界两次**。“内核 VFS → 用户态 FS → 内核块驱动”式回旋路径是微内核经典的性能坟场；要么整段在内核（主存储），要么整段外迁（次要 FS 自带缓存、直接块访问）；
- **外迁不得以关闭 SMP、降级并发或预触页为代价**换取通过；
- **双态部署不得引入语义分叉**：接口抽象层不得出现“仅内核态可用”的隐式能力，否则用户态部署就是假的。

## 分阶段路线

每阶段有独立验收标准，前一阶段未达标不得进入下一阶段。

### 阶段一：核心原语契约化（已完成）

Native ABI 成为研究本体的前提是其语义**显式、可测、防退化**。

范围：句柄 rights 代数（dup 只收缩、类型合法掩码收敛、channel 传递交集 `ρ_recv = ρ_send ∩ ρ_transfer`）、channel 背压与关闭语义（满→WOULD_BLOCK/阻塞唤醒、peer 关闭→CANCELED、FIFO 序）、EventQ 语义（重复 watch=更新、超时分级、ring 满丢弃但保唤醒）、VMO 生命周期（句柄关闭后映射存活、懒物化、对象计数回归基线）。

验收标准：`user/tests/test_native_contract.c` 全分区通过，`make smoke-native-contract` 在 riscv64 通过；loongarch64 构建通过（运行时验证受镜像条件限制时须记录）。契约文档同步更新到 [../native-abi/](../native-abi/)。

验证状态：四分区（ralg/bp/evqc/vmol）在 riscv64 验证通过，loongarch64 构建通过；修复了 `CHANNEL_ENDPOINT`/`EVENT_QUEUE` 类型掩码缺 STAT 的问题。

### 阶段二：Native ABI SMP 正确性收口

`native-shmring` 在 SMP=2/8 下约 30% 概率的内存破坏从“低优先级”升级为**阻塞项**：Native ABI 是研究本体时，其核心数据面在 SMP 下不可靠意味着后续一切结论无效。

范围：共享 VMO + channel 批量句柄/大块传输在 SMP 下的页表/帧引用交互（诊断挂载点：`frame_trace_dump_pfn`、`[VMO-PAGE]`、`[PFA DIRTY-SPLIT]`、`[LOCK-STALL]`）。

验收：`smoke-native-shmring` 在 SMP=2/8 下连续 20 轮零失败；诊断挂载点不报告脏帧回填；Linux ABI 同负载压力无退化。

并发稳定性：SMP=2/8 压力测试连续 20 轮零失败零挂起（M5 修复 `98a1260`/`1af0d02`）；`[VMO-PAGE]` 串口诊断降级为 `vmo_dirty_frames`。

### 阶段三：驱动双态部署框架 + DMA 真隔离

- 将 udriver 接口（MMIO 授权、IRQ→EventQ、DMA VMO 契约）推广为驱动唯一编写接口；选一个现有内核驱动（候选：goldfish RTC 之外的第二样板，如 virtio-input）做第一份“同源码双态部署”；
- 引入 IOMMU（QEMU virt 平台的 RISC-V IOMMU / 相应架构等价物）替换“内核分配 + pin + 信任上报”模型，DMA 映射由 IOMMU 页表强制；
- 驱动崩溃恢复从 ubd 个案推广为框架能力（在飞请求失败传导 + 重挂载）。

验收：同一份驱动源码以内核态和用户态两种部署通过同一套功能契约测试；无 IOMMU 授权窗口的 DMA 访问被硬件拒绝（可观测的 fault 事件）。

当前源码状态：框架骨架落地，见 [04-dual-placement.md](04-dual-placement.md)。`drv_env.h` 有 USER/DRVMOD/KERNEL 三后端，但活跃样板使用 USER 与 DRVMOD；virtio-input 的只读内核 probe 与用户驱动共享协议头，完整内核驱动仍是另一套实现；goldfish RTC 内核模块仍复制寄存器常量。DMA ops、连续 DMA heap 和所有权 claim/release 已存在。RISC-V IOMMU 侧已完成 DDT/CQ/FQ bring-up、per-device 翻译 domain 的动态 claim/map/unmap/release（SV39 二级页表，fail-closed）、fault queue 消费（匹配 devid 的 fault record 计数并上报 owner，触发即阻断设备上下文并关闭 bus mastering）以及用户态 DMA 接线（udriver claim 时建 domain，`drv_dma` 的 VMO 翻译走 IOVA）；`/proc/a20/iommu` 暴露 domain/map/fault 计数器。端到端样板是 edu PCI 设备 + `user/svc/uedud.c`（授权窗口内 DMA 成功、窗口外产生并消费 fault、release 后重新 claim 恢复），门禁为 `smoke-iommu-udriver-isolation` 与 `smoke-iommu-discovery`。仍缺：同一完整驱动源码双态部署的契约测试（DRVMOD 完整驱动仍独立实现）、fault 消费的中断驱动化（当前由 `a20_device_get_info` 拉取 FQ）、多设备并发 domain（当前单实例 `g_user_domain`）。因此阶段三的"完整同源双态"验收仍未完成，"未授权 DMA 被设备实际拒绝"子项已在 QEMU riscv-iommu-pci 上达成。

### 阶段四：服务接口 IDL 化

现有 svc 协议（`svc_proto.h`、`shmring_proto.h`、`ubd_proto.h`）是 ad-hoc 手写结构。服务数量增长前引入 IDL（FIDL 式）：接口可描述、可版本化、生成双端绑定，channel 上传输的消息格式由 IDL 定义而非约定俗成。

验收：svcmgr/registry/健康探针协议由 IDL 生成；新旧协议互操作期有版本协商；手写 proto 头退出活跃树。

当前源码状态：`a20_services.idl`、`tools/a20idl.py` 和 ignored 的构建生成头已接入；服务绑定槽位（svc/ping/shmring/chand/rtcd/ubd）与 shmring 几何常量也已进入 IDL 并随生成头分发。四个手写 wrapper（`rtcd_proto.h`、`svc_proto.h`、`ubd_proto.h`、`shmring_proto.h`）已退出活跃树，native 服务二进制直接依赖生成头。C/Rust codec 与动态版本区间协商已实现；双向互操作、畸形 ACK 和 legacy 回退的契约见 [IDL 与人格层 §1.5](05-idl-and-personality.md#15-版本化规则)。

### 阶段五：Linux 人格层重建（starnix 式）

在 Native 原语上重建 Linux ABI 的关键子集（fd 表→句柄表、mmap→VMO/VMAR、pipe/AF_UNIX→channel、epoll→EventQ、futex→原生 futex），与现有直通内核实现并存，跑同一测例做语义 diff 与性能对照。

验收：选定测例集（Linux 功能测例为自然候选）在两种实现下同通过；性能数据记录中位数与异常值；差异清单公开为维护中的兼容性文档。

状态：人格层已完成两阶段实现，`a20_personality.h`（channel-backed pipe）与 `a20_linux.h`（fd 表/mmap/pipe/socketpair/futex/epoll facade）。**字节流与 level 语义已完成**：跨消息拼接读取、部分读、pending 数据保持就绪直到耗尽；`user/cmds/core/pipe_ref.c` 用真实 Linux pipe(2) 跑同一序列，`smoke-native-personality` 要求两个实现输出完全一致的 PIPE_REF 行，native 与 Linux ABI 语义对照通过。剩余：fd 表 byte-stream 语义的完整覆盖、epoll level 触发通用化与更大测例集的语义 diff/性能对照，不把直通实现冒充为人格层。

## 验证纪律

- 每阶段的验收必须来自仓库内可复现的 make 目标，不接受手工结论；
- 性能结论标注中位数与异常值，注明 TCG/真实硬件来源；
- 任何阶段不得为了让测试通过而修改测试本身、预触页、固定睡眠或关闭 SMP；
- 实施推进时同步更新各阶段验收状态与能力清单。

## 驱动架构债务清理（2026-11）

本轮针对“嵌入式 bring-up → 通用 PC/桌面 → 混合内核用户态驱动”演进中遗留的硬编码债务，按五个正交方向落地了以下结构：

1. **设备对象与授权**：新增 `A20_OBJ_DEVICE_CAP` 句柄与 `device_open/get_resource/map_resource/bind_irq/map_dma`（0x0C0C–0x0C10）。句柄绑定 `device_t`、rights 与 owner，关闭或进程退出时撤销 MMIO 映射、IRQ 绑定和 IOMMU 翻译；`a20_start_info_t.device_cap` 由 `driver_manager` 在派生用户态服务时按其描述符 resource mask 创建并注入，`uinputd`/`ubd` 直接使用该句柄，物理基址只保留为脱离管理器手工启动的兼容匹配键。
2. **用户态驱动配额去固定化**：`udriver` 的窗口 claim 与 IRQ 注册改为动态链表，旧 PCI 分配 ABI 的白名单改由板级 `udriver_pci_user_policy_add()` 注册（QEMU edu 不再写死在通用核心）；`udisk` 实例改为按需分配，并新增按实例完成请求的 `device_block_complete_instance`（0x0C11）；`rtw89_broker` 的传输状态移入 `dev->drv_priv`，支持多网卡，并在 embedded/generic 两种部署中都作为内核服务构建。
3. **总线与 IOMMU 框架**：PCI 设备记录改为稳定地址的按需分配，扫描用 epoch 记录、不再使用固定 128 槽位；x86_64-pc/aarch64-efi 枚举全部 MCFG segment，非零 segment 使用各自 ECAM；平台可通过 `pci_mmio_aperture_register()` 为非零 segment 发布 MMIO aperture，ACPI 平台自动从 host bridge `_CRS` 注册，BAR 分配改为可回收区间分配器，并在该 aperture 内与解码该总线的桥非预取窗口（缺失时回退预取窗口）求交（`arch_pci_mmio_window_for_bus(segment, bus, ...)`），未注册的非零 segment 仍 fail closed。IOMMU provider 增加运行时注册表与 `iotlb_sync` 可选操作，AMD-Vi/VT-d 与 RISC-V IOMMU 均实现内核 DMA 域（`domain_alloc`），Surface Apps SMMU 作为通用 stream provider 注册。
4. **驱动模块与部署**：新增稳定 SDK v2（DMA 域/SG、IRQ drain、PCI config/MSI-X、workqueue、fence）并通过 `drv_export_table` 导出；新增 `drv_sdk_register_v2()` 与 `A20_SDK_DRIVER_DESCRIPTOR_V2`，`drivers/external/sdk-v2-probe` 作为参考驱动验证注册、workqueue/fence 与可卸载契约；`A20_DRIVER_FLAG_UNLOADABLE` 接受 SDK v2。运行时 DriverStore 改为解析描述符建立无固定上限索引，设备出现且未绑定驱动时由 `driver_manager_device_added()` 按需加载；boot pass 在索引 store 时也会按 MMIO、PCI 与固定地址匹配已发布设备，因此固定地址模块（例如 `vinput-probe.a20drv`）不再等待一个永远不会发生的热插拔通知；原生服务进程创建移入 `kernel/proc/service_spawn.c`。
5. **DevFS 与策略**：`/dev/dri/cardN`、`renderD(128+N)`、`/dev/snd/controlCN`、`pcmCNDMp/c`、`/dev/fbN`、`eventN` 以及 `rtcN` 由 class 注册表动态投影，静态设备单例节点已移除；新增 `DEV_CLASS_RTC`、`rtc_dev_ops_t` 与 `/dev/rtcN`，`/dev/rtc` 仅保留为聚合兼容节点；用户窗口白名单可由 `a20.driver.window=<base>,<size>,<user|kernel>[,probe]` 启动参数提供，内核框架不再必须认识某个 qemu-virt 槽位。

此外，sysfs 的 DRM 节点已改为按 display class index 生成 `cardN`/`renderD(128+N)`；SDK v2 已加入 Display/Audio/USB 类适配器；udisk 在传入 `device_cap` 时通过 resident VMO + `device_cap_map_dma()` 走 IOVA bounce 路径；没有 IOMMU 路由时按 `udisk_dma_select()` 的显式策略使用私有连续 bounce buffer 的 identity DMA，`a20.udisk.dma=require-iommu` 可让该平台失败关闭，其他错误不降级；挂载点由 `a20.udisk.mount=` 显式指定，缺省按实例生成 `/udisk<instance>`，不再写死 `/ubd`。`uinputd`/`ubd` 已改为 `device_open_mmio` + `get_resource`/`map_resource`/`bind_irq`，MMIO 长度、IRQ 与 DMA 地址都来自 capability。驱动核心最初为每个 `device_t` 增加了生命周期互斥锁，随后在后续收口中进一步将 `probe`/`remove` 释放到全局注册表锁之外（见下文）。

通用 `aarch64-efi` 板级目标已落地：内存来自 UEFI handoff，GICv3/MCFG 来自 ACPI MADT/MCFG，CPU bring-up 走 PSCI；`board_config_t` 不再携带 `ram_base`/`ram_end`，`ARM_PC_RAM_*` 只保留为 UEFI loader 的链接/装载窗口约定。`x86_64-pc` 与 `qemu-virt-x86_64` 的 `board_config_t` 已移除 `ram_base`/`ram_end`/timer ops：RAM 由 Multiboot/ACPI 平台层提供，TSC/HPET/PIT 时基由 x86 平台 timer 校准，`clock_get_ticks()`/`clock_ticks_per_sec()` 在 board 未提供 ops 时回退到架构时基。Surface 四个实例已迁移到 `board = "aarch64-efi"` + `machine.platform = "surface-laptop-7"`；X1E80100 启动布局由 profile 头选择，运行期资源由 `machine_profile` 注入，GCC/reset/TLMM/Apps SMMU 已分别注册为通用 clk/reset/pinctrl/iommu_stream provider，`surface_drvmod.c` 不再导出这些私有符号。驱动核心已把 probe 释放到全局注册表锁之外，使用 per-device probe guard 与 pinned snapshot。`drv_export_table` 已移除 `pfa`/`pfa_alloc`/`pfa_free`/`kallsyms_print`，其余底层符号仍需逐项审计；共享的 `virtio-blk` 模块改用新导出的 `drv_dma_range_end()` 判断直接映射缓冲的物理连续性，不再通过内联 helper 间接引用 `pfa` 全局。

Surface 的 GCC、TLMM、GENI I2C、GENI UART、Apps SMMU、Hall lid 与 QSPI HID 分别使用 mainline DTB compatible `qcom,x1e80100-gcc`/`qcom,x1e80100-tlmm`/`qcom,geni-i2c`/`qcom,geni-uart`/`qcom,x1e80100-smmu-500`/`gpio-keys`/`hid-over-spi` 并优先绑定 firmware 已发布设备。只有 firmware 未描述时才发布机器静态回退，ACPI-only 机器的 fallback 节点携带 QUP/GPI/clock/GPIO 窗口。PCIe 的 segment-aware 枚举、平台/ACPI aperture 注册、按总线 aperture 分配和 BAR 热拔除回收由生产路径实现覆盖；`smoke-pci-segment-aperture-x86_64` 验证 synthetic 非零 segment 的分配/释放/复用与 ACPI `_CRS` 解析，对应的 `test_pci_resources` host 测试位于 `tests` 子模块，子模块未检出时本树无法单独验证该 host 用例。`udisk` 已使用动态实例链表、按实例完成路由和单 worker 挂载队列；驱动退出时实例保留以支持同一块设备的 supervisor 重启重挂载，这是 crash-recovery 契约的一部分。代码、构建与门禁验证已覆盖本轮修改；实体 Surface Laptop 7 启动验收按用户要求暂缓，不作为本轮代码交付的阻塞项。

本轮收尾还补齐了以下此前仅停留在“框架”层面的能力：

- **ACPI 运行期重扫**：uACPI 根节点安装 `Notify()` handler，收到 bus check/device check/eject request 后在串行 worker 中重新求值 `_STA`、为启动时缺席的设备补齐 `_HID`/`_CRS`、注册新出现的 firmware device、注册新主机桥的 `_CRS` aperture，并重新扫描 PCI 拓扑。已绑定设备在 `_CRS` 变化时经正常 teardown 解绑并按新资源重绑；remove 失败则保留旧绑定并在下次通知重试。新出现的非 PCI ACPI 设备会注册；刷新后 `_STA` 报告缺席的设备会走 `device_unregister()`，PCIe 拔出另由 `pci_rescan()` 处理。见 `kernel/firmware/acpi/README.md`。
- **SDK v2 可注册**：新增 `drv_sdk_register_v2()` 与 `A20_SDK_DRIVER_DESCRIPTOR_V2`；`drivers/external/sdk-v2-probe` 使用 v2 descriptor、注册入口、workqueue 和 fence，匹配 QEMU `pci-testdev` 并标记 `A20_DRIVER_FLAG_UNLOADABLE`。装载器的 managed-import 白名单已覆盖 SDK v2 句柄 API，否则可卸载模块会因“无托管卸载契约”被拒绝。
- **SDK v2 卸载门禁**：`tools/a20 test smoke-driver-sdk-v2-unload-riscv64` 通过 `drvctl install --stage-only → activate → unload` 验证真实 `driver_unregister()`、`pci-testdev` 设备解绑、SDK remove 回调、注册撤销、页回收（`pages reclaimed bytes=8192`）与干净关机；门禁已在 QEMU 上 PASS。
- **RTC class**：新增 `DEV_CLASS_RTC`/`rtc_dev_ops_t`，CMOS 与 goldfish RTC 发布 `rtc0` class 设备，devfs 通过 class 注册表动态提供 `/dev/rtc0`；`/dev/rtc` 仍是聚合兼容节点。
- **ALSA 多 PCM**：新增 `DRIVER_PROTOCOL_AUDIO_PCM` 与 `audio_pcm_ops_t`；`/dev/snd/pcmC<card>D<device>p|c` 由卡片 PCM 集合投影，旧驱动仍默认 D0。`smoke-audio-pcm-multi-riscv64` 用双 PCM 测试卡验证 D0/D1 playback 与 D1 capture 的真实打开，门禁已在 QEMU 上 PASS。
- **MSI-X 向量回收**：`pci_msix_alloc_vectors()/free_vectors()/release()` 由 PCI core 记录向量范围；`device_unbind()` 在 remove 后、probe 失败清理时都调用 `bus_type::cleanup`，PCI cleanup 禁用 MSI-X 并归还向量。`smoke-msix-vector-reuse-x86_64` 通过 PCI `pci-testdev` 的重复绑定验证 `allocated reused=0 → freed → allocated reused=1`，门禁已在 QEMU 上 PASS。
- **udriver PCI 白名单**：通用核心不再包含 `0x1234:0x11e8`；legacy allocation ABI 按已发布的 PCI function 动态查找，QEMU 板只通过 `udriver_policy_add_window()` 发布 MMIO 窗口策略。
- **导出表收口**：`drv_export_table` 已移除 `pfa`/`pfa_alloc`/`pfa_free`/`kallsyms_lookup`/`kallsyms_print`；剩余 `kmalloc/kfree/printf`、`vmo_*`、`proc_*` 等是模块运行所需的底层 substrate，保留项仍按驱动契约逐项审计。
