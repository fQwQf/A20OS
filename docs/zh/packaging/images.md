# 镜像组装：world 清单与 mkrootfs

## world 文件：镜像即清单

一个 world 文件定义一张镜像的内容，每行一个 apk 包名：

```
# packages/world/devel.world
a20-base
a20-drivers

# 以下是 Alpine 上游包（联网组装时从镜像站拉取）
musl
busybox
vim
git
```

语法规则：

- `#` 开头（或行内 `#` 之后）是注释；空行忽略；
- 支持 apk 的版本约束语法：`vim=9.1.*`、`git>=2.4` 等；
- 一行一个包；可加架构前缀，如 `[x86_64,aarch64] libreoffice-writer`，只在选定架构安装。前缀外仍不允许包名含空格。

**组合镜像 = 编辑清单**。这正是旧体系做不到的事：要一个"带 vim 的最小系统"，复制 base.world、加一行 `vim`，组装即可，不需要改任何 Makefile。

内置 profile：

| world | 内容 | 网络需求 |
|-------|------|----------|
| `min` | a20-min + a20-drivers（**面向真机出厂**的最小用户态） | 无 |
| `base` | a20-base + a20-drivers（纯自有，对应旧 disk.img 的内容） | 无 |
| `devel` | base + Alpine 上游 musl/busybox/vim/git/curl 等 | 需要访问 Alpine 镜像站 |
| `xfce` | XFCE/labwc + Firefox、IBus/Rime、Geany、Evince、KeePassXC、GIMP；x86_64/AArch64 另含 LibreOffice Writer/Calc。提供 guest apk | 需要访问 Alpine 镜像站 |
| `server` | Alpine 上游 dropbear（SSH）/ chrony（NTP）/ busybox syslogd+crond，overlay init 拉起（实例 `server-riscv64`，SSH 转发 host:2222）；声明层就绪，端到端验证待办 | 需要访问 Alpine 镜像站 |
| `cli` | Alpine 上游 zsh + GNU coreutils/findutils/grep/sed/gawk + git/vim/tmux/htop/curl/python3 等，overlay init 直接开出 zsh 登录 shell（实例 `cli-<arch>`，纯命令行工作站，171 个包 / 156 MiB） | 需要访问 Alpine 镜像站 |

### `min` 与 `base` 怎么选

`base` 把 `build/user/<arch>` 下的程序平铺进根文件系统，包括开发诊断工具。`min` 用 recipe 的 `include` 正向列举启动、文件操作和诊断命令，排除压力测试。当前两者均用 BusyBox ash 和通用 applet；FAT 上的命令是调用同目录 BusyBox 的小型 POSIX 脚本，`sh` 为实际 ELF。过去基于 mksh/sbase 的大小数据不再适用于当前构建。

集合标准：能启动到 shell、做基本文件操作、提供 `ls`/`cat`/`ps`/`grep`/`head`/ `tail`/`wc`/`date`/`uname` 诊断链并正常关机。启动需 `init`、`busybox` 和 `sh`； RAMFS 用符号链接安装 applet，FAT 用脚本包装。最小包的可见命令清单刻意不含网络工具与编译器（BusyBox 二进制仍包含其配置启用的 applet）。

选择标准：**要装到设备上就用 `min`**，它才有希望放进 64 MiB NOR flash 或 128 MiB SD 卡；只在宿主机上做开发、调试和冒烟时用 `base`，工具齐全更省事。需要 Alpine 生态（vim/git/桌面）时用 `devel` / `xfce`，那些 world 不基于`min`。取舍理由写在 `packages/recipes/a20-min.toml` 的注释里。

XFCE 已使用 `packages/world/xfce.world` 与 `packages/overlay/xfce/`；软件实测范围见2026-10-23 桌面与 apk 验证。

## 组装：`mkrootfs.py`

```bash
tools/packaging/mkrootfs.py --arch riscv64 \
    --world packages/world/devel.world \
    --repo build/repo \              # 本地 A20OS 仓库（默认即此）
    --output build/images/devel-riscv64.img \
    --size-mb 1024
```

工作流程：

