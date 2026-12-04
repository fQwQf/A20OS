#ifndef _MCU_HEAP_H
#define _MCU_HEAP_H

#include "core/types.h"

typedef struct mcu_heap_stats {
    size_t arena_bytes;
    size_t used_bytes;
    size_t free_bytes;
    size_t largest_free_bytes;
    size_t peak_used_bytes;
    uint64_t worst_alloc_ticks;
    uint32_t alloc_count;
    uint32_t free_count;
    uint32_t alloc_failures;
    uint32_t backend_calls;
    uint32_t backend_success;
} mcu_heap_stats_t;

void mcu_heap_init(void);
size_t mcu_heap_available(void);
void mcu_heap_get_stats(mcu_heap_stats_t *stats);

#endif
