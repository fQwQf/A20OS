# Btrfs 文件系统

A20OS 支持 Btrfs 只读和可写快照。内核 VFS 可以读写单设备卷和多设备卷，支持 SINGLE、DUP、RAID0、RAID1、RAID10、RAID1C3、RAID1C4、RAID5 和 RAID6 块组。数据和元数据可以采用不同布局。驱动支持 CRC32C、xxHash64、SHA-256 和 BLAKE2b-256 校验。内核 VFS 和用户态 `ufsd` 共用磁盘读写引擎。

普通块设备上的 `raid-stripe-tree` 卷支持读写和快照。数据使用 DUP、RAID0、RAID1、RAID10、RAID1C3 或 RAID1C4 时，驱动按条带树记录的位置读写各副本。快照与源文件共享这份映射，最后一个数据引用释放后才会删除对应记录。

普通磁盘上的模拟 `zoned` 卷和 NVMe ZNS 卷支持读写挂载、创建及读取快照、在线只读校验和手动均衡。当前块缓存要求设备使用 512 字节逻辑扇区。Zoned 卷在可写挂载时要求所有成员在线且处于同一事务世代。驱动在 NVMe ZNS 成员上按设备写指针顺序写入数据及元数据，刷新后再向超级块日志追加提交记录。均衡可将数据、元数据和系统块组迁出旧 zone。文件和快照的引用在新事务中一起发布，旧 zone 在发布后重置。[Btrfs zoned 格式说明](https://btrfs.readthedocs.io/en/latest/Zoned-mode.html)

Zoned 卷暂未支持后台自动回收、在线加盘或移盘、成员替换和在线校验修复。驱动会拒绝预分配和关闭写时复制的请求。设备的活动 zone 数量上限仍可能限制写入。若卷上有待回放日志，`ro,nologreplay` 可挂载上一次完整提交。当 ZNS 上的条带树缺少日志 extent 的物理映射时，驱动会拒绝回放。

`remap-tree` 卷支持读写挂载、创建和删除快照，以及回放 Linux 的树日志。驱动按逻辑地址映射读取迁移后的数据和元数据，即使源块组已释放物理条带。最后一个引用释放时，同一事务会更新映射、反向引用和目标块组的空闲空间。后续写事务会清理已经空出的源块组。卷上有待回放日志时，可用 `ro,nologreplay` 查看上一次完整提交。

`remap-tree` 卷在剩余条带足以恢复全部块组时支持缺盘读写。旧成员接回后，驱动会在可写挂载返回前同步它的内容。普通块设备上的 `remap-tree` 卷支持在线均衡、RAID 布局转换和移盘。可继续或取消 Linux 留下的暂停任务。

普通块设备可以同时启用 `remap-tree` 和 `raid-stripe-tree`。驱动先翻译 extent 的逻辑地址，再用目标地址查询条带树。Linux 迁移数据后留下的源条带记录会根据重映射条目排除，并在下一次写事务中清理。最后一个引用释放时，同一事务会删除重映射和相应的目标条带记录。如果已初始化数据缺少目标布局所需的条带记录，挂载会返回 I/O 错误。在 Linux 7.3-rc1 上复测时，两项特性同时启用的 RAID1 卷在保持 RAID1 布局执行 Linux 数据均衡后出现了这种缺失。[上游特性状态](https://btrfs.readthedocs.io/en/latest/Status.html)

`extent-tree-v2` 卷支持读写、快照和树日志回放。驱动根据块组记录中的根编号，读取并更新对应的 extent 树、校验和树和空闲空间树。可在 Linux 中运行 `btrfs inspect-internal dump-super 设备路径` 查看卷的特性标志。交叉测试使用的 Linux 7.3-rc1 可以读回 A20OS 创建的快照，其自身的 `subvolume snapshot` 命令仍会拒绝在该格式上创建快照。

## 挂载

在 A20OS 的 shell 中显式指定文件系统类型。整盘卷使用 `/dev/vda`，分区卷使用实际分区号。分区路径支持 512 字节扇区磁盘的 GPT 和 MBR 主分区。

```sh
mkdir -p /mnt/data
mount -t btrfs /dev/vda1 /mnt/data
echo hello > /mnt/data/message
umount /mnt/data
mount -t btrfs -o ro /dev/vda1 /mnt/data
cat /mnt/data/message
```

读写挂载需要在线成员支持写入和刷新。驱动能读写普通和精简元数据记录，也能维护旧格式卷上的显式稀疏区。启用 v2 空闲空间树的卷需要该树有效。同一文件系统在内核中只允许一个独立挂载实例。这也防止两组互不重叠的镜像分别写入同一个卷。用户态 `ufsd` 支持单设备整盘卷，服务参数依次为挂载点、块设备序号和 `btrfs`。

支持已在 Linux 用 `btrfstune -m` 或 `-M` 完成 UUID 更改的卷。这类卷保留原 UUID 作为 `metadata_uuid`。A20OS 用新 UUID 识别卷，用原 UUID 校验和写入元数据，因此已有快照仍可读取，也可继续创建快照和管理成员。[btrfstune 使用说明](https://btrfs.readthedocs.io/en/latest/btrfstune.html)

多盘卷在内核挂载时通过每个附加成员的 `device=` 路径组装。主设备可以选任一成员。以下示例假设卷有两块盘。

```sh
mount -t btrfs -o device=/dev/vdb /dev/vda /mnt/data
a20-btrfs devices /mnt/data
umount /mnt/data
```

内核可向已读写挂载的卷添加空白整盘或分区。例如，在单盘卷挂载于 `/mnt/data`、`/dev/vdb` 是准备加入的新盘时执行以下命令。

```sh
a20-btrfs device add /dev/vdb /mnt/data
a20-btrfs devices /mnt/data
```

新设备立即计入卷容量。已有快照仍可读取，新分配的块组可使用这块盘。已有块组保留原位置和 RAID 布局。下次挂载需按上例提供全部成员。加盘需要管理员权限，设备的前 1 MiB、可用的超级块镜像位置和末尾 4 KiB 须为空。已挂载的设备、重叠分区和检测到已有文件系统头的设备会被拒绝。

移除设备时，可用设备路径或 `a20-btrfs devices` 显示的编号。下面的命令将编号 1 上仍在使用的数据、元数据及快照迁移到其他成员，成功返回后可断开该设备。下次挂载只需指定剩余成员。

```sh
a20-btrfs device remove 1 /mnt/data
a20-btrfs devices /mnt/data
```

运行期间卷保持挂载，其他文件系统操作可能等待迁移完成。在迁移提交前，可从另一个终端运行 `a20-btrfs device remove cancel /mnt/data` 取消操作。各块组保留原有 RAID 配置，剩余成员数量和可用空间须能容纳它们。迁移按卷内校验和检查数据及元数据。无校验和的数据按原内容复制。复制或校验失败会保留原成员。发布超级块期间发生 I/O 错误时应重新挂载。若已有保留盘发布新事务，挂载时指定全部保留盘。若没有保留盘发布新事务，原设备组仍可挂载。若保留盘已全部提交、仅旧盘的超级块清理失败，卷已完成移除，可在设备列表中确认。

小卷在移盘后还需为后续写入预留元数据空间。用 4 MiB 文件和 DUP 元数据测试时，Linux 在 16 MiB 剩余盘上能读回并校验原快照。树节点为 16 KiB 时，Linux 为元数据预留了 5.5 MiB，新建快照返回 `ENOSPC`。同一测试在 32 MiB 剩余盘上可以新建快照并修改源文件。树节点为 4 KiB 时，16 MiB 剩余盘也通过了这两项操作。

### 在线替换成员

已读写挂载的卷可以替换在线成员，也可以从幸存副本重建缺失成员。目标盘须为空白，容量至少等于原成员在卷内登记的容量。在线源可用设备编号或路径，离线源使用设备编号。下面的命令把编号 1 替换为 `/dev/vdc`。成功后可断开旧盘，新盘继承设备编号、UUID 和卷内容量，快照与仍打开的文件继续可用。

```sh
a20-btrfs replace start -r 1 /dev/vdc /mnt/data
a20-btrfs replace status /mnt/data
```

`start` 前台运行。复制期间，其他文件读写可能等待。可从另一终端查询进度，或在提交前运行 `a20-btrfs replace cancel /mnt/data`。驱动按已有校验和验证数据和元数据，`-r` 优先读取其他成员的完好镜像。没有校验和的数据按读到的内容复制。完成及取消状态保存在设备树中，重新挂载后可查询，Linux 的 `btrfs replace status -1` 也可读取。[Btrfs 设备替换说明](https://btrfs.readthedocs.io/en/latest/btrfs-replace.html)

`remap-tree` 卷的替换和同步按当前物理布局复制仍被引用的区间，包括迁移后的快照数据、普通元数据和重映射树节点。遇到 RAID5/6 块组时，驱动按当前条带布局重建缺失的数据或校验。迁移前的逻辑地址用于校验文件数据和元数据。

在 A20OS 中启动替换后，如果复制期间断电，原设备组保留最近一次完整提交。可在原组挂载后使用空白目标盘重新开始。若切换设备身份时两块盘都留下了相同的成员编号，重新挂载时只接入其中一块和其余成员。确认目标盘已经取得原成员编号并具有有效超级块后，可从目标盘组装卷并查询替换状态。

Linux 发起的替换若因关机或掉电中断，可在 A20OS 继续。挂载时通过 `device=` 提供已参与替换的目标盘和其他成员。例如，单盘卷的原盘是 `/dev/vda`，替换目标是 `/dev/vdb`，可按下面的方式恢复。驱动在可写挂载返回前核对卷和快照引用的区间，跳过目标盘上内容相同的部分，重新复制缺失或不一致的部分。完成后目标盘接替原盘。

```sh
mount -t btrfs -o device=/dev/vdb /dev/vda /mnt/data
a20-btrfs replace status /mnt/data
```

用 `ro,nologreplay` 可在保留介质原状的同时查看替换状态和已提交的快照。如果暂时缺少目标盘，仍需写入时用 `-o degraded` 挂载。驱动将替换保存为暂停状态并把复制进度归零，以便稍后接回目标盘时核对期间的写入。可以在这次挂载中执行 `a20-btrfs replace cancel /mnt/data` 取消任务。如果缺少的是原盘，可提供目标盘和剩余成员并加上 `degraded`，前提是每个块组在剩余成员上都可恢复。

### 缺盘挂载

普通挂载需要提供全部成员。使用 `degraded` 时，驱动逐个检查已分配的数据、元数据和系统块组。镜像布局要求每组条带至少有一个在线副本。RAID5 的每个块组允许缺一个成员，RAID6 允许缺两个。所有块组都可恢复时，卷可以读写和创建快照。`ro,degraded` 可用于只读检查。RAID10 能否挂载取决于缺失设备分布在哪些镜像组。未显式指定 `degraded` 时，缺盘仍会使挂载失败。[Btrfs 降级挂载说明](https://btrfs.readthedocs.io/en/latest/ch-mount-options.html#btrfs-specific-mount-options)

以下示例中，双盘 RAID1 的编号 2 已离线，`/dev/vda` 是幸存盘，`/dev/vdb` 是空白新盘。先确认设备列表中编号 2 的路径显示为 `missing`。

```sh
mount -t btrfs -o degraded /dev/vda /mnt/data
a20-btrfs devices /mnt/data
a20-btrfs snapshot -r /mnt/data /mnt/data/during-recovery
a20-btrfs replace start 2 /dev/vdb /mnt/data
a20-btrfs replace status /mnt/data
```

替换会恢复该设备在原有块组中的副本。若选择移除缺盘，可以先用 `device add` 添加空白设备，再用 `device remove 编号` 或 `device remove missing` 迁移块组。后者选择一个缺失成员。剩余在线设备必须有足够空间，并满足迁移块组的布局要求。

如果原盘只是暂时离线，先卸载降级卷，再用 `device=` 把原盘和最新的幸存成员一起挂载。事务编号落后的成员会在可写挂载返回前重新同步，包括已有快照引用的数据。使用 `ro,nologreplay` 可以保留盘上的原状。对于跨设备镜像中的无校验和数据，读取必须有最新事务的副本。如果仅提供旧盘，驱动无法判断其他盘是否已有更新的提交。

降级写入优先使用已有块组。需要新建块组时，分配器只使用在线设备。在当前数据或元数据布局无法满足、且没有其他可用布局时，新块组使用 SINGLE。这些块组在换盘后仍保持 SINGLE，后续缺盘能否挂载取决于其所在设备。运行中已连接设备报告写入错误时，应检查错误并用幸存成员重新组装卷。

运行 `a20-btrfs filesystem df /mnt/data` 可查看 Data、Metadata、System 或混合块组的实际布局、已分配容量与已用量。两列容量均为逻辑字节，镜像副本只计一次。A20OS 的分配器没有单独划出的全局预留空间，`GlobalReserve` 一行显示为零。

### RAID5 和 RAID6

RAID5 使用轮转的 P 校验条带，RAID6 同时使用 P、Q。文件和快照引用的带校验和数据可以在读取时重建，并按校验和验证。在线替换或接回旧盘时，驱动也会重建该盘承担的校验条带。布局转换支持 `-dconvert=raid5` 或 `-dconvert=raid6`。转换前用 `a20-btrfs filesystem df` 核对数据、元数据和系统块组各自的布局。

A20OS 写入新事务时，会保留旧事务仍引用的数据及其校验位置，直到新超级块提交。在空间紧张的卷上，这会增加写入所需的空闲空间。Linux 写入的卷沿用上游 RAID56 的掉电一致性限制，上游文档还说明了此布局用于元数据的风险。[Btrfs RAID56 状态说明](https://btrfs.readthedocs.io/en/latest/btrfs-man5.html#raid56-status-and-recommended-practices)

### 在线均衡与布局转换

双盘 RAID1 在补齐设备后，可把降级期间分配的 SINGLE 块组转换成镜像。以下命令覆盖数据、元数据和系统块组。两块在线设备均需有足够空间。完成后用 `filesystem df` 确认三类块组都显示 RAID1。

```sh
a20-btrfs balance start -dconvert=raid1,soft -mconvert=raid1,soft /mnt/data
a20-btrfs filesystem df /mnt/data
```

`soft` 跳过已有目标布局的块组。`-m` 默认同时作用于系统块组，可用 `-s` 单独指定。混合块组要求 `-d` 和 `-m` 的筛选条件相同。从冗余的元数据或系统布局转为 SINGLE 或 RAID0 需要显式传入 `-f`。例如，`balance start -dusage=0 /mnt/data` 回收空数据块组，并保留后续分配所需的布局。CLI 还支持用 `profiles`、`devid`、物理或逻辑地址范围、条带数和 `limit` 筛选块组。

均衡逐个块组提交，文件和快照继续使用原逻辑地址。其他读写以及从另一终端发出的 `balance status`、`pause` 和 `cancel` 可在两个块组之间执行。`balance resume` 继续暂停的任务。中断后，普通可写挂载会尝试恢复卷上记录的均衡。用 `-o skip_balance` 可先挂载，再查看、恢复或取消任务。筛选条件以 Linux Btrfs 的磁盘格式保存。已提交的块组转换在取消后仍然生效。[Btrfs balance 使用说明](https://btrfs.readthedocs.io/en/latest/btrfs-balance.html)

在 `remap-tree` 卷上，均衡和移盘都会搬迁重映射的目标区间、仍在原位置的区间及重映射树节点。更换条带布局时，仍有引用的重映射条目继续指向原有的目标逻辑地址。仍有原位区间的源块组保留原逻辑范围，其他块组可按实际占用范围收缩。

### 在线校验与修复（scrub）

在内核挂载上，`a20-btrfs scrub start` 检查卷中已分配的数据和元数据，包括只被快照引用的区间。默认检查所有在线成员。要先检查指定成员并保留盘上内容，可使用只读扫描。下面先检查编号 1，再对全卷执行修复扫描。

```sh
a20-btrfs scrub start -r --devid 1 /mnt/data
a20-btrfs scrub start /mnt/data
a20-btrfs scrub status /mnt/data
```

命令在前台运行，也接受 `-B`。扫描绕过块缓存逐个读取物理副本。对带校验和的数据或元数据，发现损坏时驱动会查找可验证的副本，或从 RAID5/6 重建。写回后会刷新设备并从介质读回核对。校验和与元数据头错误分别计数。只读挂载需要使用 `-r`。退出码 3 表示仍有错误，包括只读扫描发现的损坏。`corrected` 是已经修复并读回确认的数量。

`no-csum` 统计没有数据校验和的扇区，包括预分配区。这类扇区能检查读取错误，内容发生静默改变时缺少验证依据。RAID5/6 的 P、Q 校验按扇区检查。遇到校验不一致且参与计算的文件数据缺少校验和时，扫描会报告错误并保留原有内容。损坏的超级块副本计入 `super`，后续正常事务提交时会刷新这些副本。[Btrfs scrub 使用说明](https://btrfs.readthedocs.io/en/latest/btrfs-scrub.html)

在 `remap-tree` 卷上，扫描按目标块组的物理布局定位数据，用迁移前的地址查找校验和与元数据记录。重映射树自身的节点也参与检查。源块组已经迁出的区间会跳过，仍留在原位的区间继续检查。卷上的均衡任务处于暂停状态时，可执行只读扫描。可写挂载上的修复使用验证通过的副本，或使用可验证的数据重建 RAID5/6 校验。

扫描期间卷可以继续读写。另一终端可用 `a20-btrfs scrub status /mnt/data` 查看每个设备的计数和物理位置，用 `a20-btrfs scrub cancel /mnt/data` 停止正在进行的扫描。保持挂载时，`a20-btrfs scrub resume /mnt/data` 从各设备上次停止的位置继续。卸载会清除这次挂载的进度记录。

## 读写范围

| 操作 | 支持范围 |
|---|---|
| 目录与路径 | 查找、枚举、创建目录、删除空目录、硬链接和符号链接的创建与读取 |
| 普通文件 | 内联和独立 extent 的读写，支持 ZLIB、LZO、Zstandard 压缩、稀疏区、按偏移写入、追加、扩展和截断。内核挂载的 `fallocate` 支持预分配、保留文件长度、打洞和区间清零 |
| 重命名与删除 | 支持同卷跨目录移动、替换和 `RENAME_NOREPLACE`。打开的文件取消链接后可继续读写，最后一次关闭或下次可写挂载时回收 |
| 文件元数据 | 权限、所有者、时间戳和扩展属性持久化，快照保留创建时的属性 |
| 空间与校验 | 按卷布局增加数据、元数据和系统块组，验证元数据与有校验和的文件数据，镜像副本读取或校验失败时尝试其他副本 |

驱动支持数据和元数据混合块组、独立块组树（`block-group-tree`）和带共享数据块的文件。目录与文件的工作树驻留内存，每次事务重新构建相关的 B 树。大型元数据集合会增加内存占用和写入成本。若剩余空间无法容纳所需的条带或镜像，写入可能返回 `ENOSPC`。

默认的普通文件写入使用写时复制和数据校验。用 `chattr +C` 设置空文件，或以 `-o nodatacow` 挂载后创建文件，可以对独占、未压缩且没有数据校验和的区间原地覆写。目录上的 `+C` 会由新建子目录和普通文件继承。对快照或 reflink 共享的区间，首次修改会复制所涉及的扇区，保留另一份文件的内容。RAID5 和 RAID6 上的写入继续使用写时复制，以保留上一次提交的校验条带。原地覆写期间断电，正在写入的文件可能只保留部分新数据。[Btrfs 挂载选项](https://btrfs.readthedocs.io/en/latest/ch-mount-options.html)

`nodatasum` 使新文件省略数据校验和，`nodatacow` 同时启用原地覆写。卸载后更改这两项挂载选项，已有文件会保留原有属性。挂载选项按顺序解析，例如 `nodatacow,datacow` 仍省略数据校验和，`nodatacow,datasum` 恢复两项默认行为。首次写入独占的预分配区可以复用已经预留的磁盘扇区。带数据校验的文件会为已写部分建立校验和。

读已有压缩文件时自动识别算法。新数据可通过 `-o compress=zstd`、`compress=lzo` 或 `compress=zlib` 启用压缩。较大的 extent 按扇区对齐，仅在压缩后占用更少空间时存为压缩格式。写入也尊重已有的 `btrfs.compression` 文件属性，新建的普通文件和目录会继承父目录的压缩属性。

### 异常断电后的挂载

Linux 的 `fsync` 可以把修改写进树日志。A20OS 普通挂载时会回放超级块指向的日志，包括其中涉及的各个子卷。回放恢复文件范围、校验和、目录项、硬链接和扩展属性，并在同一次事务提交后清除日志指针。若写入中断，可用同一组设备重新挂载。已有只读快照保留创建时的内容。

普通 `ro` 挂载也会先把回放结果写入设备，随后以只读方式提供访问。要保留原始介质或访问只读设备上的脏卷，可用 `mount -t btrfs -o ro,nologreplay /dev/vda /mnt/data` 读取上一次完整事务提交的状态。`norecovery` 和 `rescue=nologreplay` 也支持该用法。[Linux Btrfs 挂载选项](https://btrfs.readthedocs.io/en/latest/ch-mount-options.html)

## 子卷和快照

内核挂载支持通过目录进入嵌套子卷，也支持用 `subvol=/路径` 或 `subvolid=编号` 选择挂载根。路径从顶层子卷解析，顶层编号为 5。没有指定选项时使用卷上记录的默认子卷。挂载只读快照时使用 `-o ro,subvol=/路径`。

BusyBox 系统镜像包含 `a20-btrfs`。以下命令在已读写挂载的卷上创建子卷与只读快照，然后分别查看原件和快照中的内容。

```sh
cd /mnt/data
a20-btrfs create live
echo before > live/message
a20-btrfs snapshot -r live saved
echo after > live/message
cat saved/message
a20-btrfs show saved
a20-btrfs list .
```

`cat saved/message` 输出 `before`。`list` 列出卷内的子卷名称、编号、父子卷编号和所在目录的 inode。省略 `-r` 会创建可写快照，两个子卷可以独立修改文件。快照保留嵌套子卷的空目录入口。使用 `a20-btrfs set-default saved` 可以让后续挂载选择这个快照，切换回顶层时可按 `subvolid=5` 挂载并再次设置默认子卷。`a20-btrfs delete saved` 删除指定快照，当前默认子卷、仍有打开引用的子卷和包含其他子卷的子卷不能直接删除。子卷和快照可以用 `mv` 重命名，也可以移动到同一文件系统内的另一个可写子卷。移动后编号保持不变，移入自身后代的操作会失败。管理命令通过内核挂载的 Linux ioctl 接口工作。

快照共享文件数据块。驱动为新根写入独立的元数据树，并在源文件修改时维护共享数据的引用计数。从 Linux 导入的快照可以包含共享元数据节点。首次修改这类树时，驱动在同一个事务中转移数据引用并重建涉及的树，所需临时空间随元数据规模增长。

`a20-btrfs property get saved ro` 查看子卷只读状态，`a20-btrfs property set saved ro true` 将子卷切换为只读。将接收的快照切换为可写（`ro false`）会清除其接收标识，之后重新设为只读也不能再用它匹配原发送端的增量流。若要同时保留增量基准和一份可编辑的内容，使用 `a20-btrfs snapshot saved work` 创建可写副本。

## 发送和接收快照

`a20-btrfs send` 和 `receive` 在内核挂载上支持 Linux Btrfs 发送流 v1、v2 和 v3。发送源须为只读子卷。以下示例假设 `/mnt/data/live` 已存在，`/mnt/backup` 是可写的 Btrfs 挂载点。先全量传输第一代快照，再把第二代相对第一代的变化传给同一个接收端。

```sh
mkdir -p /mnt/backup/snapshots
cd /mnt/data
a20-btrfs snapshot -r live day1
a20-btrfs send day1 | a20-btrfs receive /mnt/backup/snapshots
echo new-content > live/message
a20-btrfs snapshot -r live day2
a20-btrfs send --proto 2 -p day1 day2 | a20-btrfs receive /mnt/backup/snapshots
cat /mnt/backup/snapshots/day2/message
```

增量接收按 UUID 和发送事务编号查找基准快照。保留目标卷上的只读 `day1`，即可在另一个目录接收 `day2`。`send -c` 可以指定额外的只读克隆源，接收端也需要有对应的子卷。同一卷内可通过管道传输。在不同系统间离线传输时，用 `a20-btrfs send --compressed -f day2.stream day2` 导出，复制流文件后执行 `a20-btrfs receive -f day2.stream /mnt/backup/snapshots`。这个导出命令生成独立的全量 v2 流，目标目录中须没有同名的 `day2`。压缩传输支持 ZLIB、LZO 和 Zstandard，LZO 编码数据要求源卷与目标卷扇区大小匹配。

接收器校验每条命令，在私有临时目录还原子卷。收到结束标记，或在多子卷流中收到下一个子卷的起始命令后，会发布已还原的只读快照。命令检测到截断、校验错误或目标重名时会清理当前临时子卷，之前已发布的快照可继续使用。仅含变更区间而缺少文件数据的流无法用来还原快照。嵌套子卷需要各自创建和发送快照。协议字段见 [Btrfs 发送流格式](https://btrfs.readthedocs.io/en/latest/dev/dev-send-stream.html)。

全量与增量传输会保留 FIFO、Unix 域套接字、字符设备和块设备的目录项、权限与硬链接。设备节点保留主、次设备号，可在接收后用 `stat` 核对。打开设备时由当前系统的设备驱动处理，`nodev` 挂载允许查询节点、禁止打开设备进行 I/O。快照内的 FIFO 有独立的缓冲区。Unix 套接字的连接和 FIFO 中尚未读取的数据只存在于运行时。

当 v2 或 v3 发送流在写入数据后才指定 `NODATACOW` 或 `NODATASUM` 时，内核挂载上的接收器也能还原这些属性。切换数据校验策略时，接收器为该文件分配新的数据区间，保留硬链接、稀疏区和预分配区。基准快照继续使用原有数据块。转换需要额外可用空间。

### 在快照和传输中保留 fs-verity

在可写子卷里对普通文件启用 fs-verity 后，每次从磁盘读入数据时，驱动按照文件描述符里的根哈希验证内容。该文件的所有硬链接都受到保护。在可写快照中也可以重命名或删除这个文件，但写入和截断会失败。启用保护前创建的快照保留原来的状态。

```sh
cd /mnt/data
a20-btrfs verity enable live/message
a20-btrfs verity measure live/message
a20-btrfs snapshot -r live sealed
a20-btrfs send --proto 3 sealed | a20-btrfs receive /mnt/backup/snapshots
a20-btrfs verity measure /mnt/backup/snapshots/sealed/message
```

两次 `measure` 的摘要应相同。它覆盖文件大小、树根、算法、块大小和盐值。命令行默认使用 SHA-256、4096 字节块和空盐。应用还可通过 Linux 的三个 fs-verity ioctl 使用 SHA-512、自选块大小和盐，并读取 Merkle 树、描述符和附加签名。A20OS 保留签名字节，签名的可信性由应用按照自己的信任策略验证。上述管理接口适用于内核 Btrfs 挂载。[Linux fs-verity 接口](https://docs.kernel.org/filesystems/fsverity.html)

保留保护状态需要 v3，全量和增量传输均可使用。默认的 v1 和显式选择的 v2 只传输文件内容及其各自支持的元数据。若增量基准中已有受保护文件，基准也应使用 v3 发送。与 Linux 互传时需要确认工具及发送端内核支持 v3。本次 Linux 接收测试使用启用了 `--enable-experimental` 的 btrfs-progs 6.17.1。[上游 btrfs-progs 协议版本定义](https://github.com/kdave/btrfs-progs/blob/v6.17.1/kernel-shared/send.h)

## 文件克隆

内核挂载支持 Linux 的 `FICLONE` 和 `FICLONERANGE`。普通文件可以跨同一文件系统内的子卷克隆，源文件也可以位于只读快照中。

```sh
a20-btrfs clone /mnt/data/saved/message /mnt/data/message-copy
a20-btrfs clone-range /mnt/data/live/large /mnt/data/target 4096 8192 0
```

`clone` 创建新文件。`clone-range` 的目标文件须已存在，最后三个参数依次为源偏移、长度和目标偏移，单位是字节。长度为 0 表示复制到源文件末尾。两个偏移按文件系统扇区大小对齐，克隆部分末尾扇区时须覆盖到目标文件末尾或更远。克隆会保留区间外的目标内容。独立 extent 共享磁盘数据块，内联的小文件数据随克隆复制。之后写入任一文件只改变该文件的内容。

## 配额

普通 qgroup 支持按子卷或多层分组统计引用空间和独占空间。子卷内的共享数据只计一次。一个块的全部引用都落在某个组内时，该块计入该组的独占空间。文件系统在事务中更新配额树，写入超过上限返回 `EDQUOT`。普通 qgroup 每次提交都重新遍历卷上各子卷，适合小规模卷。

```sh
a20-btrfs quota-enable /mnt/data
a20-btrfs usage /mnt/data/live
a20-btrfs limit 10485760 /mnt/data/live
a20-btrfs limit none /mnt/data/live
```

`limit` 的单位为字节，默认限制引用空间，`limit -e` 限制独占空间。`a20-btrfs quota-status /mnt/data` 显示 `full`、`simple` 或 `disabled`。两种模式都可以按层级建立配额组，并在创建子卷或快照时用 `-i 层级/编号` 加入一个或多个已有分组。普通模式的快照继承源子卷的配额上限。

### 简单配额（squota）

简单配额把每个新数据块和元数据块记在首次分配它的子卷名下。快照继续共享已有的数据块，只为自身新分配的块计费。删除原子卷后，被快照或 reflink 文件引用的块仍计入原所有者，直到最后一个引用释放。此时可用原编号查询用量，例如 `a20-btrfs usage 0/256 /mnt/data`。简单配额下，同一组的引用字节数和独占字节数相等。压缩数据按实际分配大小计费。[Btrfs 配额组说明](https://btrfs.readthedocs.io/en/latest/Qgroups.html)

以下示例从未启用配额的卷开始，把子卷和它的快照纳入同一个 256 MiB 分组。

```sh
cd /mnt/data
a20-btrfs quota-enable --simple .
a20-btrfs qgroup create 1/100 .
a20-btrfs create -i 1/100 project
a20-btrfs limit 268435456 1/100 .
a20-btrfs snapshot -r -i 1/100 project project-backup
a20-btrfs usage 1/100 .
```

已有子卷可通过 `a20-btrfs qgroup assign 0/256 1/100 .` 加入父组，`qgroup remove` 解除关系。在简单模式下，省略 `-i` 会继承目标目录所在子卷的父配额组。在线启用简单配额从当前事务开始计费，旧数据不会因创建快照而补收。可写挂载时驱动核对分配记录，后续事务根据新增和释放的 extent 更新所有者及父组。超限写入返回 `EDQUOT`。

切换模式需要先运行 `a20-btrfs quota-disable .`。关闭配额会移除原有统计、分组和上限，重新启用后需要重建。启用过简单配额的卷保留相应磁盘格式标志，再次用 Linux 挂载时也需要支持该标志的内核。

## 实现与验证

Rust 的 `no_std` 核心解析磁盘字节、计算卷上选择的校验和、分配 extent、维护反向引用并提交事务。C 适配层负责块缓存、vnode 生命周期、页缓存和挂载锁。驱动使用 A20OS 自身的分配器和块设备接口，ZLIB 和 Zstandard 使用仓库中 `kernel/external/f-stack` 子模块固定版本的编码库，LZO1X 和 Btrfs 分段格式由驱动处理。磁盘布局可对照 [Btrfs 格式说明](https://btrfs.readthedocs.io/en/stable/dev/On-disk-format.html)。

事务在新地址写入文件数据及元数据树，刷新所有在线成员，然后在这些盘上发布超级块并再次刷新。新超级块发布前，旧事务占用的块保留。超级块写入或刷新返回错误时，当前挂载停止接受后续修改。重新挂载时，驱动比较各盘上有效超级块的事务编号，选择最新一代。

从仓库根目录运行镜像回归，需要 C 编译器、GNU Make、Rust、Python 3、支持 `mkfs.btrfs --compress` 的 `btrfs-progs`，以及已检出的 `kernel/external/f-stack` 子模块。该组合已在 `btrfs-progs 6.17.1` 上验证。脚本在临时目录覆盖 SINGLE、DUP、独立块组树、四种校验算法、三种压缩格式和分层配额，创建子卷与快照、克隆文件区间、触发块组扩容，并在在线加盘时分别向原盘和新盘的超级块写入注入 I/O 错误，再用 `btrfs check --readonly --check-data-csum` 和 `btrfs restore` 独立检查磁盘结构和文件内容。

```sh
tools/fs/btrfs-image-test.sh
```

具有 Linux 挂载权限的主机还可运行 `tools/fs/btrfs-linux-snapshot-test.sh`。该测试覆盖 Linux 创建的多层共享元数据树和部分写入的预分配区、A20OS 对共享数据的修改与回收，Linux 重新挂载后的快照创建和删除，以及断电镜像上跳过日志、回放和中断后重试的结果。测试用同一镜像分别执行 Linux 和 A20OS 回放，再比较文件内容、元数据、硬链接与扩展属性。

多设备用例覆盖上述九种布局、跨条带写入、镜像校验回退、所有非空成员组合的降级挂载、缺盘写入、旧盘同步和设备替换。替换测试注入了目标超级块写入失败、旧盘标记清除失败和新事务发布失败，并在重新组装后校验快照内容。RAID5/6 回归在数据与校验分开写入时注入故障，枚举容错上限内的缺盘组合，并核对未启用数据校验和的文件与快照。均衡测试覆盖九种目标布局、筛选、暂停恢复、提交时 I/O 错误，以及从各个 RAID1 成员单独读回快照。运行 `tools/fs/btrfs-image-test.sh --linux-arrays` 可在有 loop 设备和挂载权限的 Linux 主机上进一步检验每种布局，校验文件与快照内容，并在 Linux 新建快照后再次执行文件系统校验。

条带树的跨系统回归可用 `python3 tools/fs/btrfs_stripe_tree_test.py kernel.elf Image initramfs.cpio.gz` 运行。宿主的 `mkfs.btrfs` 和 `btrfs` 需要支持实验性条带树，Linux 测试内核需要启用 `CONFIG_BTRFS_EXPERIMENTAL`。用例覆盖上述六种数据布局、部分写入的预分配文件、只读和可写快照，以及 Linux 的 fsync 日志回放。RAID1 用例移动两个副本，在 A20OS 上校验与修复，再转换数据布局并由 Linux 读回快照。将 `BTRFS_TEST_STRIPE_MKFS` 指向启用实验特性的 `mkfs.btrfs` 后，`tools/fs/btrfs-image-test.sh` 也会在条带树卷上运行多盘降级、替换、均衡和事务失败回归。

用 `python3 tools/fs/btrfs_zoned_test.py ImageA20 ImageLinux initramfs.cpio.gz` 可验证 zoned 卷的读写。宿主和 Linux initramfs 均需提供支持 zoned 的 `mkfs.btrfs`，Linux 测试内核需启用 NVMe、zoned 块设备和实验性条带树。A20OS 采用带 BusyBox 和内建驱动的 ARM64 镜像。把对应的 `kernel.elf` 用 `aarch64-linux-gnu-objcopy -O binary` 转成原始镜像，让 QEMU 传入设备树。测试覆盖 SINGLE 和 DUP 数据布局、Linux 与 A20OS 双向读回快照、复用已清空的数据 zone、超级块日志轮换及损坏尾记录回退。测试还会让超级块写入失败，再重启验证旧事务仍可挂载并继续写入。

加 `--reclaim` 可验证模拟 zoned 卷的数据块组迁移，以及 NVMe ZNS 上的数据、元数据和系统块组迁移。用例会确认 NVMe ZNS 的旧 zone 可从头写入，并注入迁移提交阶段的超级块写入失败，确认重启后上一事务的快照和暂停记录仍可读取。

用 `python3 tools/fs/btrfs_remap_test.py ImageA20 ImageLinux initramfs.cpio.gz` 可验证 `remap-tree`。宿主工具需支持实验性 `btrfstune --convert-to-remap-tree`，Linux 内核需启用 `CONFIG_BTRFS_EXPERIMENTAL`。测试先在 Linux 上创建快照并执行均衡，再在 A20OS 读写快照、扩充块组、回放树日志并删除迁移 extent 的最后一个引用。Linux 最后重新挂载并校验快照内容、extent 和空闲空间树。用例还覆盖超级块发布失败、映射与反向引用不一致，以及迁移后 DUP 数据、元数据和重映射树节点的在线校验与修复。加 `--raid1` 可验证双盘卷，加 `--raid6` 可验证迁移后 RAID6 数据和 P/Q 修复，这两项要求 Linux initramfs 中的 `btrfs` 和 `btrfstune` 支持 `remap-tree`。加 `--interrupted-balance` 可测试均衡中断后同时存在已迁移区间和原位区间的卷。

加 `--maintenance` 可验证 RAID1 布局转换和小盘接管。与 `--raid6` 一起使用时，还会验证四盘 RAID6 移除一盘后的数据及 P/Q 校验。与 `--interrupted-balance` 一起使用时，会在 A20OS 继续执行 Linux 留下的均衡，再用 Linux 离线检查及读回快照。

加 `--stripe-tree` 可测试同时启用两棵树的卷。用例覆盖 Linux 从 RAID1 迁移到 SINGLE 后留下的源条带、RAID1 的两份镜像偏离默认条带位置、缺失目标条带记录时拒绝挂载、RAID 布局转换、Linux `fsync` 日志回放，以及删除最后一个快照引用后清理两棵树。

用 `python3 tools/fs/btrfs_extent_v2_test.py ImageA20 ImageLinux initramfs.cpio.gz` 可验证 `extent-tree-v2`。测试镜像有三组全局根，非零根实际保存 extent、校验和及空闲空间记录。用例覆盖快照、只读扫描、分配新块组、日志回放、RAID1 布局转换和移盘，并用 Linux 离线检查及读回快照。宿主需使用支持 `mkfs.btrfs -O extent-tree-v2 --num-global-roots` 的实验版工具，Linux 内核需启用 `CONFIG_BTRFS_EXPERIMENTAL`。

在线校验回归会分别损坏镜像、快照元数据和 RAID5/6 的 P、Q 校验，检查只读扫描、无法修复时保留原内容，以及修复写入失败的处理。用 `python3 tools/fs/btrfs_scrub_test.py kernel.elf Image initramfs.cpio.gz` 可运行 Linux 与 A20OS 的交叉测试。它在 A20OS 已经读过快照后修改 RAID1 测试盘上的一个副本，验证扫描能发现并修复缓存背后的损坏，还会在 Linux 创建的四盘 RAID6 上同时损坏数据和 Q，再分别核对数据、P 和 Q 的修复结果。最后由 Linux 读回快照、校验整个卷。Linux 测试内核和模块参数与设备替换测试相同。

给定带 BusyBox 的 AArch64 QEMU 内核镜像，可用 `python3 tools/fs/btrfs_stream_test.py kernel.elf` 验证全量与增量流、同卷管道、预分配区和损坏流的清理。具有 loop 挂载权限的 Linux 主机可运行 `tools/fs/btrfs-linux-stream-test.sh kernel.elf`，在 Linux 与 A20OS 间双向传输全量、增量和三种压缩流，核对数据与元数据并执行文件系统校验。

设备替换的跨系统回归可用 `python3 tools/fs/btrfs_replace_test.py kernel.elf Image initramfs.cpio.gz` 运行。宿主需要 QEMU、cpio 和 btrfs-progs。测试用 Linux 内核的 `scrub_speed_max` 限制后台替换速度，以便在复制期间断电。ARM64 Linux 的 initramfs 需要 BusyBox 和 btrfs-progs，若 Btrfs 编译为模块，可按加载顺序重复指定 `--module /模块路径`。测试在 Linux 创建 RAID1 卷和只读快照，替换过程中执行文件 `fsync` 后断电。Linux 有时会完整提交事务，使用 `--require-tree-log` 可以专门验证 A20OS 回放尚未合并的日志。加 `--remap` 会先在 Linux 迁移快照，需要 initramfs 提供支持 `remap-tree` 的 `btrfs` 和 `btrfstune`。恢复用例覆盖正常替换、原盘缺失、目标盘离线写入后接回，以及取消替换。每组磁盘最终在 Linux 中校验结构和文件数据，并读回快照。

简单配额回归覆盖在线启用、格式化时启用、快照和克隆的所有者追踪、配额继承、分组限额及关闭后重新启用。可运行 `tools/fs/btrfs-linux-snapshot-test.sh --simple` 交叉验证 Linux 创建快照并更改卷 UUID 后的共享树。对于旧式元数据 extent，`btrfs-progs 6.17.1` 的简单配额校验会漏计元数据。镜像回归在这种格式上从 extent 记录与树块头独立核对配额。另在 Linux 7.0-rc4 测试内核上，删除这种格式的快照时观察到内核报告无效内联引用类型，纯 Linux 创建的卷也能复现。该测试中删除操作完成，计费随最后一个引用正确释放。
