/*
 * STM32G431GBU6 96-bit factory UID + two-page (2 x 2 KiB = 4 KiB) boot epoch store.
 * Hardware contract: ST RM0440 Section 3.3.7 (64-bit ECC double-word Flash programming)
 * and Section 47.1 (UID at 0x1FFF7590, FLASHSIZE at 0x1FFF75E0).
 *
 * Because STM32G4 Flash computes an 8-bit ECC syndrome over each 64-bit double-word,
 * each 8-byte aligned slot can be programmed once per 2 KiB page erase. a20_epoch_next()
 * writes each 16-byte journal entry strictly in ascending half-words (0,2,4,6 for the
 * 64-bit epoch; 8,10,12,14 ending with A20_EPOCH_SEAL). Buffering the three low half-words
 * and committing the hardware 64-bit double-word on offsets +6 and +14 preserves exact
 * seal-last crash atomicity while satisfying STM32G4 64-bit ECC hardware rules.
 */
#include "board.h"
#include "board_config.h"
#include "mcu/boot_epoch.h"

#define MMIO32(addr)        (*(volatile uint32_t *)(uintptr_t)(addr))
#define FLASH_KEYR          MMIO32(STM32G4_FLASH_CONTROL_BASE + 0x08UL)
#define FLASH_SR            MMIO32(STM32G4_FLASH_CONTROL_BASE + 0x10UL)
#define FLASH_CR            MMIO32(STM32G4_FLASH_CONTROL_BASE + 0x14UL)

#define FLASH_SR_EOP        (1U << 0)
#define FLASH_SR_BSY        (1U << 16)
#define FLASH_SR_ERRORS     0x0000C3FAU

#define FLASH_CR_PG         (1U << 0)
#define FLASH_CR_PER        (1U << 1)
#define FLASH_CR_PNB_SHIFT  3U
#define FLASH_CR_PNB_MASK   (0x7FU << FLASH_CR_PNB_SHIFT)
#define FLASH_CR_STRT       (1U << 16)
#define FLASH_CR_LOCK       (1U << 31)

#define RAM_CODE __attribute__((section(".ramfunc"), noinline))

extern uint8_t _cluster_nv_start[], _cluster_nv_end[];

typedef struct g4_flash_ctx {
    uintptr_t base;
    uint32_t page_bytes;
    uint32_t staged_dword_base;
    uint16_t staged_hw[4];
    uint8_t staged_mask;
} g4_flash_ctx_t;

static RAM_CODE int g4_flash_wait(void) {
    for (unsigned i = 0; i < 1000000U; i++) {
        uint32_t sr = FLASH_SR;
        if (!(sr & FLASH_SR_BSY))
            return (sr & FLASH_SR_ERRORS) ? -1 : 0;
    }
    return -1;
}

static uint16_t g4_flash_read16(void *ctx, uint32_t offset) {
    g4_flash_ctx_t *f = (g4_flash_ctx_t *)ctx;
    return *(volatile uint16_t *)(f->base + offset);
}

static RAM_CODE int g4_flash_commit_dword(uintptr_t addr, uint32_t lo, uint32_t hi) {
    if ((addr & 7U) != 0U || g4_flash_wait() < 0)
        return -1;
    volatile uint32_t *dst = (volatile uint32_t *)addr;
    if (dst[0] != 0xFFFFFFFFU || dst[1] != 0xFFFFFFFFU)
        return -1;
    FLASH_SR = FLASH_SR_ERRORS | FLASH_SR_EOP;
    FLASH_CR = FLASH_CR_PG;
    dst[0] = lo;
    __asm__ __volatile__("dsb" ::: "memory");
    dst[1] = hi;
    __asm__ __volatile__("dsb" ::: "memory");
    int r = g4_flash_wait();
    if (FLASH_SR & FLASH_SR_EOP)
        FLASH_SR = FLASH_SR_EOP;
    FLASH_CR = 0U;
    return (r < 0 || dst[0] != lo || dst[1] != hi) ? -1 : 0;
}

