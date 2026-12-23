/*
 * Artery AT32F405KCU7-4 96-bit factory UID (0x1FFFF7E8) + two-sector (2 x 2 KiB = 4 KiB)
 * crash-atomic boot epoch store at _cluster_nv_start (0x0803F000..0x0803FFFF).
 * AT32F405 FPEC supports native 16-bit half-word programming (FPRGM bit in FLASH_CTRL),
 * matching a20_epoch_next()'s ascending half-word seal-last commit contract 1:1.
 */
#ifdef CONFIG_BOARD_PARA_KVM

#include "board.h"
#include "board_config.h"
#include "mcu/boot_epoch.h"

#define MMIO32(addr)         (*(volatile uint32_t *)(uintptr_t)(addr))
#define FLASH_UNLOCK         MMIO32(AT32F405_FLASH_CTRL_BASE + 0x04UL)
#define FLASH_STS            MMIO32(AT32F405_FLASH_CTRL_BASE + 0x0CUL)
#define FLASH_CTRL           MMIO32(AT32F405_FLASH_CTRL_BASE + 0x10UL)
#define FLASH_ADDR           MMIO32(AT32F405_FLASH_CTRL_BASE + 0x14UL)

#define FLASH_STS_OBF        (1U << 0)
#define FLASH_STS_PRGMERR    (1U << 2)
#define FLASH_STS_EPPERR     (1U << 4)
#define FLASH_STS_ODF        (1U << 5)
#define FLASH_STS_ERRORS     (FLASH_STS_PRGMERR | FLASH_STS_EPPERR)

#define FLASH_CTRL_FPRGM     (1U << 0)
#define FLASH_CTRL_SECERS    (1U << 1)
#define FLASH_CTRL_ERSTR     (1U << 6)
#define FLASH_CTRL_OPLK      (1U << 7)

#define RAM_CODE __attribute__((section(".ramfunc"), noinline))

extern uint8_t _cluster_nv_start[], _cluster_nv_end[];

typedef struct at32_flash_ctx {
    uintptr_t base;
    uint32_t  sector_bytes;
} at32_flash_ctx_t;

static RAM_CODE int at32_flash_wait(void)
{
    for (unsigned i = 0; i < 1000000U; i++) {
        uint32_t sts = FLASH_STS;
        if (!(sts & FLASH_STS_OBF))
            return (sts & FLASH_STS_ERRORS) ? -1 : 0;
    }
    return -1;
}

static uint16_t at32_flash_read16(void *ctx, uint32_t offset)
{
    at32_flash_ctx_t *f = (at32_flash_ctx_t *)ctx;
    return *(volatile uint16_t *)(f->base + offset);
}

static RAM_CODE int at32_flash_program16(void *ctx, uint32_t offset, uint16_t value)
{
    at32_flash_ctx_t *f = (at32_flash_ctx_t *)ctx;
    if ((offset & 1U) || offset >= 2U * f->sector_bytes || at32_flash_wait() < 0)
        return -1;
    volatile uint16_t *dst = (volatile uint16_t *)(f->base + offset);
    if (*dst != 0xFFFFU && value != 0xFFFFU)
        return -1;
    if (value == 0xFFFFU)
        return 0;

    FLASH_STS = FLASH_STS_ERRORS | FLASH_STS_ODF;
    FLASH_CTRL = FLASH_CTRL_FPRGM;
    *dst = value;
    __asm__ __volatile__("dsb" ::: "memory");
    int r = at32_flash_wait();
    if (FLASH_STS & FLASH_STS_ODF)
        FLASH_STS = FLASH_STS_ODF;
    FLASH_CTRL = 0U;
    return (r < 0 || *dst != value) ? -1 : 0;
}

static RAM_CODE int at32_flash_erase_sector(void *ctx, uint32_t page)
{
    at32_flash_ctx_t *f = (at32_flash_ctx_t *)ctx;
    if (page > 1U || at32_flash_wait() < 0)
        return -1;
    uintptr_t sec_addr = f->base + page * f->sector_bytes;
    FLASH_STS = FLASH_STS_ERRORS | FLASH_STS_ODF;
    FLASH_CTRL = FLASH_CTRL_SECERS;
    FLASH_ADDR = (uint32_t)sec_addr;
    FLASH_CTRL = FLASH_CTRL_SECERS | FLASH_CTRL_ERSTR;
    int r = at32_flash_wait();
    if (FLASH_STS & FLASH_STS_ODF)
        FLASH_STS = FLASH_STS_ODF;
    FLASH_CTRL = 0U;
    return r;
}

int para_kvm_cluster_boot_identity(uint8_t node_id[16], uint64_t *epoch)
{
    if (!node_id || !epoch)
        return -1;

    uint32_t kb = *(volatile uint16_t *)(uintptr_t)AT32F405_FLASHSIZE_REG;
    uint32_t sec_bytes = AT32F405_FLASH_SECTOR_BYTES;
    uintptr_t base = (uintptr_t)_cluster_nv_start;
    if (kb != STM32_FLASH_KB ||
        (uintptr_t)_cluster_nv_end - base != 2U * sec_bytes ||
        (base % sec_bytes) != 0U)
        return -1;

    const volatile uint8_t *uid = (const volatile uint8_t *)(uintptr_t)AT32F405_UID_BASE;
    unsigned any = 0U, all = 0xFFU;
    node_id[0] = 'P';
    node_id[1] = 'K';
    node_id[2] = 'V';
    node_id[3] = 'M';
    for (unsigned i = 0; i < 12U; i++) {
        uint8_t b = uid[i];
        any |= b;
        all &= b;
        node_id[4U + i] = b;
    }
    if (!any || all == 0xFFU)
        return -1;

    if (FLASH_STS & FLASH_STS_OBF)
        return -1;
    FLASH_STS = FLASH_STS_ERRORS | FLASH_STS_ODF;
    if (FLASH_CTRL & FLASH_CTRL_OPLK) {
        FLASH_UNLOCK = 0x45670123U;
        FLASH_UNLOCK = 0xCDEF89ABU;
    }
    if (FLASH_CTRL & FLASH_CTRL_OPLK)
        return -1;

    at32_flash_ctx_t ctx = {
        .base = base,
        .sector_bytes = sec_bytes,
    };
    const a20_epoch_store_t store = {
        .ctx = &ctx,
        .page_bytes = sec_bytes,
        .read16 = at32_flash_read16,
        .program16 = at32_flash_program16,
        .erase_page = at32_flash_erase_sector,
    };
    int res = a20_epoch_next(&store, epoch);
    FLASH_CTRL = FLASH_CTRL_OPLK;
    return res;
}

#endif /* CONFIG_BOARD_PARA_KVM */
