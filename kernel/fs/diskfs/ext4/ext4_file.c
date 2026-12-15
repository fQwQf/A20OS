#include "fs/pipe.h"
#include "fs/ext4.h"
#include "fs/ext4_journal.h"
#include "fs/ext4_internal.h"
#include "fs/ext4_journal.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "fs/block_cache.h"
#include "fs/page_cache.h"
#include "mm/mm.h"
#include "mm/frame.h"
#include "core/string.h"
#include "core/stdio.h"
#include "core/consts.h"
#include "core/defs.h"
#include "core/klog.h"
#include "core/timekeeping.h"
#include "core/ioctl.h"
#include "core/errno.h"
#include "sys/usercopy.h"
#include "proc/proc.h"

/* ext4 file I/O: per-open context, read/write/lseek/readdir. */

ext4_inode_t *ext4_fctx_inode(ext4_fctx_t *fc) {
    if (!fc->inode_valid) {
        if (ext4_read_inode(fc->sb, fc->inode_num, &fc->inode) < 0)
            return NULL;
        fc->inode_valid = 1;
    }
    return &fc->inode;
}


void ext4_fctx_inode_dirty(ext4_fctx_t *fc) {
    fc->inode_valid = 0;
    fc->ext_valid = 0;
}


/* Readers and writeback may hold an older EOF snapshot while a buffered
 * writer extends the vnode. Only truncate may shrink it. A plain assignment
 * here can make the next writeback skip dirty pages beyond that stale EOF. */