1. 确保有静态 `apk`（自动下载 `apk-tools-static`，缓存于`build/cache/apk-tools/`）；
2. 用真正的 apk 解析器把 world 清单 + 依赖解析到 staging 目录（`apk --root <staging> --arch <arch> --initdb add ...`）； staging 固定落在仓库内 `build/tmp/`（与输出镜像同一文件系统，避开塞满的`/tmp` tmpfs；该目录随 `make clean` 一并删除，不会像 `/tmp` 那样留下清不掉的残留），且开始前先核对该文件系统的可用空间，不足则直接报错退出；
3. 应用 `--overlay` 目录（可选，层层覆盖）；
4. 写入 `/etc/apk/repositories`（仅远程仓库），并把 `--keys-dir` 下的`*.rsa.pub` 公钥复制到 `/etc/apk/keys`（不复制私钥）。`xfce` 清单包含`apk-tools` 与 `alpine-keys`，启动后可直接使用 `apk`；其他清单若要提供该命令，也需要显式加入 `apk-tools`；
5. `mkfs.ext4 -d staging` 产出镜像。

### 权限与 --usermode

正确属主（root 拥有文件）需要 root 权限。脚本按此顺序处理：

- 已是 root（CI 容器）→ 直接做；
- 非 root → 默认对 apk/mkfs 步骤加 `sudo`（与旧 alpine 脚本一致）；
- `--usermode` → 完全不要 sudo：文件以调用者身份落盘，再用`fakeroot` + `root_owner=0:0` 让**镜像内**文件属主仍为 root。开发期最省心。`make image-world` 检测到非 root 会自动加此开关。

### 仓库来源与信任

- `--repo` 可多次给出；本地目录会自动拼接 `/<arch>/`（注意：传给 apk 的是仓库根，apk 自己追加架构目录）；URL 原样使用；
- 默认追加 Alpine `main` + `community`（`--alpine-mirror` 换镜像站，默认 USTC；`--no-alpine` 完全关闭）；
- 签名验证：`--keys-dir` 指向公钥目录（本地 dev 公钥在 `build/keys/`）； Alpine 官方公钥由脚本自动引导获取（缓存于 `build/cache/alpine-keys/`）；
- 完全离线/不在意验证时可用 `--allow-untrusted`（日志会有告警）。

### 输出格式

- `--format ext4`（默认）：raw ext4 镜像，可直接作为 QEMU 的`-drive ... format=raw` 或根盘。特性集与旧构建一致（`^has_journal,extent,huge_file,flex_bg,uninit_bg,dir_index`，与内核 ext4 实现验证过的集合相同）；
- `--format dir`：不打包镜像，把 staging 目录搬到 `--output`，适合调试内容或做进一步加工。

### 缓存

- apk 包缓存：`build/cache/apk/<arch>/`（重复组装不同 world 时上游包不会重复下载）；
- 清掉缓存即可强制全新拉取。

## 通过 make 使用

```bash
make image-world ARCH=riscv64 PKG_WORLD=base   # 打包+建库+组镜像
make run-world   ARCH=riscv64 PKG_WORLD=base   # 组镜像并直接在 QEMU 启动
```

`run-world` 把 world 镜像挂为第二块盘（内核枚举为 ext4 → 挂载到 `/extra`；若镜像内含 `/etc/a20-distro` 标记与 `/sbin/init`，则由 init 自动 chroot 接管进入 distro 模式，guest 直接落在 world rootfs 里，无需手动 chroot），根盘仍是常规 FAT32 开发镜像（→ `/bin`）。

组镜像时若存在 `packages/overlay/<world 名>/` 目录，`image-world` 会自动将其作为 overlay 应用（覆盖同名文件，例如用自定义 `/sbin/init` 顶替 busybox 的符号链接）。devtools world 即以此方式提供 distro 直通：`packages/overlay/devtools/` 内含 `etc/a20-distro` 标记与 stage-2 init 脚本，`make run-world PKG_WORLD=devtools` 启动后直接进入 Alpine shell。

| 变量 | 默认 | 含义 |
|------|------|------|
| `PKG_WORLD` | `base` | world 清单名（packages/world/\<name\>.world） |
| `PKG_SIZE_MB` | `512` | 镜像大小 |
| `PKG_ALPINE` | `1` | 是否引入 Alpine 仓库；纯本地组合设 `0` |
| `PKG_REPO_DIR` | `build/repo` | 本地仓库位置 |

## 验证镜像内容（不起 QEMU）

```bash
debugfs -R "ls /lib/drivers" build/images/base-riscv64.img
debugfs -R "cat /etc/os-release" build/images/base-riscv64.img
```

