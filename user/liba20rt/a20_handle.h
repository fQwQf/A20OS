#ifndef _A20_HANDLE_H
#define _A20_HANDLE_H

#include "a20_types.h"
#include "a20_syscall.h"

static inline a20_status_t a20_hdl_close(a20_handle_t h)
{
    return a20_syscall6(A20_SYS_handle_close, h, 0, 0, 0, 0, 0);
}

static inline a20_status_t a20_hdl_close_many(const a20_handle_t *handles, uint32_t count)
{
    return a20_syscall6(A20_SYS_handle_close_many, (uint64_t)(uintptr_t)handles,
                        count, 0, 0, 0, 0);
}

static inline a20_status_t a20_hdl_dup(a20_handle_dup_args_t *args)
{
    if (!args)
        return -A20_ERR_FAULT;

    args->size    = sizeof(*args);
    args->version = 1;
    return a20_syscall6(A20_SYS_handle_dup, (uint64_t)(uintptr_t)args, 0, 0, 0,
                        0, 0);
}

static inline a20_status_t a20_hdl_transfer(a20_transfer_args_t *args)
{
    if (!args)
        return -A20_ERR_FAULT;

    args->size    = sizeof(*args);
    args->version = 1;
    return a20_syscall6(A20_SYS_handle_transfer, (uint64_t)(uintptr_t)args, 0,
                        0, 0, 0, 0);
}

static inline a20_status_t a20_hdl_query(a20_handle_t h, a20_handle_info_t *out)
{
    if (!out)
        return -A20_ERR_FAULT;

    out->size    = sizeof(*out);
    out->version = 1;
    return a20_syscall6(A20_SYS_handle_query, h, (uint64_t)(uintptr_t)out, 0, 0,
                        0, 0);
}

static inline a20_status_t a20_hdl_replace(a20_handle_t h, a20_rights_t new_rights,
                                             a20_handle_t *out)
{
    return a20_syscall6(A20_SYS_handle_replace, h, new_rights,
                        (uint64_t)(uintptr_t)out, 0, 0, 0);
}

static inline a20_status_t a20_hdl_seek(a20_handle_t h, int64_t offset, uint32_t whence,
                                        a20_off_t *out_off)
{
    a20_off_t off = (a20_off_t)offset;
    a20_status_t r =
        a20_syscall6(A20_SYS_handle_seek, h, (uint64_t)(uintptr_t)&off,
                     (uint64_t)whence, 0, 0, 0);
    if (out_off)
        *out_off = off;
    return r;
}

static inline a20_status_t a20_hdl_read(a20_handle_t h, a20_iovec_t *iov,
                                        uint32_t iov_count, uint64_t *out_actual)
{
    a20_io_args_t args;
    args.size      = sizeof(args);
    args.version   = 1;
    args.handle    = h;
    args._pad0     = 0;
    args.iov = (uint64_t)(uintptr_t)iov;
    args.iov_count = iov_count;
    args._pad1     = 0;
    args.offset    = A20_OFFSET_CURRENT;
    args.out_count = 0;
    a20_status_t r = a20_syscall6(A20_SYS_handle_read,
                                  (uint64_t)(uintptr_t)&args, 0, 0, 0, 0, 0);
    if (out_actual)
        *out_actual = args.out_count;
    return r;
}

static inline a20_status_t a20_hdl_write(a20_handle_t h, const a20_iovec_t *iov,
                                         uint32_t iov_count, uint64_t *out_actual)
{
    a20_io_args_t args;
    args.size      = sizeof(args);
    args.version   = 1;
    args.handle    = h;
    args._pad0     = 0;
    args.iov = (uint64_t)(uintptr_t)iov;
    args.iov_count = iov_count;
    args._pad1     = 0;
    args.offset    = A20_OFFSET_CURRENT;
    args.out_count = 0;
    a20_status_t r = a20_syscall6(A20_SYS_handle_write,
                                  (uint64_t)(uintptr_t)&args, 0, 0, 0, 0, 0);
    if (out_actual)
        *out_actual = args.out_count;
    return r;
}

static inline a20_status_t a20_hdl_read_buf(a20_handle_t h, void *buf,
                                              uint64_t len, uint64_t *out_actual)
{
    a20_iovec_t iov = {(uint64_t)(uintptr_t)buf, len};
    return a20_hdl_read(h, &iov, 1, out_actual);
}

static inline a20_status_t a20_hdl_write_buf(a20_handle_t h, const void *buf,
                                             uint64_t len, uint64_t *out_actual)
{
    a20_iovec_t iov = {(uint64_t)(uintptr_t)buf, len};
    return a20_hdl_write(h, &iov, 1, out_actual);
}

static inline a20_status_t a20_hdl_stat(a20_handle_t h, a20_stat_t *out)
{
    if (!out)
        return -A20_ERR_FAULT;

    out->size    = sizeof(*out);
    out->version = 1;
    return a20_syscall6(A20_SYS_handle_stat, h, (uint64_t)(uintptr_t)out, 0, 0,
                        0, 0);
}

static inline a20_status_t a20_hdl_set_meta(a20_handle_t h, uint32_t flags,
                                            uint64_t val0, uint64_t val1)
{
    return a20_syscall6(A20_SYS_handle_set_meta, h, flags, val0, val1, 0, 0);
}

