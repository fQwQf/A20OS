#include "fs/ntfs.h"
#include "fs/ntfs_format.h"
#include "fs/ntfs_internal.h"
#include "core/consts.h"
#include "core/string.h"
#include "core/klog.h"
#include "core/sync.h"
#include "fs/block_cache.h"
#include "fs/file.h"
#include "mm/slab.h"
#include "proc/proc.h"
#include "sys/usercopy.h"

/* NTFS index: $I30 B-tree directory machinery. */

/* A directory index key contains the FILE_NAME value directly; only the
 * copy in the file's MFT record carries a resident attribute header. */
static int ntfs_file_name_value(uint8_t *v, size_t cap, uint64_t parent,
                                const char *name, int dir, uint64_t size)
{
    size_t n = strlen(name);
    if (!n || n > 255 || 0x42 + n * 2 > cap) return -ENAMETOOLONG;
    memset(v, 0, 0x42 + n * 2);
    nput64(v, parent);
    nput64(v + 0x28, (size + 7) & ~7ULL);
    nput64(v + 0x30, size);
    nput32(v + 0x38, dir ? NTFS_FILE_NAME_DIR : 0);
    v[0x40] = n;
    v[0x41] = NTFS_FILE_NAME_POSIX;
    for (size_t i = 0; i < n; i++) {
        if ((uint8_t)name[i] > 127) return -EOPNOTSUPP;
        nput16(v + 0x42 + 2 * i, name[i]);
    }
    return 0x42 + n * 2;
}

int ntfs_build_file_name_attr(uint8_t *out, size_t cap, uint64_t parent,
                              const char *name, int dir, uint64_t size)
{
    if (cap < NTFS_ATTR_HEADER_RES) return -ENOSPC;
    int n = ntfs_file_name_value(out + NTFS_ATTR_HEADER_RES, cap - NTFS_ATTR_HEADER_RES,
                                 parent, name, dir, size);
    if (n < 0) return n;
    size_t raw = NTFS_ATTR_HEADER_RES + n, total = (raw + 7) & ~(size_t)7;
    if (total > cap) return -ENOSPC;
    memset(out, 0, NTFS_ATTR_HEADER_RES);
    memset(out + raw, 0, total - raw);
    nput32(out, NTFS_AT_FILE_NAME);
    nput32(out + 4, total);
    nput16(out + 0x0e, 2);
    nput32(out + 0x10, n);
    nput16(out + 0x14, NTFS_ATTR_HEADER_RES);
    out[0x16] = 1; /* indexed */
    return total;
}

void ntfs_walk_node(const uint8_t *node, uint32_t node_size,
                           ntfs_entry_visit visit, void *ctx)
{
    if (node_size < 16)
        return;
    uint32_t off = nget32(node + 0);
    uint32_t total = nget32(node + 4);
    if (off == 0 || off >= node_size || total == 0 || total > node_size)
        return;
    while (off + 16 <= total) {
        const uint8_t *e = node + off;
        uint16_t elen = nget16(e + 8);
        uint16_t flags = nget16(e + 12);
        if (elen < 16 || off + elen > total)
            break;
        if (visit(e, elen, flags, ctx) < 0)
            return;
        if (flags & NTFS_IDX_ENTRY_LAST)
            break;
        off += elen;
    }
}


