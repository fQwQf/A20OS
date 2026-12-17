#include "fs/tty_control.h"
#include "core/ioctl.h"
#include "core/trace.h"
#include "fs/vfs/file.h"
#include "fs/vfs/file_state.h"
#include "fs/quota.h"
#include "fs/vfs/mount.h"
#include "fs/vfs/mntns.h"
#include "fs/vfs/shutdown.h"
#include "fs/ext4.h"
#include "fs/vfs/stat_perm.h"
#include "fs/file.h"
#include "fs/memfd.h"
#include "fs/pipe.h"
#include "fs/devfs.h"
#include "fs/block_cache.h"
#include "fs/page_cache.h"
#include "fs/inotify.h"
#include "ipc/ipc.h"
#include "mm/vm.h"
#include "proc/proc.h"
#include "proc/signal.h"
#include "core/timer.h"
#include "core/klog.h"

_Static_assert(FS_TYPE_RAMFS == 1 && FS_TYPE_EXT4 == 3 && FS_TYPE_PROCFS == 4 &&
               FS_TYPE_DEVFS == 5 && FS_TYPE_CGROUP == 6 && FS_TYPE_SYSFS == 7 &&
               FS_TYPE_UXFS == 10 && FS_TYPE_LITTLEFS == 11,
               "file_state mirror: fs type values");
_Static_assert(VFS_MOUNT_RDONLY == 0x1, "file_state mirror: mount flags");
_Static_assert(O_PATH == 0x200000, "file_state mirror: O_PATH");

int vfs_is_pipe_vfile(vfile_t *vf)
{
    return pipe_vfile_is(vf);
}

int vfs_is_char_device_vfile(vfile_t *vf)
{
    return devfs_is_char_vfile(vf);
}

int vfs_should_read(int flags)
{
    return a20_vfs_should_read(flags);
}

int vfs_should_write(int flags)
{
    return a20_vfs_should_write(flags);
}

static int vfs_file_uses_page_cache(vnode_t *vn)
{
    if (!vn)
        return 0;
    mount_t *mnt = vn->mnt;
    return a20_vfs_file_uses_page_cache((vn->mode & S_IFMT) == S_IFREG,
                                        mnt ? (int)mnt->type : -1);
}

static int vfs_file_uses_buffered_write(vnode_t *vn)
{
    if (!vn)
        return 0;
    mount_t *mnt = vn->mnt;
    return a20_vfs_file_uses_buffered_write(
        (vn->mode & S_IFMT) == S_IFREG, mnt ? (int)mnt->type : -1,
        mnt ? mnt->flags : 0,
        (vn->ops && vn->ops->readpage) ? 1 : 0,
        (vn->ops && vn->ops->writepage) ? 1 : 0);
}

static bool vfs_pread_supported(const vfile_t *vf, int flags)
{
    vnode_t *vn = vf->vnode;
    /* readpage() gets a vnode and index. Backends that fill by seek/read
     * still need to serialize changes to the open file description. */
    return !(flags & (O_DIRECT | O_PATH)) && vn && vn->type == VFS_FT_REGULAR &&
           vn->ops && vn->ops->readpage && vf->ops && vf->ops->read && vf->ops->lseek;
}

bool vfs_pread_uses_page_cache(const vfile_t *vf)
{
    return vf && vfs_pread_supported(vf, __atomic_load_n(&vf->flags, __ATOMIC_RELAXED));
}

static int vfs_read_target(vfile_t *vf, char *buf, size_t count,
                           bool offset_locked, size_t *position,
                           struct vfs_read_staging *staging)
{
    if (!vf)
        return -EBADF;
    if (vf->backend_close_done)
        return -ESHUTDOWN;
    int flags = __atomic_load_n(&vf->flags, __ATOMIC_RELAXED);
    if ((flags & O_PATH) || ((vf->vnode || vfs_is_pipe_vfile(vf) || vfs_is_char_device_vfile(vf)) &&
        !vfs_should_read(flags)))
        return -EBADF;
    bool cached;
    if (position) {
        /* Every backend admitted to positioned I/O already has readpage. */
        if (!vfs_pread_supported(vf, flags))
            return -EOPNOTSUPP;
        cached = true;
    } else if (flags & O_DIRECT) {
        if (vfs_file_uses_page_cache(vf->vnode)) {
            page_cache_writeback_vnode(vf->vnode, NULL, NULL);
            long cur_off = (long)vf->offset;
            page_cache_invalidate_uptodate_range(vf->vnode, (uint64_t)cur_off,
                                                  (uint64_t)(cur_off + count));
        }
        cached = false;
    } else {
        vnode_t *vn = vf->vnode;
        bool has_readpage = vn && vn->type == VFS_FT_REGULAR && vn->ops && vn->ops->readpage;
        cached = vf->ops && vf->ops->read && vf->ops->lseek &&
                 (has_readpage || vfs_file_uses_page_cache(vn));
    }
    int result;
    size_t copied = 0;
    if (cached) {
        /*
         * MAP_SHARED writers update the canonical cache frame directly.
         * Harvest hardware dirty bits before deciding whether the cached page
         * is authoritative, otherwise a stale !uptodate flag can refill the
         * page from disk and overwrite newer mmap data.
         */
        mm_sync_shared_dirty_for_vnode(vf->vnode);
        if (staging && (offset_locked || position) &&
            vf->vnode->type == VFS_FT_REGULAR) {
            bool complete = false;
            result = page_cache_read_user_resident(vf, buf, count, position, &complete);
            if (result > 0)
                staging->copied = (size_t)result;
            if (result != -EAGAIN && (result <= 0 || complete))
                goto out;
            if (result > 0) {
                copied = staging->copied;
                count -= copied;
            }
        }
    }
    if (staging) {
        staging->buffer = proc_scratch_buffer(count);
        if (!staging->buffer) {
            result = -ENOMEM;
            goto out;
        }
        buf = staging->buffer;
    }
    result = cached ? page_cache_read_vfile(vf, buf, count, position) : -ENOSYS;
    if (!position && result == -ENOSYS)
        result = vf->ops && vf->ops->read ? vf->ops->read(vf, buf, count) : -EBADF;
out:
    if (copied)
        result = (int)copied + (result > 0 ? result : 0);
    if (result > 0)
        proc_io_account((uint64_t)result, 0, 0, 0);
    return result;
}

