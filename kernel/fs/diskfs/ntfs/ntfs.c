/*
 * A20OS — NTFS read/write filesystem
 *
 * Supported:
 *   - Mount (boot sector + $MFT, USA-fixup aware record I/O)
 *   - Directory listing and lookup ($I30 index root + index allocation)
 *   - File read (resident and non-resident $DATA, sparse runs; no compression)
 *   - File write/truncate: resident data, resident->non-resident conversion,
 *     run-list extension through the $Bitmap cluster allocator
 *   - Create / unlink regular files and directories
 *
 * Known limitations (see docs/zh/fs/ntfs.md):
 *   - Compressed / encrypted attributes are rejected on read.
 *   - Index growth appends to the index root or an existing index allocation
 *     block and returns -ENOSPC when neither has room (no B-tree block split).
 */
#include "fs/ntfs.h"
#include "fs/ntfs_internal.h"
#include "fs/ntfs_format.h"

#include "core/consts.h"
#include "core/string.h"
#include "core/klog.h"
#include "core/sync.h"
#include "fs/block_cache.h"
#include "fs/file.h"
#include "mm/slab.h"
#include "proc/proc.h"
#include "sys/usercopy.h"
#define nput32 nf_put32
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Forward declarations                                                */
/* ------------------------------------------------------------------ */

void ntfs_lock(ntfs_sb_t *sb)
{
    if (sb)
        mutex_lock(&sb->lock);
}

void ntfs_unlock(ntfs_sb_t *sb)
{
    if (sb)
        mutex_unlock(&sb->lock);
}


vnode_ops_t g_ntfs_vnode_ops;
vfile_ops_t g_ntfs_fops;

/* ------------------------------------------------------------------ */
/* Byte/VLI helpers come from ntfs_format.h. */
/* ------------------------------------------------------------------ */
/* Low-level I/O                                                       */
/* ------------------------------------------------------------------ */

int ntfs_stream_read(ntfs_sb_t *sb, const ntfs_run_t *runs,
                            uint32_t count, uint64_t size, uint64_t off,
                            void *buf, size_t len)
{
    if (off >= size)
        return 0;
    if (len > size - off)
        len = (size_t)(size - off);
    char *dst = (char *)buf;
    size_t done = 0;
    while (done < len) {
        uint64_t vcn = (off + done) / sb->bytes_per_cluster;
        uint64_t within = (off + done) % sb->bytes_per_cluster;
        uint64_t lcn;
        int r = ntfs_map_vcn(runs, count, vcn, &lcn);
        if (r < 0)
            break;
        size_t chunk = sb->bytes_per_cluster - within;
        if (chunk > len - done)
            chunk = len - done;
        if (r == 0) {
            memset(dst + done, 0, chunk);
        } else if (bcache_read_bytes(sb->bc, lcn * sb->bytes_per_cluster + within,
                                     dst + done, chunk) < 0) {
            break;
        }
        done += chunk;
    }
    return (int)done;
}

int ntfs_stream_write(ntfs_sb_t *sb, const ntfs_run_t *runs,
                             uint32_t count, uint64_t off, const void *buf,
                             size_t len)
{
    const char *src = (const char *)buf;
    size_t done = 0;
    while (done < len) {
        uint64_t vcn = (off + done) / sb->bytes_per_cluster;
        uint64_t within = (off + done) % sb->bytes_per_cluster;
        uint64_t lcn;
        int r = ntfs_map_vcn(runs, count, vcn, &lcn);
        if (r < 0 || r == 0)
            return -1;
        size_t chunk = sb->bytes_per_cluster - within;
        if (chunk > len - done)
            chunk = len - done;
        if (bcache_write_bytes(sb->bc, lcn * sb->bytes_per_cluster + within,
                               src + done, chunk) < 0)
            break;
        done += chunk;
    }
    return (int)done;
}

/* ------------------------------------------------------------------ */
/* USA fixup                                                           */
/* ------------------------------------------------------------------ */