int ntfs_entry_info(const uint8_t *e, uint16_t elen, char *name,
                           size_t name_cap, int *is_dir, uint64_t *ref,
                           uint64_t *size)
{
    if (elen < 16 || !name_cap) return 0;
    size_t key_len = nget16(e + 10);
    const uint8_t *v = e + 16;
    if (key_len > (size_t)elen - 16 || key_len < 0x42) return 0;
    size_t name_off = 0x42;
    uint32_t dir_flag = NTFS_FILE_NAME_DIR;
    /* Read keys written by the earlier A20OS driver as well. */
    if (key_len >= NTFS_ATTR_HEADER_RES + 0x42 && nget32(v) == NTFS_AT_FILE_NAME &&
        nget32(v + 4) == key_len && nget16(v + 0x14) == NTFS_ATTR_HEADER_RES) {
        v += NTFS_ATTR_HEADER_RES;
        key_len -= NTFS_ATTR_HEADER_RES;
        name_off = 0x3e;
        dir_flag = NTFS_REC_IS_DIR;
    }
    uint8_t nlen = v[name_off - 2];
    if (!nlen || (size_t)nlen * 2 > key_len - name_off) return 0;
    size_t out = 0;
    for (int i = 0; i < nlen; i++) {
        uint16_t cu = (uint16_t)(v[name_off + 2 * i] | (v[name_off + 2 * i + 1] << 8));
        if (cu > 0x7F)
            cu = '?';
        if (out + 1 < name_cap)
            name[out++] = (char)cu;
    }
    name[out] = '\0';
    *is_dir = (nget32(v + 0x38) & dir_flag) != 0;
    *ref = nget64(e);
    *size = nget64(v + 0x30);
    return 1;
}


int ntfs_collect_entry(const uint8_t *e, uint16_t elen, uint16_t flags,
                              void *ctx)
{
    ntfs_collect_ctx_t *c = (ntfs_collect_ctx_t *)ctx;
    (void)elen;
    if ((flags & NTFS_IDX_ENTRY_LAST) || (e[0] == 0 && e[1] == 0 && e[2] == 0))
        return 0;
    if (!c->entries) {
        /* Counting pass: validate the entry so the fill pass gets an
         * upper bound, without needing a destination array yet. */
        char scratch[4];
        int is_dir;
        uint64_t ref, size;
        if (ntfs_entry_info(e, elen, scratch, sizeof(scratch), &is_dir,
                            &ref, &size))
            (*c->count)++;
        return 0;
    }
    if (*c->count >= c->max)
        return 0;
    ntfs_dir_entry_t *d = &c->entries[*c->count];
    if (ntfs_entry_info(e, elen, d->name, sizeof(d->name), &d->is_dir,
                        &d->ref, &d->size)) {
        (*c->count)++;
    }
    return 0;
}


/* Growable destination for a single index walk.  The directory used to be read
 * twice -- once to count, once to fill -- so every name resolution paid for two
 * full passes over the MFT record and every INDX block. */
typedef struct ntfs_dirbuf {
    ntfs_dir_entry_t *entries;
    uint32_t          count;
    uint32_t          cap;
    int               oom;
} ntfs_dirbuf_t;


static int ntfs_dirbuf_visit(const uint8_t *e, uint16_t elen, uint16_t flags,
                                    void *ctx)
{
    ntfs_dirbuf_t *b = (ntfs_dirbuf_t *)ctx;
    ntfs_dir_entry_t d;

    if ((flags & NTFS_IDX_ENTRY_LAST) || (e[0] == 0 && e[1] == 0 && e[2] == 0))
        return 0;
    if (!ntfs_entry_info(e, elen, d.name, sizeof(d.name), &d.is_dir,
                         &d.ref, &d.size))
        return 0;

    if (b->count == b->cap) {
        uint32_t cap = b->cap ? b->cap * 2 : 32;
        ntfs_dir_entry_t *grown = krealloc(b->entries,
                                           cap * sizeof(ntfs_dir_entry_t));
        if (!grown) {
            b->oom = 1;
            return -1;   /* stops the walk */
        }
        b->entries = grown;
        b->cap = cap;
    }
    b->entries[b->count++] = d;
    return 0;
}