static void ext4_publish_size(vnode_t *vn, uint64_t size)
{
    if (!vn) return;
    size_t old = __atomic_load_n(&vn->size, __ATOMIC_ACQUIRE);
    while (old < size && !__atomic_compare_exchange_n(&vn->size,
            &old, (size_t)size, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
    if (vn->fs_data) {
        ext4_vnode_priv_t *fp = vn->fs_data;
        uint64_t previous = __atomic_load_n(&fp->file_size, __ATOMIC_ACQUIRE);
        while (previous < size && !__atomic_compare_exchange_n(&fp->file_size,
                &previous, size, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
    }
}

void ext4_fctx_refresh_size(vfile_t *vf, ext4_fctx_t *fc) {
    ext4_inode_t inode;
    if (ext4_read_inode(fc->sb, fc->inode_num, &inode) < 0) return;
    ext4_fctx_set_size(vf, fc, ext4_inode_size(&inode));
}

void ext4_fctx_set_size(vfile_t *vf, ext4_fctx_t *fc, uint64_t size) {
    ext4_publish_size(vf->vnode, size);
    fc->file_size = vf->vnode && vf->vnode->size > size
        ? vf->vnode->size : size;
}

int ext4_fread(vfile_t *vf, char *buf, size_t count) {
    ext4_fctx_t *fc = (ext4_fctx_t *)vf->priv;
    if (fc->is_dir) return -EISDIR;
    if (count == 0) return 0;

    if (vf->vnode && vf->vnode->size != fc->file_size)
        ext4_fctx_inode_dirty(fc);
    ext4_inode_t *inode = ext4_fctx_inode(fc);
    if (!inode) return -EIO;
    fc->file_size = vf->vnode
        ? __atomic_load_n(&vf->vnode->size, __ATOMIC_ACQUIRE)
        : ext4_inode_size(inode);
    if (fc->file_off >= fc->file_size) return 0;

    size_t remaining = fc->file_size - fc->file_off;
    if (count > remaining) count = remaining;
    if (count == 0) return 0;

    uint32_t bs = fc->sb->block_size;
    size_t done = 0;
    while (done < count) {
        size_t foff = fc->file_off + done;
        uint32_t lblk = (uint32_t)(foff / bs);
        uint32_t loff = (uint32_t)(foff % bs);
        size_t chunk = bs - loff;
        if (chunk > count - done) chunk = count - done;

        uint64_t phys = ext4_block_map_cached(fc, inode, lblk);
        if (!phys) {
            memset(buf + done, 0, chunk);
        } else {
            int r = bcache_read_bytes(fc->sb->bc, phys * bs + loff,
                                      buf + done, chunk);
            if (r < 0) break;
        }
        done += chunk;
    }

    fc->file_off += done;
    vf->offset = fc->file_off;
    return (int)done;
}


/* These blocks are still private when initialization or mapping fails. */
static int ext4_discard_data_block(ext4_sb_info_t *sb, uint64_t block)
{
    int ret = ext4_free_block(sb, block);
    if (ret < 0) ret = ext4_free_block(sb, block);
    return ret < 0 ? ext4_record_status(sb, -117) : 0;
}

static int ext4_prepare_data_block(ext4_sb_info_t *sb, const char *data,
                                     size_t offset, size_t count, uint64_t *out)
{
    char *image = kmalloc(sb->block_size);
    if (!image) return -ENOMEM;
    memset(image, 0, sb->block_size);
    memcpy(image + offset, data, count);
    uint64_t block = 0;
    if (ext4_alloc_blocks_uninitialized(sb, 1, &block) != 1) {
        kfree(image);
        return ext4_is_inconsistent(sb) ? -117 : -ENOSPC;
    }
    /* A partial file block needs zero padding, but is still ordered DATA.
     * ext4_alloc_block() logs its zeroed block as metadata; using it here
     * fills a bounded JBD2 descriptor with ordinary file pages at writeback.
     * Write the complete initialized image before publishing its mapping.
     * The commit's ordered flush makes it durable before inode/extent metadata. */
    int ret = ext4_journal_write_data(sb, block * sb->block_size, image,
                                 sb->block_size);
    kfree(image);
    if (ret < 0) {
        int discarded = ext4_discard_data_block(sb, block);
        return discarded < 0 ? discarded : ret;
    }
    *out = block;
    return 0;
}

static int ext4_fwrite_unlocked(vfile_t *vf, const char *buf, size_t count) {
    ext4_fctx_t *fc = (ext4_fctx_t *)vf->priv;
    if (ext4_is_inconsistent(fc->sb)) return -117;
    if (fc->is_dir) return -EISDIR;
    if (count == 0) return 0;

    uint64_t logical_size = fc->file_size;
    if (vf->vnode && vf->vnode->size > logical_size)
        logical_size = vf->vnode->size;
    if (vf->vnode && vf->vnode->size != fc->file_size)
        ext4_fctx_inode_dirty(fc);
    ext4_inode_t *inode = ext4_fctx_inode(fc);
    if (!inode) return -EIO;
    if (ext4_inode_size(inode) > logical_size)
        logical_size = ext4_inode_size(inode);
    ext4_fctx_set_size(vf, fc, logical_size);

    uint32_t bs = fc->sb->block_size;
    size_t done = 0;
    int inode_dirty = 0;
    int write_error = 0;

    while (done < count) {
        size_t foff = fc->file_off + done;
        uint32_t lblk = (uint32_t)(foff / bs);
        uint32_t loff = (uint32_t)(foff % bs);
        size_t chunk = bs - loff;
        if (chunk > count - done) chunk = count - done;

        uint64_t phys = ext4_block_map_cached(fc, inode, lblk);
        if (!phys && loff == 0 && chunk == bs) {
            /* Page-cache writeback supplies an aligned, full-overwrite
             * window.  Reserve and publish a bounded physical run at once;
             * this replaces hundreds of bitmap scans and group-descriptor
             * rewrites while preserving the existing extent grow contract. */
            size_t wanted = (count - done) / bs;
            if (wanted > 256)
                wanted = 256;
            /* The writeback window may span a hole followed by existing
             * extents. Allocate only the hole: growing across a mapped block
             * inserts overlapping extents and leaks its old allocation. */
            for (size_t i = 1; i < wanted; i++) {
                if (ext4_block_map_cached(fc, inode, lblk + (uint32_t)i)) {
                    wanted = i;
                    break;
                }
            }
            uint64_t first_phys = 0;
            size_t allocated = ext4_alloc_blocks_uninitialized(
                fc->sb, wanted, &first_phys);
            if (allocated != 0) {
                size_t grown = 0;
                while (grown < allocated) {
                    int gr = ext4_block_grow(fc->sb, fc->inode_num, inode,
                                             lblk + (uint32_t)grown,
                                             first_phys + grown);
                    if (gr < 0)
                        break;
                    grown++;
                }
                for (size_t i = grown; i < allocated; i++)
                    ext4_free_block(fc->sb, first_phys + i);
                if (grown == 0)
                    break;

                fc->ext_valid = 0;
                inode_dirty = 1;
                size_t bytes = grown * bs;
                if (ext4_journal_write_data(fc->sb, first_phys * bs,
                                       buf + done, bytes) < 0)
                    break;
                done += bytes;
                if (grown != allocated)
                    break;
                continue;
            }
        }
        if (!phys) {
            uint64_t nb = 0;
            write_error = ext4_prepare_data_block(fc->sb, buf + done, loff, chunk, &nb);
            if (write_error < 0) break;
            int gr = ext4_block_grow(fc->sb, fc->inode_num, inode, lblk, nb);
            if (gr < 0) {
                int discarded = ext4_discard_data_block(fc->sb, nb);
                write_error = discarded < 0 ? discarded : gr;
                break;
            }
            fc->ext_valid = 0;
            inode_dirty = 1;
            done += chunk;
            continue; /* The prepared image already contains this payload. */
        }

        int r = ext4_journal_write_data(fc->sb, phys * bs + loff, buf + done, chunk);
        if (r < 0) break;
        done += chunk;
    }

    if (done > 0) {
        fc->file_off += done;
        uint64_t final_size = fc->file_size;
        if (fc->file_off > final_size)
            final_size = fc->file_off;
        if (ext4_inode_size(inode) != final_size) {
            fc->file_size = final_size;
            ext4_inode_set_size(inode, fc->file_size);
            inode_dirty = 1;
        }
        ext4_publish_size(vf->vnode, final_size);
        vf->offset = fc->file_off;
    }
    /* A contiguous page-cache batch may allocate many adjacent blocks.  The
     * inode image contains the complete merged extent, so publish it once per
     * write call instead of rewriting the same inode-table page for every
     * 4 KiB block. */
    if (inode_dirty &&
        ext4_write_inode(fc->sb, fc->inode_num, inode) < 0)
        return -EIO;
    return done ? (int)done : write_error;
}


int ext4_fwrite(vfile_t *vf, const char *buf, size_t count)
{
    ext4_fctx_t *fc = vf ? vf->priv : NULL;
    if (!fc || !fc->sb)
        return -EINVAL;
    /* Namespace changes, orphan-link edits and truncate also rewrite this
     * inode. Serialize the complete read/modify/write, including allocation,
     * and refresh per-open snapshots even when EOF has not changed. Otherwise
     * writeback can resurrect i_links_count/i_dtime from before an unlink or
     * overwrite another writer's extent tree. */
    int lock_status = ext4_lock_update(fc->sb);
    if (lock_status < 0) return lock_status;
    ext4_fctx_inode_dirty(fc);
    int ret = ext4_fwrite_unlocked(vf, buf, count);
    rw_mutex_write_unlock(&fc->sb->metadata_lock);
    return ret;
}


int ext4_vn_readpage(vnode_t *vn, uint64_t index,
                            void *data, size_t len)
{
    if (!vn || !vn->fs_data || !data)
        return -EINVAL;
    ext4_vnode_priv_t *fp = (ext4_vnode_priv_t *)vn->fs_data;
    if (fp->type == VFS_FT_DIR)
        return -EISDIR;

    memset(data, 0, len);
    uint64_t logical_size = __atomic_load_n(&vn->size, __ATOMIC_ACQUIRE);
    uint64_t off = index * PAGE_SIZE;
    if (off >= logical_size)
        return 0;
    size_t n = logical_size - (size_t)off;
    if (n > len)
        n = len;

    ext4_fctx_t fc;
    memset(&fc, 0, sizeof(fc));
    fc.sb = fp->sb;
    fc.inode_num = fp->inode_num;
    fc.file_size = fp->file_size;
    fc.is_dir = 0;
    fc.file_off = (size_t)off;

    vfile_t local;
    memset(&local, 0, sizeof(local));
    local.vnode = vn;
    local.flags = O_RDONLY;
    local.offset = (size_t)off;
    local.priv = &fc;
    int r = ext4_fread(&local, (char *)data, n);
    return r;
}


/* Read a contiguous file-page window while preserving sparse extents and the
 * block cache's dirty-page authority.  Physically adjacent cold 4 KiB cache
 * pages are merged by bcache_read_bytes_batch() into one VirtIO request. */
int ext4_vn_readpages(vnode_t *vn, uint64_t index,
                             void *data, size_t len)
{
    if (!vn || !vn->fs_data || !data || len == 0)
        return -EINVAL;
    ext4_vnode_priv_t *fp = (ext4_vnode_priv_t *)vn->fs_data;
    if (fp->type == VFS_FT_DIR)
        return -EISDIR;

    char *dst = data;
    uint64_t off = index * PAGE_SIZE;
    uint64_t size = __atomic_load_n(&vn->size, __ATOMIC_ACQUIRE);
    if (off >= size) {
        memset(dst, 0, len);
        return 0;
    }
    size_t n = MIN(size - off, len);

    ext4_fctx_t fc;
    memset(&fc, 0, sizeof(fc));
    fc.sb = fp->sb;
    fc.inode_num = fp->inode_num;
    fc.file_size = size;
    fc.file_off = (size_t)off;
    ext4_inode_t *inode = ext4_fctx_inode(&fc);
    if (!inode)
        return -EIO;

    uint32_t bs = fc.sb->block_size;
    size_t done = 0;
    while (done < n) {
        uint64_t foff = off + done;
        uint32_t lblk = (uint32_t)(foff / bs);
        uint32_t loff = (uint32_t)(foff % bs);
        size_t first = bs - loff;
        if (first > n - done)
            first = n - done;

        uint32_t limit = loff == 0 && first == bs ? (n - done) / bs : 1;
        uint32_t run_blocks;
        uint64_t phys = ext4_block_read_run(&fc, inode, lblk, limit,
                                            &run_blocks);
        if (!phys) {
            memset(dst + done, 0, first);
            done += first;
            continue;
        }

        /* Partial blocks cannot use the aligned batch interface. */
        if (loff != 0 || first != bs) {
            if (bcache_read_bytes(fc.sb->bc, phys * bs + loff,
                                  dst + done, first) < 0)
                return -EIO;
            done += first;
            continue;
        }

        size_t run_bytes = (size_t)run_blocks * bs;
        int r = bcache_read_bytes_batch(fc.sb->bc, phys * bs,
                                        dst + done, run_bytes);
        if (r < 0)
            return r;
        done += run_bytes;
    }
    if (n < len)
        memset(dst + n, 0, len - n);
    return (int)n;
}


int ext4_vn_writepage(vnode_t *vn, uint64_t index,
                             const void *data, size_t len)
{
    if (!vn || !vn->fs_data || !data)
        return -EINVAL;
    ext4_vnode_priv_t *fp = (ext4_vnode_priv_t *)vn->fs_data;
    if (fp->type == VFS_FT_DIR)
        return -EISDIR;

    uint64_t logical_size = vn->size;
    ext4_publish_size(vn, logical_size);
    uint64_t off = index * PAGE_SIZE;
    if (off >= logical_size)
        return 0;
    size_t n = logical_size - (size_t)off;
    if (n > len)
        n = len;

    ext4_fctx_t fc;
    memset(&fc, 0, sizeof(fc));
    fc.sb = fp->sb;
    fc.inode_num = fp->inode_num;
    fc.file_size = logical_size;
    fc.is_dir = (fp->type == VFS_FT_DIR);
    fc.file_off = (size_t)off;

    vfile_t vf;
    memset(&vf, 0, sizeof(vf));
    vf.vnode = vn;
    vf.flags = O_RDWR;
    vf.offset = (size_t)off;
    vf.priv = &fc;

    int r = ext4_fwrite(&vf, (const char *)data, n);
    if (r < 0)
        return r;
    return (size_t)r == n ? 0 : -EIO;
}

int ext4_vn_writepages(vnode_t *vn, uint64_t index,
                       const void *data, size_t len)
{
    if (!vn || !vn->fs_data || !data || len == 0)
        return len == 0 ? 0 : -EINVAL;
    ext4_vnode_priv_t *fp = (ext4_vnode_priv_t *)vn->fs_data;
    if (fp->type == VFS_FT_DIR)
        return -EISDIR;

    uint64_t logical_size = vn->size;
    ext4_publish_size(vn, logical_size);
    uint64_t off = index * PAGE_SIZE;
    if (off >= logical_size)
        return 0;
    size_t n = logical_size - (size_t)off;
    if (n > len)
        n = len;

    ext4_fctx_t fc;
    memset(&fc, 0, sizeof(fc));
    fc.sb = fp->sb;
    fc.inode_num = fp->inode_num;
    fc.file_size = logical_size;
    fc.is_dir = 0;
    fc.file_off = (size_t)off;

    vfile_t vf;
    memset(&vf, 0, sizeof(vf));
    vf.vnode = vn;
    vf.flags = O_RDWR;
    vf.offset = (size_t)off;
    vf.priv = &fc;

    int r = ext4_fwrite(&vf, (const char *)data, n);
    if (r < 0)
        return r;
    return (size_t)r == n ? 0 : -EIO;
}


long ext4_flseek(vfile_t *vf, long offset, int whence) {
    ext4_fctx_t *fc = (ext4_fctx_t *)vf->priv;
    long new_off;
    switch (whence) {
        case SEEK_SET: new_off = offset; break;
        case SEEK_CUR:
            new_off = (long)(fc->is_dir ? fc->dir_off : vf->offset) + offset;
            break;
        case SEEK_END:
            if (vf->vnode && vf->vnode->size > fc->file_size)
                fc->file_size = vf->vnode->size;
            new_off = (long)fc->file_size + offset;
            break;
        default: return -EINVAL;
    }
    if (new_off < 0) return -EINVAL;
    vf->offset   = (size_t)new_off;
    fc->file_off = (size_t)new_off;
    if (fc->is_dir)
        fc->dir_off = (size_t)new_off;
    return new_off;
}


int ext4_freaddir(vfile_t *vf, void *dirp, size_t count) {
    ext4_fctx_t *fc = (ext4_fctx_t *)vf->priv;
    if (!fc->is_dir) return -ENOTDIR;

    ext4_inode_t di;
    if (ext4_read_inode(fc->sb, fc->inode_num, &di) < 0) return -EIO;

    uint32_t bs = fc->sb->block_size;
    uint32_t total_blocks = (fc->file_size + bs - 1) / bs;
    char *out = (char *)dirp;
    size_t total = 0;

    for (uint32_t b = (uint32_t)(fc->dir_off / bs); b < total_blocks; b++) {
        uint64_t p = ext4_block_map(fc->sb, &di, b);
        if (!p) continue;
        char *blk = (char *)kmalloc(bs);
        if (!blk) break;
        if (bcache_read_bytes(fc->sb->bc, p * bs, blk, bs) < 0) { kfree(blk); break; }

        uint32_t start = (b == (uint32_t)(fc->dir_off / bs)) ? (uint32_t)(fc->dir_off % bs) : 0;
        uint32_t off = start;
        while (off < bs) {
            ext4_dir_entry_t *de = (ext4_dir_entry_t *)(blk + off);
            if (ext4_dir_entry_check(de, off, bs, NULL) < 0)
                break;
            size_t next = (size_t)b * bs + off + de->rec_len;
            if (de->inode == 0) {
                off += de->rec_len;
                fc->dir_off = next;
                continue;
            }

            char fname[256];
            size_t nl = de->name_len;
            if (nl > 255) nl = 255;
            memcpy(fname, de->name, nl);
            fname[nl] = '\0';

            size_t reclen = offsetof(vfs_dirent64_t, d_name) + nl + 1;
            reclen = (reclen + 7) & ~7UL;
            if (total + reclen > count) { kfree(blk); goto out; }

            vfs_dirent64_t *dent = (vfs_dirent64_t *)(out + total);
            dent->d_ino    = de->inode;
            dent->d_off    = (int64_t)next;
            dent->d_reclen = (uint16_t)reclen;
            dent->d_type   = (de->file_type == EXT4_FT_DIR) ? DT_DIR :
                             (de->file_type == EXT4_FT_SYMLINK) ? DT_LNK :
                             (de->file_type == EXT4_FT_FIFO) ? DT_FIFO :
                             (de->file_type == EXT4_FT_SOCK) ? DT_SOCK : DT_REG;
            memcpy(dent->d_name, fname, nl + 1);
            total += reclen;

            off += de->rec_len;
            fc->dir_off = next;
        }
        kfree(blk);
    }

out:
    vf->offset = fc->dir_off;
    return (int)total;
}


int ext4_fclose(vfile_t *vf) {
    if (vf && vf->vnode && vf->vnode->fs_data) {
        ext4_vnode_priv_t *fp =
            (ext4_vnode_priv_t *)vf->vnode->fs_data;
        uint32_t previous = __atomic_fetch_sub(&fp->open_count, 1,
                                               __ATOMIC_ACQ_REL);
        if (previous == 1 &&
            __atomic_load_n(&fp->unlinked, __ATOMIC_ACQUIRE))
            page_cache_discard_unlinked(vf->vnode);
    }
    if (vf->priv) { kfree(vf->priv); vf->priv = NULL; }
    return 0;
}


vfile_t *ext4_open_vnode(vnode_t *vn, int flags) {
    if ((vn->mode & S_IFMT) == S_IFIFO) return fifo_open_vnode(vn, flags);
    if ((vn->mode & S_IFMT) == S_IFSOCK) {
#ifdef A20_KERNEL_BUILD
        if (flags & O_PATH) return vfs_open_path(vn, flags);
        task_t *cur = proc_current();
        if (cur) cur->vfs_open_errno = -ENXIO;
#endif
        return NULL;
    }
    ext4_vnode_priv_t *fp = (ext4_vnode_priv_t *)vn->fs_data;
    ext4_fctx_t *fc = (ext4_fctx_t *)kmalloc(sizeof(ext4_fctx_t));
    if (!fc) return NULL;
    memset(fc, 0, sizeof(*fc));
    fc->sb        = fp->sb;
    fc->inode_num = fp->inode_num;
    fc->is_dir    = (fp->type == VFS_FT_DIR);
    /* Vnode publication and size changes already account for the inode and
     * buffered writes. Read the block map only when an operation needs it. */
    fc->file_size = fc->is_dir ?
        __atomic_load_n(&fp->file_size, __ATOMIC_ACQUIRE) :
        __atomic_load_n(&vn->size, __ATOMIC_ACQUIRE);
    fc->file_off  = (flags & O_APPEND) ? fc->file_size : 0;

    vfile_t *vf = vfile_alloc();
    if (!vf) { kfree(fc); return NULL; }
    vf->vnode     = vn;
    vnode_get(vn);
    vf->flags     = flags;
    vf->offset    = fc->file_off;
    vfile_ref_init(vf, 1);
    vf->ops       = &g_ext4_fops;
    vf->priv      = fc;
    __atomic_fetch_add(&fp->open_count, 1, __ATOMIC_RELEASE);
    return vf;
}


/*
 * FS_IOC_GETFLAGS reports the inode's real on-disk i_flags.  SETFLAGS is
 * refused: A20OS enforces none of the FS_* mutation semantics in the write
 * path, so storing the bits would promise behaviour the kernel does not
 * implement.  This matches how fileattr.c reports the syscall form.
 */
static int ext4_ioctl(vfile_t *vf, unsigned long req, void *arg)
{
    ext4_fctx_t *fc = (ext4_fctx_t *)vf->priv;
    if (!fc)
        return -ENOTTY;

    if (req == FS_IOC_GETFLAGS_LP64 || req == FS_IOC_GETFLAGS_ILP32) {
        uint32_t flags;
        if (fc->inode_valid) {
            flags = fc->inode.i_flags;
        } else {
            ext4_inode_t ino;
            if (ext4_read_inode(fc->sb, fc->inode_num, &ino) < 0)
                return -EIO;
            flags = ino.i_flags;
        }
        /* EXT4_EXTENTS_FL is ext4-internal bookkeeping, not a Linux FS_* flag,
         * so it must not leak out through the ABI word. */
        flags &= ~EXT4_EXTENTS_FL;
        long v = (long)flags;
        return copy_to_user(arg, &v, sizeof(v)) < 0 ? -EFAULT : 0;
    }
    if (req == FS_IOC_SETFLAGS_LP64 || req == FS_IOC_SETFLAGS_ILP32)
        return -EOPNOTSUPP;
    return -ENOTTY;
}


vfile_ops_t g_ext4_fops = {
    .read    = ext4_fread,
    .write   = ext4_fwrite,
    .lseek   = ext4_flseek,
    .readdir = ext4_freaddir,
    .ioctl   = ext4_ioctl,
    .close   = ext4_fclose,
};