## 启动组装出的镜像

```bash
make run-world ARCH=riscv64 PKG_WORLD=base
```

它复用根 Makefile 的 QEMU 配置（不要手抄 QEMU 参数，各平台的`-bios default`、virtio 总线槽位等易错细节都在 `Makefile`/`tools/mk/run-targets.mk`里维护），把 world 镜像作为第二块盘启动。镜像是不含分区表的 raw ext4，也可以手工挂到任何现有 `run-*`/`distro-run` 命令的第二盘位。

## world 基础系统盘的共享缓存

XFCE 虚拟机、`make image-world`、使用 APK world 的 PC / AArch64 UEFI 启动盘和 VisionFive 2 SD 卡，默认从当前 checkout 的 `build/cache/world-images/` 复用只读基础盘。各架构和配置共用同一份配额，默认最多 **2 个镜像、8192 MiB**。启动时按完整 raw 逻辑容量预留空间，所以标称 4096 MiB 的稀疏镜像始终按 4096 MiB 计费。构建中尚未发布的镜像也占一个名额。

两个上限可以通过 Make 变量调小，例如让所有 XFCE 架构合计只保留一个标准桌面镜像：

```sh
tools/a20 run xfce-x86_64 -- WORLD_CACHE_MAX_IMAGES=1 WORLD_CACHE_MAX_MIB=4096
```

启动时按最近使用时间淘汰空闲镜像，为可以缓存的新盘腾出名额。运行中的基础盘受锁保护。单盘超过容量上限，或运行中的基础盘占用了新盘所需的配额时，启动器会为本次运行组装一块私有稀疏盘。这样可以保留已有热缓存。例如，保留默认配额即可启动一块 16 GiB 系统盘：

```sh
tools/a20 run xfce-x86_64 -- PKG_SIZE_MB=16384
```

临时盘组装在 `build/tmp/world-run/`，启动前解除文件名链接，由 QEMU 持有打开的文件。虚拟机退出或被终止时，宿主自动回收这块盘。再次启动超额实例需要重新组装。调低配额时，启动器会先清理超额的空闲基础盘，已被占用的基础盘在释放后可于下次启动时清理。要长期使用自定义限额，可在环境中导出这两个变量，取值为正整数。

缓存记录 APK 实际安装的本地包，包括由依赖或虚拟包选中的包。只修改内核而根文件系统没有安装 `a20-kernel` 时，可以复用基础盘；内核 ELF、EFI 引导文件等外部组件仍按各自依赖重建。如果 world 安装了 `a20-kernel`，内核包内容改变就会使该基础盘失效。已选本地包的内容、world 清单、架构、软件包配方、额外 APK、桌面配置、盘内驱动、媒体、密钥和组装工具也参与校验。启用 Alpine 时，仓库索引变化会使缓存失效，每个 UTC 日会重新走一次正常的包解析流程。

例如，`tools/a20 package x86_64-laptop-uefi` 首次组盘时会查找基础盘，在独立副本中安装 PC 驱动，然后组装 U 盘文件。导出的 rootfs 和最终启动介质是独立产物，大小不计入基础盘配额。`PREBUILT_WORLD=1` 仍表示使用调用方指定的已有系统盘。`make image-world` 会按其公开接口更新本地包仓库；启动介质打包可以在命中时直接跳过该步骤。

XFCE 虚拟机命中基础盘时，每个实例使用独立的临时写层。使用私有盘时，实例直接写入该盘。两种方式的改动都随实例退出而丢弃。缓存配额只覆盖保留的基础镜像。运行中的私有盘和写层、组装目录、APK 下载缓存以及显式构建产物另占空间。组装前会按所在文件系统合计解包内容、缺少的包、稀疏输出及余量，生成 ext4 前还会用实际暂存内容复查输出空间。`make image-world` 仍会生成可独立使用的镜像。传入 `WORLD_CACHE=0` 可关闭基础盘缓存。显式指定其他 `PKG_IMAGE_DIR` 时，基础盘缓存默认关闭。

## 连续修改内核时的开发介质