/* Update-sequence entries 1..n describe the ends of sectors 0..n-1. */
int ntfs_record_fixup(uint8_t *buf, uint32_t bytes, uint32_t sector, int writing)
{
    uint16_t off = nget16(buf + 4), count = nget16(buf + 6);
    if (sector < 2 || bytes % sector || count != bytes / sector + 1 ||
        off < 8 || off > sector - 2 || count * 2u > sector - 2 - off)
        return -EIO;
    uint16_t seq = nget16(buf + off);
    if (writing) {
        if (++seq == 0 || seq == 0xffff) seq = 1;
        nput16(buf + off, seq);
    }
    for (uint32_t i = 1; i < count; i++) {
        uint8_t *end = buf + i * sector - 2;
        uint8_t *saved = buf + off + 2 * i;
        if (writing) {
            nput16(saved, nget16(end));
            nput16(end, seq);
        } else {
            if (nget16(end) != seq) return -EIO;
            nput16(end, nget16(saved));
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* $MFT record I/O                                                     */
/* ------------------------------------------------------------------ */

int ntfs_build_mft_runs(ntfs_sb_t *sb, uint8_t *rec0)
{
    uint16_t first_attr = nget16(rec0 + 0x14);
    uint32_t off = first_attr;
    while (off + 16 <= sb->mft_record_size) {
        uint32_t type = nget32(rec0 + off);
        uint32_t alen = nget32(rec0 + off + 4);
        if (type == NTFS_AT_END)
            break;
        if (alen < 24 || off + alen > sb->mft_record_size)
            break;
        if (type == NTFS_AT_DATA && rec0[off + 9] == 0 && rec0[off + 8] == 1) {
            uint16_t run_off = nget16(rec0 + off + 0x20);
            sb->mft_data_size = nget64(rec0 + off + 0x30);
            uint8_t *runp = rec0 + off + run_off;
            ntfs_run_t tmp[512];
            uint32_t cap = 0;
            uint64_t prev_lcn = 0;
            for (;;) {
                uint8_t hdr = *runp++;
                uint8_t ll = hdr & 0x0F, lc = hdr >> 4;
                if (ll == 0 && lc == 0)
                    break;
                if (ll > 8 || lc > 8 || cap >= 512)
                    return -1;
                uint64_t length = 0;
                for (int i = 0; i < ll; i++)
                    length |= (uint64_t)runp[i] << (8 * i);
                runp += ll;
                int64_t delta = 0;
                for (int i = 0; i < lc; i++)
                    delta |= (int64_t)runp[i] << (8 * i);
                runp += lc;
                if (lc == 0)
                    tmp[cap].lcn = 0;
                else {
                    prev_lcn += delta;
                    tmp[cap].lcn = prev_lcn;
                }
                tmp[cap].length = length;
                cap++;
            }
            sb->mft_runs = kmalloc(cap * sizeof(ntfs_run_t));
            if (!sb->mft_runs)
                return -1;
            memcpy(sb->mft_runs, tmp, cap * sizeof(ntfs_run_t));
            sb->mft_run_count = cap;
            return 0;
        }
        off += alen;
    }
    return -1;
}

int ntfs_read_record(ntfs_sb_t *sb, uint64_t index, uint8_t *rec)
{
    memset(rec, 0, sb->mft_record_size);
    uint64_t byte_off = index * sb->mft_record_size;
    uint64_t done = 0;
    while (done < sb->mft_record_size) {
        uint64_t abs = byte_off + done;
        uint64_t vcn = abs / sb->bytes_per_cluster;
        uint64_t off_in = abs % sb->bytes_per_cluster;
        size_t chunk = sb->bytes_per_cluster - off_in;
        if (chunk > sb->mft_record_size - done)
            chunk = sb->mft_record_size - done;
        uint64_t lcn;
        int r = ntfs_map_vcn(sb->mft_runs, sb->mft_run_count, vcn, &lcn);
        if (r < 0)
            return -1;
        if (r > 0 &&
            bcache_read_bytes(sb->bc, lcn * sb->bytes_per_cluster + off_in,
                              rec + done, chunk) < 0)
            return -1;
        /* r == 0: sparse MFT cluster stays zeroed */
        done += chunk;
    }
    if (memcmp(rec, "FILE", 4) != 0)
        return -2; /* readable but uninitialized slot: caller may allocate */
    return ntfs_record_fixup(rec, sb->mft_record_size, sb->bytes_per_sector, 0);
}

int ntfs_write_record(ntfs_sb_t *sb, uint64_t index, uint8_t *rec)
{
    uint8_t *fix = kmalloc(sb->mft_record_size);
    if (!fix)
        return -1;
    memcpy(fix, rec, sb->mft_record_size);
    if (ntfs_record_fixup(fix, sb->mft_record_size, sb->bytes_per_sector, 1) < 0) {
        kfree(fix);
        return -EIO;
    }

    uint64_t byte_off = index * sb->mft_record_size;
    uint64_t done = 0;
    int result = 0;
    while (done < sb->mft_record_size) {
        uint64_t abs = byte_off + done;
        uint64_t vcn = abs / sb->bytes_per_cluster;
        uint64_t off_in = abs % sb->bytes_per_cluster;
        size_t chunk = sb->bytes_per_cluster - off_in;
        if (chunk > sb->mft_record_size - done)
            chunk = sb->mft_record_size - done;
        uint64_t lcn;
        int r = ntfs_map_vcn(sb->mft_runs, sb->mft_run_count, vcn, &lcn);
        if (r <= 0) {
            result = -1;
            break;
        }
        if (bcache_write_bytes(sb->bc, lcn * sb->bytes_per_cluster + off_in,
                               fix + done, chunk) < 0) {
            result = -1;
            break;
        }
        done += chunk;
    }
    /* $MFTMirr duplicates the first four records (or one cluster). */
    uint64_t mirrored = sb->bytes_per_cluster / sb->mft_record_size;
    if (!result && index < (mirrored > 4 ? mirrored : 4)) {
        uint64_t addr = sb->mft_mirror_lcn * sb->bytes_per_cluster + byte_off;
        result = bcache_write_bytes(sb->bc, addr, fix, sb->mft_record_size);
        if (result >= 0) result = 0;
    }
    kfree(fix);
    return result;
}

/* ------------------------------------------------------------------ */
/* Attribute helpers                                                   */
/* ------------------------------------------------------------------ */

uint8_t *ntfs_find_attr(uint8_t *rec, uint64_t rec_size, uint32_t type,
                               int unnamed)
{
    uint16_t first_attr = nget16(rec + 0x14);
    uint32_t off = first_attr;
    while (off + 16 <= rec_size) {
        uint32_t t = nget32(rec + off);
        uint32_t alen = nget32(rec + off + 4);
        if (t == NTFS_AT_END)
            break;
        if (alen < 24 || off + alen > rec_size)
            break;
        if (t == type && (!unnamed || rec[off + 9] == 0))
            return rec + off;
        off += alen;
    }
    return NULL;
}

/* Resize one resident value, retaining subsequent attributes and the end marker. */
int ntfs_resize_resident(uint8_t *rec, uint32_t capacity, uint8_t *attr, uint32_t size)
{
    uint32_t used = nget32(rec + 0x18), pos = (uint32_t)(attr - rec);
    uint32_t old = nget32(attr + 4), voff = nget16(attr + 0x14);
    if (used > capacity || pos > used || old > used - pos || voff > old ||
        nget32(attr + 0x10) > old - voff || voff < NTFS_ATTR_HEADER_RES)
        return -EIO;
    if ((uint64_t)voff + size + 7 > UINT32_MAX) return -ENOSPC;
    uint32_t length = (voff + size + 7) & ~7u;
    if (length > capacity - (used - old)) return -ENOSPC;
    memmove(attr + length, attr + old, used - pos - old);
    nput32(rec + 0x18, used - old + length);
    nput32(attr + 4, length);
    nput32(attr + 0x10, size);
    return 0;
}

int ntfs_parse_runs(uint8_t *attr, uint32_t cap, ntfs_run_t *out,
                           uint32_t *out_count, uint64_t *data_size)
{
    uint16_t run_off = nget16(attr + 0x20);
    *data_size = nget64(attr + 0x30);
    uint8_t *runp = attr + run_off;
    uint32_t c = 0;
    uint64_t prev_lcn = 0;
    for (;;) {
        uint8_t hdr = *runp++;
        uint8_t ll = hdr & 0x0F, lc = hdr >> 4;
        if (ll == 0 && lc == 0)
            break;
        if (ll > 8 || lc > 8 || c >= cap)
            return -1;
        uint64_t length = 0;
        for (int i = 0; i < ll; i++)
            length |= (uint64_t)runp[i] << (8 * i);
        runp += ll;
        int64_t delta = 0;
        for (int i = 0; i < lc; i++)
            delta |= (int64_t)runp[i] << (8 * i);
        runp += lc;
        if (lc == 0)
            out[c].lcn = 0;
        else {
            prev_lcn += delta;
            out[c].lcn = prev_lcn;
        }
        out[c].length = length;
        c++;
    }
    *out_count = c;
    return 0;
}

/* ------------------------------------------------------------------ */
/* $DATA resolution                                                    */
/* ------------------------------------------------------------------ */

int ntfs_resolve_data(ntfs_vnode_priv_t *fp)
{
    uint8_t *rec = kmalloc(fp->sb->mft_record_size);
    if (!rec)
        return -1;
    if (ntfs_read_record(fp->sb, fp->mft_index, rec) < 0) {
        kfree(rec);
        return -1;
    }
    uint8_t *data = ntfs_find_attr(rec, fp->sb->mft_record_size, NTFS_AT_DATA, 1);
    int result = -1;
    if (data) {
        if (data[8] == 0) {
            fp->data_resident = 1;
            /* Record-relative so fread/fwrite/convert can address the
             * value directly; 0x14 itself is attribute-relative. */
            fp->data_res_off = (uint32_t)(data - rec) + nget16(data + 0x14);
            fp->data_res_len = nget32(data + 0x10);
            fp->data_size = fp->data_res_len;
            result = 0;
        } else {
            uint16_t flags = nget16(data + 0x0C);
            if (flags & (NTFS_ATTR_COMPRESSED | NTFS_ATTR_ENCRYPTED)) {
                result = -1;
            } else {
                fp->data_resident = 0;
                if (!fp->runs) {
                    fp->runs = kmalloc(512 * sizeof(ntfs_run_t));
                    if (!fp->runs) {
                        kfree(rec);
                        return -1;
                    }
                }
                if (ntfs_parse_runs(data, 512, fp->runs, &fp->run_count,
                                    &fp->data_size) == 0)
                    result = 0;
            }
        }
    }
    kfree(rec);
    return result;
}

/* ------------------------------------------------------------------ */
/* Run-list encoding lives in ntfs_format.h. */

/* ------------------------------------------------------------------ */
/* $Bitmap cluster allocator                                           */
/* ------------------------------------------------------------------ */

/* Both bitmaps NTFS keeps -- the cluster bitmap and the MFT in-use bitmap --
 * are little-endian bit arrays: a set bit means "in use".  The supported
 * architectures are all little-endian, which the rest of the driver already
 * relies on for every on-disk field. */

static uint64_t ntfs_bit_word(const uint8_t *bm, uint64_t bit)
{
    uint64_t w;
    memcpy(&w, bm + (bit >> 3), sizeof w);
    return w;
}

static int ntfs_bit_test(const uint8_t *bm, uint64_t bit)
{
    return (bm[bit >> 3] >> (bit & 7)) & 1;
}

static void ntfs_bit_set(uint8_t *bm, uint64_t bit, int on)
{
    uint8_t mask = (uint8_t)(1u << (bit & 7));
    if (on)
        bm[bit >> 3] |= mask;
    else
        bm[bit >> 3] &= (uint8_t)~mask;
}

/* First position at or after @base holding @count consecutive free bits.
 * Returns 0 when there is no such run.  Whole words of free bits are accepted
 * 64 at a time; only a word holding a set bit, or one the run ends inside,
 * falls through to per-bit tests. */
static uint64_t ntfs_bit_scan(const uint8_t *bm, uint64_t total_bits,
                                    uint64_t base, uint64_t count)
{
    while (base + count <= total_bits) {
        uint64_t run = 0;
        while (base + run < total_bits) {
            uint64_t bit = base + run;
            if (bit + 64 <= total_bits && run + 64 <= count &&
                ntfs_bit_word(bm, bit) == 0) {
                run += 64;
                continue;
            }
            if (ntfs_bit_test(bm, bit))
                break;
            run++;
            if (run == count)
                break;
        }
        if (run >= count)
            return base;
        base += run + 1;
    }
    return 0;
}

/* Resident $Bitmap.
 *
 * Loading the cluster bitmap costs an MFT record read plus a read of the whole
 * map, and writing it back costs another MFT record read plus a write of the
 * whole map.  The allocator did both per cluster handed out, and then walked
 * the map one bit at a time, so a create or an append cost a fixed number of
 * whole-volume I/Os multiplied by the number of clusters it needed.
 *
 * Lifetime: a slot is claimed by the volume's first allocation and released by
 * ntfs_bmap_release() from ntfs_unmount().  A slot's bytes are only read or
 * written with that volume's sb->lock held, which every allocation and free
 * already takes; the slot table's own lock is held only across pointer
 * bookkeeping, never across disk I/O.  A volume that finds no free slot uses
 * the uncached path, so running out of slots costs speed and not correctness.
 */
#define NTFS_BMAP_SLOTS 4

typedef struct ntfs_bmap_slot {
    ntfs_sb_t *sb;      /* owning volume, NULL when the slot is free */
    uint8_t   *data;    /* resident bitmap; NULL until first use */
    uint64_t   size;
    int        dirty;   /* changed in memory and not yet written back */
} ntfs_bmap_slot_t;

static ntfs_bmap_slot_t g_bmap_slot[NTFS_BMAP_SLOTS];
static spinlock_t g_bmap_slot_lock = SPINLOCK_INIT;


static ntfs_bmap_slot_t *ntfs_bmap_claim(ntfs_sb_t *sb)
{
    ntfs_bmap_slot_t *s = NULL;
    uint64_t flags = spin_lock_irqsave(&g_bmap_slot_lock);
    for (int i = 0; i < NTFS_BMAP_SLOTS; i++)
        if (g_bmap_slot[i].sb == sb) {
            s = &g_bmap_slot[i];
            break;
        }
    if (!s)
        for (int i = 0; i < NTFS_BMAP_SLOTS; i++)
            if (!g_bmap_slot[i].sb) {
                g_bmap_slot[i].sb = sb;
                s = &g_bmap_slot[i];
                break;
            }
    spin_unlock_irqrestore(&g_bmap_slot_lock, flags);
    return s;
}


static int ntfs_bmap_flush(ntfs_bmap_slot_t *s)
{
    if (!s->data || !s->dirty)
        return 0;
    int r = ntfs_save_bmap(s->sb, s->data, s->size);
    if (r == 0)
        s->dirty = 0;
    return r;
}


/* Make @s hold @sb's $Bitmap.  The slot invariant is that resident bytes always
 * belong to the volume the slot is claimed for, so no foreign state is lost
 * here.  Returns 0 once the bytes are in memory. */
static int ntfs_bmap_resident(ntfs_bmap_slot_t *s, ntfs_sb_t *sb)
{
    if (s->data)
        return 0;
    uint8_t *data = NULL;
    uint64_t size = 0;
    if (ntfs_load_bmap(sb, &data, &size) < 0 || size == 0) {
        kfree(data);
        return -1;
    }
    s->data = data;
    s->size = size;
    s->dirty = 0;
    return 0;
}


/* Called from ntfs_unmount(), which only runs once the mount's last user is
 * gone, so no allocation or free can still be reaching the slot.  The bitmap
 * goes to the volume before the slot is freed. */
static void ntfs_bmap_release(ntfs_sb_t *sb)
{
    ntfs_bmap_slot_t *s = NULL;
    uint64_t flags = spin_lock_irqsave(&g_bmap_slot_lock);
    for (int i = 0; i < NTFS_BMAP_SLOTS; i++)
        if (g_bmap_slot[i].sb == sb) {
            s = &g_bmap_slot[i];
            break;
        }
    spin_unlock_irqrestore(&g_bmap_slot_lock, flags);
    if (!s)
        return;

    ntfs_bmap_flush(s);
    uint8_t *data = s->data;
    flags = spin_lock_irqsave(&g_bmap_slot_lock);
    s->sb = NULL;
    s->data = NULL;
    s->size = 0;
    s->dirty = 0;
    spin_unlock_irqrestore(&g_bmap_slot_lock, flags);
    kfree(data);
}


/* Copy the $Bitmap file's $DATA into *out (freshly allocated). */
int ntfs_load_bmap(ntfs_sb_t *sb, uint8_t **out, uint64_t *out_size)
{
    uint8_t *rec = kmalloc(sb->mft_record_size);
    if (!rec)
        return -1;
    if (ntfs_read_record(sb, NTFS_MFT_REC_BITMAP, rec) < 0) {
        kfree(rec);
        return -1;
    }
    uint8_t *attr = ntfs_find_attr(rec, sb->mft_record_size, NTFS_AT_DATA, 0);
    int result = -1;
    if (attr) {
        if (attr[8] == 0) {
            uint32_t vlen = nget32(attr + 0x10);
            uint16_t voff = nget16(attr + 0x14);
            uint8_t *data = kmalloc(vlen);
            if (data) {
                memcpy(data, attr + voff, vlen);
                *out = data;
                *out_size = vlen;
                result = 0;
            }
        } else {
            ntfs_run_t runs[1024];
            uint32_t count;
            uint64_t size;
            if (ntfs_parse_runs(attr, 1024, runs, &count, &size) == 0) {
                uint8_t *data = kmalloc(size);
                if (data) {
                    memset(data, 0, size);
                    if (ntfs_stream_read(sb, runs, count, size, 0, data, size) >= 0) {
                        *out = data;
                        *out_size = size;
                        result = 0;
                    } else {
                        kfree(data);
                    }
                }
            }
        }
    }
    kfree(rec);
    return result;
}

/* Write *data back into the $Bitmap file's $DATA. */
int ntfs_save_bmap(ntfs_sb_t *sb, uint8_t *data, uint64_t size)
{
    uint8_t *rec = kmalloc(sb->mft_record_size);
    if (!rec)
        return -1;
    if (ntfs_read_record(sb, NTFS_MFT_REC_BITMAP, rec) < 0) {
        kfree(rec);
        return -1;
    }
    uint8_t *attr = ntfs_find_attr(rec, sb->mft_record_size, NTFS_AT_DATA, 0);
    int result = -1;
    if (attr) {
        if (attr[8] == 0) {
            uint32_t vlen = nget32(attr + 0x10);
            uint16_t voff = nget16(attr + 0x14);
            if (vlen >= size) {
                memcpy(attr + voff, data, size);
                result = ntfs_write_record(sb, NTFS_MFT_REC_BITMAP, rec);
            }
        } else {
            ntfs_run_t runs[1024];
            uint32_t count;
            uint64_t size_;
            if (ntfs_parse_runs(attr, 1024, runs, &count, &size_) == 0)
                result = ntfs_stream_write(sb, runs, count, 0, data, size);
        }
    }
    kfree(rec);
    return result;
}

uint64_t ntfs_alloc_clusters(ntfs_sb_t *sb, uint64_t count)
{
    ntfs_bmap_slot_t *slot = ntfs_bmap_claim(sb);
    if (slot && ntfs_bmap_resident(slot, sb) == 0) {
        uint64_t total_bits = slot->size * 8;
        if (total_bits > sb->total_clusters)
            total_bits = sb->total_clusters;
        uint64_t found = ntfs_bit_scan(slot->data, total_bits, 0, count);
        if (found) {
            for (uint64_t i = 0; i < count; i++)
                ntfs_bit_set(slot->data, found + i, 1);
            slot->dirty = 1;
            /* A writeback that fails leaves the bits set in memory: the run
             * is then skipped rather than handed out twice, which is the only
             * safe reading of a bitmap that is not the one on the volume. */
            if (ntfs_bmap_flush(slot) < 0)
                return 0;
        }
        return found;
    }

    /* No slot available, or the bitmap would not read: read, use and write it
     * back for this one allocation. */
    uint8_t *bm = NULL;
    uint64_t bm_size = 0;
    if (ntfs_load_bmap(sb, &bm, &bm_size) < 0 || bm_size == 0) {
        kfree(bm);
        return 0;
    }
    uint64_t total_bits = bm_size * 8;
    if (total_bits > sb->total_clusters)
        total_bits = sb->total_clusters;
    uint64_t found = ntfs_bit_scan(bm, total_bits, 0, count);
    if (found) {
        for (uint64_t i = 0; i < count; i++)
            ntfs_bit_set(bm, found + i, 1);
        if (ntfs_save_bmap(sb, bm, bm_size) < 0)
            found = 0;
    }
    kfree(bm);
    return found;
}

void ntfs_free_clusters(ntfs_sb_t *sb, uint64_t lcn, uint64_t count)
{
    ntfs_bmap_slot_t *slot = ntfs_bmap_claim(sb);
    if (slot && ntfs_bmap_resident(slot, sb) == 0) {
        for (uint64_t i = 0; i < count; i++) {
            uint64_t c = lcn + i;
            if (c >= slot->size * 8)
                break;
            ntfs_bit_set(slot->data, c, 0);
        }
        slot->dirty = 1;
        ntfs_bmap_flush(slot);
        return;
    }

    uint8_t *bm = NULL;
    uint64_t bm_size = 0;
    if (ntfs_load_bmap(sb, &bm, &bm_size) < 0) {
        kfree(bm);
        return;
    }
    for (uint64_t i = 0; i < count; i++) {
        uint64_t c = lcn + i;
        if (c >= bm_size * 8)
            break;
        ntfs_bit_set(bm, c, 0);
    }
    ntfs_save_bmap(sb, bm, bm_size);
    kfree(bm);
}

/* ------------------------------------------------------------------ */
/* MFT record allocation / freeing                                     */
/* ------------------------------------------------------------------ */

/* The MFT in-use bitmap is the unnamed $BITMAP of MFT record 0: one bit per
 * record, set while the record is in use.  mkntfs writes it, so it is normally
 * non-resident.  A read that does not produce the whole map is a failure rather
 * than a partial answer: a short map would name records as free that the
 * volume has no room for. */
static int ntfs_mft_bitmap_read(ntfs_sb_t *sb, uint8_t **out, uint64_t *out_size)
{
    uint8_t *rec = kmalloc(sb->mft_record_size);
    if (!rec)
        return -1;
    int result = -1;
    if (ntfs_read_record(sb, 0, rec) == 0) {
        uint8_t *attr = ntfs_find_attr(rec, sb->mft_record_size,
                                       NTFS_AT_BITMAP, 1);
        if (attr && attr[8] == 0) {
            uint32_t vlen = nget32(attr + 0x10);
            uint16_t voff = nget16(attr + 0x14);
            if (vlen && voff + vlen <= sb->mft_record_size) {
                uint8_t *data = kmalloc(vlen);
                if (data) {
                    memcpy(data, attr + voff, vlen);
                    *out = data;
                    *out_size = vlen;
                    result = 0;
                }
            }
        } else if (attr) {
            ntfs_run_t runs[1024];
            uint32_t count;
            uint64_t size;
            if (ntfs_parse_runs(attr, 1024, runs, &count, &size) == 0 && size) {
                uint8_t *data = kmalloc(size);
                if (data) {
                    memset(data, 0, size);
                    if (ntfs_stream_read(sb, runs, count, size, 0, data,
                                         size) >= 0) {
                        *out = data;
                        *out_size = size;
                        result = 0;
                    } else {
                        kfree(data);
                    }
                }
            }
        }
    }
    kfree(rec);
    return result;
}


/* Mirror one record's in-use flag into the bitmap.  Best effort by design: a
 * record is in use or free according to its own flag, and the bitmap only has
 * to be right often enough to save the scan, so a volume whose map cannot be
 * updated loses speed and nothing else. */
int ntfs_mft_bitmap_set(ntfs_sb_t *sb, uint64_t index, int in_use)
{
    uint8_t *rec = kmalloc(sb->mft_record_size);
    if (!rec) return -ENOMEM;
    int rc = -EIO;
    uint64_t off = index / 8;
    if (ntfs_read_record(sb, 0, rec)) goto out;
    uint8_t *attr = ntfs_find_attr(rec, sb->mft_record_size, NTFS_AT_BITMAP, 1);
    if (!attr) goto out;
    if (!attr[8]) {
        uint32_t pos = nget16(attr + 0x14), size = nget32(attr + 0x10);
        if (off >= size || pos > nget32(attr + 4) || size > nget32(attr + 4) - pos)
            goto out;
        ntfs_bit_set(attr + pos, index, in_use);
        rc = ntfs_write_record(sb, 0, rec);
    } else {
        ntfs_run_t *runs = kmalloc(1024 * sizeof(*runs));
        if (!runs) { rc = -ENOMEM; goto out; }
        uint64_t size;
        uint32_t count;
        uint8_t byte;
        if (!ntfs_parse_runs(attr, 1024, runs, &count, &size) && off < size &&
            ntfs_stream_read(sb, runs, count, size, off, &byte, 1) == 1) {
            ntfs_bit_set(&byte, index & 7, in_use);
            if (ntfs_stream_write(sb, runs, count, off, &byte, 1) == 1) rc = 0;
        }
        kfree(runs);
    }
out:
    kfree(rec);
    return rc;
}

/* First-fit from @start, reading one MFT record per candidate slot.  This is
 * the authority on whether a record is free; the bitmap below only chooses
 * where to start looking, because it and the per-record in-use flags are two
 * copies of the same fact that a half-completed update can leave disagreeing. */
static int64_t ntfs_find_free_record_scan(ntfs_sb_t *sb, uint64_t start)
{
    uint8_t *rec = kmalloc(sb->mft_record_size);
    if (!rec)
        return -1;
    uint64_t max_records = sb->mft_data_size / sb->mft_record_size;
    for (uint64_t i = start; i < max_records; i++) {
        int r = ntfs_read_record(sb, i, rec);
        if (r == -2) {
            /* Zeroed/uninitialized MFT slot inside the allocated $MFT
             * range: never used, hand it out. */
            kfree(rec);
            return (int64_t)i;
        }
        if (r < 0)
            continue;
        if (!(nget16(rec + 0x16) & NTFS_REC_IN_USE)) {
            kfree(rec);
            return (int64_t)i;
        }
    }
    kfree(rec);
    return -1;
}


/* mkntfs initializes only the system records on an empty volume. Add a
 * batch of FILE records within the range described by the existing bitmap. */
static int64_t ntfs_extend_mft(ntfs_sb_t *sb, uint64_t bitmap_slots)
{
    uint32_t rs = sb->mft_record_size, cs = sb->bytes_per_cluster;
    uint64_t first = sb->mft_data_size / rs;
    if (first >= bitmap_slots || first > UINT32_MAX - 16 || sb->mft_data_size % rs)
        return -ENOSPC;
    uint64_t last = first + 16 < bitmap_slots ? first + 16 : bitmap_slots;
    uint64_t end = last * rs;
    uint32_t nr = sb->mft_run_count;
    if (nr >= 512) return -ENOSPC;
    uint8_t *rec = kmalloc(rs), *empty = kcalloc(1, rs), *encoded = kmalloc(rs);
    ntfs_run_t *runs = kmalloc((nr + 1) * sizeof(*runs));
    int64_t rc = -ENOMEM;
    uint64_t allocated = 0, extra = 0;
    if (!rec || !empty || !encoded || !runs) goto out;
    rc = -EIO;
    if (ntfs_read_record(sb, 0, rec)) goto out;
    uint8_t *attr = ntfs_find_attr(rec, rs, NTFS_AT_DATA, 1);
    if (!attr || attr[8] != 1 || nget16(attr + 12) || nget64(attr + 16)) goto out;
    uint64_t capacity = nget64(attr + 40);
    if (capacity < sb->mft_data_size || capacity % cs) goto out;
    memcpy(runs, sb->mft_runs, nr * sizeof(*runs));
    if (end > capacity) {
        extra = (end - capacity + cs - 1) / cs;
        allocated = ntfs_alloc_clusters(sb, extra);
        if (!allocated) { rc = -ENOSPC; goto out; }
        runs[nr++] = (ntfs_run_t){.lcn = allocated, .length = extra};
        uint32_t roff = nget16(attr + 32), used = nget32(rec + 24);
        uint32_t old = nget32(attr + 4), pos = (uint32_t)(attr - rec);
        int elen = ntfs_encode_runs(encoded, rs, runs, nr);
        if (elen <= 0 || roff < 64 || roff > old || pos + old > used || used > rs) goto out;
        uint32_t size = (roff + elen + 7) & ~7u;
        if (size > rs - (used - old)) { rc = -ENOSPC; goto out; }
        memmove(attr + size, attr + old, used - pos - old);
        memcpy(attr + roff, encoded, elen);
        nput32(rec + 24, used - old + size);
        nput32(attr + 4, size);
        capacity += extra * cs;
        nput64(attr + 24, capacity / cs - 1);
        nput64(attr + 40, capacity);
    }
    nput64(attr + 48, end);
    nput64(attr + 56, end);

    uint16_t count = rs / sb->bytes_per_sector + 1;
    uint16_t attrs = (0x30 + 2 * count + 7) & ~7u;
    if (attrs + 8u > rs) goto out;
    for (uint64_t n = first; n < last; n++) {
        memset(empty, 0, rs);
        memcpy(empty, "FILE", 4);
        nput16(empty + 4, 0x30);
        nput16(empty + 6, count);
        nput16(empty + 0x10, 1);
        nput16(empty + 0x14, attrs);
        nput32(empty + 0x18, attrs + 8);
        nput32(empty + 0x1c, rs);
        nput32(empty + 0x2c, n);
        nput32(empty + attrs, NTFS_AT_END);
        if (ntfs_record_fixup(empty, rs, sb->bytes_per_sector, 1) ||
            ntfs_stream_write(sb, runs, nr, n * rs, empty, rs) != (int)rs) goto out;
    }
    if (bcache_sync_checked(sb->bc)) goto out;
    /* Once the mapping may be visible, its clusters must stay reserved. */
    allocated = 0;
    if (ntfs_write_record(sb, 0, rec) || bcache_sync_checked(sb->bc)) goto out;
    kfree(sb->mft_runs);
    sb->mft_runs = runs;
    runs = NULL;
    sb->mft_run_count = nr;
    sb->mft_data_size = end;
    rc = first;
out:
    if (allocated) ntfs_free_clusters(sb, allocated, extra);
    kfree(runs);
    kfree(encoded);
    kfree(empty);
    kfree(rec);
    return rc;
}

/* Find a free MFT record index (first-fit from @start).
 *
 * Reading every record from @start upwards costs one MFT record read per slot,
 * so a volume with many files turned every create into an O(#inodes) read
 * storm.  The in-use bitmap names the first free slot, so the scan starts
 * there instead.  The bitmap is only a hint: the candidate is confirmed by
 * reading its record, and any disagreement -- map missing, unreadable, or out
 * of step with the flags it mirrors -- falls back to the full scan, which
 * returns the same index the original always returned. */
int64_t ntfs_find_free_record(ntfs_sb_t *sb, uint64_t start)
{
    uint8_t *bm = NULL;
    uint64_t bm_size = 0;

    if (ntfs_mft_bitmap_read(sb, &bm, &bm_size) == 0) {
        uint64_t max_records = sb->mft_data_size / sb->mft_record_size;
        uint64_t total_bits = bm_size * 8;
        if (total_bits > max_records)
            total_bits = max_records;
        if (start < total_bits) {
            /* Record 0 always holds $MFT itself, so a zero return means "no
             * free bit at or after start" rather than "free at record 0". */
            uint64_t bit = ntfs_bit_scan(bm, total_bits, start, 1);
            if (bit && bit < max_records) {
                uint8_t *rec = kmalloc(sb->mft_record_size);
                if (rec) {
                    int r = ntfs_read_record(sb, bit, rec);
                    /* -2 is an uninitialised slot inside the allocated $MFT
                     * range: never written, so free. */
                    if (r == -2 ||
                        (r == 0 && !(nget16(rec + 0x16) & NTFS_REC_IN_USE))) {
                        kfree(rec);
                        kfree(bm);
                        return (int64_t)bit;
                    }
                    kfree(rec);
                }
            }
        }
    }
    kfree(bm);

    int64_t slot = ntfs_find_free_record_scan(sb, start);
    return slot >= 0 ? slot : ntfs_extend_mft(sb, bm_size * 8);
}


void ntfs_free_mft_record(ntfs_sb_t *sb, uint64_t index)
{
    uint8_t *rec = kmalloc(sb->mft_record_size);
    if (!rec)
        return;
    if (ntfs_read_record(sb, index, rec) == 0) {
        nput16(rec + 0x16, nget16(rec + 0x16) & ~(uint16_t)NTFS_REC_IN_USE);
        uint16_t seq = nget16(rec + 0x10) + 1;
        nput16(rec + 0x10, seq ? seq : 1);
        if (!ntfs_write_record(sb, index, rec))
            ntfs_mft_bitmap_set(sb, index, 0);
    }
    kfree(rec);
}

/* ------------------------------------------------------------------ */
/* $FILE_NAME attribute building                                       */
/* ------------------------------------------------------------------ */

/* Build a full resident $FILE_NAME attribute (header + value) into out.
 * Returns total length. */

/* ------------------------------------------------------------------ */
/* Index (directory) support                                           */
/* ------------------------------------------------------------------ */

/* Iterate the entries of an in-memory index node. */

/* Extract name/is_dir/ref/size from an index entry.  Returns 1 on success. */


/* Load all directory entries into a freshly allocated array. */

/* ------------------------------------------------------------------ */
/* Index entry insertion / removal                                     */
/* ------------------------------------------------------------------ */

/* Build an index entry (without sub-node) into buf. */

/* Insert a new entry into a directory's index (root first, then blocks).
 * Returns 0 on success. */

/* Remove an entry by name from a directory's index (root + blocks). */

/* ------------------------------------------------------------------ */
/* $DATA manipulation (write path)                                     */
/* ------------------------------------------------------------------ */

/* Ensure the file's $DATA covers [off, off+len).  Grows non-resident runs
 * and writes the updated MFT record back.  Called with fp->runs resolved. */

/* Convert a resident $DATA attribute into a non-resident one and allocate
 * clusters for the initial data. */

/* ------------------------------------------------------------------ */
/* vnode lifecycle                                                     */
/* ------------------------------------------------------------------ */




/* ------------------------------------------------------------------ */
/* vnode ops: lookup / stat / create / mkdir / unlink / rmdir          */
/* ------------------------------------------------------------------ */




/* Update the $FILE_NAME size fields in a file's record after size changes. */

/* Rewrite a record's resident $FILE_NAME attribute with a new parent
 * reference and name (used by rename).  The attribute may change length, so
 * the attributes that follow are shifted and the record's used-size is
 * updated.  On-disk state is only touched once the new layout is fully
 * staged in memory. */

/* Create a new MFT record for a file/dir and register it in dir's index. */





/* vnode_ops: rename (file or directory)
 * Steps, all under sb->lock so no other mutation can interleave:
 *   1. resolve the source child and look for a target of the same name;
 *   2. remove the old directory entry;
 *   3. rewrite the child's $FILE_NAME attribute (new parent ref + new name);
 *   4. insert the child into the new directory index.
 * If step 3 or 4 fails, the old entry is restored so the name is never
 * silently lost.  Directory moves repoint the cached vnode's parent. */
/* ------------------------------------------------------------------ */




/* ------------------------------------------------------------------ */
/* vfile ops                                                           */
/* ------------------------------------------------------------------ */







/* ------------------------------------------------------------------ */
/* Common write helper (used by fwrite and writepage)                  */
/* ------------------------------------------------------------------ */


/* ------------------------------------------------------------------ */
/* vnode / vfile op tables                                             */
/* ------------------------------------------------------------------ */

vnode_ops_t g_ntfs_vnode_ops = {
    .lookup   = ntfs_lookup,
    .create   = ntfs_vn_create,
    .mkdir    = ntfs_vn_mkdir,
    .unlink   = ntfs_vn_unlink,
    .rmdir    = ntfs_vn_rmdir,
    .rename   = ntfs_vn_rename,
    .stat     = ntfs_stat,
    .statfs   = ntfs_statfs,
    .truncate = ntfs_vn_truncate,
    .readpage = ntfs_vn_readpage,
    .writepage = ntfs_vn_writepage,
    .open     = ntfs_open_vnode,
    .release  = ntfs_release_vn,
};

vfile_ops_t g_ntfs_fops = {
    .read    = ntfs_fread,
    .write   = ntfs_fwrite,
    .lseek   = ntfs_flseek,
    .readdir = ntfs_freaddir,
    .close   = ntfs_fclose,
};

/* ------------------------------------------------------------------ */
/* Mount / unmount                                                     */
/* ------------------------------------------------------------------ */

vnode_t *ntfs_mount(struct bcache *bc)
{
    if (!bc)
        return NULL;

    ntfs_sb_t *sb = (ntfs_sb_t *)kmalloc(sizeof(ntfs_sb_t));
    if (!sb)
        return NULL;
    memset(sb, 0, sizeof(*sb));
    mutex_init(&sb->lock);
    sb->bc = bc;

    /* Boot sector. */
    uint8_t boot[512];
    if (bcache_read_bytes(bc, 0, boot, 512) < 0) {
        kfree(sb);
        return NULL;
    }
    if (memcmp(boot + 3, "NTFS    ", 8) != 0) {
        kfree(sb);
        return NULL;
    }
    sb->bytes_per_sector = nget16(boot + 0x0B);
    sb->sectors_per_cluster = boot[0x0D];
    sb->mft_mirror_lcn = nget64(boot + 0x38);
    sb->mft_lcn = nget64(boot + 0x30);
    if (sb->bytes_per_sector == 0 || sb->sectors_per_cluster == 0 ||
        sb->mft_lcn == 0) {
        kfree(sb);
        return NULL;
    }
    sb->total_clusters = nget64(boot + 0x28) / sb->sectors_per_cluster;
    if (!sb->mft_mirror_lcn || sb->mft_mirror_lcn >= sb->total_clusters) {
        kfree(sb);
        return NULL;
    }
    sb->bytes_per_cluster = (uint64_t)sb->bytes_per_sector *
                            sb->sectors_per_cluster;

    int8_t cpf = (int8_t)boot[0x40];
    if (cpf > 0)
        sb->mft_record_size = (uint64_t)cpf * sb->bytes_per_cluster;
    else
        sb->mft_record_size = 1ULL << (-cpf);
    int8_t cpi = (int8_t)boot[0x44];
    if (cpi > 0)
        sb->index_record_size = (uint64_t)cpi * sb->bytes_per_cluster;
    else
        sb->index_record_size = 1ULL << (-cpi);
    if (sb->mft_record_size < 1024 || sb->mft_record_size > 4096 ||
        sb->index_record_size < 512) {
        kfree(sb);
        return NULL;
    }

    /* Read MFT record 0 directly (it starts at mft_lcn). */
    uint8_t *rec0 = kmalloc(sb->mft_record_size);
    if (!rec0) {
        kfree(sb);
        return NULL;
    }
    memset(rec0, 0, sb->mft_record_size);
    uint64_t rec0_clusters = (sb->mft_record_size + sb->bytes_per_cluster - 1) /
                             sb->bytes_per_cluster;
    for (uint64_t i = 0; i < rec0_clusters; i++) {
        size_t chunk = sb->mft_record_size - i * sb->bytes_per_cluster;
        if (chunk > sb->bytes_per_cluster)
            chunk = sb->bytes_per_cluster;
        if (bcache_read_bytes(bc, (sb->mft_lcn + i) * sb->bytes_per_cluster,
                              rec0 + i * sb->bytes_per_cluster, chunk) < 0) {
            kfree(rec0);
            kfree(sb);
            return NULL;
        }
    }
    if (memcmp(rec0, "FILE", 4) != 0) {
        kfree(rec0);
        kfree(sb);
        return NULL;
    }
    if (ntfs_record_fixup(rec0, sb->mft_record_size, sb->bytes_per_sector, 0) < 0 ||
        ntfs_build_mft_runs(sb, rec0) < 0) {
        kfree(rec0);
        kfree(sb);
        return NULL;
    }
    kfree(rec0);

    /* Root directory (record 5). */
    uint8_t *rec_root = kmalloc(sb->mft_record_size);
    if (!rec_root) {
        kfree(sb->mft_runs);
        kfree(sb);
        return NULL;
    }
    if (ntfs_read_record(sb, NTFS_MFT_REC_ROOT, rec_root) < 0) {
        kfree(rec_root);
        kfree(sb->mft_runs);
        kfree(sb);
        return NULL;
    }
    uint32_t root_flags = nget16(rec_root + 0x16);
    uint32_t root_seq = nget16(rec_root + 0x10);
    kfree(rec_root);

    vnode_t *root = ntfs_make_vnode(sb, NTFS_MFT_REC_ROOT, root_seq,
                                    (root_flags & NTFS_REC_IS_DIR) != 0, NULL);
    if (!root) {
        kfree(sb->mft_runs);
        kfree(sb);
        return NULL;
    }
    root->parent = root;

    klog_event(KLOG_DEBUG, "NTFS", "Mounted: bps=%u spc=%u cluster=%lluB rec=%lluB idx=%lluB\n",
               sb->bytes_per_sector, sb->sectors_per_cluster,
               (unsigned long long)sb->bytes_per_cluster,
               (unsigned long long)sb->mft_record_size,
               (unsigned long long)sb->index_record_size);
    return root;
}

void ntfs_unmount(vnode_t *root)
{
    if (!root || !root->fs_data)
        return;
    ntfs_vnode_priv_t *fp = (ntfs_vnode_priv_t *)root->fs_data;
    ntfs_sb_t *sb = fp->sb;
    /* Write the resident cluster bitmap out before sb goes away; there is no
     * later moment at which a dirty copy could reach the volume. */
    ntfs_bmap_release(sb);
    bcache_sync(sb->bc);
    if (sb->mft_runs)
        kfree(sb->mft_runs);
    kfree(sb);
    root->fs_data = NULL;
}
