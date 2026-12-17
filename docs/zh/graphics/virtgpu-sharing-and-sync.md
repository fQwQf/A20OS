# Virtgpu 传输、scanout 与共享缓冲

native virtgpu 传输路径现在双向都发送固定的 virtio 线格式负载。`RESOURCE_ATTACH_BACKING` 提供 guest 页；传输命令不再携带另一份 entry 列表。DMA cache 维护覆盖已挂载的 VMO。普通资源使用零 stride/layer-stride，这是非 blob 协议的要求。host 侧校验与格式相关的 box 与偏移。

由 host 渲染的 framebuffer 通过 `SET_SCANOUT` 与 `RESOURCE_FLUSH` 呈现。CPU framebuffer 路径在 flush 之前恢复它自己的 scanout 资源，从而避免在渲染到 host texture 之后仍然显示未更新的 guest 后端。

`SUBMIT_3D` 请求一个 host GPU fence 并等待其响应。同步后端只在该 fence 真正完成之后导出已完成的 `sync_file`。对已完成的 fence，实现了输入 `sync_file`、poll、`FILE_INFO`（含 details）、`MERGE` 与 deadline 提示。该 DRM adapter 目前还没有异步 fence 生产者。原生内核 fence 已有一次性 watch/显式撤销，可从完成上下文调度后台 work；它不自动改变这里的同步提交或 sync-file 导出行为。登记 owner 必须保留到 callback 退休，已调度工作另行排空；不能将 fence terminal 当作 backing 可回收证明。一个设备互斥量对提交、CPU 同步与 fence 导出排序；操作完成时唤醒等待者。

GEM backing 已使用原生固定 resident RAM 工厂；最初分配任务的 cgroup charge 和 owner pin 随 VMO 存活，导入/映射到另一文件或进程不转移 charge。创建失败、最后一个 backing 引用退出或失败清理确认后按原生 MM 契约交还。独立 DMA 页 pin 与 map_vmo 不保留预算 owner；需要预算存活的请求另持 VMO，或显式通过 map_owned_vmo 保留整个固定 RAM backing。后者保持原始 charge 归属，未映射页也保留，不赋予接收文件权限或自动建立跨设备 attach。确认失效后 owner 在 domain 锁外退休，失败清理继续保留。

PRIME 导出持有活跃的 GEM 对象并映射同一个 VMO，取代了 memfd 快照与 64 项描述符表。`dup` 与 `SCM_RIGHTS` 保留该文件及其对象 pin。导入的缓冲在导出方 `GEM_CLOSE` 与 fd close 之后仍然存活。最后一个描述符关闭之后映射仍保留 VMO。导出标志使用 Linux 的 `DRM_CLOEXEC=O_CLOEXEC` 与 `DRM_RDWR=O_RDWR`。

`DMA_BUF_IOCTL_SYNC` 在 START READ 时下载 host 数据，在 END WRITE 时上传 CPU 数据。该同步后端支持 sync-file 的导出/导入与 poll。CPU 同步目前覆盖线性的 level-zero 资源；压缩格式、mip 链与数组布局需要进一步的布局跟踪。GEM 的 ID 在每 publication 内分配，handle owner 属于每个 open file；通过 PRIME/GEM_OPEN 才能建立另一文件的引用，同一文件重复导入幂等。正常最后 close 回收本文件 GEM/FB，保留其他文件、dma-buf 与 VMA 的独立存储引用。完整 master/auth、只读共享权限与命令流隔离仍未实现。不导入任意外部 DMA-BUF exporter。

设备 mmap 分派使用 `vfile_ops_t.mmap`，由 DRM 与 DMA-BUF 文件共用；syscall 层不再识别 DRM 文件。当前模块 ABI 为 12，旧模块必须重建；本轮私有 handle/FB owner 不改变公开布局。

## 覆盖范围

四 CPU 抢占式 x86_64 与 riscv64 guest 配合 host virgl 覆盖：

- native 资源分配与 96 个并发对象；
- 非均匀上传、擦除 guest 后端、下载并比对；
- 真实由 host 渲染的红、蓝像素；
- 针对 host 资源的 DMA-BUF CPU 上传与下载；
- native fence 导出、依赖导入、poll 与 `FILE_INFO`；
- 双向共享 mmap 写入、80 个并发导出、跨 fork 的 `SCM_RIGHTS`、导入方先于导出方拆除、fd 关闭后映射仍可用；
- sync-file merge、details、deadline 提示与非法参数拒绝。

`make smoke-drm-prime` 是可复用的非 virgl 共享回归门禁；同时要求 `DRM_FILE` 标记，覆盖两个独立 open 的未导入拒绝、PRIME 导入、直接 close 自动移除 framebuffer/handle 与 VMA 保留，不把既有 host virgl 历史记录当成本轮硬件渲染证据。ARM32 与 AArch64 内核构建以及七项架构边界断言也在覆盖范围内。这些是接口测试；Minecraft 的实际可玩性另行验证。

