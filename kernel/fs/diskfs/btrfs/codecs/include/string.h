/* The freestanding codec build needs only the standard memory operations. */
#ifndef A20_BTRFS_CODEC_STRING_H
#define A20_BTRFS_CODEC_STRING_H
#include <stddef.h>
void *memcpy(void *, const void *, size_t);
void *memmove(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);
#endif
