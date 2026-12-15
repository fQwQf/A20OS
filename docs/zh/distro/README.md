# A20OS 发行版 rootfs 运行（`make distro-run`）

A20OS 当前唯一的 XFCE Wayland 桌面路径就是本目录描述的 **distro 路径**：直接用包管理器拉一个原生 Alpine Linux 发行版做用户态，A20OS 只当内核。

（历史上还有一条 from-source 路径：`user/wayland/` 下自研编译的 wlroots/labwc/xfce 组件，dbus/elogind/seatd/eudev 等服务层用 stub 替代。该路径与 LVGL 原生桌面已退役，归档在分支 `archive/legacy-desktop`。）

distro 路径的价值，在于它没有"改自研组件绕过去"的自由度。内核要么把行为做到位，要么桌面起不来。为此在内核侧补齐了一批 Linux 行为（netlink uevent、`PR_SET_PDEATHSIG`、`/sys/dev/char`、DRM 能力位、唯一 KMS 对象 ID 等），这些内容单独写在 `kernel-requirements.md`。

## 快速开始

```sh
make distro-run              # 默认 riscv64：构建内核 + rootfs + 启动 QEMU(GUI)
make distro-run-riscv64
make distro-run-x86_64
make distro-run ARCH=x86_64 QEMU_GUI_DISPLAY=none   # 无显示器环境

# 只构建 rootfs，不起 QEMU
make rootfs-alpine ARCH=riscv64
```

`make distro-run` 做三件事：`dev-build` 编内核、`rootfs-alpine` 出发行版镜像、最后用 `QEMU_GUI_DISPLAY` 指定的显示后端启动。磁盘布局是 `dev0=fat32.img`（A20OS 自研用户态）+ `dev1=rootfs.img`（发行版），内核从 fat32 引导，发行版 rootfs 挂到 `/extra`。

### 用实例放视频（`run-gui-*` + `GUI_MEDIA`）

`xfce` world 的桌面实例可以直接带媒体文件启动：`GUI_MEDIA` 接受空格分隔的多个文件或目录，全部注入镜像的 `/usr/share/a20-media/`，并在 `~/Desktop/`放一个 `a20-media` 链接（双击即可在文件管理器里打开）。

```sh
make run-gui-x86_64                                    # 只启动桌面
make run-gui-x86_64 GUI_MEDIA=~/Videos/demo.mp4        # 注入一个视频
make run-gui-x86_64 GUI_MEDIA="a.mp4 b.mkv clips/"     # 多文件 + 目录
make run-gui-riscv64 GUI_MEDIA=~/Videos/demo.mp4       # 其他架构同理
```

`run-gui-<arch>` 等价于 `tools/a20 run xfce-<arch>`（先 `image-world` 再 GUI 启动），只构建镜像用 `make ARCH=<arch> image-world PKG_WORLD=xfce GUI_MEDIA=...`。

镜像内自带的播放器有 ffplay（推荐；ffmpeg 的软件解码，实测 guest 内 15/15 次播放/解码全过、0 崩溃）、parole（GStreamer 后端）、mpv（命令行）。**mpv 偶发崩溃**：其内建 Lua 脚本跑在独立线程中，依赖稳定的线程局部存储；推荐使用 ffplay。命令行播放：`ffplay /usr/share/a20-media/demo.mp4`（`Super+Enter` 开终端），或在 Thunar 里双击。

### 桌面里的 JVM 与图形栈

- **JVM**：world 装了 `openjdk21-jre`。`/usr/bin/java` 是 overlay 提供的封装（直接 exec 真实路径并传递默认堆参数）。`java -version` 可用。
- **图形 API**：world 装了 Mesa（`mesa`/`mesa-dri-gallium`/`mesa-gl`/ `mesa-gles`/`mesa-egl`/`mesa-gbm` + `mesa-utils`/`mesa-demos`）与`virglrenderer`，镜像里有 `swrast`/`kms_swrast`/`virtio_gpu`/`zink` DRI 驱动和 `libGL/libEGL/libgbm`。**GL 客户端目前出不了图**：内核的 DRM 是 dumb-buffer KMS，缺 GEM 对象分配与 render node，PRIME 也只是 memfd 拷贝。细节与 Minecraft 的前置条件见[../graphics/3d-graphics.md](../graphics/3d-graphics.md) 第 8 节。

## 文档索引与阅读指引

| 文档 | 说明 |
|---|---|
| [build.md](build.md) | 发行版 rootfs 构建指南（Alpine apk world 装配、依赖安装与已知坑点） |
| [boot.md](boot.md) | 完整启动链路解析（从 A20OS 内核/init 到 labwc/XFCE 桌面就绪） |
| [kernel-requirements.md](kernel-requirements.md) | 发行版对内核行为的要求台账（Netlink、KMS、PRCTL 与各子系统支撑点） |
| [xfce-input.md](xfce-input.md) | XFCE 桌面环境下的键盘、鼠标输入映射与热键交互规范 |
| [minecraft.md](minecraft.md) | Minecraft 运行环境搭建与 LWJGL/Wayland 启动验证 |
| [minecraft-components.md](minecraft-components.md) | Minecraft 依赖组件状态矩阵（JVM、OpenAL、Mesa 渲染支持） |
| [wine.md](wine.md) | XFCE 桌面可选 Wine（`--with-wine`）、DXVK、Venus 与 AArch64 FEX 支持 |
| [source-software-porting.md](source-software-porting.md) | 源码软件移植与第三方应用编译接入指南 |
| [../graphics/3d-graphics.md](../graphics/3d-graphics.md) | 桌面与 3D 图形呈现、Mesa 集成与硬件加速排查进展 |
