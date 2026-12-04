/* The filesystem supplies one bounded compression unit at a time. */
#include "allocator.h"
#include "zlib.h"
#define ZSTD_STATIC_LINKING_ONLY
#include "zstd.h"
#include "zstd_errors.h"

static voidpf zalloc_pages(voidpf opaque, uInt items, uInt size)
{
    (void)opaque;
    return btrfs_codec_calloc(items, size);
}
static void zfree_pages(voidpf opaque, voidpf address)
{
    (void)opaque;
    kfree(address);
}

int a20_btrfs_codec(unsigned kind, int encode, int level,
                    const void *src, size_t len, void *dst, size_t capacity)
{
    if (!len || len > 131072 || !capacity || capacity > 131072) return -5;
    if (kind == 1) {
        z_stream z = {.zalloc = zalloc_pages, .zfree = zfree_pages};
        z.next_in = (Bytef *)src;
        z.avail_in = (uInt)len;
        z.next_out = dst;
        z.avail_out = (uInt)capacity;
        int rc = encode ? deflateInit(&z, level) : inflateInit(&z);
        if (rc != Z_OK) return rc == Z_MEM_ERROR ? -12 : -5;
        rc = encode ? deflate(&z, Z_FINISH) : inflate(&z, Z_FINISH);
        if (encode) deflateEnd(&z);
        else inflateEnd(&z);
        if (rc == Z_STREAM_END) return (int)z.total_out;
        if (rc == Z_MEM_ERROR) return -12;
        return encode && !z.avail_out ? -28 : -5;
    }
    if (kind == 3) {
        size_t n;
        if (encode) {
            ZSTD_CCtx *ctx = ZSTD_createCCtx();
            if (!ctx) return -12;
            n = ZSTD_CCtx_setParameter(ctx, ZSTD_c_compressionLevel, level);
            if (!ZSTD_isError(n)) n = ZSTD_CCtx_setParameter(ctx, ZSTD_c_windowLog, 17);
            if (!ZSTD_isError(n)) n = ZSTD_compress2(ctx, dst, capacity, src, len);
            ZSTD_freeCCtx(ctx);
        } else {
            ZSTD_frameHeader h;
            size_t frame = ZSTD_findFrameCompressedSize(src, len);
            if (ZSTD_isError(frame) || ZSTD_getFrameHeader(&h, src, frame) != 0 ||
                h.frameType != ZSTD_frame || h.windowSize > 131072 || h.dictID) return -5;
            ZSTD_DCtx *ctx = ZSTD_createDCtx();
            if (!ctx) return -12;
            n = ZSTD_decompressDCtx(ctx, dst, capacity, src, frame);
            ZSTD_freeDCtx(ctx);
        }
        if (ZSTD_isError(n)) {
            ZSTD_ErrorCode error = ZSTD_getErrorCode(n);
            if (error == ZSTD_error_memory_allocation) return -12;
            return encode && error == ZSTD_error_dstSize_tooSmall ? -28 : -5;
        }
        return (int)n;
    }
    return -95;
}