int ntfs_read_directory(ntfs_vnode_priv_t *fp, ntfs_dir_entry_t **out,
                               uint32_t *out_count)
{
    ntfs_sb_t *sb = fp->sb;
    ntfs_dirbuf_t buf;
    memset(&buf, 0, sizeof(buf));

    uint8_t *rec = kmalloc(sb->mft_record_size);
    if (!rec)
        return -1;
    if (ntfs_read_record(sb, fp->mft_index, rec) < 0) {
        kfree(rec);
        return -1;
    }

    uint8_t *ix_root = ntfs_find_attr(rec, sb->mft_record_size, NTFS_AT_INDEX_ROOT, 0);
    uint8_t *ix_alloc = ntfs_find_attr(rec, sb->mft_record_size, NTFS_AT_INDEX_ALLOC, 0);
    if (!ix_root) {
        kfree(rec);
        return -1;
    }

    /* Walk the index root node. */
    if (ix_root[8] == 0) {
        uint16_t voff = nget16(ix_root + 0x14);
        uint32_t vlen = nget32(ix_root + 0x10);
        const uint8_t *node = ix_root + voff + 16;   /* after ntfs_index_root_t */
        ntfs_walk_node(node, vlen - 16, ntfs_dirbuf_visit, &buf);
    }

    /* Walk the index allocation blocks. */
    ntfs_run_t *blocks = NULL;
    uint32_t block_count = 0;
    uint64_t block_size = 0;
    if (ix_alloc && ix_alloc[8] == 1) {
        uint16_t flags = nget16(ix_alloc + 0x0C);
        /* A compressed or encrypted index cannot be interpreted without its
         * codec, so it is not walked at all. */
        if (!(flags & (NTFS_ATTR_COMPRESSED | NTFS_ATTR_ENCRYPTED))) {
            blocks = kmalloc(1024 * sizeof(ntfs_run_t));
            if (blocks && ntfs_parse_runs(ix_alloc, 1024, blocks, &block_count,
                                          &block_size) != 0) {
                kfree(blocks);
                blocks = NULL;
            }
        }
    }

    if (blocks) {
        uint8_t *blk = kmalloc(sb->index_record_size);
        if (blk) {
            uint64_t nblocks = block_size / sb->index_record_size;
            for (uint64_t bi = 0; bi < nblocks && !buf.oom; bi++) {
                memset(blk, 0, sb->index_record_size);
                if (ntfs_stream_read(sb, blocks, block_count, block_size,
                                     bi * sb->index_record_size, blk,
                                     sb->index_record_size) < 0)
                    break;
                if (memcmp(blk, "INDX", 4) != 0)
                    break;
                if (ntfs_record_fixup(blk, sb->index_record_size, sb->bytes_per_sector, 0)) break;
                ntfs_walk_node(blk + 24, sb->index_record_size - 24,
                               ntfs_dirbuf_visit, &buf);
            }
            kfree(blk);
        }
        kfree(blocks);
    }
    kfree(rec);

    if (buf.oom) {
        kfree(buf.entries);
        return -1;
    }
    if (buf.count == 0) {
        kfree(buf.entries);
        *out = NULL;
        *out_count = 0;
        return 0;
    }

    *out = buf.entries;
    *out_count = buf.count;
    return 0;
}


/* Locate the insertion point or the leaf containing the key by following the
 * child VCN stored at the end of an internal entry. Leaves can grow within
 * their record. Splitting nodes also requires allocating new index blocks. */
static int ntfs_name_order(const char *a, const char *b)
{
    while (*a && *b) {
        unsigned x = (uint8_t)*a++, y = (uint8_t)*b++;
        if (x >= 'a' && x <= 'z') x -= 'a' - 'A';
        if (y >= 'a' && y <= 'z') y -= 'a' - 'A';
        if (x != y) return x < y ? -1 : 1;
    }
    return (uint8_t)*a - (uint8_t)*b;
}

