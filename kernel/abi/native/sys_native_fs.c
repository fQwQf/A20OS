/*
 * A20OS Native ABI — Phase 2 syscall implementations.
 *
 * This file is part of the mechanically split Native Phase 2 ABI.
 * See sys_phase2.c for shared helpers and forward declarations.
 */
#include "core/types.h"
#include <limits.h>
#include "core/defs.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/consts.h"
#include "core/version.h"
#include "core/timekeeping.h"
#include "core/timer.h"
#include "core/random.h"
#include "trap_frame.h"
#include "proc/proc.h"
#include "mm/mm.h"
#include "mm/slab.h"
#include "mm/frame.h"
#include "mm/vm.h"
#include "fs/vfs.h"
#include "fs/uxfs.h"
#include "fs/vfs/path.h"
#include "syscall/syscall_internal.h"
#include "fs/fdtable.h"
#include "fs/tty.h"
#include "fs/locks.h"
#include "fs/xattr.h"
#include "security/mls.h"
#include "security/audit.h"
#include "net/socket.h"
#include "sys/usercopy.h"

#include "abi/native/types.h"
#include "abi/native/errno.h"
#include "abi/native/rights.h"
#include "core/fcntl.h"
#include "abi/native/syscall_entry.h"
#include "sys_validate.h"
#include "abi/native/startup.h"
#include "abi/native/vmo.h"
#include "abi/native/vmar.h"
#include "abi/native/ipc_internal.h"
#include "abi/native/resource.h"

#define A20_ARG(n) (args->arg[(n)])

extern struct a20_ht_internal *task_get_a20_ht(task_t *t);
extern int64_t a20_handle_install(struct a20_ht_internal *ht, void *object,
                                  uint16_t type, a20_rights_t rights);
extern int64_t a20_handle_install_temporal(struct a20_ht_internal *ht, void *object,
                                           uint16_t type, a20_rights_t rights,
                                           uint64_t expiry_tick, uint32_t remaining_ops,
                                           uint32_t temporal_flags, uint8_t security_label);
extern int64_t a20_handle_lookup_internal(struct a20_ht_internal *ht, a20_handle_t h,
                                           uint16_t expected_type, a20_rights_t required_rights,
                                           a20_handle_entry_t *out);
extern int64_t a20_handle_lookup_ref_internal(struct a20_ht_internal *ht,
                                               a20_handle_t h,
                                               uint16_t expected_type,
                                               a20_rights_t required_rights,
                                               a20_handle_entry_t *out);
extern int64_t a20_handle_remove(struct a20_ht_internal *ht, a20_handle_t h);
extern void a20_object_release(void *object, uint16_t type);

extern uint8_t a20_ht_get_label(struct a20_ht_internal *ht);
extern void a20_ht_set_label(struct a20_ht_internal *ht, uint8_t label);
extern int64_t a20_handle_set_temporal(struct a20_ht_internal *ht, a20_handle_t h,
                                       uint64_t expiry_tick, uint32_t remaining_ops,
                                       uint32_t temporal_flags);
extern int64_t a20_handle_get_temporal(struct a20_ht_internal *ht, a20_handle_t h,
                                       uint64_t *expiry_tick, uint32_t *remaining_ops,
                                       uint32_t *temporal_flags);
extern int64_t a20_handle_set_label(struct a20_ht_internal *ht, a20_handle_t h,
                                    uint8_t label, uint16_t categories);

extern int copy_path_from_user(char *dst, const char *uptr, uint32_t len);
extern void resolve_path(const char *in, char *out);
extern int64_t a20_path_open_impl(const a20_path_open_args_t *kargs,
                                   a20_handle_t *out_handle);
extern int64_t a20_dir_handle_get_ref(a20_handle_t dir_h,
                                      a20_rights_t required_rights,
                                      vfile_t **out_dir);

int64_t a20_native_vfs_result(int r)
{
    if (r >= 0) return r;
    static const struct { int err; int32_t native; } map[] = {
        { EPERM,        -A20_ERR_PERM },
        { EACCES,       -A20_ERR_ACCESS },
        { ENOENT,       -A20_ERR_NO_ENTRY },
        { EBADF,        -A20_ERR_BAD_HANDLE },
        { ENOMEM,       -A20_ERR_NO_MEMORY },
        { EEXIST,       -A20_ERR_EXISTS },
        { ENOTDIR,      -A20_ERR_NOT_DIR },
        { EISDIR,       -A20_ERR_IS_DIR },
        { ENOTEMPTY,    -A20_ERR_NOT_EMPTY },
        { ENAMETOOLONG, -A20_ERR_NAME_TOO_LONG },
        { ENOSPC,       -A20_ERR_NO_SPACE },
        { EDQUOT,       -A20_ERR_NO_SPACE },
        { EROFS,        -A20_ERR_ACCESS },
        { EAGAIN,       -A20_ERR_WOULD_BLOCK },
        { EINTR,        -A20_ERR_INTERRUPTED },
        { ERESTARTSYS,  -A20_ERR_INTERRUPTED },
        { EFAULT,       -A20_ERR_FAULT },
        { EOVERFLOW,    -A20_ERR_OVERFLOW },
        { ENOLCK,       -A20_ERR_NO_LOCKS },
        { EDEADLK,      -A20_ERR_DEADLOCK },
        { EPIPE,        -A20_ERR_BROKEN_PIPE },
        { ESPIPE,       -A20_ERR_ILLEGAL_SEEK },
        { ENOTTY,       -A20_ERR_NOT_TERMINAL },
        { ETIMEDOUT,    -A20_ERR_TIMED_OUT },
        { EINVAL,       -A20_ERR_INVALID_ARGUMENT },
        { ENOSYS,       -A20_ERR_NOT_SUPPORTED },
        { EOPNOTSUPP,   -A20_ERR_NOT_SUPPORTED },
    };
    int err = -r;
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (map[i].err == err)
            return map[i].native;
    }
    return -A20_ERR_IO;
}

/* Resolve a relative path against a directory capability.  The older Native
 * path syscalls resolve against the task cwd; the *_at extension keeps the
 * POSIX dirfd contract without exposing kernel fd numbers to userspace. */
static int64_t a20_native_join_dir_path(a20_handle_t dir_h, const char *path,
                                         char *out)
{
    if (!path || !out)
        return -A20_ERR_INVALID_ARGUMENT;
    vfile_t *dir = NULL;
    int64_t r = a20_dir_handle_get_ref(dir_h, A20_RIGHT_READ, &dir);
    if (r < 0)
        return r;
    int vr = vfs_path_at_ref(dir, path, out, MAX_PATH_LEN, false);
    if (dir)
        vfs_put_file(dir);
    if (vr < 0)
        return a20_native_vfs_result(vr);
    return A20_OK;
}

static int64_t a20_native_copy_join(a20_handle_t dir_h, uint64_t upath,
                                    uint32_t path_len, char *out)
{
    char path[MAX_PATH_LEN];
    if (copy_path_from_user(path, (const char *)(uintptr_t)upath, path_len) < 0)
        return -A20_ERR_FAULT;
    return a20_native_join_dir_path(dir_h, path, out);
}

/* ===== Path/Filesystem (0x0400) continued ===== */