static inline a20_status_t a20_hdl_control(a20_handle_t h, uint32_t op,
                                             uint64_t arg0, uint64_t arg1)
{
    return a20_syscall6(A20_SYS_handle_control, h, op, arg0, arg1, 0, 0);
}

/* ---- Temporal capabilities (docs/zh/native-abi/03-handle.md §2.6) ---- */

static inline a20_status_t a20_hdl_set_temporal(a20_handle_t h, uint64_t expiry_ns,
                                                  uint32_t remaining_ops,
                                                  uint32_t temporal_flags)
{
    a20_handle_temporal_args_t ta;
    ta.size          = sizeof(ta);
    ta.version       = 1;
    ta.expiry_ns     = expiry_ns;
    ta.remaining_ops = remaining_ops;
    ta.temporal_flags = temporal_flags;
    return a20_hdl_control(h, A20_HANDLE_CTRL_SET_TEMPORAL,
                           (uint64_t)(uintptr_t)&ta, 0);
}

static inline a20_status_t a20_hdl_get_temporal(a20_handle_t h,
                                                  a20_handle_temporal_args_t *out)
{
    if (!out)
        return -A20_ERR_FAULT;
    out->size    = sizeof(*out);
    out->version = 1;
    return a20_hdl_control(h, A20_HANDLE_CTRL_GET_TEMPORAL,
                           (uint64_t)(uintptr_t)out, 0);
}

static inline a20_status_t a20_hdl_set_label(a20_handle_t h, uint32_t label)
{
    a20_ctl_int_args_t args = {sizeof(args), 1, (int32_t)label, 0};
    return a20_hdl_control(h, A20_HANDLE_CTRL_SET_LABEL, (uint64_t)(uintptr_t)&args, 0);
}

/* Put a handle (and every dup/transfer descendant) into a revocation group,
 * or invalidate the whole group.  Both operations require TRANSFER right. */
static inline a20_status_t a20_hdl_make_revocable(a20_handle_t h)
{
    return a20_hdl_control(h, A20_HANDLE_CTRL_MAKE_REVOCABLE, 0, 0);
}

static inline a20_status_t a20_hdl_revoke(a20_handle_t h)
{
    return a20_hdl_control(h, A20_HANDLE_CTRL_REVOKE, 0, 0);
}

/* Every typed control carries the documented fixed schema. These helpers
 * allocate no heap storage and never forward an ioctl/fcntl namespace. */
static inline a20_status_t a20_hdl_socket_config(a20_handle_t h, int setting,
                                                a20_socket_config_t *args) {
    if (!args) return -A20_ERR_FAULT;
    args->size = sizeof(*args); args->version = 1;
    return a20_hdl_control(h, setting ? A20_HANDLE_CTRL_SET_SOCKET_CONFIG : A20_HANDLE_CTRL_GET_SOCKET_CONFIG,
                            (uint64_t)(uintptr_t)args, 0);
}
static inline a20_status_t a20_hdl_terminal_config(a20_handle_t h, int setting,
                                                  a20_terminal_config_t *args) {
    if (!args) return -A20_ERR_FAULT;
    args->size = sizeof(*args); args->version = 1;
    return a20_hdl_control(h, setting ? A20_HANDLE_CTRL_SET_TERMINAL_CONFIG : A20_HANDLE_CTRL_GET_TERMINAL_CONFIG,
                            (uint64_t)(uintptr_t)args, 0);
}
static inline a20_status_t a20_hdl_file_lock(a20_handle_t h, a20_file_lock_args_t *args) {
    if (!args) return -A20_ERR_FAULT;
    args->size = sizeof(*args); args->version = 1;
    return a20_hdl_control(h, A20_HANDLE_CTRL_FILE_LOCK, (uint64_t)(uintptr_t)args, 0);
}

/* The xattr syscalls take their arguments flat (0x0108-0x010B in
 * 03-handle.md §6); a20_xattr_args_t is not the wire form. */
static inline a20_status_t a20_hdl_xattr_set(a20_handle_t h, const char *key,
                                              const void *val, uint64_t val_len)
{
    return a20_syscall6(A20_SYS_handle_xattr_set, h, (uint64_t)(uintptr_t)key,
                        (uint64_t)(uintptr_t)val, val_len, 0, 0);
}

static inline a20_status_t a20_hdl_xattr_get(a20_handle_t h, const char *key,
                                             void *val, uint64_t val_len,
                                             uint64_t *out_len)
{
    a20_status_t r =
        a20_syscall6(A20_SYS_handle_xattr_get, h, (uint64_t)(uintptr_t)key,
                     (uint64_t)(uintptr_t)val, val_len, 0, 0);
    if (out_len && !A20_IS_ERROR(r))
        *out_len = (uint64_t)r;
    return r;
}

static inline a20_status_t a20_hdl_xattr_list(a20_handle_t h, void *list,
                                              uint64_t list_len)
{
    return a20_syscall6(A20_SYS_handle_xattr_list, h, (uint64_t)(uintptr_t)list,
                        list_len, 0, 0, 0);
}

static inline a20_status_t a20_hdl_xattr_remove(a20_handle_t h, const char *key)
{
    return a20_syscall6(A20_SYS_handle_xattr_remove, h,
                        (uint64_t)(uintptr_t)key, 0, 0, 0, 0);
}

#endif