static int ntfs_index_change(ntfs_vnode_priv_t *fp, const char *name,
                             const uint8_t *entry, uint16_t new_len)
{
    ntfs_sb_t *sb = fp->sb;
    uint8_t *rec = kmalloc(sb->mft_record_size), *blk = NULL;
    ntfs_run_t *runs = NULL;
    int rc = -EIO;
    if (!rec) return -ENOMEM;
    if (ntfs_read_record(sb, fp->mft_index, rec) < 0) goto out;
    uint8_t *attr = ntfs_find_attr(rec, sb->mft_record_size, NTFS_AT_INDEX_ROOT, 0);
    if (!attr || attr[8]) goto out;
    uint32_t voff = nget16(attr + 0x14), vlen = nget32(attr + 0x10);
    if (voff > nget32(attr + 4) || vlen > nget32(attr + 4) - voff || vlen < 32) goto out;
    uint8_t *node = attr + voff + 16;
    uint32_t cap = vlen - 16, run_count = 0;
    uint64_t stream_size = 0, blk_off = 0;
    for (unsigned depth = 0; depth < 32; depth++) {
        uint32_t off = nget32(node), used = nget32(node + 4), alloc = nget32(node + 8);
        if (off < 16 || used > alloc || alloc > cap) goto out;
        while (off <= used && used - off >= 16) {
            uint8_t *e = node + off;
            uint16_t len = nget16(e + 8), flags = nget16(e + 12);
            if (len < 16 || len > used - off || (len & 7)) goto out;
            int cmp = -1;
            if (!(flags & NTFS_IDX_ENTRY_LAST)) {
                char key[256];
                int dir;
                uint64_t ref, size;
                if (!ntfs_entry_info(e, len, key, sizeof(key), &dir, &ref, &size)) goto out;
                if (strchr(key, '?')) { rc = -EOPNOTSUPP; goto out; }
                cmp = ntfs_name_order(name, key);
            }
            if (cmp > 0) { off += len; continue; }
            if (!cmp && entry) { rc = -EEXIST; goto out; }
            if (flags & NTFS_IDX_ENTRY_NODE) {
                if (!cmp) { rc = -EOPNOTSUPP; goto out; }
                if (len < 24) goto out;
                uint64_t vcn = nget64(e + len - 8);
                if (!runs) {
                    uint8_t *allocation = ntfs_find_attr(rec, sb->mft_record_size, NTFS_AT_INDEX_ALLOC, 0);
                    if (!allocation || !allocation[8] || nget16(allocation + 12)) goto out;
                    runs = kmalloc(1024 * sizeof(*runs));
                    blk = kmalloc(sb->index_record_size);
                    if (!runs || !blk) { rc = -ENOMEM; goto out; }
                    if (ntfs_parse_runs(allocation, 1024, runs, &run_count, &stream_size)) goto out;
                }
                uint32_t unit = sb->bytes_per_cluster <= sb->index_record_size ?
                                sb->bytes_per_cluster : sb->bytes_per_sector;
                if (__builtin_mul_overflow(vcn, (uint64_t)unit, &blk_off) ||
                    blk_off > stream_size || sb->index_record_size > stream_size - blk_off ||
                    ntfs_stream_read(sb, runs, run_count, stream_size, blk_off,
                                     blk, sb->index_record_size) != (int)sb->index_record_size ||
                    memcmp(blk, "INDX", 4) || nget64(blk + 16) != vcn ||
                    ntfs_record_fixup(blk, sb->index_record_size, sb->bytes_per_sector, 0))
                    goto out;
                node = blk + 24;
                cap = sb->index_record_size - 24;
                break;
            }
            if (!entry && cmp) { rc = -ENOENT; goto out; }
            if (node[12] & 1) goto out;
            if (entry) {
                if (blk && new_len > alloc - used) { rc = -ENOSPC; goto out; }
                if (!blk) {
                    rc = ntfs_resize_resident(rec, sb->mft_record_size, attr, vlen + new_len);
                    if (rc) goto out;
                    nput32(node + 8, alloc + new_len);
                }
                memmove(e + new_len, e, used - off);
                memcpy(e, entry, new_len);
                nput32(node + 4, used + new_len);
            } else {
                memmove(e, e + len, used - off - len);
                nput32(node + 4, used - len);
                if (!blk) {
                    nput32(node + 8, alloc - len);
                    rc = ntfs_resize_resident(rec, sb->mft_record_size, attr, vlen - len);
                    if (rc) goto out;
                }
            }
            if (!blk) {
                rc = ntfs_write_record(sb, fp->mft_index, rec);
            } else {
                rc = ntfs_record_fixup(blk, sb->index_record_size, sb->bytes_per_sector, 1);
                if (!rc && ntfs_stream_write(sb, runs, run_count, blk_off, blk,
                                             sb->index_record_size) != (int)sb->index_record_size)
                    rc = -EIO;
            }
            goto out;
        }
        if (off >= used || used - off < 16) goto out;
    }
out:
    kfree(runs);
    kfree(blk);
    kfree(rec);
    return rc;
}