static int vfs_read_file_impl(vfile_t *vf, char *buf, size_t count)
{
    return vfs_read_target(vf, buf, count, false, NULL, NULL);
}

/* Anonymous IPC/character-device I/O does not access mount data. Holding the
 * namespace transaction counter while a desktop service waits for a pipe or
 * tty byte makes orderly shutdown permanently EBUSY. Block-device and vnode filesystem I/O remain gated; FIFO payloads
 * live only in the pipe ring and do not access filesystem metadata. */
static int vfs_rw_needs_mount_gate(vfile_t *vf)
{
    if (!vf || !vf->vnode)
        return 0;
    unsigned type = vf->vnode->mode & S_IFMT;
    return type != S_IFCHR && type != S_IFIFO;
}

static int vfs_read_file_gated(vfile_t *vf, char *buf, size_t count)
{
    if (!vfs_rw_needs_mount_gate(vf))
        return vfs_read_file_impl(vf, buf, count);
    int ret = mntns_fileop_enter();
    if (ret < 0)
        return ret;
    ret = vfs_read_file_impl(vf, buf, count);
    mntns_fileop_leave();
    return ret;
}

static uint64_t current_file_size_limit(void)
{
    uint64_t limits[2];
    signal_task_get_rlim_fsize(proc_current(), limits);
    return limits[0];
}

static int file_size_limit_exceeded(void)
{
    (void)signal_send_thread_task(proc_current(), SIGXFSZ);
    return -EFBIG;
}

int vfs_check_fsize_growth(vnode_t *vn, uint64_t size)
{
    if ((vn->mode & S_IFMT) == S_IFREG && size > vn->size &&
        size > current_file_size_limit())
        return file_size_limit_exceeded();
    return 0;
}

enum vfs_write_context {
    VFS_WRITE_START,
    VFS_WRITE_CONTINUE,
    VFS_WRITE_KERNEL,
};

void vfs_notify_write(vnode_t *vn)
{
    inotify_vnode_event(vn, NULL, IN_MODIFY);
    a20_fs_notify(vn, A20_EVENT_FS_MODIFY, NULL, 0, 0);
}