static const uint32_t terminal_baud_rates[] = {
    0, 50, 75, 110, 134, 150, 200, 300, 600, 1200, 1800, 2400, 4800, 9600,
    19200, 38400, 57600, 115200, 230400, 460800, 500000, 576000, 921600,
    1000000, 1152000, 1500000, 2000000, 2500000, 3000000, 3500000, 4000000
};
static const uint32_t term_iflag_bits[] = {
    256u, 64u, 128u, 1u, 2u, 4u, 8u, 16u, 32u,
    512u, 1024u, 2048u, 4096u, 8192u, 16384u
};
static const uint32_t term_oflag_bits[] = {
    1u, 4u, 8u, 16u, 32u, 2u, 64u, 128u
};
static const uint32_t term_lflag_bits[] = {
    2u, 1u, 8u, 16u, 32u, 64u, 512u, 1024u,
    2048u, 128u, 256u, 32768u, 4096u, 16384u, 65536u, 4u
};
static const uint32_t term_cflag_dev_bits[] = { 0x80u, 0x400u, 0x800u, 0x80000000u };

static uint32_t terminal_map_bits(uint32_t src, const uint32_t *bits,
                                  size_t n, int to_native)
{
    uint32_t dst = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t sbit = to_native ? bits[i] : (1u << i);
        uint32_t dbit = to_native ? (1u << i) : bits[i];
        if (src & sbit)
            dst |= dbit;
    }
    return dst;
}

static int terminal_to_native(a20_terminal_config_t *native, const ktty_termios_t *state)
{
    uint32_t device = state->c_cflag;
    if ((state->c_iflag & ~32767u) || (state->c_oflag & ~255u) ||
        (state->c_lflag & ~122879u) || state->c_line || (device & ~0xc0001fffu))
        return -1;
    uint32_t speed = device & 0x100fu;
    unsigned index = speed < 16 ? speed
        : (speed >= 0x1001 && speed <= 0x100f ? speed - 0x1001 + 16 : 99);
    if (index >= sizeof(terminal_baud_rates) / sizeof(*terminal_baud_rates) ||
        state->c_cc[17] || state->c_cc[18])
        return -1;
    native->input_modes = terminal_map_bits(state->c_iflag, term_iflag_bits, 15, 1);
    native->output_modes = terminal_map_bits(state->c_oflag, term_oflag_bits, 8, 1);
    native->local_modes = terminal_map_bits(state->c_lflag, term_lflag_bits, 16, 1);
    native->baud_rate = terminal_baud_rates[index];
    native->data_bits = 5 + ((device & 0x30u) >> 4);
    native->stop_bits = (device & 0x40u) ? 2 : 1;
    native->parity = !(device & 0x100u) ? 0
        : (device & 0x40000000u ? ((device & 0x200u) ? 3 : 4)
                                : ((device & 0x200u) ? 1 : 2));
    native->device_modes = terminal_map_bits(device, term_cflag_dev_bits, 4, 1);
    native->interrupt_char = state->c_cc[0];  native->quit_char = state->c_cc[1];
    native->erase_char = state->c_cc[2];      native->kill_char = state->c_cc[3];
    native->eof_char = state->c_cc[4];        native->start_char = state->c_cc[8];
    native->stop_char = state->c_cc[9];       native->suspend_char = state->c_cc[10];
    native->eol_char = state->c_cc[11];       native->reprint_char = state->c_cc[12];
    native->discard_char = state->c_cc[13];   native->word_erase_char = state->c_cc[14];
    native->literal_next_char = state->c_cc[15]; native->eol2_char = state->c_cc[16];
    native->minimum_bytes = state->c_cc[6];   native->timeout_deciseconds = state->c_cc[5];
    native->switch_char = state->c_cc[7];
    return 0;
}

static int terminal_from_native(ktty_termios_t *state, const a20_terminal_config_t *native)
{
    if (native->reserved || native->reserved_byte || native->reserved_tail[0] ||
        native->reserved_tail[1] || native->reserved_tail[2] ||
        native->data_bits < 5 || native->data_bits > 8 ||
        native->stop_bits < 1 || native->stop_bits > 2 ||
        native->parity > 4 || (native->device_modes & ~15u) ||
        (native->input_modes & ~32767u) || (native->output_modes & ~255u) ||
        (native->local_modes & ~65535u))
        return -1;
    size_t nrates = sizeof(terminal_baud_rates) / sizeof(*terminal_baud_rates);
    unsigned index = 0;
    while (index < nrates && terminal_baud_rates[index] != native->baud_rate)
        index++;
    if (index == nrates)
        return -1;
    memset(state, 0, sizeof(*state));
    state->c_iflag = terminal_map_bits(native->input_modes, term_iflag_bits, 15, 0);
    state->c_oflag = terminal_map_bits(native->output_modes, term_oflag_bits, 8, 0);
    state->c_lflag = terminal_map_bits(native->local_modes, term_lflag_bits, 16, 0);
    state->c_cflag = (index < 16 ? index : index - 16 + 0x1001) |
                     ((uint32_t)(native->data_bits - 5) << 4) |
                     (native->stop_bits == 2 ? 0x40u : 0u) |
                     (native->parity ? 0x100u : 0u) |
                     ((native->parity == 1 || native->parity == 3) ? 0x200u : 0u) |
                     (native->parity >= 3 ? 0x40000000u : 0u) |
                     terminal_map_bits(native->device_modes, term_cflag_dev_bits, 4, 0);
    state->c_cc[0] = native->interrupt_char;  state->c_cc[1] = native->quit_char;
    state->c_cc[2] = native->erase_char;      state->c_cc[3] = native->kill_char;
    state->c_cc[4] = native->eof_char;        state->c_cc[8] = native->start_char;
    state->c_cc[9] = native->stop_char;       state->c_cc[10] = native->suspend_char;
    state->c_cc[11] = native->eol_char;       state->c_cc[12] = native->reprint_char;
    state->c_cc[13] = native->discard_char;   state->c_cc[14] = native->word_erase_char;
    state->c_cc[15] = native->literal_next_char; state->c_cc[16] = native->eol2_char;
    state->c_cc[6] = native->minimum_bytes;   state->c_cc[5] = native->timeout_deciseconds;
    state->c_cc[7] = native->switch_char;
    return 0;
}

int64_t sys_a20_path_create(const a20_syscall_args_t *args)
{
    a20_path_create_args_t *uargs = (a20_path_create_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs) return -A20_ERR_FAULT;

    a20_path_create_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);

    char kpath[MAX_PATH_LEN];
    if (copy_path_from_user(kpath, (const char *)(uintptr_t)kargs.path, (uint32_t)kargs.path_len) < 0)
        return -A20_ERR_FAULT;

    vfile_t *dir = NULL;
    int64_t r = a20_dir_handle_get_ref(kargs.dir,
                                       A20_RIGHT_READ | A20_RIGHT_WRITE,
                                       &dir);
    if (r < 0) return r;

    vfile_t *vf = NULL;
    int open_r;
    if (kargs.type == 1) {
        char full[MAX_PATH_LEN];
        /* Mutation paths name the global mount tree. The reference-based
         * resolver applies the same cwd/chroot and normalisation rules as
         * Linux mkdirat, without borrowing a descriptor. */
        int path_r = vfs_path_at_ref(dir, kpath, full, sizeof(full), true);
        if (path_r < 0) {
            if (dir) vfs_put_file(dir);
            return a20_native_vfs_result(path_r);
        }
        int mkdir_r = vfs_mkdir(full, (int)kargs.mode);
        if (mkdir_r < 0) {
            if (dir) vfs_put_file(dir);
            return -A20_ERR_NO_ENTRY;
        }
        open_r = vfs_open_ref(dir, kpath, O_RDONLY | O_DIRECTORY, 0, 0, &vf);
    } else {
        open_r = vfs_open_ref(dir, kpath, O_RDWR | O_CREAT,
                              (int)kargs.mode, 0, &vf);
    }
    if (dir) vfs_put_file(dir);
    if (open_r < 0) return -A20_ERR_NO_ENTRY;

    a20_rights_t rights = A20_RIGHT_STAT | A20_RIGHT_SEEK | A20_RIGHT_DUP |
                          A20_RIGHT_TRANSFER | A20_RIGHT_READ;
    if (kargs.type != 1)
        rights |= A20_RIGHT_WRITE;

    struct a20_ht_internal *ht = task_get_a20_ht(proc_current());
    if (!ht) {
        vfs_put_file(vf);
        return -A20_ERR_BAD_HANDLE;
    }
    a20_handle_t h;
    int64_t rc = a20_handle_install(ht, vf,
                                    (kargs.type == 1) ? A20_OBJ_DIRECTORY
                                                      : A20_OBJ_FILE,
                                    rights);
    if (rc < 0) {
        vfs_put_file(vf);
        return rc;
    }
    h = (a20_handle_t)rc;

    kargs.out_handle = h;
    if (a20_copy_struct_to_user(uargs, &kargs, sizeof(kargs)) < 0) {
        task_t *cur = proc_current();
        struct a20_ht_internal *ht = task_get_a20_ht(cur);
        if (ht) a20_handle_remove(ht, h);
        return -A20_ERR_FAULT;
    }
    return A20_OK;
}