int ntfs_index_insert(ntfs_vnode_priv_t *fp, const char *name, uint64_t ref,
                      int is_dir, uint64_t size)
{
    uint8_t entry[16 + 0x42 + 510 + 8] = {0};
    uint64_t parent = fp->mft_index | ((uint64_t)fp->seq << 48);
    int keylen = ntfs_file_name_value(entry + 16, sizeof(entry) - 16,
                                      parent, name, is_dir, size);
    if (keylen < 0) return keylen;
    uint16_t len = (16 + keylen + 7) & ~7u;
    nput64(entry, ref);
    nput16(entry + 8, len);
    nput16(entry + 10, keylen);
    return ntfs_index_change(fp, name, entry, len);
}

int ntfs_index_remove(ntfs_vnode_priv_t *fp, const char *name)
{
    return ntfs_index_change(fp, name, NULL, 0);
}


int ntfs_ensure_data_runs(ntfs_vnode_priv_t *fp, uint64_t need_end)
{
    ntfs_sb_t *sb = fp->sb;
    uint64_t alloc_end = 0;
    for (uint32_t i = 0; i < fp->run_count; i++)
        alloc_end += fp->runs[i].length * sb->bytes_per_cluster;
    if (need_end <= alloc_end)
        return 0;

    uint64_t want_clusters = (need_end - alloc_end + sb->bytes_per_cluster - 1) /
                             sb->bytes_per_cluster;
    uint64_t lcn = ntfs_alloc_clusters(sb, want_clusters);
    if (lcn == 0)
        return -ENOSPC;

    if (fp->run_count >= 512)
        return -ENOSPC;
    fp->runs[fp->run_count].lcn = lcn;
    fp->runs[fp->run_count].length = want_clusters;
    fp->run_count++;

    /* Update the MFT record's $DATA attribute. */
    uint8_t *rec = kmalloc(sb->mft_record_size);
    if (!rec)
        return -1;
    if (ntfs_read_record(sb, fp->mft_index, rec) < 0) {
        kfree(rec);
        return -1;
    }
    uint8_t *attr = ntfs_find_attr(rec, sb->mft_record_size, NTFS_AT_DATA, 1);
    int result = -1;
    if (attr && attr[8] == 1) {
        uint8_t runbuf[1024];
        int rlen = ntfs_encode_runs(runbuf, sizeof(runbuf), fp->runs,
                                    fp->run_count);
        if (rlen > 0) {
            uint16_t run_off = nget16(attr + 0x20);
            /* Grow the attribute when the new run list needs more room:
             * shift every following attribute (and the end marker) right,
             * bounded by the record's used size. */
            size_t attr_len = nget32(attr + 4);
            size_t header_len = run_off;
            size_t new_attr_len = header_len + (size_t)rlen;
            uint32_t attr_off = (uint32_t)((uintptr_t)attr - (uintptr_t)rec);
            if (new_attr_len > attr_len) {
                uint32_t used = nget32(rec + 0x18);
                uint32_t grow = (uint32_t)(new_attr_len - attr_len);
                if (used + grow > sb->mft_record_size) {
                    kfree(rec);
                    return -ENOSPC;
                }
                memmove(rec + attr_off + new_attr_len,
                        rec + attr_off + attr_len,
                        used - (attr_off + attr_len));
                memset(rec + attr_off + attr_len, 0, grow);
                nput32(rec + 0x18, used + grow);
            }
            memcpy(rec + attr_off + run_off, runbuf, rlen);
            nput32(attr + 4, (uint32_t)new_attr_len);
            nput64(attr + 0x28, alloc_end + want_clusters * sb->bytes_per_cluster);
            nput64(attr + 0x38, need_end);
            nput64(attr + 0x30, need_end);
            result = ntfs_write_record(sb, fp->mft_index, rec);
        }
    }
    kfree(rec);
    return result;
}