static int vfs_write_file_impl(vfile_t *vf, const char *buf, size_t count,
                               enum vfs_write_context context)
{
    if (!vf)
        return -EBADF;
    if (vf->backend_close_done)
        return -ESHUTDOWN;
    if ((vf->flags & O_PATH) || ((vf->vnode || vfs_is_pipe_vfile(vf) || vfs_is_char_device_vfile(vf)) &&
        !vfs_should_write(vf->flags)))
        return -EBADF;
    /* Named FIFOs have an inode for lookup/stat, but pipe bytes never grow
     * that inode, consume disk quota, or invalidate filesystem page cache. */
    if (vfs_is_pipe_vfile(vf) || (vf->vnode && vf->vnode->type == VFS_FT_SPECIAL)) {
        if (!vf->ops || !vf->ops->write) return -EBADF;
        int result = vf->ops->write(vf, buf, count);
        if (result <= 0) return result;
        proc_io_account(0, (uint64_t)result, 0, 0);
        vnode_t *vn = vf->vnode;
        if (vn) vfs_notify_write(vn);
        /* Like Linux fifo_pipe_write, enqueue first. A readonly subvolume
         * can reject the following timestamp update after bytes arrived.
         * On a readonly mount the VFS skips that update altogether. */
        if (vn && vn->type == VFS_FT_FIFO && vn->mnt && !(vn->mnt->flags & VFS_MOUNT_RDONLY)) {
            int rc = mntns_fileop_enter();
            if (rc < 0) return rc;
            rc = vfs_touch_mtime(vn);
            mntns_fileop_leave();
            if (rc < 0) return rc;
        }
        return result;
    }
    int seals = vfile_get_seals(vf);
    if (seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))
        return -EPERM;
    if ((seals & F_SEAL_GROW) && vf->vnode && count > 0) {
        size_t cur_size = vf->vnode->size;
        size_t eff_start = (vf->flags & O_APPEND) ? cur_size : vf->offset;
        if (eff_start > cur_size || count > cur_size - eff_start)
            return -EPERM;
    }
    /* The sink consumes bytes without updating file data or timestamps.
     * Preserve write notifications and per-task accounting. */
    if (vf->vnode && devfs_write_discards_payload(vf)) {
        if (vf->flags & O_APPEND)
            vf->offset = vf->vnode->size;
        int result = vf->ops->write(vf, buf, count);
        if (result > 0) {
            vfs_notify_write(vf->vnode);
            proc_io_account(0, (uint64_t)result, 0, 0);
        }
        return result;
    }
    int use_page_cache = vfs_file_uses_page_cache(vf->vnode);
    int has_mmap_cache = vf->vnode && vf->vnode->ops &&
                         vf->vnode->ops->readpage;
    int buffered_write = !(vf->flags & O_DIRECT) &&
                         vfs_file_uses_buffered_write(vf->vnode);
    if ((vf->flags & O_DIRECT) && use_page_cache) {
        page_cache_writeback_vnode(vf->vnode, NULL, NULL);
        long cur_off = (long)vf->offset;
        page_cache_invalidate_uptodate_range(vf->vnode, (uint64_t)cur_off,
                                              (uint64_t)(cur_off + count));
    }
    if (vf->ops && vf->ops->write) {
        int is_sealable = vf->vnode &&
            (vfile_is_memfd(vf) ||
             (vf->vnode->mnt && vf->vnode->mnt->type == FS_TYPE_RAMFS));
        mutex_t *write_lock =
            vf->vnode &&
            (is_sealable ||
             (use_page_cache && (!(vf->flags & O_DIRECT) ||
                 (vf->vnode->mnt && vf->vnode->mnt->type == FS_TYPE_BTRFS))))
                ? &vf->vnode->write_lock : NULL;
        if (write_lock)
            mutex_lock(write_lock);
        if ((vf->flags & O_APPEND) && vf->vnode)
            vf->offset = vf->vnode->size;
        size_t write_start = vf->offset;
        size_t old_size = vf->vnode ? vf->vnode->size : 0;
        /* Re-check seals under write_lock so concurrent F_ADD_SEALS cannot
         * race with an in-flight write or O_APPEND size growth. */
        int locked_seals = vfile_get_seals(vf);
        if ((locked_seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) ||
            ((locked_seals & F_SEAL_GROW) && vf->vnode && count > 0 &&
             (write_start > old_size || count > old_size - write_start))) {
            if (write_lock)
                mutex_unlock(write_lock);
            return -EPERM;
        }
        if (context != VFS_WRITE_KERNEL && count && vf->vnode &&
            (vf->vnode->mode & S_IFMT) == S_IFREG) {
            uint64_t limit = current_file_size_limit();
            if (write_start >= limit) {
                if (write_lock)
                    mutex_unlock(write_lock);
                /* Linux reports a short write if this syscall already
                 * reached the limit in an earlier internal chunk. */
                return context == VFS_WRITE_CONTINUE ? 0 : file_size_limit_exceeded();
            }
            if (count > limit - write_start)
                count = (size_t)(limit - write_start);
        }
        if (vf->vnode && write_start + count > old_size &&
            quota_check_space(vf->vnode,
                              (uint64_t)(write_start + count) - old_size) <
                0) {
            if (write_lock)
                mutex_unlock(write_lock);
            return -EDQUOT;
        }
        int r = buffered_write
            ? page_cache_write_vfile(vf, buf, count)
            : vf->ops->write(vf, buf, count);
        if (r > 0 && vf->vnode) {
            size_t new_end = write_start + (size_t)r;
            if (new_end > old_size)
                quota_account_space(vf->vnode, new_end - old_size);
            if ((vf->flags & O_DIRECT) && use_page_cache)
                page_cache_invalidate_uptodate_range(vf->vnode, write_start,
                                                      write_start + (size_t)r);
            else if (use_page_cache && !buffered_write)
                page_cache_update_after_write(vf->vnode, write_start,
                                              old_size, buf, (size_t)r);
            else if (!use_page_cache && has_mmap_cache)
                page_cache_invalidate_uptodate_range(vf->vnode, write_start,
                                                      write_start + (size_t)r);
            vfs_touch_mtime(vf->vnode);
            vfs_notify_write(vf->vnode);
        }
        if (write_lock)
            mutex_unlock(write_lock);
        if (r > 0)
            proc_io_account(0, (uint64_t)r, 0, 0);
        return r;
    }
    return -EBADF;
}

static int vfs_fsync_vfile_impl(vfile_t *vf, bool data_only);

static int vfs_write_file_gated(vfile_t *vf, const char *buf, size_t count,
                                enum vfs_write_context context)
{
    bool gated = vfs_rw_needs_mount_gate(vf);
    if (gated) {
        int ret = mntns_fileop_enter();
        if (ret < 0)
            return ret;
    }
    int ret = vfs_write_file_impl(vf, buf, count, context);
    /* O_SYNC includes O_DSYNC. Both require the data and its allocation
     * metadata to be durable before reporting a successful regular write. */
    if (ret > 0 && (vf->flags & O_DSYNC) && vf->vnode &&
        (vf->vnode->mode & S_IFMT) == S_IFREG) {
        int sync = vfs_fsync_vfile_impl(vf, (vf->flags & O_SYNC) != O_SYNC);
        if (sync < 0)
            ret = sync;
    }
    if (gated)
        mntns_fileop_leave();
    return ret;
}

int vfs_read_file(vfile_t *vf, char *buf, size_t count) {
    a20_trace_token_t span = a20_trace_begin(A20_TRACE_IO, count, (uint64_t)proc_task_pid(proc_current()) << 1);
    int ret = vfs_read_file_gated(vf, buf, count);
    a20_trace_end(span, ret);
    return ret;
}

static int vfs_read_traced(vfile_t *vf, char *buf, size_t count, bool offset_locked,
                           size_t *position, struct vfs_read_staging *staging)
{
    a20_trace_token_t span = a20_trace_begin(A20_TRACE_IO, count,
                                      (uint64_t)proc_task_pid(proc_current()) << 1);
    bool gated = vfs_rw_needs_mount_gate(vf);
    int ret = gated ? mntns_fileop_enter() : 0;
    if (ret == 0) {
        ret = vfs_read_target(vf, buf, count, offset_locked, position, staging);
        if (gated)
            mntns_fileop_leave();
    }
    a20_trace_end(span, ret);
    return ret;
}