static int64_t a20_copy_resolve_path(uint64_t upath, uint32_t len, char *out)
{
    char kpath[MAX_PATH_LEN];
    if (copy_path_from_user(kpath, (const char *)(uintptr_t)upath, len) < 0)
        return -A20_ERR_FAULT;
    resolve_path(kpath, out);
    return A20_OK;
}

int64_t sys_a20_path_unlink(const a20_syscall_args_t *args)
{
    char full[MAX_PATH_LEN];
    if (a20_copy_resolve_path(A20_ARG(0), (uint32_t)A20_ARG(1), full) < 0)
        return -A20_ERR_FAULT;
    int r = vfs_unlink(full);
    return r < 0 ? vfs_rmdir(full) : r;
}

int64_t sys_a20_path_rename(const a20_syscall_args_t *args)
{
    char full_old[MAX_PATH_LEN], full_new[MAX_PATH_LEN];
    if (a20_copy_resolve_path(A20_ARG(0), (uint32_t)A20_ARG(1), full_old) < 0 ||
        a20_copy_resolve_path(A20_ARG(2), (uint32_t)A20_ARG(3), full_new) < 0)
        return -A20_ERR_FAULT;
    return vfs_rename(full_old, full_new);
}

int64_t sys_a20_path_readdir(const a20_syscall_args_t *args)
{
    a20_handle_t dir_h = (a20_handle_t)A20_ARG(0);
    void *buf = (void *)(uintptr_t)A20_ARG(1);
    size_t len = (size_t)A20_ARG(2);

    if (!buf || len == 0) return -A20_ERR_INVALID_ARGUMENT;

    task_t *cur = proc_current();
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht) return -A20_ERR_BAD_HANDLE;

    a20_handle_entry_t entry;
    int64_t r = a20_handle_lookup_ref_internal(ht, dir_h, A20_OBJ_DIRECTORY,
                                               A20_RIGHT_READ, &entry);
    if (r < 0) return r;

    vfile_t *vf = (vfile_t *)entry.object;

    char kbuf[4096];
    if (len > sizeof(kbuf)) len = sizeof(kbuf);
    int64_t n = vfs_getdents64_vfile(vf, kbuf, len);
    a20_object_release(entry.object, entry.type);
    if (n < 0) return -A20_ERR_IO;


    uint64_t out_off = 0;
    uint64_t in_off = 0;
    while (in_off < (uint64_t)n) {
        vfs_dirent64_t *vd = (vfs_dirent64_t *)(kbuf + in_off);
        if (vd->d_reclen == 0) break;

        a20_dirent_t out;
        out.type = vd->d_type;
        size_t name_len = strlen(vd->d_name);
        if (name_len > sizeof(out.name) - 1)
            name_len = sizeof(out.name) - 1;
        out.name_len = (uint32_t)name_len;
        memcpy(out.name, vd->d_name, name_len);
        out.name[name_len] = '\0';

        if (out_off + sizeof(out) > len) break;
        if (copy_to_user((char *)buf + out_off, &out, sizeof(out)) < 0)
            return -A20_ERR_FAULT;
        out_off += sizeof(out);
        in_off += vd->d_reclen;
    }

    return (int64_t)out_off;
}

int64_t sys_a20_path_link(const a20_syscall_args_t *args)
{
    char full_old[MAX_PATH_LEN], full_new[MAX_PATH_LEN];
    if (a20_copy_resolve_path(A20_ARG(0), (uint32_t)A20_ARG(1), full_old) < 0 ||
        a20_copy_resolve_path(A20_ARG(2), (uint32_t)A20_ARG(3), full_new) < 0)
        return -A20_ERR_FAULT;
    return vfs_link(full_old, full_new);
}

int64_t sys_a20_path_symlink(const a20_syscall_args_t *args)
{
    char ktgt[MAX_PATH_LEN], full_lnk[MAX_PATH_LEN];
    if (copy_path_from_user(ktgt, (const char *)(uintptr_t)A20_ARG(0),
                            (uint32_t)A20_ARG(1)) < 0 ||
        a20_copy_resolve_path(A20_ARG(2), (uint32_t)A20_ARG(3), full_lnk) < 0)
        return -A20_ERR_FAULT;
    return vfs_symlink(ktgt, full_lnk);
}

int64_t sys_a20_path_readlink(const a20_syscall_args_t *args)
{
    char full[MAX_PATH_LEN], kbuf[4096];
    char *ubuf = (char *)(uintptr_t)A20_ARG(2);
    size_t bufsz = (size_t)A20_ARG(3);
    if (a20_copy_resolve_path(A20_ARG(0), (uint32_t)A20_ARG(1), full) < 0)
        return -A20_ERR_FAULT;
    int64_t r = vfs_readlinkat(-1, full, kbuf, bufsz < sizeof(kbuf) ? bufsz : sizeof(kbuf));
    if (r < 0) return -A20_ERR_NO_ENTRY;
    return copy_to_user(ubuf, kbuf, (size_t)r) < 0 ? -A20_ERR_FAULT : r;
}

int64_t sys_a20_path_resolve(const a20_syscall_args_t *args)
{
    char full[MAX_PATH_LEN];
    if (a20_copy_resolve_path(A20_ARG(0), (uint32_t)A20_ARG(1), full) < 0)
        return -A20_ERR_FAULT;
    vfile_t *vf = NULL;
    if (vfs_open_ref(NULL, full, O_RDONLY, 0, 0, &vf) < 0)
        return -A20_ERR_NO_ENTRY;
    vfs_put_file(vf);
    return A20_OK;
}

