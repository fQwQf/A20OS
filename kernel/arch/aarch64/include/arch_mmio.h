#ifndef A20_AARCH64_MMIO_H
#define A20_AARCH64_MMIO_H

#include "core/types.h"

/* Use single-register, non-writeback loads and stores for MMIO. EL2 can
 * decode these directly from the stage-2 data-abort syndrome. Callers own
 * barriers and register sequencing. */
static inline uint32_t aarch64_mmio_read32(const volatile void *addr) {
    uint32_t value;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(value) : "r"(addr) : "memory");
    return value;
}

static inline uint64_t aarch64_mmio_read64(const volatile void *addr) {
    uint64_t value;
    __asm__ volatile("ldr %0, [%1]" : "=r"(value) : "r"(addr) : "memory");
    return value;
}

static inline void aarch64_mmio_write8(volatile void *addr, uint8_t value) {
    __asm__ volatile("strb %w0, [%1]" :: "r"(value), "r"(addr) : "memory");
}

static inline void aarch64_mmio_write32(volatile void *addr, uint32_t value) {
    __asm__ volatile("str %w0, [%1]" :: "r"(value), "r"(addr) : "memory");
}

static inline void aarch64_mmio_write64(volatile void *addr, uint64_t value) {
    __asm__ volatile("str %0, [%1]" :: "r"(value), "r"(addr) : "memory");
}

#endif