int vfs_read_user(vfile_t *vf, char *buf, size_t count, bool offset_locked,
                  size_t *position, struct vfs_read_staging *staging)
{
    *staging = (struct vfs_read_staging){0};
    if (!count)
        return 0;
    return vfs_read_traced(vf, buf, count, offset_locked, position, staging);
}
int vfs_write_file_progress(vfile_t *vf, const char *buf, size_t count,
                            bool written)
{
    a20_trace_token_t span = a20_trace_begin(A20_TRACE_IO, count, ((uint64_t)proc_task_pid(proc_current()) << 1) | 1);
    int ret = vfs_write_file_gated(vf, buf, count,
                                   written ? VFS_WRITE_CONTINUE : VFS_WRITE_START);
    a20_trace_end(span, ret);
    return ret;
}

int vfs_write_file(vfile_t *vf, const char *buf, size_t count)
{
    return vfs_write_file_progress(vf, buf, count, false);
}

int vfs_kernel_write_file(vfile_t *vf, const char *buf, size_t count)
{
    return vfs_write_file_gated(vf, buf, count, VFS_WRITE_KERNEL);
}

int vfs_kernel_write(int fd, const char *buf, size_t count)
{
    vfile_t *vf = vfs_get_file_ref(fd);
    int ret = vfs_kernel_write_file(vf, buf, count);
    vfs_put_file_ref(fd, vf);
    return ret;
}

int vfs_read(int fd, char *buf, size_t count)
{
    vfile_t *vf = vfs_get_file_ref(fd);
    int r = vfs_read_file(vf, buf, count);
    vfs_put_file_ref(fd, vf);
    return r;
}

int vfs_write(int fd, const char *buf, size_t count)
{
    vfile_t *vf = vfs_get_file_ref(fd);
    int r = vfs_write_file(vf, buf, count);
    vfs_put_file_ref(fd, vf);
    return r;
}

int vfs_pread_file(vfile_t *vf, char *buf, size_t count, uint64_t offset)
{
    if (!vf) return -EBADF;
    if (!buf && count) return -EFAULT;
    if (offset > (uint64_t)__LONG_MAX__) return -EINVAL;
    if (!vf->vnode || !vf->ops || !vf->ops->lseek) return -ESPIPE;
    if (vfs_pread_uses_page_cache(vf)) {
        size_t position = (size_t)offset;
        return vfs_read_traced(vf, buf, count, false, &position, NULL);
    }
    mutex_lock(&vf->offset_lock);
    long saved = vf->ops->lseek(vf, 0, SEEK_CUR);
    int result = (int)saved;
    if (saved >= 0) {
        long position = vf->ops->lseek(vf, (long)offset, SEEK_SET);
        result = position < 0 ? (int)position : vfs_read_file(vf, buf, count);
        long restored = vf->ops->lseek(vf, saved, SEEK_SET);
        if (restored < 0 && result >= 0) result = (int)restored;
    }
    mutex_unlock(&vf->offset_lock);
    return result;
}

static int vfs_sendfile_cached_pipe(vfile_t *in, vfile_t *out, size_t position,
                                    size_t count)
{
    int result = mntns_fileop_enter();
    if (result < 0)
        return result;
    a20_trace_token_t span = a20_trace_begin(A20_TRACE_IO, count,
                                              (uint64_t)proc_task_pid(proc_current()) << 1);
    int flags = __atomic_load_n(&in->flags, __ATOMIC_RELAXED);
    size_t size = in->vnode->size;
    if (!vfs_pread_supported(in, flags)) {
        result = -EOPNOTSUPP;
    } else if (position < size) {
        mm_sync_shared_dirty_for_vnode(in->vnode);
        result = pipe_write_cached_file(out, in, position, MIN(count, size - position));
        if (result > 0)
            proc_io_account((uint64_t)result, (uint64_t)result, 0, 0);
    }
    a20_trace_end(span, result);
    mntns_fileop_leave();
    return result;
}