int64_t sys_a20_fs_stat(const a20_syscall_args_t *args)
{
    a20_handle_t h = (a20_handle_t)A20_ARG(0);
    a20_fs_stat_t *out = (a20_fs_stat_t *)(uintptr_t)A20_ARG(1);
    if (!out) return -A20_ERR_FAULT;

    task_t *cur = proc_current();
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht) return -A20_ERR_BAD_HANDLE;

    a20_handle_entry_t entry;
    int64_t r = a20_handle_lookup_ref_internal(ht, h, A20_OBJ_INVALID,
                                               A20_RIGHT_STAT, &entry);
    if (r < 0) return r;

    a20_fs_stat_t fs;
    memset(&fs, 0, sizeof(fs));

    switch (entry.type) {
    case A20_OBJ_FILE:
    case A20_OBJ_DIRECTORY: {
        vfile_t *vf = (vfile_t *)entry.object;
        if (vf && vf->vnode)
            fs.block_size = 4096;
        break;
    }
    case A20_OBJ_MEMORY: {
        struct vmo *vmo = (struct vmo *)entry.object;
        fs.block_size = 4096;
        fs.total_blocks = vmo->size / 4096;
        break;
    }
    case A20_OBJ_CHANNEL_ENDPOINT: {
        a20_channel_ep_t *ep = (a20_channel_ep_t *)entry.object;
        fs.block_size = 4096;
        fs.total_files = ep->msg_count;
        break;
    }
    default:
        break;
    }
    a20_object_release(entry.object, entry.type);


    if (copy_to_user(out, &fs, sizeof(fs)) < 0) return -A20_ERR_FAULT;
    return A20_OK;
}

static int64_t ctrl_set_temporal(struct a20_ht_internal *ht, a20_handle_t h,
                                 uint64_t arg0)
{
    a20_handle_temporal_args_t *uta = (a20_handle_temporal_args_t *)(uintptr_t)arg0;
    if (!uta)
        return -A20_ERR_FAULT;
    a20_handle_temporal_args_t ta;
    int64_t r = a20_validate_struct_header(uta, sizeof(ta), 1);
    if (r < 0)
        return r;
    uint32_t usz;
    if (copy_from_user(&usz, uta, sizeof(usz)) < 0)
        return -A20_ERR_FAULT;
    memset(&ta, 0, sizeof(ta));
    uint32_t cpn = usz < (uint32_t)sizeof(ta) ? usz : (uint32_t)sizeof(ta);
    if (copy_from_user(&ta, uta, cpn) < 0)
        return -A20_ERR_FAULT;
    uint64_t expiry_tick = 0;
    if (ta.expiry_ns > 0) {
        uint64_t sec = ta.expiry_ns / 1000000000ULL;
        uint64_t nsec = ta.expiry_ns % 1000000000ULL;
        expiry_tick = sec > UINT64_MAX / TICKS_PER_SEC
                          ? UINT64_MAX / 2
                          : sec * TICKS_PER_SEC +
                                nsec * TICKS_PER_SEC / 1000000000ULL;
    }
    return a20_handle_set_temporal(ht, h, expiry_tick, ta.remaining_ops,
                                   ta.temporal_flags);
}

static int64_t ctrl_get_temporal(struct a20_ht_internal *ht, a20_handle_t h,
                                 uint64_t arg0)
{
    a20_handle_temporal_args_t *uta = (a20_handle_temporal_args_t *)(uintptr_t)arg0;
    if (!uta)
        return -A20_ERR_FAULT;
    uint64_t expiry_tick;
    uint32_t remaining_ops, temporal_flags;
    int64_t r = a20_handle_get_temporal(ht, h, &expiry_tick, &remaining_ops,
                                        &temporal_flags);
    if (r < 0)
        return r;
    a20_handle_temporal_args_t ta;
    memset(&ta, 0, sizeof(ta));
    ta.size = sizeof(ta);
    ta.version = 1;
    ta.expiry_ns = expiry_tick
                   ? expiry_tick * (1000000000ULL / TICKS_PER_SEC) : 0;
    ta.remaining_ops = remaining_ops;
    ta.temporal_flags = temporal_flags;
    return copy_to_user(uta, &ta, sizeof(ta)) < 0 ? -A20_ERR_FAULT : A20_OK;
}

static int64_t ctrl_set_label(struct a20_ht_internal *ht, a20_handle_t h,
                              uint64_t arg0, uint64_t arg1)
{
    a20_ctl_int_args_t *ui = (a20_ctl_int_args_t *)(uintptr_t)arg0;
    if (!ui || arg1 != 0)
        return -A20_ERR_INVALID_ARGUMENT;
    a20_ctl_int_args_t ci;
    int64_t r = a20_validate_struct_header(ui, sizeof(ci), 1);
    if (r < 0)
        return r;
    if (copy_from_user(&ci, ui, sizeof(ci)) < 0)
        return -A20_ERR_FAULT;
    uint32_t packed = (uint32_t)ci.value;
    if (mls_level(packed) > MLS_LEVEL_MAX)
        return -A20_ERR_INVALID_ARGUMENT;
    return a20_handle_set_label(ht, h, mls_level(packed),
                                mls_categories(packed));
}

static int64_t ctrl_chdir(const a20_handle_entry_t *entry,
                          uint64_t arg0, uint64_t arg1)
{
    if (arg0 != 0 || arg1 != 0 || entry->type != A20_OBJ_DIRECTORY)
        return -A20_ERR_INVALID_ARGUMENT;
    vfile_t *vf = (vfile_t *)entry->object;
    if (!vf || !vf->path[0])
        return -A20_ERR_BAD_HANDLE;
    char path[MAX_PATH_LEN];
    strncpy(path, vf->path, sizeof(path) - 1);
    path[sizeof(path) - 1] = '\0';
    int chdir_ret = vfs_chdir(path);
    switch (chdir_ret) {
    case 0:             return A20_OK;
    case -EACCES:       return -A20_ERR_ACCESS;
    case -ENOENT:       return -A20_ERR_NO_ENTRY;
    case -ENOTDIR:      return -A20_ERR_NOT_DIR;
    case -ENAMETOOLONG: return -A20_ERR_NAME_TOO_LONG;
    default:            return -A20_ERR_IO;
    }
}

static int64_t ctrl_winsize(const a20_handle_entry_t *entry, uint32_t op,
                            uint64_t arg0)
{
    if (!a20_object_is_vfile_backed(entry->type))
        return -A20_ERR_NOT_TERMINAL;
    a20_winsize_args_t *user = (void *)(uintptr_t)arg0;
    a20_winsize_args_t control;
    int64_t r = a20_validate_struct_header(user, sizeof(control), 1);
    if (r < 0)
        return r;
    if (copy_from_user(&control, user, sizeof(control)) < 0)
        return -A20_ERR_FAULT;
    ktty_winsize_t state;
    if (op == A20_HANDLE_CTRL_GET_WINSIZE) {
        r = a20_native_vfs_result(tty_vfile_get_winsize(entry->object, &state));
        if (r < 0)
            return r;
        control.ws_row = state.row;
        control.ws_col = state.col;
        control.ws_xpixel = state.xpixel;
        control.ws_ypixel = state.ypixel;
        return a20_copy_struct_to_user(user, &control, sizeof(control));
    }
    state = (ktty_winsize_t){control.ws_row, control.ws_col,
                             control.ws_xpixel, control.ws_ypixel};
    return a20_native_vfs_result(tty_vfile_set_winsize(entry->object, &state));
}

