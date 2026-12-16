/*
 * A20OS Native ABI — userspace filesystem service (uxfs) and umask syscalls.
 */
#include "core/types.h"
#include "core/stdio.h"
#include "proc/proc.h"
#include "mm/slab.h"
#include "fs/vfs.h"
#include "fs/uxfs.h"
#include "sys/usercopy.h"
#include "abi/native/types.h"
#include "abi/native/errno.h"
#include "abi/native/rights.h"
#include "abi/native/syscall_entry.h"
#include "sys_validate.h"
#include "sys_native_internal.h"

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
