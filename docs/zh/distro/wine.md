# XFCE 桌面可选 Wine 与 3D 游戏支持（`--with-wine`）

A20OS 将 Wine 集成为标准 XFCE 桌面的**显式可选开关**（`--with-wine` / `WITH_WINE=1`，默认关闭），不单独维护独立的 Wine world 或实例文件。默认执行 `tools/a20 run xfce-x86_64` 或 `tools/a20 run xfce-aarch64` 时，不会打包 Wine、DXVK、FEX-Emu 或任何 Wine 启动器/桌面菜单/MIME 关联，保持基础桌面镜像与缓存键干净。

## 架构与支持矩阵

| 目标架构 | Wine 构建模式 | Windows 程序兼容 | 3D 图形链路 | 内核同步 |
| --- | --- | --- | --- | --- |
| `x86_64` | WoW64（Wine 10.19） | 64 位 PE64 + 32 位 PE32 | VirtIO-GPU Venus（Mesa 25.2.7）+ DXVK 2.4.1 / virgl OpenGL / llvmpipe | `/dev/ntsync` |
| `aarch64` | ARM64EC + WoW64（Wine 10.19） | ARM64 + x86_64 PE64 + i386 PE32（经官方 FEX-Emu PE DLL） | VirtIO-GPU Venus（Mesa 25.2.7）+ DXVK 2.4.1 / virgl OpenGL / llvmpipe | `/dev/ntsync` |

- 仅支持 `xfce` world 下的 `x86_64` 与 `aarch64`（`tools/a20` 与 `tools/mk/targets-pkg.mk` 均会显式拒绝在其他 world 或架构上使用 `--with-wine` / `WITH_WINE=1`）。
- 第三方 Windows 游戏与商业软件不提交进 Git，也不默认打入基础系统镜像；测试或游玩时可通过 `PKG_EXTRA_OVERLAY` 或运行时可写盘接入。

## 构建与启动

```sh
# x86_64：构建并启动带 Wine 的 XFCE 桌面
tools/a20 run xfce-x86_64 --with-wine

# aarch64：构建并启动带 Wine + FEX-Emu 的 XFCE 桌面
tools/a20 run xfce-aarch64 --with-wine

# 仅构建镜像 / 查看展开后的 make 变量
tools/a20 build xfce-x86_64 --with-wine
tools/a20 show-vars xfce-aarch64 --with-wine
```

传入 `--with-wine` 时，`tools/a20` 会自动附加 `WITH_WINE=1 GPU_3D=1 GPU_VENUS=1`，并将根分区下限提升至 5120 MiB（AArch64 下默认内存提升至 4G），叠加 `packages/world/addons/wine.list` 与本地包 `a20-wine`、`a20-mesa-venus`、`a20-dxvk`（AArch64 额外包含 `a20-fex-wine`）。

### 宿主机与客体双层自适应降级

为兼容不同显卡、内核版本与 QEMU 编译选项，图形与加速参数采用两级自动探测：

1. **宿主机侧**（`tools/probe_qemu_host.py`）：
   - **GPU**：优先 `virtio-gpu-gl-pci,blob=true,venus=true,hostmem=256M`，缺失时依次回退 `virgl`（OpenGL 3D）与纯 2D `virtio-gpu`；
   - **加速**：优先 `kvm,honor-guest-pat=on`（x86_64 Venus 需要 guest PAT 以匹配主机 WC 缓存属性）→ `kvm` → `tcg,thread=multi`；
   - **显示与音频**：`gtk` → `sdl` → `egl-headless` → `none`（macOS 为 `cocoa`）；`pipewire` → `pa` → `alsa` → `none`（macOS 为 `coreaudio`）。
