# 清单 1：Native 文件、目录、网络入口的 FD 使用

生成命令：

```bash
rg -n 'fdtable_|vfs_open(at2)?\(|gfd|dirfd' kernel/abi/native
```

原始输出：`raw-native-fd.txt`。该 grep 只命中仍显式使用 Linux FD 的位置；其余游标为 `vfile_t *`/handle 的直接路径需要按入口逐项列出。

## 逐入口分类

| 入口 | 位置 | FD 操作 | 类别 | 当前行为 |
|---|---|---|---|---|
| `a20_dir_handle_get_ref` | `kernel/abi/native/sys_file.c:88` | 无 | 目录能力 → 持有引用 | 校验目录 handle 类型/READ 后返回 `vfile_t` 引用 |
| `a20_path_open_impl` | `kernel/abi/native/sys_file.c:111` | 无 | 直接发布 handle | `vfs_open_ref` 后 `a20_handle_install`；Linux FD 配额耗尽仍可打开 |
| `sys_a20_handle_stat` | `kernel/abi/native/sys_file.c:382` | 无 | 对象操作 | `vfs_vfile_stat`，不借 FD |
| `sys_a20_path_create` | `kernel/abi/native/sys_native_fs.c:309` | 无 | 直接发布 handle | `vfs_path_at_ref(..., true)` + `vfs_open_ref`；目录创建/普通创建均不装临时 FD |
| `sys_a20_path_resolve` | `kernel/abi/native/sys_native_fs.c:523` | 无 | 路径查询 | `vfs_open_ref(NULL, ...)`，查询后 `vfs_put_file` |
| `sys_a20_handle_control` 元数据操作 | `kernel/abi/native/sys_native_handle.c:297` | 无 | 对象操作 | `vfs_vfile_truncate`/`utimens`/`chmod`/`chown` |
| `sys_a20_net_socket` | `kernel/abi/native/sys_native_net.c:128` | 无 | 直接发布 handle | `net_socket_create_vfile` → handle |
| `sys_a20_net_accept` | `kernel/abi/native/sys_native_net.c:227` | 无 | 直接发布 handle | `net_accept_sock_vfile` → handle |
| `sys_a20_net_socketpair` | `kernel/abi/native/sys_native_net.c:605` | 无 | 直接发布 handle | `net_socketpair_create_vfile` → 两个 handle |
| Native `SCM_RIGHTS` 接收 | `kernel/abi/native/sys_native_net.c:531` | 无 | 显式桥接 | 收到 vfile 后直接安装 handle；不经过 fd 槽 |
| Native spawn 镜像加载 | `kernel/abi/native/sys_core.c:657` | install/get/close | 内部临时 FD | 为 `elf_load` 临时安装镜像 vfile，`sys_core.c:668` 关闭 |
| Native checkpoint/restore 路径 | `kernel/abi/native/sys_native_ckpt.c:38`、`:57` | `vfs_open` 由 `proc_ckpt_*_path` 内部完成 | 显式桥接 | 写/读镜像时临时使用 caller 的 Linux fd；写入路径在 `kernel/proc/checkpoint.c:331` 关闭，restore 失败路径关闭 |
| 早期 Native startup | `kernel/abi/native/startup.c:33` | `vfs_open` + `fdtable_get_current_file_ref` + `vfs_close` | 内部临时 FD | 早期 `/`、`/dev/console` 就绪前桥接；成功安装后关闭 gfd |

## 结论

- 普通 Native 文件/目录/网络入口（open/create/resolve/socket/socketpair/accept/SCM_RIGHTS/metadata）为零临时 FD；直接使用持有引用。
- 仍存在的临时 FD 只有三类明确的内部桥接：ELF loader、checkpoint path、早期 startup。三者都不把 FD 数字发布给 Native 用户态。
- 未发现 Native 路径把目录 handle 换成 `dirfd` 后再 `vfs_openat2` 的旧路径。
