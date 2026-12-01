# PCI 与 VirtIO 驱动开发

A20OS 的 PCI/PCIe 枚举、BAR 资源和 modern VirtIO transport 由 VirtualBox ARM64、VirtualBox x86_64 以及多种 QEMU/物理平台共享。平台相关运行细节见 [VirtualBox 驱动栈](../../platforms/virtualbox.md)、[VirtualBox ARM64 运行手册](../../platforms/virtualbox-aarch64.md) 和 [VirtualBox x86_64 运行手册](../../platforms/virtualbox-x86_64.md)。

## PCI 发现路径

平台先获得 ECAM 地址和 bus 范围，再调用：

```c
pci_enumerate(ecam_kernel_va, first_bus, last_bus_exclusive);
```

枚举器注册 `pci_bus`，扫描 bus/device/function，为每个 function 创建长生命周期 `device_t`、PCI 私有 `plat_data` 和资源数组，然后 `device_register()`。此时 BAR 只被记录，尚未保证启用/分配；具体驱动 probe 调用 `pci_enable_and_assign_bars(dev)`。

VirtualBox ARM64 的 ECAM 来自 UEFI ACPI RSDP -> XSDT/RSDT -> MCFG。`aarch64-efi` 与 `x86_64-pc` 遍历 MCFG 的全部 segment：AArch64（`kernel/arch/aarch64/platform/pci_host.c`）与 x86_64 均实现 `arch_pci_segment_init()` / `arch_pci_segment_supported()` / `arch_pci_config_read32_segment()`，segment 0 保留各自架构 HAL（含 x86 legacy 回退），非零 segment 使用各自 ECAM 访问；INTx 通过弱符号 `arch_pci_intx_irq_segment()` 路由（未提供跨段路由的平台对非零 segment fail-closed 返回 `-1`）。平台用 `pci_mmio_aperture_register(segment, base, length)` 为某个 segment 注册 CPU 物理 MMIO aperture；未注册的非零 segment 仍 fail closed，只使用固件已分配 BAR。ACPI 平台在枚举前调用 `acpi_pci_register_mmio_apertures()`，从 PNP0A03/PNP0A08 host bridge 的 `_CRS` 自动提取 memory window（优先低于 4 GiB 的窗口，确保 32 位 BAR 也能分配）：非零 segment 总是尝试注册；segment 0 只在架构没有 host window 时注册，因此 x86 保持既有窗口，aarch64-efi 则用 `_CRS` 覆盖未分配 BAR。`pci_bridge_mmio_window()` 按 4 字节对齐读取 Type-1 桥 `0x20`/`0x24` 寄存器（以 `(pf_lo & 0xfU) == 0x1U` 判定 64 位 prefetchable），在 prefetchable 超出 host aperture 时继续尝试 `0x20` 非 prefetchable 窗口，再由弱符号 `arch_pci_mmio_window_for_bus(segment, bus, ...)` 与对应总线窗口求交；架构仍可整体覆盖该符号。

## PCI ID 表

```c
static const device_id_t ids[] = {
    { .vendor = 0x8086, .device = 0x100e,
      .subvendor = VENDOR_ANY, .subdevice = DEVICE_ANY,
      .driver_data = MODEL_82540EM },
    { 0 },
};
```

`vendor/device` 是 PCI configuration space 的 16 位值。未限制的 subsystem 字段必须显式填 ANY。class 驱动使用 ANY ID 表和 `driver_t.match`，在 bus ID 匹配后验证完整的 class/subclass/prog-if；不能只检查 class/subclass 后假定所有 programming interface 相同。

匹配后 `dev->matched_id` 可读取 `driver_data`。`pci_device_id(dev)` 返回 `vendor << 16 | device`；`pci_class_code(dev)` 返回 `class << 16 | subclass << 8 | prog-if`。

通过 `pci_device_find_get(segment, requester, &device)` 可查找已发布的 function，成功取得设备引用后须 `device_put()`；未绑定设备也可查询。查找以 `(segment, requester)` 为键；平台没有该 segment 的 config 访问时不会回退到 segment 0，而是因没有发布记录返回 `-ENODEV`。引用保留元数据，不能冻结物理热插拔或驱动绑定；需要一致的 lookup/config/lifecycle 观察时，用外层 discovery 事务覆盖完整操作。