2. **客体侧**（`/usr/local/bin/a20-wine`，仅随 `a20-wine` 包安装）：
   - 启动器通过 DRM `GETPARAM`（`VIRTGPU_PARAM_3D_FEATURES`、`VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs`）与 `vulkaninfo --summary`（要求命令退出码为 0 并校验 Vulkan API ≥ 1.3，满足 DXVK 2.4.1 要求）探测实际渲染层级，按 `venus` → `venus-nofb`（关闭 fence feedback）→ `virgl`（禁用 DXVK，改用 Wine 内置 WineD3D）→ `sw`（`LIBGL_ALWAYS_SOFTWARE=1`）自动切换；
   - 自动检测 `/dev/ntsync`、按需拉起 PulseAudio（`/etc/pulse/a20-wine.pa`）；初始化 `WINEPREFIX` 时要求客体 `flock` 可用，并通过兼容 BusyBox 1.37 的 `flock -x -n` 有界重试循环（退出或信号触发 `flock -u` 与独立 `exec 9>&-`，保留 stderr 诊断输出）串行化前缀初始化；在 AArch64 上强制校验并预置 `libarm64ecfex.dll` 与 `libwow64fex.dll`（缺失时显式报错退出，除非显式设置 `A20_WINE_ALLOW_NO_FEX=1`），校验 `wineboot --init`（写入独立 `.a20-wineboot-v1` 标记）、注册表写入与 DXVK DLL 复制全部成功后才落盘完成标记；
   - Wine 启动器、PulseAudio 配置、桌面菜单项（`a20-wine.desktop`、`a20-winecfg.desktop`、`a20-winefile.desktop`，均声明绝对路径 `TryExec=/usr/bin/wine`）以及 Windows PE MIME 关联（`/usr/share/applications/mimeapps.list`）均置于 `packages/wine/overlay/` 并仅打包进 `a20-wine`，未启用 `--with-wine` 的标准 XFCE 镜像、本地仓库与缓存键均排除 Wine 工具、补丁与包产物。

常用客体命令：

```sh
a20-wine --info                         # 查看架构、ntsync、FEX、渲染层级与 Vulkan ICD
a20-wine --init                         # 初始化 WINEPREFIX（部署 DXVK / FEX DLL）
a20-wine /path/to/app.exe [args...]     # 运行 Windows 可执行文件
A20_WINE_RENDERER=sw a20-wine app.exe   # 手动覆盖渲染后端（auto|venus|venus-nofb|virgl|sw）
```

## 内核支撑要点

除既有桌面内核要求（见 [内核要求](kernel-requirements.md)）外，Wine + 3D 栈依赖以下跨架构或架构专属内核能力：

- **跨架构 `/dev/ntsync`**：`kernel/fs/ntsync.c` 实现 Linux 6.14+ `/dev/ntsync` UAPI（信号量、递归互斥锁含 `EOWNERDEAD`、手动/自动重置事件、`WAIT_ANY`/`WAIT_ALL`、无界原子唤醒队列与可中断超时等待）。
- **VirtIO-GPU Venus 与 DRM SYNCOBJ**：`kernel/drivers/gpu/virtio_gpu.c` 与 `kernel/drivers/gpu/drm.c` 增加 `VIRTIO_GPU_F_RESOURCE_BLOB`、PCI/MMIO 共享内存窗口（SHM id=1）、per-blob 物理映射生命周期管理、`CONTEXT_INIT`（Venus capset=4）、ring 索引校验 `SUBMIT_3D`、独立 context ID 分配以及面向同步提交模型的二进制/时间线 DRM SYNCOBJ（`EXECBUFFER` 在 GPU 互斥锁外等待输入 syncobj 依赖，`EXECBUFFER`、`SYNCOBJ_WAIT`/`TIMELINE_WAIT` 与 `SYNCOBJ_TRANSFER(WAIT_FOR_SUBMIT)` 均支持 waiter 依赖锁存与发起设备下线 `-ENODEV` 取消，同时不影响跨设备导入的在线对端等待）；AArch64 `qemu-virt-aarch64` 启用高地址 PCIe ECAM（`0x40_1000_0000`）与 32 位 PCI MMIO 窗口（`0x1000_0000..0x3efe_ffff`），仅对经 PCI 能力表确认为 VirtIO `SHARED_MEMORY_CFG` 的 64 位可预取 BAR（如 `hostmem=256M`）采用按需用户态物理映射而非抢占内核固定 MMIO 窗口。
- **AArch64 用户态地址空间、CPUID 仿真与策略**：将 AArch64 用户 VA 上限扩展至 39-bit（512 GiB）并将栈/mmap/vDSO 置于高位，保留低地址区间给 WoW64 / PE64 / FEX JIT；在 `kernel/arch/aarch64/trap/irqchip.c` 中按核采集 `midr_el1` 并对在线核 ID 寄存器按字段做 OS 支持掩码与系统级交集裁剪生成 `AT_HWCAP`（含 `HWCAP_CPUID`）与一致的 EL0 `MRS` 仿真结果、对 ARMv8 对齐异常投递 `SIGBUS`（`BUS_ADRALN`），并在 `kernel/fs/sysfs.c` 暴露 `/sys/devices/system/cpu/online`、合成单封装拓扑与逐核 `midr_el1`；`qemu-virt-aarch64` 默认启用 `AARCH64_BOOT_USER_WX_POLICY=1`（与 `surface-laptop-7` 及其他架构的 `a20.wx=off` 默认策略一致，内核正文/数据仍保持严格分离的 PXN/UXN 页权限，可通过 `-DAARCH64_BOOT_USER_WX_POLICY=0` 切回强制硬件 `WXN=1`）。
- **跨架构无 `binfmt_misc` rootfs 打包**：`tools/packaging/mkrootfs.py` 检查全局 `binfmt_misc` 状态、ELF class/machine 掩码、`F` 固定解释器标志以及同时覆盖 `ET_EXEC` 与 `ET_DYN`（Alpine `/bin/busybox` 为 PIE）的注册项，在宿主机无法在 chroot 中直接执行目标架构二进制时自动回退至 `apk.static --no-scripts`（记入缓存键与 `/etc/a20-assembly-mode`，离线补齐 BusyBox 符号链接并校验关键服务账号），桌面首次启动由 `packages/overlay/xfce/usr/lib/a20/platform-setup` 补生成缓存与每实例 `/etc/machine-id`。