static int64_t ctrl_terminal_config(const a20_handle_entry_t *entry,
                                    uint32_t op, uint64_t arg0)
{
    if (!a20_object_is_vfile_backed(entry->type))
        return -A20_ERR_NOT_TERMINAL;
    a20_terminal_config_t *user = (void *)(uintptr_t)arg0;
    a20_terminal_config_t control;
    int64_t r = a20_validate_struct_header(user, sizeof(control), 1);
    if (r < 0)
        return r;
    if (copy_from_user(&control, user, sizeof(control)) < 0)
        return -A20_ERR_FAULT;
    if (control.reserved || control.reserved_byte ||
        control.reserved_tail[0] || control.reserved_tail[1] ||
        control.reserved_tail[2] || control.action > 2)
        return -A20_ERR_INVALID_ARGUMENT;
    ktty_termios_t state;
    if (op == A20_HANDLE_CTRL_GET_TERMINAL_CONFIG) {
        r = a20_native_vfs_result(tty_vfile_get_termios(entry->object, &state));
        if (r < 0)
            return r;
        if (terminal_to_native(&control, &state))
            return -A20_ERR_NOT_SUPPORTED;
        return a20_copy_struct_to_user(user, &control, sizeof(control));
    }
    if (terminal_from_native(&state, &control))
        return -A20_ERR_INVALID_ARGUMENT;
    return a20_native_vfs_result(
        tty_vfile_set_termios(entry->object, &state, control.action));
}

static int64_t ctrl_tcflush(const a20_handle_entry_t *entry, uint64_t arg0)
{
    if (!a20_object_is_vfile_backed(entry->type))
        return -A20_ERR_NOT_TERMINAL;
    a20_ctl_int_args_t *user = (void *)(uintptr_t)arg0;
    a20_ctl_int_args_t control;
    int64_t r = a20_validate_struct_header(user, sizeof(control), 1);
    if (r < 0)
        return r;
    if (copy_from_user(&control, user, sizeof(control)) < 0)
        return -A20_ERR_FAULT;
    return control.reserved
               ? -A20_ERR_INVALID_ARGUMENT
               : a20_native_vfs_result(tty_vfile_flush(entry->object, control.value));
}

static int64_t ctrl_file_lock(struct a20_ht_internal *ht,
                              const a20_handle_entry_t *entry, uint64_t arg0)
{
    static const int native_to_posix_ltype[3] = {
        [A20_RANGE_UNLOCK] = F_UNLCK,
        [A20_RANGE_SHARED] = F_RDLCK,
        [A20_RANGE_EXCLUSIVE] = F_WRLCK,
    };
    vfile_t *file = (vfile_t *)entry->object;
    if (entry->type != A20_OBJ_FILE || !file->vnode ||
        file->vnode->type != VFS_FT_REGULAR)
        return -A20_ERR_BAD_HANDLE;
    a20_file_lock_args_t *user = (void *)(uintptr_t)arg0, control;
    int64_t r = a20_validate_struct_header(user, sizeof(control), 1);
    if (r < 0)
        return r;
    if (copy_from_user(&control, user, sizeof(control)) < 0)
        return -A20_ERR_FAULT;
    if (control.reserved || control.operation > 2 || control.owner_kind > 1 ||
        (control.owner_kind && control.owner_identity) ||
        (uint32_t)control.type > A20_RANGE_EXCLUSIVE)
        return -A20_ERR_INVALID_ARGUMENT;
    int lock_type = native_to_posix_ltype[control.type];
    a20_rights_t req = lock_type == F_RDLCK ? A20_RIGHT_READ
                     : (lock_type == F_WRLCK ? A20_RIGHT_WRITE : 0);
    if (control.operation && (entry->rights & req) != req)
        return -A20_ERR_BAD_HANDLE;
    fs_flock_t lock = {lock_type, control.whence, control.start,
                       control.length, control.owner_identity};
    int kind = control.owner_kind ? FS_LOCK_OWNER_OFD : FS_LOCK_OWNER_NATIVE;
    uintptr_t owner = control.owner_kind ? (uintptr_t)file : (uintptr_t)ht;
    r = a20_native_vfs_result(
        control.operation
            ? fs_locks_set(file, &lock, kind, owner, control.operation == 2)
            : fs_locks_get(file, &lock, kind, owner));
    if (r < 0 || control.operation)
        return r;
    control.type = lock.l_type == F_RDLCK ? A20_RANGE_SHARED
                 : (lock.l_type == F_WRLCK ? A20_RANGE_EXCLUSIVE : A20_RANGE_UNLOCK);
    control.whence = lock.l_whence;
    control.start = lock.l_start;
    control.length = lock.l_len;
    control.owner_identity = lock.l_pid;
    return a20_copy_struct_to_user(user, &control, sizeof(control));
}

static int64_t ctrl_socket_identity(struct net_socket *socket,
                                    a20_socket_config_t *user,
                                    a20_socket_config_t *control)
{
    extern int64_t a20_native_net_result(int64_t);
    int family = 0, type = 0, transport = 0;
    size_t n = sizeof(int);
    int result = net_getsockopt_sock(socket, SOL_SOCKET, SO_DOMAIN, &family, &n);
    if (!result)
        result = net_getsockopt_sock(socket, SOL_SOCKET, SO_TYPE, &type, &n);
    if (!result)
        result = net_getsockopt_sock(socket, SOL_SOCKET, SO_PROTOCOL, &transport, &n);
    if (result < 0)
        return a20_native_net_result(result);
    control->family = family == AF_UNIX ? A20_SOCKET_FAMILY_LOCAL
                    : family == AF_INET ? A20_SOCKET_FAMILY_IPV4
                    : family == AF_INET6 ? A20_SOCKET_FAMILY_IPV6 : 0;
    control->type = type == SOCK_STREAM ? A20_SOCKET_TYPE_STREAM
                  : type == SOCK_DGRAM ? A20_SOCKET_TYPE_DATAGRAM
                  : type == SOCK_SEQPACKET ? A20_SOCKET_TYPE_SEQUENCE : 0;
    if (!control->family || !control->type)
        return -A20_ERR_NOT_SUPPORTED;
    if (family == AF_UNIX)
        control->transport = A20_SOCKET_TRANSPORT_LOCAL;
    else if (transport == IPPROTO_TCP || (!transport && type == SOCK_STREAM))
        control->transport = A20_SOCKET_TRANSPORT_TCP;
    else if (transport == IPPROTO_UDP || (!transport && type == SOCK_DGRAM))
        control->transport = A20_SOCKET_TRANSPORT_UDP;
    else
        control->transport = A20_SOCKET_TRANSPORT_LOCAL;
    return a20_copy_struct_to_user(user, control, sizeof(*control));
}