int ntfs_convert_resident_to_nonresident(ntfs_vnode_priv_t *fp)
{
    ntfs_sb_t *sb = fp->sb;
    uint32_t res_len = fp->data_res_len;
    uint32_t res_off = fp->data_res_off;
    uint64_t clusters = (res_len + sb->bytes_per_cluster - 1) /
                        sb->bytes_per_cluster;
    if (clusters == 0)
        clusters = 1;
    uint64_t lcn = ntfs_alloc_clusters(sb, clusters);
    if (lcn == 0)
        return -ENOSPC;

    fp->runs = kmalloc(512 * sizeof(ntfs_run_t));
    if (!fp->runs)
        return -ENOMEM;
    fp->runs[0].lcn = lcn;
    fp->runs[0].length = clusters;
    fp->run_count = 1;

    uint8_t *rec = kmalloc(sb->mft_record_size);
    if (!rec) {
        ntfs_free_clusters(sb, lcn, clusters);
        return -ENOMEM;
    }
    if (ntfs_read_record(sb, fp->mft_index, rec) < 0) {
        kfree(rec);
        return -1;
    }
    uint8_t *attr = ntfs_find_attr(rec, sb->mft_record_size, NTFS_AT_DATA, 1);
    if (!attr) {
        kfree(rec);
        return -1;
    }

    /* Read resident data before we overwrite the attribute. */
    uint8_t *tmp = kmalloc(res_len ? res_len : 1);
    if (!tmp) {
        kfree(rec);
        return -ENOMEM;
    }
    if (res_len)
        memcpy(tmp, rec + res_off, res_len);

    /* Rebuild the attribute as non-resident.  We reuse the same slot and
     * expand it; a 1024-byte run buffer leaves room. */
    uint8_t runbuf[1024];
    int rlen = ntfs_encode_runs(runbuf, sizeof(runbuf), fp->runs, 1);
    if (rlen <= 0) {
        kfree(tmp);
        kfree(rec);
        return -1;
    }

    uint32_t attr_off = (uint32_t)((uintptr_t)attr - (uintptr_t)rec);
    uint32_t old_alen = nget32(rec + attr_off + 4);
    uint32_t new_alen = 0x40 + (uint32_t)rlen;
    if (new_alen > old_alen) {
        /* Grow: move following attributes. */
        uint32_t attr_end = attr_off + old_alen;
        uint32_t rec_end = nget32(rec + 0x18);
        size_t move_len = rec_end - attr_end;
        memmove(rec + attr_off + new_alen, rec + attr_off + old_alen, move_len);
    }
    memset(rec + attr_off, 0, new_alen);
    attr = rec + attr_off;
    nput32(rec + attr_off + 0x00, NTFS_AT_DATA);
    nput32(rec + attr_off + 0x04, new_alen);
    rec[attr_off + 0x08] = 1;   /* non-resident */
    rec[attr_off + 0x09] = 0;
    nput16(rec + attr_off + 0x0A, 0x40);
    nput16(rec + attr_off + 0x0E, nget16(rec + attr_off + 0x0E));
    nput64(rec + attr_off + 0x10, 0);           /* lowest VCN */
    nput64(rec + attr_off + 0x18, clusters - 1); /* highest VCN */
    nput16(rec + attr_off + 0x20, 0x40);        /* run list offset */
    rec[attr_off + 0x22] = 0;                   /* compression unit */
    nput64(rec + attr_off + 0x28, clusters * sb->bytes_per_cluster);
    nput64(rec + attr_off + 0x30, res_len);
    nput64(rec + attr_off + 0x38, res_len);
    memcpy(rec + attr_off + 0x40, runbuf, rlen);

    uint32_t used = nget32(rec + 0x18);
    nput32(rec + 0x18, used + (new_alen > old_alen ? new_alen - old_alen : 0));

    /* Write the resident data into the new clusters. */
    ntfs_stream_write(sb, fp->runs, 1, 0, tmp, res_len);
    kfree(tmp);

    fp->data_resident = 0;
    fp->data_size = res_len;
    int r = ntfs_write_record(sb, fp->mft_index, rec);
    kfree(rec);
    return r;
}