## 实测验收范围

在宿主机（Fedora Linux x86_64 + QEMU KVM/TCG + Intel Arc / NVIDIA Vulkan）的验证按层次区分如下：

- **必选构建与门禁**：6 架构 `kernel-only`（`x86_64`、`aarch64`、`riscv64`、`arm32`、`loongarch64`、`riscv32`）、主仓固定 `tests` 提交 `75640ae` 下的必选 `make check`、`make check-docs`、`smoke-x86_64`、`smoke-aarch64`、`smoke-gpu3d-x86_64`、`smoke-gpu3d-aarch64`。需要适配新内核接口的可选扩展主机测试（如引用 `mm_mmap_physical_owned()` 的 `test_drm_binding`、引用 `a20_mprotect_file_writable()` 的 `test_mprotect_txn` 以及新增回归 `test_xfce_with_wine`、`test_alsa_timer`、`test_aarch64_cpufeature`、`test_probe_qemu_host`、`test_frame_pcp_drain`、`test_ntsync_pulse`）维护于独立的 `tests` 仓库伴随分支（本轮实测参考提交 `482c8cb`），主仓不改动 `tests` gitlink（保持 `75640ae`）。
- **`xfce-x86_64 --with-wine`**（KVM + Venus）：桌面与 `virtio-tablet` 鼠标分类就绪、`vulkaninfo --summary` 枚举 `Virtio-GPU Venus`、`a20-wine --init` 部署并校验 DXVK 2.4.1、`win64_console_probe.exe` 全部断言通过（`WIN64_CONSOLE_PROBE: PASS`）；2D QEMU 模式下自动降级为 `renderer: sw`、`dxvk: disabled`；Windows 64 位 3D 沙盒游戏 Luanti 5.18.1（Minetest Game 5.8.0）通过硬件 OpenGL 4.6（virgl）与 OpenAL 音频进入 3D 世界。最终版 `a20-wine` 启动器的 BusyBox 1.37 `flock -x -n` 并发加锁、超时 stderr 诊断与解锁后 stderr 保留路径额外经由 BusyBox 1.37.0 `sh`/`flock` 与 ASAN/Python 夹具实测验证。
- **`xfce-aarch64 --with-wine`**（TCG + Venus + FEX-Emu）：XFCE + `virtio-tablet` + Venus Vulkan 枚举就绪，`a20-wine --init` 单次初始化同时生成 `system32` 与 `syswow64` 并部署校验 DXVK 2.4.1 与双 FEX DLL；`win64_console_probe.exe`（x86_64 PE64 经 ARM64EC `libarm64ecfex.dll`）与 `win32_console_probe.exe`（i386 PE32 经 WoW64 `libwow64fex.dll`）均返回 `PASS`。
- **已知边界**：DXVK 2.4.1 需要宿主机 Vulkan 1.3 支持，较老核显（仅 Vulkan 1.1/1.2）会自动降级至 `virgl` 或 `sw`；`tools/packaging/build_wine.py` 交叉构建容器当前使用 `linux/amd64` 宿主镜像；裸机 ARM64 硬件（如 Surface Laptop 7）目前仅具备 UEFI simplefb 2D 帧缓冲，尚未实现裸机 Adreno 3D 驱动。