int vfs_sendfile(vfile_t *in, vfile_t *out, long *offset, size_t count)
{
    if (!vfs_should_read(in->flags) || !vfs_should_write(out->flags) ||
        ((in->flags | out->flags) & O_PATH))
        return -EBADF;
    if (out->flags & O_APPEND)
        return -EINVAL;
    if (!in->ops || !in->ops->lseek || vfs_is_pipe_vfile(in))
        return offset ? -ESPIPE : -EINVAL;
    if (in->vnode && in->vnode->type == VFS_FT_DIR)
        return -EINVAL;
    if (in->backend_close_done || out->backend_close_done)
        return -ESHUTDOWN;
    if (!count)
        return 0;

    bool positioned = vfs_pread_uses_page_cache(in);
    bool to_pipe = vfs_is_pipe_vfile(out);
    bool discard = positioned && devfs_write_discards_payload(out);
    /* An explicit cached read never changes the input description. Order the
     * remaining locks so concurrent transfers in opposite directions agree. */
    mutex_t *first = (!offset || !positioned) && !vfs_is_procfs_vfile(in) ?
                     &in->offset_lock : NULL;
    mutex_t *second = out->vnode && out->ops && out->ops->lseek &&
                      !vfs_is_procfs_vfile(out) ? &out->offset_lock : NULL;
    if (second == first) {
        second = NULL;
    } else if (second && (!first || (uintptr_t)second < (uintptr_t)first)) {
        mutex_t *tmp = first;
        first = second;
        second = tmp;
    }
    if (first)
        mutex_lock(first);
    if (second)
        mutex_lock(second);

    long start = offset ? *offset : (long)in->offset;
    size_t pos = start;
    size_t limit = MIN(count, 65536u);
    char *buf = NULL;
    size_t total = 0;
    int result = 0;
    bool seek_for_read = !positioned && (offset || in == out);
    bool cached_to_pipe = to_pipe && positioned;
    while (total < count) {
        size_t chunk = MIN(count - total, limit);
        if (pos > (size_t)__LONG_MAX__ || chunk > (size_t)__LONG_MAX__ - pos) {
            result = -EOVERFLOW;
            break;
        }
        if (cached_to_pipe) {
            result = pipe_transfer_room(out);
            if (result < 0)
                break;
            /* Avoid staging bytes the pipe could not currently accept. */
            chunk = MIN(chunk, (size_t)result);
            if (pos < in->vnode->size) {
                result = vfs_sendfile_cached_pipe(in, out, pos, chunk);
                if (result != 0) {
                    if (result > 0) {
                        total += (size_t)result;
                        pos = (size_t)start + total;
                    }
                    break;
                }
            }
        }
        /* A discard device needs only the readable byte count. The source
         * still runs through the cache so disk errors and EOF are observed. */
        if (!buf && !discard) {
            buf = proc_scratch_buffer(cached_to_pipe ? chunk : limit);
            if (!buf) {
                result = -ENOMEM;
                break;
            }
        }
        int n;
        if (positioned) {
            n = vfs_read_traced(in, buf, chunk, false, &pos, NULL);
        } else if (seek_for_read) {
            long saved = in->ops->lseek(in, 0, SEEK_CUR);
            if (saved < 0) {
                result = (int)saved;
                break;
            }
            long seek = in->ops->lseek(in, (long)pos, SEEK_SET);
            n = seek < 0 ? (int)seek : vfs_read_file(in, buf, chunk);
            long restored = in->ops->lseek(in, saved, SEEK_SET);
            if (restored < 0 && n >= 0)
                n = (int)restored;
        } else {
            n = vfs_read_file(in, buf, chunk);
        }
        if (n <= 0) {
            result = n;
            break;
        }
        result = to_pipe ? pipe_write_transfer(out, buf, (size_t)n) :
                           vfs_write_file(out, buf, (size_t)n);
        if (to_pipe && result > 0)
            proc_io_account(0, (uint64_t)result, 0, 0);
        if (result > 0)
            total += (size_t)result;
        pos = (size_t)start + total;
        if (to_pipe || result < n)
            break;
    }
    /* On a short write or an error, a read may have consumed extra bytes. */
    if (!offset && in->offset != pos)
        in->ops->lseek(in, (long)pos, SEEK_SET);
    if (offset)
        *offset = (long)pos;
    if (second)
        mutex_unlock(second);
    if (first)
        mutex_unlock(first);
    return total ? (int)total : result;
}

int vfs_pwrite_file(vfile_t *vf, const char *buf, size_t count, uint64_t offset)
{
    if (!vf) return -EBADF;
    if (!buf && count) return -EFAULT;
    if (offset > (uint64_t)__LONG_MAX__) return -EINVAL;
    if (!vf->vnode || !vf->ops || !vf->ops->lseek) return -ESPIPE;
    mutex_lock(&vf->offset_lock);
    long saved = vf->ops->lseek(vf, 0, SEEK_CUR);
    int result = (int)saved;
    if (saved >= 0) {
        long position = vf->ops->lseek(vf, (long)offset, SEEK_SET);
        result = position < 0 ? (int)position : vfs_write_file(vf, buf, count);
        long restored = vf->ops->lseek(vf, saved, SEEK_SET);
        if (restored < 0 && result >= 0) result = (int)restored;
    }
    mutex_unlock(&vf->offset_lock);
    return result;
}

int vfs_pread(int fd, char *buf, size_t count, uint64_t offset)
{
    vfile_t *vf = vfs_get_file_ref(fd);
    int result = vfs_pread_file(vf, buf, count, offset);
    vfs_put_file_ref(fd, vf);
    return result;
}

static long vfs_lseek_vfile_impl(vfile_t *vf, long offset, int whence)
{
    if (!vf || (vf->flags & O_PATH))
        return -EBADF;
    if (vf->backend_close_done)
        return -ESHUTDOWN;
    int lock_offset = vf->vnode && vf->ops && vf->ops->lseek;
    if (lock_offset)
        mutex_lock(&vf->offset_lock);
    long r;
    if (devfs_is_tty_vfile(vf) || vfs_is_pipe_vfile(vf)) {
        r = -ESPIPE;
    } else if (vf->vnode && (((vf->vnode->mode) & S_IFMT) == S_IFIFO)) {
        r = -ESPIPE;
    } else if (vf->vnode && (((vf->vnode->mode) & S_IFMT) == 0140000)) { /* S_IFSOCK is 0140000 */
        r = -ESPIPE;
    } else if (vf->ops && vf->ops->lseek) {
        r = vf->ops->lseek(vf, offset, whence);
    } else {
        r = -EBADF;
    }
    if (lock_offset)
        mutex_unlock(&vf->offset_lock);
    return r;
}

long vfs_lseek_vfile(vfile_t *vf, long offset, int whence)
{
    int ret = mntns_fileop_enter();
    if (ret < 0)
        return ret;
    long result = vfs_lseek_vfile_impl(vf, offset, whence);
    mntns_fileop_leave();
    return result;
}

long vfs_lseek(int fd, long offset, int whence)
{
    vfile_t *vf = vfs_get_file_ref(fd);
    long r = vfs_lseek_vfile(vf, offset, whence);
    vfs_put_file(vf);
    return r;
}

static int vfs_getdents64_vfile_impl(vfile_t *vf, void *dirp, size_t count)
{
    if (!vf)
        return -EBADF;
    if (vf->backend_close_done)
        return -ESHUTDOWN;
    if (vf->ops && vf->ops->readdir)
        return vf->ops->readdir(vf, dirp, count);
    return -EBADF;
}

