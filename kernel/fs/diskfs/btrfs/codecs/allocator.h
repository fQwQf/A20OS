#ifndef A20_BTRFS_CODEC_ALLOCATOR_H
#define A20_BTRFS_CODEC_ALLOCATOR_H
#include <stddef.h>
extern void *kmalloc(size_t);
extern void kfree(void *);
static inline void *btrfs_codec_calloc(size_t n, size_t size)
{
    size_t total;
    if (__builtin_mul_overflow(n, size, &total)) return NULL;
    void *p = kmalloc(total);
    if (p) __builtin_memset(p, 0, total);
    return p;
}
#define ZSTD_DEPS_MALLOC
#define ZSTD_malloc kmalloc
#define ZSTD_calloc btrfs_codec_calloc
#define ZSTD_free kfree
#endif
