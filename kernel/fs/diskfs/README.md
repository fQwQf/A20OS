# 磁盘文件系统驱动

每种磁盘格式对应一个子目录。内核和用户态文件系统服务（ufsd）共用的驱动代码也放在对应目录中。

| 目录 | 内容 |
| --- | --- |
| [btrfs](btrfs/) | C 语言 VFS 接口、Rust 磁盘格式与写时复制事务、镜像测试 |
| [ext4](ext4/) | inode、目录、文件 I/O、JBD2 日志、Rust 事务逻辑和宿主机测试 |
| [fat32](fat32/) | 完整 FAT32 驱动和用于精简配置及 ufsd 的 FAT32lite |
| [iso9660](iso9660/) | 只读光盘文件系统 |
| [littlefs](littlefs/) | littlefs 的 VFS 适配层 |
| [ntfs](ntfs/) | MFT、目录索引、文件 I/O 和路径操作 |

内存文件系统位于 [ramfs.c](../ramfs.c)。跨驱动的 QEMU 镜像回归测试与运行方法见 [tools/fs](../../../tools/fs/README.md#disk-filesystem-smoke-test)。