int vfs_getdents64_vfile(vfile_t *vf, void *dirp, size_t count)
{
    int ret = mntns_fileop_enter();
    if (ret < 0)
        return ret;
    ret = vfs_getdents64_vfile_impl(vf, dirp, count);
    mntns_fileop_leave();
    return ret;
}

int vfs_getdents64(int fd, void *dirp, size_t count)
{
    vfile_t *vf = vfs_get_file_ref(fd);
    int r = vfs_getdents64_vfile(vf, dirp, count);
    vfs_put_file(vf);
    return r;
}

static int vfs_ioctl_vfile_impl(vfile_t *vf, unsigned long req, void *arg)
{
    if (!vf)
        return -EBADF;
    if (vf->backend_close_done)
        return -ESHUTDOWN;
    if (tty_control_is_ioctl(req)) return (int)tty_control_ioctl(vf, req, arg);
    if (tty_control_revoked(vf)) return -EIO;
    if (req == TCSETS || req == TCSETSW || req == TCSETSF ||
        req == TCFLSH || req == TCSBRK || req == TIOCSWINSZ) {
        int r = tty_control_access(vf, 1, 1);
        if (r < 0) return r;
    }
    if (vf->ops && vf->ops->ioctl)
        return vf->ops->ioctl(vf, req, arg);
    return -ENOTTY;
}

int vfs_ioctl_vfile(vfile_t *vf, unsigned long req, void *arg)
{
    int ret = mntns_fileop_enter();
    if (ret < 0)
        return ret;
    ret = vfs_ioctl_vfile_impl(vf, req, arg);
    mntns_fileop_leave();
    return ret;
}

int vfs_ioctl(int fd, unsigned long req, void *arg)
{
    vfile_t *vf = vfs_get_file_ref(fd);
    if (!vf)
        return -EBADF;
    int r = vfs_ioctl_vfile(vf, req, arg);
    vfs_put_file(vf);
    return r;
}

/* mount_t::fs_data is only a bcache_t for the filesystem types below.  cgroup
 * stores its cg_sb_t and uxfs its uxfs_sb_t there, both far smaller than a
 * bcache_t, so handing them to bcache_sync() reads past the object and syncs
 * whatever memory follows it. */
static bcache_t *vfs_mount_bcache(mount_t *mnt)
{
    if (!mnt)
        return NULL;
    switch (mnt->type) {
    case FS_TYPE_FAT32:
    case FS_TYPE_NTFS:
    case FS_TYPE_EXT4:
    case FS_TYPE_LITTLEFS:
    case FS_TYPE_ISOFS:
        return (bcache_t *)mnt->fs_data;
    default:
        return NULL;
    }
}

int vfs_sync(void)
{
    uint64_t started = timer_get_ticks();
    klog_event(KLOG_INFO, "SYNC", "Saving file data...\n");
    int pc_r = page_cache_writeback_all(NULL, NULL);
    kinfo("[SYNC] File data result=%d elapsed_ms=%llu\n", pc_r,
          (unsigned long long)((timer_get_ticks() - started) * 1000 / TICKS_PER_SEC));
    if (pc_r < 0)
        return pc_r;
    for (int i = 0; i < vfs_mount_count(); i++) {
        mount_t *mnt = vfs_mount_at(i);
        if (!mnt)
            continue;
        bcache_t *bc = vfs_mount_bcache(mnt);
        if (bc) {
            uint64_t before = timer_get_ticks();
            klog_event(KLOG_INFO, "SYNC", "Saving filesystem %s...\n", mnt->path);
            int ret = bcache_sync_checked(bc);
            kinfo("[SYNC] Filesystem %s result=%d elapsed_ms=%llu\n", mnt->path,
                  ret, (unsigned long long)((timer_get_ticks() - before) * 1000 / TICKS_PER_SEC));
            if (ret < 0)
                return ret;
        } else if ((mnt->type == FS_TYPE_UXFS || mnt->type == FS_TYPE_BTRFS) && mnt->root &&
                   mnt->root->ops && mnt->root->ops->sync_vnode) {
            /* UXFS owns its service cache. Btrfs owns a mutable set of member caches. */
            int ret = mnt->root->ops->sync_vnode(mnt->root);
            if (ret < 0)
                return ret;
        }
    }
    kinfo("[SYNC] Complete elapsed_ms=%llu\n",
          (unsigned long long)((timer_get_ticks() - started) * 1000 / TICKS_PER_SEC));
    return 0;
}

static uint64_t g_shutdown_mm_generation;
static int g_shutdown_mm_prepared;
static int g_shutdown_vfile_snapshot;

extern int mm_shared_write_shutdown_begin(uint64_t *generation);
extern int mm_shared_write_shutdown_drained(uint64_t generation);
extern int mm_shared_write_shutdown_revoke(uint64_t generation);
extern int mm_shared_write_shutdown_abort(uint64_t generation);
extern int mm_shared_write_shutdown_commit(uint64_t generation);

static int vfs_shutdown_begin_cb(void *context)
{
    (void)context;
    int ret = mntns_shutdown_begin();
    if (ret < 0)
        return ret;
    ret = vfile_shutdown_snapshot_begin();
    if (ret < 0) {
        klog_event(KLOG_INFO, "SHUTDOWN", "open-file snapshot refused: %d\n", ret);
        mntns_shutdown_abort();
        return ret;
    }
    g_shutdown_vfile_snapshot = 1;
    g_shutdown_mm_prepared = 0;
    g_shutdown_mm_generation = 0;
    ret = mm_shared_write_shutdown_begin(&g_shutdown_mm_generation);
    if (ret < 0) {
        klog_event(KLOG_INFO, "SHUTDOWN", "shared-write admission refused: %d\n", ret);
        vfile_shutdown_snapshot_end();
        g_shutdown_vfile_snapshot = 0;
        mntns_shutdown_abort();
        return ret;
    }
    g_shutdown_mm_prepared = 1;
    return 0;
}