大请求、后端挂载与 fenced 提交现在使用与短命令相同的「中断优先」等待策略：订阅之后重新检查 used index，为启动阶段或 IRQ 注册失败保留有界的 poll/yield。这消除了运行时任务进入睡眠之前固定的 65,536 次 cache 同步轮询。

## VirtIO-GPU Venus、Blob 资源与 DRM SYNCOBJ

为支持客体 Vulkan（Mesa Venus）与 DXVK，`kernel/drivers/gpu/virtio_gpu.c` 与 `kernel/drivers/gpu/drm.c` 在既有 virgl 路径之上扩展了 VirtIO-GPU 1.2 Blob 与多上下文协议：

- **共享内存窗口（SHM）与 Blob 映射**：PCI 传输（`kernel/drivers/bus/pci_bus.c`）解析 `VIRTIO_PCI_CAP_SHARED_MEMORY_CFG`（id=1，host-visible 窗口），MMIO 传输探测 v2 SHM 寄存器；驱动协商 `VIRTIO_GPU_F_RESOURCE_BLOB`，实现 `RESOURCE_CREATE_BLOB` / `RESOURCE_MAP_BLOB` / `RESOURCE_UNMAP_BLOB`，并通过 per-blob 物理映射 owner（持有 GEM pin 与设备映射 owner 至最终 VMA 退休）把 host-visible blob 暴露给用户态 `mmap`。SHM 空间回收采用预分配节点有序链表以防碎片丢区间；仅在 host unmap/unref 确认成功或返回已不存在（`-ENOENT`）后释放 SHM 与本地对象，传输不确定时保留待 reaper 重试（并在 `store_lock` 下读取回收状态）。AArch64 `qemu-virt-aarch64` 启用高地址 PCIe ECAM（`0x40_1000_0000`）与 32 位 PCI MMIO 窗口（`0x1000_0000..0x3efe_ffff`），仅对经 PCI 能力表确认为 VirtIO `SHARED_MEMORY_CFG` 的 64 位可预取 BAR（如 `hostmem=256M`）采用按需用户态物理映射而不占用内核固定 MMIO 窗口；本次 `virtio_transport_t` 与 `gpu_dev_ops_t` 布局扩展按策略将内部驱动 `A20_DRIVER_ABI` 提升至 `15U`。
- **多 Capset 上下文与 Ring 提交**：`DRM_IOCTL_VIRTGPU_CONTEXT_INIT` 支持按 capset（如 Venus capset=4）与 ring 数量初始化上下文：明确主机拒绝时立即清除上下文 ID，仅传输不确定时保留关闭/reaper 清理责任；`EXECBUFFER` 在 GPU 互斥锁外解析并等待所有输入二进制/时间线 syncobj 依赖（支持设备下线唤醒取消）、校验 `ring_idx < num_rings` 后提交，仅在成功提交后重置输入并触发输出 syncobj；VirtIO-GPU 上下文 ID 与资源 ID 分离分配（`virtgpu_next_ctx` 从 1 起递增，资源 ID 保留 1 给启动 scanout）。
- **DRM SYNCOBJ（同步提交模型）**：基于当前同步 `SUBMIT_3D` 模型实现了二进制与时间线 syncobj（create/destroy、wait/timeline_wait、reset/signal/timeline_signal、transfer、handle↔fd 与 `sync_file` 互转）：信号路径在 `g_drm_syncobj_lock` 下直接向所有活跃 waiter 锁存已满足的依赖，防止后续并发 `SYNCOBJ_RESET` 丢失已完成信号；`WAIT_AVAILABLE` 仅用于 `TIMELINE_WAIT`，`SYNCOBJ_TRANSFER` 在源点尚未就绪时返回 `-EINVAL`（除非指定 `WAIT_FOR_SUBMIT` 阻塞等待并直接消费已锁存依赖）；`EXECBUFFER`、`SYNCOBJ_WAIT`/`TIMELINE_WAIT` 与 `SYNCOBJ_TRANSFER(WAIT_FOR_SUBMIT)` 均绑定发起设备（`ctx->device`），设备下线时统一唤醒并以 `-ENODEV` 取消，而不影响跨设备导入到在线对端设备上的等待者。异步未完成 host fence 挂载到 syncobj 与未完成 `sync_file` 导出仍属后续工作。

回归覆盖包括 `smoke-gpu3d-x86_64` 与 `smoke-gpu3d-aarch64`、配套 `tests` 仓库伴随分支（本轮实测参考提交 `482c8cb`，主仓 `tests` gitlink 保持固定于 `75640ae`）中的 `test_drm_binding` / `test_drm_scanout` / `test_drm_scanout_mapping` 主机夹具测试，以及 `xfce-{x86_64,aarch64} --with-wine` 下的实时 `vulkaninfo --summary` 枚举验证；上述桌面整合说明见 [XFCE 可选 Wine 与 3D 支持](../distro/wine.md)。
