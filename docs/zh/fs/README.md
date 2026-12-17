# 文件系统（VFS & FS）文档索引

A20OS 采用虚拟文件系统（VFS）分层架构，核心页缓存与路径解析运行于内核态，具体文件系统实现支持以内核模块或用户态服务（ufsd/uxfs）双重形态运行。

---

## 核心机制与规范

| 文档 | 说明 |
|---|---|
| [vfs-edge-semantics.md](vfs-edge-semantics.md) | VFS 边界语义规范：路径解析、符号链接循环与特殊文件处理 |
| [fs-consistency-model.md](fs-consistency-model.md) | 文件系统一致性与持久性模型：JBD2 日志、ordered 模式与 crash consistency |
| [ufs-close-token.md](ufs-close-token.md) | 用户态文件系统（ufsd）Close Token 语义与所有权流转 |
| [ntfs.md](ntfs.md) | NTFS 读写、目录索引与属性解析 |
| [btrfs.md](btrfs.md) | Btrfs 单盘与多盘读写、缺盘挂载、只读与可写快照、全量与增量快照传输、压缩、普通配额与简单配额 |

磁盘驱动的源码目录和测试入口见 [diskfs 目录索引](../../../kernel/fs/diskfs/README.md)。

---

## VFS 运行时并发与缓存结构

- **打开文件对象分片（`kernel/fs/file.c`）**：进程 fd 表（`kernel/fs/fdtable.c`）直接索引 `vfile_t *`；内核按 8 个 64 字节缓存行对齐的每 CPU 分片（`g_vfile_shards[]`）维护活跃 `vfile` 注册表与本地回收缓存（hosted 每分片上限 32 项）。
- **挂载命名空间顺序锁（`kernel/fs/vfs/mount.c`、`kernel/include/fs/vfs/mntns.h`）**：`mntns` 维护 `table_seq` 顺序锁（seqlock）与原子变更门控，路径解析在读侧无锁校验挂载表快照，挂载/卸载在写侧串行化并按挂载点执行定向缓存失效。
- **目录项与时间戳缓存（`kernel/fs/vfs/dcache.c`、`kernel/fs/vfs/stat_perm.c`）**：`dcache` 桶锁按 64 字节缓存行对齐，卸载时按目标挂载点定向清理表项；RAM 时间戳元数据通过 `g_time_meta_seq` 顺序锁执行无锁读路径。
- **内存文件系统与扩展属性（`kernel/fs/ramfs.c`、`kernel/fs/xattr.c`）**：`ramfs` 以 O(1) 空闲链表（`g_inode_free_head`）与哈希索引管理 inode；全局 RAM `xattr` 表维护原子计数 `g_xattr_count`，表空时查询与 vnode 清理直接无锁返回。