static int64_t ctrl_socket_map_option(const a20_socket_config_t *control,
                                      int setting, int *level, int *option,
                                      int *value, long times[2],
                                      void **buffer, size_t *length)
{
    switch (control->fields) {
    case A20_SOCKET_OPTIONS:
        if (!control->option_mask ||
            (control->option_mask & (control->option_mask - 1)) ||
            (control->options & ~control->option_mask))
            return -A20_ERR_INVALID_ARGUMENT;
        switch (control->option_mask) {
        case A20_SOCKET_REUSE_ADDRESS: *option = SO_REUSEADDR; break;
        case A20_SOCKET_REUSE_PORT:    *option = SO_REUSEPORT; break;
        case A20_SOCKET_KEEP_ALIVE:    *option = SO_KEEPALIVE; break;
        case A20_SOCKET_NO_DELAY:      *level = IPPROTO_TCP; *option = TCP_NODELAY; break;
        default: return -A20_ERR_NOT_SUPPORTED;
        }
        *value = !!control->options;
        return 0;
    case A20_SOCKET_TX_CAPACITY: *option = SO_SNDBUF; *value = control->transmit_capacity; return 0;
    case A20_SOCKET_RX_CAPACITY: *option = SO_RCVBUF; *value = control->receive_capacity; return 0;
    case A20_SOCKET_RX_TIMEOUT:
    case A20_SOCKET_TX_TIMEOUT: {
        uint64_t ns = control->fields == A20_SOCKET_RX_TIMEOUT
                          ? control->receive_timeout_ns
                          : control->transmit_timeout_ns;
        if (ns / 1000000000ULL > LONG_MAX)
            return -A20_ERR_OVERFLOW;
        times[0] = ns / 1000000000ULL;
        times[1] = ns % 1000000000ULL / 1000;
        if (ns && !times[0] && !times[1])
            times[1] = 1;
        *option = control->fields == A20_SOCKET_RX_TIMEOUT ? SO_RCVTIMEO : SO_SNDTIMEO;
        *buffer = times;
        *length = sizeof(long) * 2;
        return 0;
    }
    case A20_SOCKET_HOP_LIMIT: *level = IPPROTO_IP; *option = IP_TTL; *value = control->hop_limit; return 0;
    case A20_SOCKET_FAILURE:
        if (setting)
            return -A20_ERR_NOT_SUPPORTED;
        *option = SO_ERROR;
        return 0;
    default:
        return -A20_ERR_NOT_SUPPORTED;
    }
}

static int64_t ctrl_socket_config(const a20_handle_entry_t *entry, uint32_t op,
                                  uint64_t arg0)
{
    if (entry->type != A20_OBJ_SOCKET)
        return -A20_ERR_NOT_SOCKET;
    a20_socket_config_t *user = (void *)(uintptr_t)arg0, control;
    int64_t r = a20_validate_struct_header(user, sizeof(control), 1);
    if (r < 0)
        return r;
    if (copy_from_user(&control, user, sizeof(control)) < 0)
        return -A20_ERR_FAULT;
    if (control.reserved || !control.fields ||
        (control.fields & (control.fields - 1)) ||
        control.fields > A20_SOCKET_FAILURE)
        return -A20_ERR_INVALID_ARGUMENT;
    struct net_socket *socket = net_socket_from_vfile((vfile_t *)entry->object);
    int setting = op == A20_HANDLE_CTRL_SET_SOCKET_CONFIG;
    if (control.fields == A20_SOCKET_IDENTITY)
        return setting ? -A20_ERR_NOT_SUPPORTED
                       : ctrl_socket_identity(socket, user, &control);

    extern int64_t a20_native_net_result(int64_t);
    int level = SOL_SOCKET, option = 0, value = 0;
    long times[2] = {0};
    void *buffer = &value;
    size_t length = sizeof(value);
    r = ctrl_socket_map_option(&control, setting, &level, &option, &value,
                               times, &buffer, &length);
    if (r < 0)
        return r;
    r = a20_native_net_result(
        setting ? net_setsockopt_sock(socket, level, option, buffer, length)
                : net_getsockopt_sock(socket, level, option, buffer, &length));
    if (r < 0 || setting)
        return r;
    switch (control.fields) {
    case A20_SOCKET_OPTIONS:     control.options = value ? control.option_mask : 0; break;
    case A20_SOCKET_TX_CAPACITY: control.transmit_capacity = value; break;
    case A20_SOCKET_RX_CAPACITY: control.receive_capacity = value; break;
    case A20_SOCKET_RX_TIMEOUT:  control.receive_timeout_ns = (uint64_t)times[0] * 1000000000ULL + times[1] * 1000; break;
    case A20_SOCKET_TX_TIMEOUT:  control.transmit_timeout_ns = (uint64_t)times[0] * 1000000000ULL + times[1] * 1000; break;
    case A20_SOCKET_HOP_LIMIT:   control.hop_limit = value; break;
    case A20_SOCKET_FAILURE:     control.failure = value ? (uint32_t)-a20_native_net_result(-value) : 0; break;
    }
    return a20_copy_struct_to_user(user, &control, sizeof(control));
}

static int64_t ctrl_file_flags(const a20_handle_entry_t *entry, uint32_t op,
                               uint64_t arg0)
{
    if (entry->type != A20_OBJ_FILE && entry->type != A20_OBJ_DEVICE &&
        entry->type != A20_OBJ_SOCKET && entry->type != A20_OBJ_PIPE_ENDPOINT)
        return -A20_ERR_INVALID_ARGUMENT;
    a20_ctl_flags_args_t *uf = (a20_ctl_flags_args_t *)(uintptr_t)arg0;
    if (!uf)
        return -A20_ERR_FAULT;
    a20_ctl_flags_args_t cf;
    int64_t r = a20_validate_struct_header(uf, sizeof(cf), 1);
    if (r < 0)
        return r;
    if (copy_from_user(&cf, uf, sizeof(cf)) < 0)
        return -A20_ERR_FAULT;
    vfile_t *vf = (vfile_t *)entry->object;
    int current = vfs_fcntl_vfile(vf, F_GETFL, 0);
    if (current < 0)
        return a20_native_vfs_result(current);
    uint32_t allowed = O_APPEND | O_DIRECT | O_NONBLOCK;
    if (op == A20_HANDLE_CTRL_GET_FLAGS) {
        cf.flags = current & ~(O_CREAT | O_EXCL | O_TRUNC | O_CLOEXEC);
        cf.valid_mask = allowed;
        return a20_copy_struct_to_user(uf, &cf, sizeof(cf));
    }
    if (cf.valid_mask & ~allowed)
        return -A20_ERR_INVALID_ARGUMENT;
    cf.flags = ((uint32_t)current & ~cf.valid_mask) | (cf.flags & cf.valid_mask);
    if (entry->type == A20_OBJ_SOCKET)
        return a20_native_vfs_result(
            net_set_nonblock_vfile(vf, (cf.flags & O_NONBLOCK) != 0));
    return a20_native_vfs_result(vfs_fcntl_vfile(vf, F_SETFL, (long)cf.flags));
}

int64_t sys_a20_handle_control(const a20_syscall_args_t *args)
{
    a20_handle_t h = (a20_handle_t)A20_ARG(0);
    uint32_t op = (uint32_t)A20_ARG(1);
    uint64_t arg0 = A20_ARG(2);
    uint64_t arg1 = A20_ARG(3);

    struct a20_ht_internal *ht = task_get_a20_ht(proc_current());
    if (!ht)
        return -A20_ERR_BAD_HANDLE;

    a20_handle_entry_t entry;
    a20_rights_t required =
        (op == A20_HANDLE_CTRL_SET_TEMPORAL || op == A20_HANDLE_CTRL_GET_TEMPORAL)
            ? A20_RIGHT_DUP : A20_RIGHT_CONTROL;
    int64_t r = a20_handle_lookup_ref_internal(ht, h, A20_OBJ_INVALID,
                                               required, &entry);
    if (r < 0)
        return r;

    switch (op) {
    case A20_HANDLE_CTRL_SET_TEMPORAL: r = ctrl_set_temporal(ht, h, arg0); break;
    case A20_HANDLE_CTRL_GET_TEMPORAL: r = ctrl_get_temporal(ht, h, arg0); break;
    case A20_HANDLE_CTRL_SET_LABEL:    r = ctrl_set_label(ht, h, arg0, arg1); break;
    case A20_HANDLE_CTRL_CHDIR:        r = ctrl_chdir(&entry, arg0, arg1); break;
    case A20_HANDLE_CTRL_GET_WINSIZE:
    case A20_HANDLE_CTRL_SET_WINSIZE:  r = ctrl_winsize(&entry, op, arg0); break;
    case A20_HANDLE_CTRL_GET_TERMINAL_CONFIG:
    case A20_HANDLE_CTRL_SET_TERMINAL_CONFIG:
        r = ctrl_terminal_config(&entry, op, arg0);
        break;
    case A20_HANDLE_CTRL_TCFLUSH:      r = ctrl_tcflush(&entry, arg0); break;
    case A20_HANDLE_CTRL_FILE_LOCK:    r = ctrl_file_lock(ht, &entry, arg0); break;
    case A20_HANDLE_CTRL_GET_SOCKET_CONFIG:
    case A20_HANDLE_CTRL_SET_SOCKET_CONFIG:
        r = ctrl_socket_config(&entry, op, arg0);
        break;
    case A20_HANDLE_CTRL_SET_FLAGS:
    case A20_HANDLE_CTRL_GET_FLAGS:    r = ctrl_file_flags(&entry, op, arg0); break;
    default:
        r = (entry.type == A20_OBJ_EVENT_QUEUE && op == 0 && arg0 == 1)
                ? a20_eventq_cancel((a20_eventq_t *)entry.object, (a20_handle_t)arg1)
                : -A20_ERR_INVALID_ARGUMENT;
        break;
    }
    a20_object_release(entry.object, entry.type);
    return r;
}