static int vfs_shutdown_abort_cb(void *context)
{
    (void)context;
    int ret = 0;
    if (g_shutdown_mm_prepared) {
        ret = mm_shared_write_shutdown_abort(g_shutdown_mm_generation);
        if (ret < 0)
            return ret;
        g_shutdown_mm_prepared = 0;
    }
    if (g_shutdown_vfile_snapshot) {
        vfile_shutdown_snapshot_end();
        g_shutdown_vfile_snapshot = 0;
    }
    mntns_shutdown_abort();
    return 0;
}

static bcache_t *shutdown_mount_cache(mount_t *mnt)
{
    if (!mnt)
        return NULL;
    switch (mnt->type) {
    case FS_TYPE_FAT32:
    case FS_TYPE_NTFS:
    case FS_TYPE_EXT4:
    case FS_TYPE_LITTLEFS:
    case FS_TYPE_ISOFS:
        return (bcache_t *)mnt->fs_data;
    default:
        return NULL;
    }
}

static int vfs_shutdown_sync_cb(void *context)
{
    (void)context;
    uint64_t generation = g_shutdown_mm_generation;
    int ret;
    /* This waits only for admitted MM write-grant transactions, not for user
     * tasks as a class; the UFSD service and ordinary kernel I/O keep running. */
    uint64_t wait_start = timer_get_ticks();
    uint64_t wait_budget = 5ULL * TICKS_PER_SEC;
    uint32_t wait_iterations = 0;
    do {
        ret = mm_shared_write_shutdown_drained(generation);
        if (ret == 0) {
            if ((uint64_t)(timer_get_ticks() - wait_start) >= wait_budget ||
                ++wait_iterations >= 1000000U)
                return -ETIMEDOUT;
            proc_yield();
        }
    } while (ret == 0);
    if (ret < 0)
        return ret;
    ret = mm_shared_write_shutdown_revoke(generation);
    if (ret < 0) {
        klog_event(KLOG_INFO, "SHUTDOWN", "shared mapping revoke failed: %d\n", ret);
        return ret;
    }

    ret = page_cache_writeback_all(NULL, NULL);
    if (ret < 0) {
        klog_event(KLOG_INFO, "SHUTDOWN", "file-page writeback failed: %d\n", ret);
        return ret;
    }
    int ns_count = mntns_shutdown_namespace_count();
    for (int n = 0; n < ns_count; n++) {
        mnt_namespace_t *ns = mntns_shutdown_namespace_at(n);
        if (!ns)
            return -EIO;
        for (int i = 0; i < ns->nmounts; i++) {
            mount_t *mnt = ns->mounts[i];
            if (!mnt || !mnt->publish_ready || mnt->shared_source ||
                mnt->ns_users == 0)
                continue;
            bcache_t *bc = shutdown_mount_cache(mnt);
            if (bc) {
                ret = bcache_sync_checked(bc);
                if (ret < 0) {
                    klog_event(KLOG_INFO, "SHUTDOWN",
                               "block-cache sync failed type=%d rc=%d\n", (int)mnt->type, ret);
                    return ret;
                }
            } else if ((mnt->type == FS_TYPE_UXFS || mnt->type == FS_TYPE_BTRFS) && mnt->root &&
                       mnt->root->ops && mnt->root->ops->sync_vnode) {
                ret = mnt->root->ops->sync_vnode(mnt->root);
                if (ret < 0)
                    return ret;
            }
        }
    }
    return 0;
}

static int vfs_shutdown_commit_cb(void *context)
{
    (void)context;
    if (!g_shutdown_mm_prepared || !g_shutdown_vfile_snapshot)
        return -EINVAL;
    if (g_shutdown_mm_prepared == 1) {
        int ret = mm_shared_write_shutdown_commit(g_shutdown_mm_generation);
        if (ret < 0)
            return ret;
        /* From this point the VFS/MM write gates are permanent; a later
         * failure is retried in place and never resumes ordinary operations. */
        g_shutdown_mm_prepared = 2;
    }
    int result = vfile_shutdown_close_mounted();
    if (result < 0)
        klog_event(KLOG_INFO, "SHUTDOWN", "backend close failed: %d\n", result);
    return result;
}