static int g4_flash_program16(void *ctx, uint32_t offset, uint16_t value) {
    g4_flash_ctx_t *f = (g4_flash_ctx_t *)ctx;
    if ((offset & 1U) || offset >= 2U * f->page_bytes)
        return -1;

    uint32_t dword_base = offset & ~7U;
    uint32_t slot = (offset & 7U) >> 1;

    if (slot == 0U || f->staged_dword_base != dword_base) {
        f->staged_dword_base = dword_base;
        f->staged_hw[0] = 0xFFFFU;
        f->staged_hw[1] = 0xFFFFU;
        f->staged_hw[2] = 0xFFFFU;
        f->staged_hw[3] = 0xFFFFU;
        f->staged_mask = 0U;
    }

    f->staged_hw[slot] = value;
    f->staged_mask |= (uint8_t)(1U << slot);

    if (slot == 3U) {
        if (f->staged_mask != 0x0FU)
            return -1;
        uint32_t lo = (uint32_t)f->staged_hw[0] | ((uint32_t)f->staged_hw[1] << 16);
        uint32_t hi = (uint32_t)f->staged_hw[2] | ((uint32_t)f->staged_hw[3] << 16);
        f->staged_mask = 0U;
        if (lo == 0xFFFFFFFFU && hi == 0xFFFFFFFFU)
            return 0;
        return g4_flash_commit_dword(f->base + dword_base, lo, hi);
    }
    return 0;
}

static RAM_CODE int g4_flash_erase_page(void *ctx, uint32_t page) {
    g4_flash_ctx_t *f = (g4_flash_ctx_t *)ctx;
    if (page > 1U || g4_flash_wait() < 0)
        return -1;
    uintptr_t page_addr = f->base + page * f->page_bytes;
    uint32_t pnb = (uint32_t)((page_addr - ARMV7M_FLASH_BASE) / STM32G4_FLASH_PAGE_BYTES);
    if (pnb >= 64U)
        return -1;

    FLASH_SR = FLASH_SR_ERRORS | FLASH_SR_EOP;
    FLASH_CR = FLASH_CR_PER | ((pnb << FLASH_CR_PNB_SHIFT) & FLASH_CR_PNB_MASK);
    FLASH_CR |= FLASH_CR_STRT;
    int r = g4_flash_wait();
    FLASH_CR = 0U;
    return r;
}

int para_ec_cluster_boot_identity(uint8_t node_id[16], uint64_t *epoch) {
    if (!node_id || !epoch)
        return -1;

    uint32_t kb = *(volatile uint16_t *)(uintptr_t)STM32G4_FLASHSIZE_REG;
    uint32_t page_bytes = STM32G4_FLASH_PAGE_BYTES;
    uintptr_t base = (uintptr_t)_cluster_nv_start;
    if (kb != STM32_FLASH_KB ||
        (uintptr_t)_cluster_nv_end - base != 2U * page_bytes ||
        (base % page_bytes) != 0U)
        return -1;

    const volatile uint8_t *uid = (const volatile uint8_t *)(uintptr_t)STM32G4_UID_BASE;
    unsigned any = 0U, all = 0xFFU;
    node_id[0] = 'P';
    node_id[1] = 'E';
    node_id[2] = 'C';
    node_id[3] = '4';
    for (unsigned i = 0; i < 12U; i++) {
        uint8_t b = uid[i];
        any |= b;
        all &= b;
        node_id[4U + i] = b;
    }
    if (!any || all == 0xFFU)
        return -1;

    if (FLASH_SR & FLASH_SR_BSY)
        return -1;
    FLASH_SR = FLASH_SR_ERRORS | FLASH_SR_EOP;
    if (FLASH_CR & FLASH_CR_LOCK) {
        FLASH_KEYR = 0x45670123U;
        FLASH_KEYR = 0xCDEF89ABU;
    }
    if (FLASH_CR & FLASH_CR_LOCK)
        return -1;

    g4_flash_ctx_t ctx = {
        .base = base,
        .page_bytes = page_bytes,
        .staged_dword_base = 0xFFFFFFFFU,
        .staged_hw = {0xFFFFU, 0xFFFFU, 0xFFFFU, 0xFFFFU},
        .staged_mask = 0U,
    };
    const a20_epoch_store_t store = {
        .ctx = &ctx,
        .page_bytes = page_bytes,
        .read16 = g4_flash_read16,
        .program16 = g4_flash_program16,
        .erase_page = g4_flash_erase_page,
    };
    int res = a20_epoch_next(&store, epoch);
    FLASH_CR = FLASH_CR_LOCK;
    return res;
}
