# 发行版对内核提出了哪些要求

distro 路径跑的是原生 Alpine，内核没有"改自研组件绕过去"的自由。wlroots/labwc、libinput、libdrm、eudev 这些上游组件会按 Linux 的标准行为去探测设备，缺一样就起不来。下面按子系统列出这些要求，并注明内核在哪里满足。

## Linux ABI 与进程模型

Alpine 的二进制全部是 musl 动态链接，所以第一条硬要求就是 `exec` 能正确处理 shebang、ELF interpreter（`/lib/ld-musl-riscv64.so.1`），mmap 支持 MAP_PRIVATE/MAP_FIXED，TLS（`tp` 寄存器）能正确建立。这块是整个桌面能起来的地基，也是当初踩坑最多的地方：一个 musl 加载期空指针崩溃的问题就是从 `exec`/mmap 语义不对引出来的。

## /dev（devfs）

内核的 devfs（`kernel/fs/devfs/devfs.c`）静态提供这些节点：

- `/dev/dri/cardN` / `/dev/dri/renderD(128+N)`：DRM 设备（virtio-gpu）。这两个节点的 `st_rdev` 必须是 `226:N` / `226:(128+N)`，不能复用 display class 的 framebuffer devt（13:0）。libdrm 2.4.131 的 `drmGetDeviceNameFromFd2()` 会先 `fstat()` 再对 `/sys/dev/char/<maj>:<min>/device/drm` 做 `stat()`；devt 错了 labwc 就报 `drmGetDeviceNameFromFd2() failed: No such file or directory`，无法创建 DRM backend；
- `/dev/input/event0`：输入复用器，同时挂一个 `/dev/input/event0` 别名 （libseat/seatd 只认 `/dev/input/event*`）；
- 以及 loop、ptmx/pts、tty 等基础节点。

一个已知的不完全点：udevd 会报 `failed to chmod '/dev/loop-control'` 和 `failed to apply permissions on static device nodes`。devfs 不支持按 udev 规则改权限，报错但不致命。

## /proc 与 /sys

sysfs 是精简实现（`kernel/fs/sysfs.c`），但发行版需要的东西都补上了：

- `/sys/class/drm/card0`，含 `card0-Virtual-1/{enabled,status,modes}` 和 `device/modalias`；
- `/sys/class/input/event0` / `event1`，含 `dev`、`uevent`、`subsystem` 符号链接；
- `/sys/dev/char/<maj>:<min>`：libdrm 用它识别 DRM 设备，**它同时响应 `readlink()` 返回 class 路径**（保持目录结构供 libdrm 走 `device/drm` 子路径）。libudev 的 `udev_device_new_from_devnum()` 解析这个链接后得到与 `/sys/class` 枚举一致的 syspath。libinput 打开设备时会逐字节比较两个 syspath，不一致就拒收设备。
- `/sys/devices/virtual/<subsys>/<name>`：udev 收到 uevent 后按 DEVPATH 来这里找设备。
- `/sys/devices/system/cpu/`：`online`/`present`/`possible`、合成单封装拓扑 `cpuN/topology/*` 与 AArch64 逐核采集的 `cpuN/regs/identification/midr_el1`，供 Wine/FEX 等多核逻辑处理器与 CPU 型号识别路径查询。

设备热插拔走 netlink KOBJECT_UEVENT（`kernel/net/control/socket_netlink.c` + `kernel/drivers/core/driver_class.c`）：设备发布时广播 add uevent；udevd 的 netlink socket bind 时把当前设备集重放一遍；sysfs 的 uevent 文件做成可写，让 `udevadm trigger` 的冷插拔路径能走通。**每条 uevent 带全局递增的 `SEQNUM=`**。eudev 的事件队列用 seqnum 判断事件间依赖，缺了它所有事件 seqnum 都为 0，第一个事件会被误判为 busy、worker 永不 spawn。调试时在串口里能看到的 `[UEVENT] add input/event0 -> delivered=1` 就是这条广播的痕迹。

## DRM

wlroots 探测显卡的流程极其严格，下面每一条都是实测中卡过、然后在内核补齐的：

- plane/crtc/connector/encoder 的 ID 必须互不相同（connector=1/encoder=2/crtc=3/plane=4）。wlroots 的 `get_drm_prop` 用 `DRM_MODE_OBJECT_ANY` 只按 ID 反查对象属性，之前全部用 1 导致它查 plane 时拿到 connector 的 EDID，后端创建直接失败。
- `drm_mode_get_plane` 必须是标准 32 字节 UAPI 结构。曾给它多塞了三个非 UAPI 字段，`copy_to_user` 按 44 字节写回，溢出 libdrm 栈上的结构、踩掉 canary，labwc 一启动就在 `drmModeGetPlane` 里 `__stack_chk_fail`。plane 的 type 要通过属性机制（`OBJ_GETPROPERTIES`/`GETPROPERTY` 里的 "type"）暴露，不能塞进结构体。
- 能力位与属性：`DRM_CAP_PRIME`、`SET_CLIENT_CAP` 的 universal planes（cap 2/3），plane 的 `type=PRIMARY` 属性，以及连接器的 EDID blob 属性。
- 页翻转事件语义：wlroots 依赖 flip 完成事件推进帧调度，事件丢一个就可能永久卡死。当前实现是每 fd 一个固定 FIFO、seq 单调、时间戳用单调钟、pending flip 未完成时再 flip 返回 EBUSY。

## 输入 / evdev

`/dev/input/event0` 提供完整的 evdev ioctl 面（`EVIOCGVERSION`/`EVIOCGID`/`EVIOCGBIT`/`EVIOCGNAME`/`EVIOCGKEY`/`EVIOCGABS` 等，`kernel/drivers/input/input_mux.c`），这样 udev 的 input_id 和 libinput 才能读到设备能力位去分类设备。输入设备作为 class device 发布时，其 devt 要和 devfs 节点一致（`/dev/input/event0` = 29:1），否则 udev 数据库里的设备对不上实际节点。**devfs 的 `/dev/input/` 目录动态列出每个发布的 input class device**，所以 `/dev/input/event1+` 与 `/sys/class/input/eventN` 一一对应，libseat/seatd 才能打开全部设备（seatd 只认 `/dev/input/event*`）。

## 其它零零碎碎

- `PR_SET_PDEATHSIG` / `PR_GET_PDEATHSIG`（elogind 需要，`kernel/abi/linux/sys_proc.c`、`kernel/proc/exit.c`）。
- `/dev/ntsync`（`kernel/fs/ntsync.c`）：跨架构 Linux 6.14+ NT 同步原语设备，供可选 Wine 路径使用。
- AArch64 `HWCAP_CPUID` 与对齐信号（`kernel/arch/aarch64/trap/irqchip.c`）：仿真 EL0 `MRS` 读取只读 `ID_AA64*`/`CTR_EL0` 寄存器，并对 ARMv8 对齐异常投递 `SIGBUS`（`BUS_ADRALN`）。
- cgroup：elogind 想挂 `/sys/fs/cgroup`，内核目前没有，挂载失败但非致命。