static int64_t a20_copy_at_fdcwd(uint64_t upath, uint32_t len, char *out)
{
    char kpath[MAX_PATH_LEN];
    if (copy_path_from_user(kpath, (const char *)(uintptr_t)upath, len) < 0)
        return -A20_ERR_FAULT;
    int r = syscall_path_at(AT_FDCWD, kpath, out, MAX_PATH_LEN);
    return r < 0 ? a20_native_vfs_result(r) : A20_OK;
}

int64_t sys_a20_fs_mount(const a20_syscall_args_t *args)
{
    a20_fs_mount_args_t *uargs = (a20_fs_mount_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs) return -A20_ERR_FAULT;

    a20_fs_mount_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);

    char ksrc[MAX_PATH_LEN], kfs[64], full_tgt[MAX_PATH_LEN];
    if (copy_path_from_user(ksrc, (const char *)(uintptr_t)kargs.source, kargs.source_len) < 0 ||
        copy_path_from_user(kfs, (const char *)(uintptr_t)kargs.fs_type, kargs.fs_type_len) < 0)
        return -A20_ERR_FAULT;
    int64_t path_r = a20_copy_at_fdcwd(kargs.target, kargs.target_len, full_tgt);
    if (path_r < 0) return path_r;

    /* Native mount is the same host-global operation as mount(2); handles do
     * not convey the authority to publish a filesystem over a path. */
    task_t *cur = proc_current();
    if (!cur || !proc_has_cap(cur, CAP_SYS_ADMIN)) {
        sec_audit_log(SEC_AUDIT_MOUNT, -EPERM, sec_audit_hash(full_tgt),
                      sec_audit_hash(kfs));
        return -A20_ERR_PERM;
    }
    int r = vfs_mount(ksrc[0] ? ksrc : NULL, full_tgt,
                       kfs[0] ? kfs : "ext2",
                       (int)kargs.flags & VFS_MOUNT_ATTR_MASK, NULL);
    sec_audit_log(SEC_AUDIT_MOUNT, r < 0 ? r : 0, sec_audit_hash(full_tgt),
                  sec_audit_hash(kfs));
    return r < 0 ? -A20_ERR_IO : A20_OK;
}

int64_t sys_a20_fs_umount(const a20_syscall_args_t *args)
{
    uint64_t flags = A20_ARG(2);
    char full_tgt[MAX_PATH_LEN];
    int64_t path_r = a20_copy_at_fdcwd(A20_ARG(0), (uint32_t)A20_ARG(1), full_tgt);
    if (path_r < 0) return path_r;

    task_t *cur = proc_current();
    if (!cur || !proc_has_cap(cur, CAP_SYS_ADMIN)) {
        sec_audit_log(SEC_AUDIT_UMOUNT, -EPERM, sec_audit_hash(full_tgt),
                      flags);
        return -A20_ERR_PERM;
    }
    int r = vfs_umount(full_tgt);
    sec_audit_log(SEC_AUDIT_UMOUNT, r < 0 ? r : 0,
                  sec_audit_hash(full_tgt), flags);
    return r < 0 ? -A20_ERR_IO : A20_OK;
}

int64_t sys_a20_fs_sync(const a20_syscall_args_t *args)
{
    (void)args;
    return vfs_sync();
}

int64_t sys_a20_path_unlink_at(const a20_syscall_args_t *args)
{
    a20_path_unlink_args_t *uargs = (a20_path_unlink_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs) return -A20_ERR_FAULT;
    a20_path_unlink_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);
    if (kargs.flags & ~AT_REMOVEDIR)
        return -A20_ERR_INVALID_ARGUMENT;

    char full[MAX_PATH_LEN];
    int64_t r = a20_native_copy_join(kargs.dir, kargs.path,
                                     kargs.path_len, full);
    if (r < 0) return r;
    int vr = (kargs.flags & AT_REMOVEDIR) ? vfs_rmdir(full) : vfs_unlink(full);
    return a20_native_vfs_result(vr);
}

int64_t sys_a20_path_rename_at(const a20_syscall_args_t *args)
{
    a20_path_rename_args_t *uargs = (a20_path_rename_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs) return -A20_ERR_FAULT;
    a20_path_rename_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);

    char old_path[MAX_PATH_LEN], new_path[MAX_PATH_LEN];
    int64_t r = a20_native_copy_join(kargs.old_dir, kargs.old_path,
                                     kargs.old_path_len, old_path);
    if (r < 0) return r;
    r = a20_native_copy_join(kargs.new_dir, kargs.new_path,
                             kargs.new_path_len, new_path);
    if (r < 0) return r;
    return a20_native_vfs_result(vfs_rename_flags(old_path, new_path,
                                                   kargs.flags));
}

int64_t sys_a20_path_link_at(const a20_syscall_args_t *args)
{
    a20_path_link_args_t *uargs = (a20_path_link_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs) return -A20_ERR_FAULT;
    a20_path_link_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);
    /* AT_SYMLINK_FOLLOW is the default for linkat (vfs_link already resolves
     * the source through symlinks); reject any other flag. */
    if (kargs.flags & ~AT_SYMLINK_FOLLOW)
        return -A20_ERR_INVALID_ARGUMENT;

    char old_path[MAX_PATH_LEN], new_path[MAX_PATH_LEN];
    int64_t r = a20_native_copy_join(kargs.old_dir, kargs.old_path,
                                     kargs.old_path_len, old_path);
    if (r < 0) return r;
    r = a20_native_copy_join(kargs.new_dir, kargs.new_path,
                             kargs.new_path_len, new_path);
    if (r < 0) return r;
    return a20_native_vfs_result(vfs_link(old_path, new_path));
}

int64_t sys_a20_path_symlink_at(const a20_syscall_args_t *args)
{
    a20_path_symlink_args_t *uargs = (a20_path_symlink_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs) return -A20_ERR_FAULT;
    a20_path_symlink_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);

    char target[MAX_PATH_LEN], link_path[MAX_PATH_LEN];
    if (copy_path_from_user(target, (const char *)(uintptr_t)kargs.target,
                             kargs.target_len) < 0)
        return -A20_ERR_FAULT;
    int64_t r = a20_native_copy_join(kargs.dir, kargs.linkpath,
                                     kargs.linkpath_len, link_path);
    if (r < 0) return r;
    return a20_native_vfs_result(vfs_symlink(target, link_path));
}