static int vfs_shutdown_teardown_cb(void *context)
{
    (void)context;
    if (g_shutdown_mm_prepared != 2)
        return -EINVAL;
    /* Backend CLOSE can dirty inode/orphan metadata. Re-run checked writeback
     * after every close ACK before asking a filesystem to persist CLEAN. */
    int ret = page_cache_writeback_all(NULL, NULL);
    if (ret < 0)
        return ret;
    int ns_count = mntns_shutdown_namespace_count();
    for (int n = 0; n < ns_count; n++) {
        mnt_namespace_t *ns = mntns_shutdown_namespace_at(n);
        if (!ns)
            return -EIO;
        for (int i = 0; i < ns->nmounts; i++) {
            mount_t *mnt = ns->mounts[i];
            if (!mnt || !mnt->publish_ready || mnt->shared_source ||
                mnt->ns_users == 0)
                continue;
            bcache_t *bc = shutdown_mount_cache(mnt);
            if (bc && (ret = bcache_sync_checked(bc)) < 0)
                return ret;
            if ((mnt->type == FS_TYPE_UXFS || mnt->type == FS_TYPE_BTRFS) && mnt->root && mnt->root->ops &&
                mnt->root->ops->sync_vnode &&
                (ret = mnt->root->ops->sync_vnode(mnt->root)) < 0)
                return ret;
        }
    }
    /* Namespace registry is newest-first, so private clones are visited
     * before their shared source. This callback commits in-memory instances
     * without freeing mount/vnode objects that surviving task references may
     * still name while firmware poweroff is pending.
     *
     * Per-mount faults are isolated: one mount's failure must not starve
     * remaining mounts of their clean-shutdown attempt (a no-journal backend
     * left dirty by a skipped peer fail-closes its next mount).  The first
     * error is remembered and returned so the shutdown state machine keeps
     * its refuse-and-retry contract. */
    int first_ret = 0;
    for (int n = 0; n < ns_count; n++) {
        mnt_namespace_t *ns = mntns_shutdown_namespace_at(n);
        if (!ns)
            return -EIO;
        /* Snapshot the table before iterating: a concurrent unmount (e.g.
         * the peer service's exit cleanup running vfs_mount_remove on its
         * own CPU after acknowledging SHUTDOWN) compacts ns->mounts and
         * drops ns->nmounts mid-loop, which would silently skip every mount
         * past the removed slot — a no-journal backend left dirty by a
         * skipped entry then fail-closes its next mount.  Root references
         * keep the snapshot entries coherent after removal. */
        mount_t *snapshot[MNTNS_MAX_MOUNTS];
        int snap_count = 0;
        uint64_t snap_flags = mntns_mount_table_lock();
        for (int i = 0; i < ns->nmounts && snap_count < MNTNS_MAX_MOUNTS;
             i++) {
            if (!ns->mounts[i])
                continue;
            snapshot[snap_count++] = ns->mounts[i];
            vfs_mount_root_get(ns->mounts[i]);
        }
        mntns_mount_table_unlock(snap_flags);
        for (int i = 0; i < snap_count; i++) {
            mount_t *mnt = snapshot[i];
            if (!mnt->publish_ready || mnt->shared_source ||
                mnt->ns_users == 0)
                continue;
            ret = 0;
            if (mnt->type == FS_TYPE_EXT4) {
                ret = ext4_shutdown_clean(mnt->root);
                if (ret < 0)
                    klog_event(KLOG_INFO, "SHUTDOWN", "ext4 clean shutdown failed: %d\n", ret);
            } else if (mnt->type == FS_TYPE_UXFS) {
                extern int uxfs_unmount(struct vnode *root);
                ret = uxfs_unmount(mnt->root);
            }
            if (ret < 0 && first_ret == 0)
                first_ret = ret;
            vfs_mount_root_put(mnt);
        }
    }
    if (first_ret < 0)
        return first_ret;
    vfile_shutdown_snapshot_end();
    g_shutdown_vfile_snapshot = 0;
    return 0;
}

int vfs_system_shutdown(void)
{
    static const vfs_shutdown_ops_t ops = {
        .context = NULL,
        .begin = vfs_shutdown_begin_cb,
        .sync = vfs_shutdown_sync_cb,
        .teardown = vfs_shutdown_teardown_cb,
        .abort = vfs_shutdown_abort_cb,
        .commit = vfs_shutdown_commit_cb,
    };
    return a20_vfs_shutdown_run(&ops);
}

static int vfs_fsync_vfile_impl(vfile_t *vf, bool data_only)
{
    if (!vf)
        return -EBADF;
    if (vf->backend_close_done)
        return -ESHUTDOWN;
    if (vfs_is_pipe_vfile(vf)) return -EINVAL;
    int r = 0;
    /* Filesystems that commit per open file (littlefs) sync here, before
     * the generic device flush below. */
    if (vf->ops && vf->ops->sync) {
        r = vf->ops->sync(vf);
        if (r < 0)
            return r;
    }
    if (vf->vnode) {
        mm_sync_shared_dirty_for_vnode(vf->vnode);
        int pc_r = page_cache_writeback_vnode(vf->vnode, NULL, NULL);
        if (pc_r < 0)
            return pc_r;
        /* A filesystem-provided sync scopes the block-cache flush to this
         * vnode's own data and allocation metadata instead of flushing the
         * whole mount (which makes one fsync pay for every concurrent
         * writer's dirty pages).  Filesystems without the op fall back to
         * the full mount sync. */
        const vnode_ops_t *ops = vf->vnode->ops;
        if (data_only && ops && ops->sync_data_vnode) {
            r = ops->sync_data_vnode(vf->vnode);
        } else if (ops && ops->sync_vnode) {
            r = ops->sync_vnode(vf->vnode);
        } else {
            bcache_t *bc = vfs_mount_bcache(vf->vnode->mnt);
            if (bc)
                r = bcache_sync_checked(bc);
        }
    }
    return r;
}

static int vfs_sync_vfile(vfile_t *vf, bool data_only)
{
    int ret = mntns_fileop_enter();
    if (ret < 0)
        return ret;
    ret = vfs_fsync_vfile_impl(vf, data_only);
    mntns_fileop_leave();
    return ret;
}

int vfs_fsync_vfile(vfile_t *vf)
{
    return vfs_sync_vfile(vf, false);
}

static int vfs_sync_fd(int fd, bool data_only)
{
    vfile_t *vf = vfs_get_file_ref(fd);
    if (!vf)
        return -EBADF;
    int r = vfs_sync_vfile(vf, data_only);
    vfs_put_file_ref(fd, vf);
    return r;
}

int vfs_fsync(int fd)
{
    return vfs_sync_fd(fd, false);
}

int vfs_fdatasync(int fd)
{
    return vfs_sync_fd(fd, true);
}