直接运行 `tools/a20 run cli-x86_64` 或 `tools/a20 run xfce-x86_64` 即可。普通匿名 world 实例默认使用缓存的系统盘，由 QEMU 从宿主加载当前内核。发行版盘和配套的 FAT 启动盘都会复用；FAT 按实际装入的用户程序、驱动、动态库和引导文件判断是否变化。缓存模式下运行中的写入进入临时写层或私有盘，退出后丢弃。`run --dev` 仍支持显式选择临时运行模式。

普通 `tools/a20 package x86_64-laptop-uefi` 每次都在原部署路径 `build/x86_64-pc/a20os-laptop-uefi.img` 交付可直接写盘的完整镜像。x86_64 和 AArch64 原生 UEFI 实例共用这一流程。

- 输入与上次相同且产物完好时，保留镜像和修改时间。
- 仅 EFI 改变时，从上一份完整镜像创建暂存副本，更新 ESP 中的加载器与清单，回读核对并重新计算整盘 SHA-256，再替换发布文件。支持 reflink 的文件系统可共享未修改块，其他文件系统使用稀疏复制。整盘校验仍需读取镜像。
- 发行版、已安装的本地包、驱动、分区配置等数据输入改变时，重新组盘。若某个配置在系统分区内记录 EFI 摘要，内核改动也会触发该分区更新。
- 镜像旁的隐藏目录 `.<镜像文件名>.a20/` 保存输入指纹和上次发布状态。删除状态或修改已有镜像会在下次打包时触发重建。需要单独导出发行版文件系统时使用 `make image-world`。

此外，以下入口可生成分开的开发介质，或只更新已部署介质的 ESP。

| 使用方式 | 命令 | 产物和部署方式 |
| --- | --- | --- |
| 另行生成单盘开发基线 | `tools/a20 package x86_64-laptop-uefi --dev` | 首次将 `provision.img` 部署到测试介质。它包含 ESP、发行版和实例配置的日志分区。 |
| 已部署的 U 盘 | `tools/a20 package x86_64-laptop-uefi --esp /mnt/a20-esp` | 在构建机挂载该 U 盘的 ESP 后执行。更新器校验介质标记，替换 EFI 和清单，保留盘内系统和日志。完成后正常卸载。 |
| 两块独立设备或虚拟盘 | `tools/a20 package x86_64-laptop-uefi --split` | 首次分别部署 `boot.img` 和 `data.img`。在固件中选择第一块盘启动。第二块盘有发行版和配置的日志分区。 |
| 更新双盘中的启动盘 | `tools/a20 package x86_64-laptop-uefi --split --esp /mnt/a20-esp` | 可直接更新已挂载的启动盘。虚拟机也可在关机后直接挂载新生成的 `boot.img`。 |

虚拟机需要保留系统写入时，请在首次部署时复制数据盘作为虚拟机自己的磁盘；临时测试可以使用快照。开发工具发现已发布的数据盘在输出目录中被改写时会停止，以便先保存这份盘。

显式 `--dev` 的单盘输出在 `build/dev-media/<实例>/`，双盘输出在 `build/dev-media/<实例>-split/`。只改内核时，最新内核位于独立 EFI 文件和 `boot.img` 中，`provision.img` 保留该开发基线生成时的内核。普通 `package` 输出的完整镜像始终包含本次内核。用旧的 `provision.img` 新制 U 盘时，可在写盘后运行一次 `--esp` 更新到当前内核。只改内核时向 ESP 写入这两个文件即可，实体机上的可写系统状态会保留。更新器要求目标来自同一实例和布局，并且与本地系统数据版本相符。

修改已安装的软件包、盘内驱动、固件或分区配置时，开发工具会重新生成相关介质。world 也会重新检查仓库索引和额外 APK；如果切换实例改变了共享仓库中的这些输入，下次构建可能需要重新组盘。此时需部署匹配的新介质，重新部署前应保存所需的运行数据。对于用户态完全内嵌或存放在 ESP 的实例，`--dev` 只生成启动盘和 EFI 文件。使用独立内核包的板卡沿用原有交付方式。例如，`tools/a20 package licheerv-nano-e-tftp --dev` 生成供 U-Boot 通过 TFTP 加载的 `kernel.bin`。GRUB ISO、专用 SD 卡和微控制器烧录继续使用各自的介质格式。

开发介质是显式构建产物，每个实例、每种布局只保留一套当前输出。它们与发布镜像一样另占空间，不计入 world 基础盘缓存配额。结束一个实例的开发后可删除其对应输出目录；下次使用该模式将重新生成。