int64_t sys_a20_path_readlink_at(const a20_syscall_args_t *args)
{
    a20_path_readlink_args_t *uargs = (a20_path_readlink_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs) return -A20_ERR_FAULT;
    a20_path_readlink_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);

    char full[MAX_PATH_LEN];
    int64_t r = a20_native_copy_join(kargs.dir, kargs.path,
                                     kargs.path_len, full);
    if (r < 0) return r;
    if (kargs.buf_len > 0 && !kargs.buf)
        return -A20_ERR_FAULT;

    char buffer[4096];
    size_t size = kargs.buf_len < sizeof(buffer) ? (size_t)kargs.buf_len : sizeof(buffer);
    int vr = vfs_readlinkat(-1, full, buffer, size);
    if (vr < 0)
        return a20_native_vfs_result(vr);
    if (vr > 0 && copy_to_user((void *)(uintptr_t)kargs.buf, buffer, (size_t)vr) < 0)
        return -A20_ERR_FAULT;
    kargs.out_len = (uint64_t)vr;
    if (a20_copy_struct_to_user(uargs, &kargs, sizeof(kargs)) < 0)
        return -A20_ERR_FAULT;
    return A20_OK;
}

/* ------------------------------------------------------------------ */
/* uxfs: user-space file service registration and controlled block IO     */
/* ------------------------------------------------------------------ */

int64_t sys_a20_fs_serve(const a20_syscall_args_t *args)
{
    a20_fs_serve_args_t *uargs = (a20_fs_serve_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs) return -A20_ERR_FAULT;
    a20_fs_serve_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);

    char full_tgt[MAX_PATH_LEN];
    int64_t path_r = a20_copy_at_fdcwd(kargs.target, kargs.target_len, full_tgt);
    if (path_r < 0) return path_r;

    task_t *cur = proc_current();
    /* Publishing a userspace filesystem registers a server that answers every
     * VFS operation under @target and claims a block-device index.  That is an
     * administrative mount operation; an ordinary task must not be able to
     * interpose on /etc or read raw sectors through the resulting mount. */
    if (!cur || !proc_has_cap(cur, CAP_SYS_ADMIN))
        return -A20_ERR_PERM;
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht) return -A20_ERR_BAD_HANDLE;

    a20_handle_entry_t entry;
    int64_t r = a20_handle_lookup_ref_internal(
        ht, kargs.server_channel, A20_OBJ_CHANNEL_ENDPOINT,
        A20_RIGHT_READ | A20_RIGHT_WRITE, &entry);
    if (r < 0) return r;

    /*
     * Success path: the endpoint object reference taken by lookup_ref is
     * handed to the uxfs mount to own, and returned on umount through
     * uxfs_unmount -> a20_channel_ep_release.
     */
    r = uxfs_serve_mount(full_tgt, (a20_channel_ep_t *)entry.object, cur,
                         (int)kargs.block_index, kargs.flags);
    if (r < 0)
        a20_object_release(entry.object, A20_OBJ_CHANNEL_ENDPOINT);
    return (r < 0) ? -A20_ERR_IO : A20_OK;
}

#define UFS_BLOCK_IO_MAX_BYTES (1024u * 1024u)

int64_t sys_a20_fs_block_io(const a20_syscall_args_t *args)
{
    a20_fs_block_io_args_t *uargs = (a20_fs_block_io_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs) return -A20_ERR_FAULT;
    a20_fs_block_io_args_t kargs;
    int validate = a20_validate_struct_header(uargs, sizeof(kargs), 2);
    if (validate < 0) return validate;
    if (copy_from_user(&kargs, uargs, sizeof(kargs)) < 0)
        return -A20_ERR_FAULT;

    task_t *cur = proc_current();

    /* count == 0/write == 2 is a flush request. It needs no user buffer;
     * devices without an explicit durability operation report unsupported. */
    if (kargs.count == 0) {
        if (kargs.write == 2 && kargs.buf == 0)
            return a20_native_vfs_result(
                uxfs_block_flush(cur, (int)kargs.block_index));
        /* UXFS extension capability query. The output is 0/1 and lets
         * optional-flush clients leave their callback NULL when absent. */
        if (kargs.version == 2 && kargs.write == 2 && kargs.buf != 0) {
            int supported = uxfs_block_flush_supported(
                cur, (int)kargs.block_index);
            if (supported < 0)
                return a20_native_vfs_result(supported);
            /* Fixed-width magic response prevents a legacy u64 capacity
             * value from being mistaken for this capability. */
            uint64_t out = 0x5546585300000000ull | (uint32_t)supported;
            if (copy_to_user((void *)(uintptr_t)kargs.buf, &out,
                             sizeof(out)) < 0)
                return -A20_ERR_FAULT;
            return A20_OK;
        }
        /* Preserve the v1 capacity query for every non-flush write value:
         * older callers treated this field as a boolean and ignored it here. */
        if (!kargs.buf)
            return -A20_ERR_INVALID_ARGUMENT;
        uint64_t sectors = 0;
        int qrc = uxfs_block_capacity(cur, (int)kargs.block_index,
                                      &sectors);
        if (qrc < 0)
            return -A20_ERR_IO;
        uint64_t out = sectors;
        if (copy_to_user((void *)(uintptr_t)kargs.buf, &out, sizeof(out)) < 0)
            return -A20_ERR_FAULT;
        return A20_OK;
    }

    if (!kargs.buf || kargs.count > 4096)
        return -A20_ERR_INVALID_ARGUMENT;

    uint32_t secsz = 512; /* probe with 512 first; the real sector size is
                          * verified once the device is in hand */
    size_t bytes = (size_t)kargs.count * secsz;
    if (bytes > UFS_BLOCK_IO_MAX_BYTES)
        return -A20_ERR_INVALID_ARGUMENT;

    void *kbuf = kmalloc(bytes);
    if (!kbuf) return -A20_ERR_NO_MEMORY;

    if (kargs.write &&
        copy_from_user(kbuf, (const void *)(uintptr_t)kargs.buf, bytes) < 0) {
        kfree(kbuf);
        return -A20_ERR_FAULT;
    }

    int rc = uxfs_block_io(cur, (int)kargs.block_index, (int)kargs.write,
                           kargs.lba, kbuf, kargs.count);
    if (rc < 0) {
        printf("[UXFS] block_io idx=%d write=%d lba=%llu count=%u rc=%d\n",
               (int)kargs.block_index, (int)kargs.write,
               (unsigned long long)kargs.lba, kargs.count, rc);
        kfree(kbuf);
        return -A20_ERR_IO;
    }

    if (!kargs.write &&
        copy_to_user((void *)(uintptr_t)kargs.buf, kbuf, bytes) < 0) {
        kfree(kbuf);
        return -A20_ERR_FAULT;
    }
    kfree(kbuf);
    return A20_OK;
}

/* Native tasks inherit task_t::fs.umask just like Linux tasks; expose the
 * setter so a service that creates a world-accessible AF_UNIX socket can bind
 * with mode 0777 instead of inheriting the image's 022. */
int64_t sys_a20_fs_umask(const a20_syscall_args_t *args)
{
    task_t *t = proc_current();
    if (!t)
        return -A20_ERR_INVALID_ARGUMENT;
    int old = t->fs.umask;
    t->fs.umask = (int)A20_ARG(0) & 0777;
    return old;
}