`pci_device_scope_get(client, scope_bus, first_devfn, last_devfn, &anchor)` 可查询 client 或上游 bridge 是否位于指定 bus/devfn 范围，成功返回需配对 `device_put()` 的引用。它检查核心注册状态、live 身份、唯一父桥、完整窗口包含关系、循环与重叠路由；不会以更宽的 subordinate 区间猜测缺失桥。范围包含 function 位，查询不重扫或写配置，也不自动建立 parent/dependency。引用不保证物理存在或 DMA 隔离；错误与 AMD Range 辅助查询见 [桥路径与作用域](native-runtime.md#pci-桥路径与-amd-range-补充查询)。

`pci_requester_reserve(owner, segment, ids, count, &reservation)` 原子占用复制的显式 requester 集合，同 owner 重叠也拒绝；成功保留 owner 引用，注销/替换不会自动释放，用 `pci_requester_release()` 显式回收。输入最多 128 项；旧入口只接受 segment 0，已经验证固件 segment 的内核 IOMMU/IVRS owner 使用 `pci_requester_reserve_segment()`。不要求键已发布、不推断 alias 或授予 DMA。契约见 [集合占用](native-runtime.md#pci-requester-集合占用)。

RISC-V IOMMU 的原生和用户 domain 都在 DC 发布前接入同一 requester 登记，冲突拒绝，失效失败保留占用。原生成功 shutdown 后直到最后 domain put 才释放占用；用户成功 release 才释放。它只占用显式单个 RID，不推断 alias，见 [原生运行时](native-runtime.md)。

AMD-Vi 的 [保留路由对象](native-runtime.md#保留路由对象与控制器生命周期) 在上述观察接口之上组合 IVRS、原 requester/alias 路径与被动控制器绑定。它保留查询对象和资源租约，并在解绑后拒绝活跃路由校验；仅 acquire 不占用 requester；requesters 可复制完整固件声明集合；显式 reserve 检查每个成员的发布/身份/路径、用户归属和 BME，再原子占用并保留成员引用。成员消失/替换使校验失败但继续占用，仍需调用者通过各所属驱动停止 DMA；不证明硬件隔离或建立 DMA domain。

`amd_iommu_route_policy_create()` 还可将完整声明集合中任一成员（含 sibling alias）的匹配 IVMD 逐记录复制为独立 `driver_dma_policy`，供带约束的 managed domain 做整批权限预检及 Unity 地址核对。相关 ExclusionRange/未知 flags 拒绝，不降级为无约束映射。它不自动占用 requester、保持绑定或配置硬件，见 [IVMD policy](native-runtime.md#从-ivmd-构造独立-dma-policy)。

## BAR 处理

probe 首先：

```c
int ret = pci_enable_and_assign_bars(dev);
if (ret < 0)
    return ret;
resource_t *regs = pci_get_bar_resource(dev, 0);
```

调用者必须先停止设备提交并排空 DMA；该 helper 会在 BAR sizing 和规划期间暂时关闭地址 decoding 与 bus mastering，计算大小，为 x86_64 或 LoongArch 未分配的 MMIO BAR 从平台 PCI 窗口分配地址，启用 memory/bus-master，并把 MMIO BAR 转换成 `RES_MMIO`。原始 BAR 为零可能表示“已实现但固件尚未分配”，因此仍须写全一 sizing；只有 sizing mask 也表明 size 为零时才是未实现 BAR。分配时必须保留 sizing mask 返回的 I/O、32/64 位和 prefetchable 类型位。

LoongArch 分配必须完全落在 `PCIE_MMIO_BASE..PCIE_MMIO_BASE+PCIE_MMIO_SIZE`，越界时 probe 失败而不是写入截断地址。已分配的 I/O port BAR 发布为 `RES_IOPORT`；未分配的 I/O BAR 没有端口分配器，不猜测端口。INTx 只有经 host 路由为驱动 IRQ 后才追加 `RES_IRQ`。

64 位 BAR 占两个配置 BAR slot，但只生成一个 MMIO resource，所以必须用 `pci_get_bar_resource(dev, physical_bar_number)`。校验 `end >= start` 和最小 aperture 大小后才能访问。资源中的 BAR 地址是 CPU 物理地址；驱动用 `pci_map_bar(dev, physical_bar_number)` 获取受管映射，不能直接访问资源地址。

BAR 更新由 `driver_discovery_begin/end` 生命周期事务串行化。新 MMIO 分配跳过已发布设备声明、active claims 和物理存储保留区；已有非零 BAR 先核对其他 owner 的 active claims 与物理存储，再调用可能建立映射的 reachability hook。受管 RAM 与 ACPI 表页由启动导入保护；其他可信存储可使用独立的 `driver_memory_reserve()` 对象。全部 BAR 规划通过后，才写入新的分配地址并发布资源表。规划失败会恢复原 command，保留原 BAR 和资源元数据；失败前已预留的区间记录可能保留到设备移除。sizing 本身仍会临时写 BAR，此保证不涵盖设备消失或 PCI 配置写入失效。

`pci_map_bar()` 通过受管映射申请资源占用；MMIO 映射撤销完成后才释放占用。它使用基本 claim，不自动核对全部未绑定设备声明。需要保留非 BAR aperture 的调用者，应另行使用 `driver_resource_request_checked()` 并管理完整窗口的生命周期。AMD-Vi 被动 PCI 驱动已采用此路径，保留固件视图与完整窗口占用；只读启动报告本身不保留占用，也不承担硬件接管。详细接口与限制见 [原生驱动运行时](native-runtime.md#资源占用与受管映射)。

## MSI-X

`kernel/drivers/bus/pci_msix.c` 提供与协议无关的 MSI-X 层：解析能力、按平台提供的信息编排表项、分配向量。每设备 MSI-X 状态（`pci_msix_state_t`）与向量范围登记（`struct pci_msix_vectors`）均采用互斥锁保护的动态链表，没有固定 32 设备上限；`pci_msix_disable()` / `pci_msix_free_vectors()` 释放对应节点（映射失败不留悬空条目），且 mask/affinity 辅助路径避免持 `g_msix_lock` 自死锁。协议驱动只声明"我要几个向量"。

```c
int base = 0;
int r = pci_msix_alloc_vectors(dev, vectors, &base); /* PCI core owns range */
if (!r) r = pci_msix_enable(dev, vectors);           /* 关 Enable + 置 function mask */
for (i = 0; i < vectors; i++)
    pci_msix_program_vector(dev, i, base + i);      /* 表项初值，先 masked */
request_irq(base + i, handler, 0, dev);             /* 装 handler */
pci_msix_set_vector_mask(dev, i, 0);                 /* 逐项解除 mask */
pci_msix_commit(dev);                                /* 清 function mask，置 Enable */
```

失败一律回到 `-EOPNOTSUPP`/`-EINVAL` 等负 errno，由驱动退回 INTx 或轮询；不允许"半装好"的中间态存在。`pci_msix_release(dev)` 负责关闭 capability 并归还该范围；`device_unbind()` 在驱动 `remove()` 成功后、probe 失败清理时都会先调用 PCI bus 的 cleanup，因此热拔除/驱动卸载/失败探测即使驱动路径忘记释放，也会由 core 回收向量。`pci_msix_alloc_vectors()` 记录首次可用范围并在同一 function 重新绑定时复用；门禁 `smoke-msix-vector-reuse-x86_64` 要求第二次分配出现 `allocated reused=1`。重复 `pci_msix_release()` 是幂等的。

### 表在哪里：两个字段，两种编码

能力头之后偏移 `0x10` 是 **Vector Control**（PCIe 形式），偏移 `0x04` 是**Message Address Lower**（继承自 PCI 之前的 MSI 编码）。两处都可能描述同一件事，且**字段决定编码，不由设备决定**：

| 字段 | BIR 位 | 偏移位 | 偏移是否缩放 |
|---|---|---|---|
| Vector Control | `[3:1]` | `[31:12]` | 是，字节偏移 = 值 << 4 |
| Message Address Lower | `[2:0]` | `[31:3]` | 否，字节偏移就是值 |

`pci_msix_capability()` 优先读 Vector Control，读到零则退回 Message Address Lower，并在 `pci_msix_info_t::from_vector_ctrl` 里记录来源。

为什么 Vector Control 常读到零：**它由平台固件写**。用 `-kernel` 引导意味着没有任何固件跑过，所有设备的 Vector Control 都是零。QEMU 的 virtio-pci （`virtio_pci_dc_realize` → `msix_init_exclusive_bar`）和 e1000e 都走`msix_init()` 里的 `pci_set_long(config + PCI_MSIX_TABLE, ...)`，即把表位置写进 Message Address Lower，用的正是 pre-PCIe 编码。所以这不是兼容包袱而是实际布局。

两处都是零时，BIR 0 / 偏移 0 与"没人配置过"无法区分，`pci_msix_enable()`返回 `-EOPNOTSUPP` 并保留传统中断路径——对 BAR0 是 I/O 窗口的设备，照字面解释会把表项写到活寄存器上。

**BAR 号是实现细节，不要猜。** QEMU 的 virtio-pci 表在 BAR1（`msix_bar_idx = 1`），e1000e 在 BAR3，virtio spec 一个字都没规定。表项写完立刻读回，不符就是打错了窗口，`pci_msix_program_vector()` 因此会拒绝`"this window is not an MSI-X table"`。

### `queue_msix_vector` 是表索引，不是中断号

common config 偏移 `0x1A`（与队列选择 `0x16` 配合使用）里的值是 **MSI-X 表的第几项**，不是这条中断线的号。QEMU 的 `virtio_pci_common_write()` 会判`val < proxy->nvectors`，超界就不调用 `msix_vector_use()`，之后`msix_notify()` 因为 `msix_entry_used[vector]` 为 0 直接返回——表项看起来编程得完全正确，永远不会有中断。把 208 写进去正是这样。

表项本身携带的是中断号（`pci_msix_program_vector()` 写进 message data），两处不要混。

### 平台钩子与消息地址

```c
int arch_msix_message_address(uint32_t vector, int cpu,
                              uint32_t *addr_lo, uint32_t *addr_hi);
int arch_msix_vector_setup(uint32_t vector, int cpu, int masked);
int arch_irq_msix_vector_range(int *base, int *end);
int arch_irq_msix_cpu_count(void);
```

前两个是 weak 符号，默认返回负 errno；`arch_irq_msix_vector_range()` 给出本平台的向量窗口，`arch_irq_msix_cpu_count()` 给出合法目标 CPU 的个数，只有 x86_64 实现了它们：向量窗口 `0xD0..0xF0`，LVT 按 `LAPIC_LVT_TIMER + ((V - 0x10) & 0xFF) * 16` 定位，CPU 个数取 `smp_online_cpu_count()`。其他架构返回失败，驱动因此停在轮询或 INTx，而不会去编程一条永远不会被投递的中断。`arch_irq_msix_cpu_count()` 返回 1 时只有 `PCI_MSIX_CPU_BOOT` 合法，迁移请求会被干净地拒绝。

消息地址必须是 **APIC 自己那一页的基地址**（x86_64 上是 `LAPIC_PHYS_BASE` `0xFEE00000`），向量放在消息数据里，不放在地址里。真实硬件确实会忽略该页内的偏移，但软件没有理由去依赖这一点：LAPIC 窗口同时是寄存器文件，把向量 OR 进地址得到的偏移落在前 1 KiB 内，实现按寄存器写解码，**什么都不投递，也不报错**。表项编程正确、message control 正确、function mask 已清，设备照常 notify，就是一条中断都没有。向页基址投递是所有实现都解释为"这是一个中断"的唯一地址。

`cpu` 是这条消息要交给哪个处理器，boot CPU 是 `PCI_MSIX_CPU_BOOT`（0）。x86_64 把它翻译成 `LAPIC_PHYS_BASE + (apic_id << 12)`（xAPIC 物理目的模式，APIC ID 取自 `smp_logical_to_hw()`）。**LVT 住在目标处理器自己的 LAPIC 页里**，所以给别的 CPU 编程必须在那里执行：`arch_msix_vector_setup()` 在目标不是当前 CPU 时把请求经 IPI（向量 `IRQ_VECTOR_MSIX_VECTOR`）下发到目标 CPU，等它回 ack 再返回。没有这一步，表项会指向一个从未被 unmask 的 LVT，一条中断都不会来。

### 把条目迁到别的 CPU

```c
int pci_msix_set_affinity(device_t *dev, unsigned index, int cpu);
int pci_msix_get_affinity(device_t *dev, unsigned index, int *cpu);
int pci_msix_set_all_affinity(int cpu);
unsigned pci_msix_affinity_snapshot(pci_msix_affinity_entry_t *out, unsigned max);
```

`index` 是表索引，和 `queue_msix_vector` 是同一个坐标系。`pci_msix_set_affinity()`的顺序是固定的：先让平台把**目标 CPU** 上的 LVT mask 住（平台不支持就到这里为止，表项一个字节都没动），再 mask 该条目、改写 `message address`、读回校验，然后解除目标 CPU 上的 LVT mask，最后解除条目 mask。写入与读回之间条目是 masked 的，所以迁移过程中不会有中断丢在两个 CPU 之间。

失败时的状态要分两种读：

- **地址回读不符**（`pci_msix_program_vector()` 之外同一类"打错窗口"的错误）返回`-EIO`。写本来就没进去，条目地址仍是旧 CPU 的，所以回滚按成功路径的镜像执行：先把**旧 CPU** 的 LVT 重新 arm 回来，再解除条目 mask，条目与控制器两侧都回到调用前的状态，`target_cpu[index]` 不动。旧 CPU 的 LVT 没能重新 arm 时打一条 `kerr` 并让条目保持 masked（宁可停住也不丢中断），返回的仍是 `-EIO`。
- **远端 LVT 没能 arm**（IPI 超时等）返回平台的 errno。**此时地址已经是新 CPU 的，条目保持 masked，不再回滚**——设备被 mask 住、数据发不出去，这是唯一不丢中断的落点。调用方拿到错误就应当知道这条 vector 现在是不通的，需要重试或退回。

`cpu` 越界或平台没有 per-CPU 目的地时返回 `-EINVAL`/`-EOPNOTSUPP`，状态不变。目标已经是该 CPU 时直接返回 0，不产生一次多余的远端 IPI。

`pci_msix_set_all_affinity()` 是遍历所有已登记 MSI-X function 的便捷版本，供`/proc/a20/irq_affinity` 这种"整机一个值"的运行时旋钮使用；它逐条目调用上面的单条目版本，返回第一个失败的 errno。**批量迁移不是一个事务**：已经迁走的条目留在新 CPU 上，失败的条目按上面的规则留在各自的状态上。`pci_msix_get_affinity()` / `pci_msix_affinity_snapshot()` 读的是内核侧的记录，不是回读硬件，回读只在写入路径上做。

驱动自己调用这些接口不需要额外注册任何东西：`pci_msix_set_affinity()` 与`pci_msix_get_affinity()` 已在 drvmod 符号白名单里，`.a20drv` 模块可以直接用。

## PCI probe 模式

```c
static driver_t my_driver = {
    .name = "my-pci-device",
    .id_table = ids,
    .bus = &pci_bus,
    .probe = my_probe,
    .remove = my_remove,
    .class_ops = &my_ops,
    .class_type = DEV_CLASS_BLOCK,
};
```

把 `.bus` 设为 `&pci_bus` 最清晰。部分兼容驱动设 `NULL` 以同时匹配 PCI 和 VirtIO-MMIO，只有 ID 表和 probe 真正支持两个 transport 时才允许这样做。

生命周期统一采用[核心模型的 PCI 骨架](core-model.md#可编译的-pci-网络驱动骨架)：先 managed rollback、部分实例和 execution stop，再启用/映射 BAR，建立 DMA/IRQ/队列，最后健康检查并返回成功。异步控制器使用[原生请求与队列](request-queues.md)。

BAR 资源保存物理范围，不能把 regs->start 强制转成 CPU 指针。先核对 end>=start 和最小长度，再 pci_map_bar；映射失败即返回错误。初始化或 publication 失败进入可失败退出，停止未确认时保留实例/映射/IRQ/DMA。停止在 call drain 前完成，remove 不承担唯一的请求唤醒入口。

## 协议驱动的可移植契约

PCI 协议驱动只能依赖以下公共输入：

- `device_t`、`matched_id` 与 `pci_class_code()` 提供身份；
- `pci_enable_and_assign_bars()` 与 `pci_get_bar_resource()` 发布物理 BAR，`pci_map_bar()` 提供可访问映射；
- `read*/write*` 提供有序寄存器访问；
- `dma_alloc_coherent_aligned()` 返回 CPU 地址和设备 DMA handle，`dma_sync_for_*()` 转移可见性；
- 队列、descriptor table、共享请求/响应区和 bounce 存储应使用 `driver_dma_buffer_create()`：`driver_dma_buffer_address()` 给出的设备地址是该 allocation 的 DMA 域地址，不能再用 `va_to_pa()` 从内核虚拟地址推导；调用者提供的普通 buffer 必须走显式 DMA mapping 或有界 bounce。
- `request_irq/free_irq` 提供中断能力，或由驱动明确记录轮询模式。

驱动不得包含架构私有 `platform.h`，不得自行加 `PAGE_OFFSET`，也不得假定 DMA handle 等于 CPU 指针。平台若缺少 PCI 枚举、BAR 窗口分配或正确 DMA/cache hook，应在平台层补齐；不能用 `CONFIG_<ARCH>` 把通用协议代码隐藏起来。

当前平台状态：

| 平台 | PCI 发现/BAR | NVMe/HDA/VirtIO Sound 证据 |
|---|---|---|
| QEMU x86_64 q35 | ECAM 与 MMIO BAR 分配 | HDA BDL DMA、virtio-sound PCI PCM/WAV 已验证；NVMe 可绑定 |
| QEMU LoongArch64 virt | ECAM 与 `0x40000000` PCI MMIO 窗口分配 | HDA BDL DMA；NVMe queue/Identify、跨 chunk 写入/flush/读回已联合验证 |
| QEMU RISC-V64 virt | ECAM 与高半核映射的 PCI MMIO BAR 窗口 | HDA 环形 PCM 与 Wayland/PulseAudio 已验证；virtio-sound MMIO probe 已验证 |
| VirtualBox AArch64 | ACPI MCFG；依赖固件预分配且低于已映射范围的 BAR | 通用驱动可编译，尚无 HDA/NVMe 运行日志 |
| 通用 AArch64 EFI（`aarch64-efi`） | ACPI MCFG 多段 ECAM 与 `_CRS` aperture，支持 SMMUv3 `domain_alloc` | 已通过内核编译矩阵与宿主测试，尚未完成实体 ACPI 机器启动验收 |
| QEMU AArch64 virt | 当前 board 只枚举 VirtIO-MMIO | 驱动可编译，不构成 PCI 运行支持 |

LoongArch 验证入口是 `make smoke-pci-portability`。它在同一客户机挂载 HDA codec 与 NVMe namespace，要求 HDA PCM DMA 完成且两个 class 驱动都绑定。目标自动创建 128 MiB 可丢弃 NVMe 镜像，并以 `CONFIG_NVME_SMOKE_TEST` 写入 LBA 0 开始的 17 个 512 字节扇区，强制跨越 8 KiB bounce chunk，再执行 flush、读回和逐字节比较。该配置会改写介质，禁止对普通镜像或真实磁盘启用。

NVMe controller 启用前必须由 `CAP.CSS` 声明 NVM command set，并由 `CAP.MPSMIN/MPSMAX` 覆盖内核使用的 4 KiB memory page；驱动据此设置 `CC.MPS`，并按 `CAP.TO` 等待 `CSTS.RDY`。能力不兼容时 probe 直接返回 `-EOPNOTSUPP`，不能写 `CC.EN` 后等待无意义的固定超时。

## VirtIO transport

`virtio_transport_t` 提供 MMIO 风格的 `read32/write32`、私有数据、legacy 标志和 IRQ。设备驱动使用统一 `VIRTIO_MMIO_*` offset；PCI transport 在内部翻译 common/notify/ISR/device capabilities，MMIO transport 直接访问 slot。block、net、GPU、input 和 sound 都复用该边界；virtio-sound 的同一个协议驱动可绑定 PCI device 25 或 VirtIO-MMIO device 25。

modern PCI 初始化：

```c
virtio_transport_t vt;
if (pci_virtio_transport_init(dev, VIRTIO_ID_SCSI, &vt) < 0)
    return -ENODEV;
```

helper 要求 capability list 中存在 common cfg、notify cfg、device cfg 和有效 notify multiplier。PCI transport 的 `msix_prepare`/`msix_arm`/`msix_teardown` 把 MSI-X 暴露成与 MMIO transport 同形的三个回调，block/net 驱动据此按「MSI-X → INTx → 轮询」的顺序降级，`irq = -1` 只表示这条 INTx 线已经让给了 MSI-X。

## VirtIO feature 协商

标准顺序：设备 status 清零；置 ACKNOWLEDGE/DRIVER；读取 feature words；只写驱动理解的位；必须协商 `VIRTIO_F_VERSION_1`；置 FEATURES_OK 并回读确认；配置所有 queue；最后置 DRIVER_OK。失败可设置 FAILED，但该位不证明 DMA 已停；使用 managed failed-probe 清理，在确认 reset/停止后才释放资源。

不得接受后不实现 feature。例如协商 packed ring、indirect descriptors、event idx 后就必须遵守其布局。当前驱动使用 split virtqueue。

协商按 transport 的寄存器访问接口实现，不复制一个只读低 32 位的伪代码模板：

1. virtio_transport_reset 有界写 0 并等待读回，失败保留 transport、IRQ 和 DMA 存储。
2. 写 ACKNOWLEDGE/DRIVER，分别选择并读取 feature word 0/1；VERSION_1 位于高 word，缺失则拒绝 modern 协商。
3. 每个 word 只提交已实现的 feature；GPU 等还须显式协商自身特性，而不把“观察到”当作“已接受”。
4. 写 FEATURES_OK 并回读，失败进入受管退出。
5. 创建并初始化所有 queue/descriptor/稳定 DMA owner，按正确 cache/barrier 顺序发布地址，最后 DRIVER_OK。
6. IRQ/poll 推进同一队列完成路径；异常完成或超时保留未知 DMA，停止证据与存储退休分开处理。

参考实际 `virtio_gpu_init_transport` 与 [reset 契约](native-runtime.md#virtio-reset-确认与-gpu-退出)，设备专有 feature/queue 限制仍由驱动验证。

## Split virtqueue

descriptor 包含 DMA 地址、长度、flags 和 next。设备可读 descriptor 必须在设备可写 descriptor 之前，具体设备协议可能进一步规定顺序。构造链后同步 descriptor/buffer，写 avail ring 和 idx，屏障后 notify。完成时同步 used ring，验证：

- used id 小于 queue size，并且是本次请求 head；
- used length 不超过提供 buffer；
- 16 位 idx 回绕用无符号差值处理；
- 请求未完成前 descriptor 和 buffer 不复用。

VirtIO-SCSI data-in 的链顺序是 request -> response -> data-in；VirtualBox 会在首个 writable descriptor 处分割 outbound/inbound，因此不能把 data-in 放到 response 前。

```c
/* 构造一次请求：desc[0] 设备可读，desc[1] 设备可写 */
static int submit_request(vq_t *vq, void *out, size_t out_len,
                          void *in, size_t in_len)
{
    uint16_t head = vq->free_head;
    vq->desc[head].addr  = dma_phys(out);
    vq->desc[head].len   = out_len;
    vq->desc[head].flags = VIRTQ_DESC_F_NEXT;
    vq->desc[head].next  = head + 1;

    vq->desc[head + 1].addr  = dma_phys(in);
    vq->desc[head + 1].len   = in_len;
    vq->desc[head + 1].flags = VIRTQ_DESC_F_WRITE;

    dma_sync(vq->desc, sizeof(vq->desc[0]) * 2);
    vq->avail->ring[vq->avail->idx % vq->size] = head;
    vq->avail->idx++;
    dma_sync(vq->avail, sizeof(*vq->avail));
    memory_barrier();
    notify(vq);
    return 0;
}
```

## 现有 VirtIO PCI ID

| 类型 | modern ID | transitional ID | A20OS 驱动 |
|---|---|---:|---|
| network (1) | `1af4:1041` | `1af4:1001` | `virtio_net.c` |
| block (2) | `1af4:1042` | `1af4:1002` | `virtio_blk.c` |
| SCSI (8) | `1af4:1048` | `1af4:1008` | `virtio_scsi.c` |
| GPU (16) | `1af4:1050` | `1af4:1010` | `virtio_gpu.c` |
| input (18) | `1af4:1052` | `1af4:1012` | `virtio_input.c` |
| console (3) | `1af4:1043` | `1af4:1003` | `virtio_console.c` |
| entropy (4) | `1af4:1044` | `1af4:1005` | `virtio_rng.c` |

transitional ID 的 subsystem device 常用来区分 VirtIO type，ID 表必须按现有 bus match 语义填写。

console(3) 与 virtio-guest-agent 共用 device id，本树只有 virtio-serial 设备模型实现驱动使用的端口队列。它的队列顺序与其它设备不同：非 multiport 的 virtio-serial 在 QEMU 里先加 port 0 的 receive/transmit，再加 control 一对，之后才是每个端口自己的一对（`hw/char/virtio-serial-bus.c`）。因此 `virtio_console.c` 只协商 `VIRTIO_F_VERSION_1`、**不协商 MULTIPORT**，用 q0=rx(port0)、q1=tx(port0) 承载唯一端口，并且完全不设控制队列；设备在驱动写 `DRIVER_OK` 时就把 port 0 标记为 guest_connected。若要支持 port 1 以上，必须补上 control virtqueue 的 `VIRTIO_CONSOLE_PORT_OPEN` 握手，而不是简单加队列。

PCI BAR 的 sizing、分配和 capability 地址解析只属于 `pci_enumerate()` 与 `pci_virtio_transport_init()`。驱动、类消费者和 `arch_virtio_*_probe()` 不得再次扫描同一 PCI host 或重写 BAR。QEMU/VirtualBox 的 PCI VirtIO 设备走统一 PCI bus；VirtIO-MMIO 固件节点通过 transport bridge 发布子设备，无固件板使用显式 `virtio_mmio_enumerate()` slot fallback，二者最终进入同一 driver probe，不以运行期 fallback 互相探测。

## Board-bound transport 的发布与重试

PCI 与 `virtio_mmio_enumerate()` 两条路径的差别只有「谁来构造这个 transport」，但它们必须落到同一个可见性规则上：**驱动不会自动出现在设备模型里**。

transport 必须先通过 `device_register()` 发布设备，再由 bus 匹配与 probe 完成绑定。只有成功发布 class 的在线设备才出现在 `device_find_get_by_class()` 中；该 API 返回持有引用的设备，调用者以 `device_put()` 归还。持有设备引用并不允许绕过 class 调用保护访问驱动 vtable。

VirtIO-MMIO 的固件 bridge 在 probe 中建立子设备，并用 devres 在 bridge 解绑时先撤销子设备。显式 slot 枚举按板级声明的 slot 数检查每个位置；空 slot 不终止后面的扫描。VirtIO 子设备仍走统一 VirtIO bus，不在模块入口或 class 消费者中重复探测硬件。

模块自行创建设备时同样使用导出的注册与引用 API，并在 remove 或失败清理中撤销发布。类消费者可缓存受生命周期管理的适配器；解绑后，适配器返回 `-ENODEV`，不得转向另一设备。

## 查询已持有的 function

`pci_user_device_find_index()` / `pci_user_device_find_index_segment()` 对已绑定（包括只读 probe）或 `user_owned` 的 function 只读取现有 BAR/IRQ 清单，保持配置空间、BME、资源声明和 IRQ 路由。跨 segment 查找或内核热插拔/运行时匹配另提供 `pci_user_device_find_any()`、`pci_user_device_prepare()` 与 `pci_device_find_get_any_by_id()`。尚未被持有的 function 仍可走受 discovery 协调的 BAR 准备。查询不能重编程运行中设备；显式 BAR/BME 改动仍需要拥有者先停止硬件。相关测试见 `selftests/pci_segment_test.c`、`selftests/pci_mmio_segment_test.c` 及子模块中的 `test_pci_resources`，行为边界见 [原生运行时](native-runtime.md#已持有-pci-function-的查询)。

## 失败定位

没有 probe 日志时先找 `[BUS] pci ... id=vendor:device`；没有设备说明 ECAM/固件问题。有设备但未绑定，检查 ID 表和 `.driver_init`。BAR setup 失败检查 BAR size/地址窗口。`incomplete capabilities` 是 VirtualBox 控制器模式或 capability 解析问题。feature rejected 是驱动写了设备不接受的位。queue timeout 时同时检查 DMA 地址是否为物理地址、cache sync、descriptor writable 顺序、queue notify offset 和设备 status。

ID 表里只写 `vendor = 0x1af4, device = 0x1000` 这种宽泛 class ID，匹配语义会错，也无法覆盖所有 VirtIO 设备：subsystem 字段必须显式填 ANY。同样不要把不支持的 feature 位写进 `DRIVER_FEATURES` 里协商。

## VirtIO reset 的确认

`virtio_transport_reset(t, timeout_ms)` 使用既有 MMIO 风格 read32/write32；PCI adapter 仍在内部转换 status 寄存器宽度。写 status=0 后必须等待读回 0，不能立即设置 ACK/DRIVER 重新初始化，也不能把 FAILED 当作停止。helper 在任务上下文执行，时间预算 1–1000 ms，另有独立 poll 上限；失败保留 transport、IRQ 和所有 DMA 可达资源，调用者继续通过原生可失败 remove 重试。它不授予 PCI BME、IOMMU 或资源占用权限，不延长裸 ops 的绑定寿命。virtio-gpu 是首个接入者；其他 VirtIO 驱动没有自动迁移，见 [完整契约](native-runtime.md#virtio-reset-确认与-gpu-退出)。
