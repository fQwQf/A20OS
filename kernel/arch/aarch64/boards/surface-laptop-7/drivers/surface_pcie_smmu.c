/* SPDX-License-Identifier: Apache-2.0 */
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"
#include "drivers/core/driver_hwapi.h"
#include "surface_pcie_smmu.h"
#include "surface_wcn.h"

#ifdef CONFIG_SURFACE_DRIVERS

/* ARM IHI 0070. The PCIe SMMUv3 is independent of the board's Apps SMMU. */
#include "surface_pcie_smmu_regs.h"

#define SMMU_ENABLE BIT(0)
#define CMDQ_ENABLE BIT(3)
#define GBPA_ABORT  BIT(20)
#define GBPA_UPDATE BIT(31)
#define CONFIG_PRESET ((uint32_t)(BIT(29) | BIT(30)))
#define GERROR_MASK 0x1fdU
#define CMDQ_LOG2 4U
#define CMDQ_CONS_ERROR (0x7fU << 24)

#define STREAM_SPLIT 8U
#define MAX_SID_BITS 19U
#define PAGE_BYTES 4096U
#define BLOCK_BYTES SURFACE_PCIE_DMA_BLOCK
#define DMA_BLOCK_FLAGS ((3ULL << 53) | (1U << 10) | (3U << 8) | (1U << 6) | 1U)

#define TCR_IF_WB    ((1ULL << 10) | (1ULL << 8))
#define TCR_SH_INNER (3ULL << 12)
#define CD_VALID (1ULL << 31)
#define CD_AA64  (1ULL << 41)
#define CD_REPORT (1ULL << 45)
#define CD_ACCESS (1ULL << 46)
#define CD_ASID_SET (1ULL << 47)
#define CD_EPD1 (1ULL << 30)
#define CR1_WB_ISH 0xd75U

struct smmu_tables {
    uint64_t l1[1U << (MAX_SID_BITS - STREAM_SPLIT)] ALIGNED(16384);
    uint64_t l2[1U << STREAM_SPLIT][8] ALIGNED(16384);
    uint64_t cd[8] ALIGNED(64);
    uint64_t ttbr[512] ALIGNED(PAGE_BYTES);
    uint64_t blocks[512] ALIGNED(PAGE_BYTES);
    uint64_t cmd[1U << CMDQ_LOG2][2] ALIGNED(256);
};

STATIC_ASSERT(SURFACE_PCIE_DMA_BASE + SURFACE_PCIE_DMA_SIZE +
              SURFACE_PCIE_DMA_EXTRA_BLOCKS * BLOCK_BYTES <= (1U << 30), wcn_dma_l2_span);

static int wait_register(volatile uint8_t *reg, uint32_t mask, uint32_t expected)
{
    for (unsigned attempt = 0; attempt < 2000; attempt++) {
        uint32_t actual;
        int rc = surface_wcn_try_read32(reg, &actual);
        if (rc)
            return rc;
        if ((actual & mask) == expected)
            return 0;
        udelay(5);
    }
    return -ETIMEDOUT;
}

static int set_control(volatile uint8_t *regs, uint32_t value)
{
    int rc = surface_wcn_try_write32(regs + CR0, value);
    return rc ? rc : wait_register(regs + CR0ACK, 0xffffffffU, value);
}

static int ensure_abort(volatile uint8_t *regs)
{
    uint32_t value;
    int rc = wait_register(regs + GBPA, GBPA_UPDATE, 0);
    if (!rc)
        rc = surface_wcn_try_read32(regs + GBPA, &value);
    if (rc || (value & GBPA_ABORT))
        return rc;
    rc = surface_wcn_try_write32(regs + GBPA, value | GBPA_UPDATE | GBPA_ABORT);
    return rc ? rc : wait_register(regs + GBPA, GBPA_UPDATE | GBPA_ABORT, GBPA_ABORT);
}

static int smmu_handoff(volatile uint8_t *regs, uint32_t id0)
{
    uint32_t id1, cr0, error, error_ack;
    int rc = surface_wcn_try_read32(regs + IDR1, &id1);
    if (rc) return rc;
    if (!(id0 & BIT(1)) || !(id0 & BIT(3)) || id0 == ~0U ||
        id1 == ~0U || (id1 & CONFIG_PRESET)) return -EOPNOTSUPP;
    rc = surface_wcn_try_read32(regs + CR0, &cr0);
    if (!rc) rc = wait_register(regs + CR0ACK, ~0U, cr0);
    /* Linux arm_smmu_device_reset: assert ABORT before disabling an inherited
     * SMMU, so the transition can never briefly enable untranslated DMA. */
    if (!rc) rc = ensure_abort(regs);
    if (!rc) rc = surface_wcn_try_write32(regs + IRQ_CTRL, 0);
    if (!rc) rc = wait_register(regs + IRQ_CTRLACK, ~0U, 0);
    if (!rc) rc = set_control(regs, 0);
    if (!rc) rc = surface_wcn_try_read32(regs + GERROR, &error);
    if (!rc) rc = surface_wcn_try_read32(regs + GERRORN, &error_ack);
    if (!rc && ((error ^ error_ack) & BIT(8))) rc = -EIO; /* service failure */
    if (!rc && error != error_ack)
        rc = surface_wcn_try_write32(regs + GERRORN, error);
    if (!rc)
        kinfo("[SURFACE-WCN] PCIe SMMUv3 firmware handoff complete (CR0 was 0x%x)\n", cr0);
    else
        kwarn("[SURFACE-WCN] PCIe SMMUv3 handoff rejected after reading IDR0=0x%x (%d)\n",
              id0, rc);
    return rc;
}

static int command_completion(volatile uint8_t *regs, unsigned expected)
{
    for (unsigned attempt = 0; attempt < 2000; attempt++) {
        uint32_t cons, error, ack;
        int rc = surface_wcn_try_read32(regs + CMDQ_CONS, &cons);
        if (!rc)
            rc = surface_wcn_try_read32(regs + GERROR, &error);
        if (!rc)
            rc = surface_wcn_try_read32(regs + GERRORN, &ack);
        if (rc)
            return rc;
        if ((cons & CMDQ_CONS_ERROR) || ((error ^ ack) & GERROR_MASK)) {
            kwarn("[SURFACE-WCN] SMMUv3 command rejected CONS=0x%x GERROR=0x%x\n",
                  cons, error ^ ack);
            return -EIO;
        }
        if (cons == expected)
            return 0;
        udelay(5);
    }
    return -ETIMEDOUT;
}

static int save_tables(struct surface_pcie_smmu *smmu)
{
    volatile uint8_t *r = smmu->regs;
    int rc = surface_wcn_try_read64(r + STRTAB_BASE, &smmu->old_strtab);
    if (!rc)
        rc = surface_wcn_try_read64(r + CMDQ_BASE, &smmu->old_cmdq);
    if (!rc)
        rc = surface_wcn_try_read32(r + STRTAB_CFG, &smmu->old_cfg);
    if (!rc)
        rc = surface_wcn_try_read32(r + CR1, &smmu->old_cr1);
    if (!rc)
        rc = surface_wcn_try_read32(r + CR2, &smmu->old_cr2);
    if (!rc)
        rc = surface_wcn_try_read32(r + CMDQ_PROD, &smmu->old_prod);
    if (!rc)
        rc = surface_wcn_try_read32(r + CMDQ_CONS, &smmu->old_cons);
    return rc;
}

static int write_tables(volatile uint8_t *r, uint64_t strtab, uint64_t cmdq,
                        uint32_t cfg, uint32_t cr1, uint32_t cr2, uint32_t prod, uint32_t cons)
{
    int rc = surface_wcn_try_write32(r + CR1, cr1);
    if (!rc)
        rc = surface_wcn_try_write32(r + CR2, cr2);
    if (!rc)
        rc = surface_wcn_try_write64(r + STRTAB_BASE, strtab);
    if (!rc)
        rc = surface_wcn_try_write32(r + STRTAB_CFG, cfg);
    if (!rc)
        rc = surface_wcn_try_write64(r + CMDQ_BASE, cmdq);
    if (!rc)
        rc = surface_wcn_try_write32(r + CMDQ_PROD, prod);
    if (!rc)
        rc = surface_wcn_try_write32(r + CMDQ_CONS, cons);
    return rc;
}

static int verify_tables(volatile uint8_t *r, uint64_t strtab, uint64_t cmdq, uint32_t cfg)
{
    uint64_t actual_strtab, actual_cmdq;
    uint32_t actual_cfg, cr1;
    int rc = surface_wcn_try_read64(r + STRTAB_BASE, &actual_strtab);
    if (!rc)
        rc = surface_wcn_try_read64(r + CMDQ_BASE, &actual_cmdq);
    if (!rc)
        rc = surface_wcn_try_read32(r + STRTAB_CFG, &actual_cfg);
    if (!rc)
        rc = surface_wcn_try_read32(r + CR1, &cr1);
    if (!rc && ((actual_strtab & 0x000fffffffffffffULL) != strtab ||
                (actual_cmdq & 0x000fffffffffffffULL) != cmdq ||
                (actual_cfg & 0x307ffU) != cfg || (cr1 & 0xfffU) != CR1_WB_ISH))
        rc = -EIO;
    if (!rc)
        rc = wait_register(r + CMDQ_PROD, ~0U, 0);
    if (!rc)
        rc = wait_register(r + CMDQ_CONS, ~0U, 0);
    return rc;
}

int surface_pcie_smmu_stop(struct surface_pcie_smmu *smmu)
{
    if (smmu->programmed) {
        int rc = set_control(smmu->regs, 0);
        if (!rc)
            rc = write_tables(smmu->regs, smmu->old_strtab, smmu->old_cmdq, smmu->old_cfg,
                              smmu->old_cr1, smmu->old_cr2, smmu->old_prod, smmu->old_cons);
        if (rc)
            return rc;
        /* Continue aborting untranslated PCIe DMA until a new owner attaches. */
        smmu->programmed = false;
    }
    driver_dma_buffer_put(smmu->tables);
    driver_dma_buffer_put(smmu->arena);
    for (unsigned i = 0; i < smmu->extra_count; i++) {
        driver_dma_buffer_put(smmu->extra[i]);
        smmu->extra[i] = NULL;
    }
    smmu->extra_count = 0;
    smmu->direct_blocks = 0;
    smmu->arena_dma = 0;
    smmu->firmware_owned = false;
    smmu->failed = false;
    smmu->tables = NULL;
    smmu->arena = NULL;
    return 0;
}

static void build_tables(struct surface_pcie_smmu *smmu, unsigned sid)
{
    struct smmu_tables *t = driver_dma_buffer_data(smmu->tables);
    uint64_t table = driver_dma_buffer_address(smmu->tables);
    uint64_t arena = driver_dma_buffer_address(smmu->arena);
    t->l1[sid >> STREAM_SPLIT] = (table + __builtin_offsetof(struct smmu_tables, l2)) |
                               (STREAM_SPLIT + 1);
    uint64_t *ste = t->l2[sid & ((1U << STREAM_SPLIT) - 1)];
    /* V, S1 translation, linear CD table. Non-PASID traffic uses CD 0. */
    ste[0] = (table + __builtin_offsetof(struct smmu_tables, cd)) | (5U << 1) | 1U;
    ste[1] = (3U << 6) | (3U << 4) | (3U << 2) | 2U;
    t->cd[0] = CD_ASID_SET | CD_ACCESS | CD_REPORT | CD_AA64 | CD_VALID |
               CD_EPD1 | TCR_SH_INNER | TCR_IF_WB | 32U;
    t->cd[1] = table + __builtin_offsetof(struct smmu_tables, ttbr);
    t->cd[3] = 0xffU; /* AttrIndx 0, normal write-back memory. */
    t->ttbr[SURFACE_PCIE_DMA_BASE >> 30] =
        (table + __builtin_offsetof(struct smmu_tables, blocks)) | 3U;
    unsigned first = (SURFACE_PCIE_DMA_BASE >> 21) & 511U;
    for (unsigned i = 0; i < SURFACE_PCIE_DMA_SIZE / BLOCK_BYTES; i++) {
        /* Block, AF, inner shareable, read/write, unprivileged, XN. */
        t->blocks[first + i] = (arena + i * BLOCK_BYTES) | DMA_BLOCK_FLAGS;
    }
    t->cmd[0][0] = 0x04; /* CFGI_ALL */
    t->cmd[0][1] = 31;
    t->cmd[1][0] = 0x30; /* TLBI_NSNH_ALL */
    t->cmd[2][0] = 0x46; /* CMD_SYNC with no MSI */
    dma_sync_for_device(t, sizeof(*t));
}

static int invalidate_tables(struct surface_pcie_smmu *smmu)
{
    int rc = command_completion(smmu->regs, smmu->command_prod);
    if (rc)
        return rc;
    struct smmu_tables *t = driver_dma_buffer_data(smmu->tables);
    unsigned prod = smmu->command_prod;
    unsigned mask = (1U << CMDQ_LOG2) - 1;
    t->cmd[prod & mask][0] = 0x30; /* TLBI_NSNH_ALL */
    t->cmd[prod & mask][1] = 0;
    prod = (prod + 1) & ((1U << (CMDQ_LOG2 + 1)) - 1);
    t->cmd[prod & mask][0] = 0x46; /* CMD_SYNC */
    t->cmd[prod & mask][1] = 0;
    prod = (prod + 1) & ((1U << (CMDQ_LOG2 + 1)) - 1);
    dma_sync_for_device(t, sizeof(*t));
    smmu->command_prod = prod;
    rc = surface_wcn_try_write32(smmu->regs + CMDQ_PROD, prod);
    return rc ? rc : command_completion(smmu->regs, prod);
}

unsigned surface_pcie_dma_blocks_free(const struct surface_pcie_smmu *smmu)
{
    unsigned used = smmu->firmware_owned ? smmu->direct_blocks : smmu->extra_count;
    return SURFACE_PCIE_DMA_EXTRA_BLOCKS - used;
}

static int allocate_direct(struct surface_pcie_smmu *smmu, struct device *dev,
                           size_t bytes, unsigned blocks, uint32_t *address)
{
    struct driver_dma_buffer *buffer;
    int rc = driver_dma_buffer_create(dev, bytes, PAGE_BYTES, &buffer);
    if (rc)
        return rc;
    uint64_t pa = driver_dma_buffer_address(buffer);
    if (!pa || pa > DMA_MASK_32BIT || bytes - 1 > DMA_MASK_32BIT - pa) {
        driver_dma_buffer_put(buffer);
        return -ERANGE;
    }
    dma_sync_for_device(driver_dma_buffer_data(buffer), bytes);
    smmu->extra[smmu->extra_count++] = buffer;
    smmu->direct_blocks += blocks;
    *address = (uint32_t)pa;
    return 0;
}

int surface_pcie_smmu_alloc(struct surface_pcie_smmu *smmu, struct device *dev,
                            size_t bytes, uint32_t *iova)
{
    if (!iova)
        return -EINVAL;
    *iova = 0;
    if (!smmu->arena_dma || smmu->failed)
        return -ENODEV;
    unsigned available = surface_pcie_dma_blocks_free(smmu);
    if (!bytes || bytes > (size_t)available * BLOCK_BYTES)
        return bytes ? -ENOSPC : -EINVAL;
    unsigned blocks = (bytes + BLOCK_BYTES - 1) / BLOCK_BYTES;
    if (smmu->firmware_owned)
        return allocate_direct(smmu, dev, bytes, blocks, iova);
    unsigned start = smmu->extra_count;
    int rc = 0;
    for (unsigned i = 0; i < blocks; i++) {
        rc = driver_dma_buffer_create(dev, BLOCK_BYTES, BLOCK_BYTES, &smmu->extra[start + i]);
        if (rc) {
            for (unsigned j = 0; j < i; j++) {
                driver_dma_buffer_put(smmu->extra[start + j]);
                smmu->extra[start + j] = NULL;
            }
            return rc;
        }
        dma_sync_for_device(driver_dma_buffer_data(smmu->extra[start + i]), BLOCK_BYTES);
    }
    /* Record ownership before publishing any table entry. On a hardware
     * error only full controller shutdown can release these allocations. */
    smmu->extra_count += blocks;
    struct smmu_tables *t = driver_dma_buffer_data(smmu->tables);
    uint32_t address = SURFACE_PCIE_DMA_BASE + SURFACE_PCIE_DMA_SIZE + start * BLOCK_BYTES;
    unsigned first = address >> 21;
    for (unsigned i = 0; i < blocks; i++)
        t->blocks[first + i] = driver_dma_buffer_address(smmu->extra[start + i]) | DMA_BLOCK_FLAGS;
    rc = invalidate_tables(smmu);
    if (rc) {
        smmu->failed = true;
        kwarn("[SURFACE-WCN] SMMUv3 DMA expansion failed (%d), backing retained\n", rc);
        return rc;
    }
    *iova = address;
    return 0;
}

int surface_pcie_smmu_release_unpublished(struct surface_pcie_smmu *smmu, unsigned first)
{
    if (!surface_pcie_dma_ready(smmu) || first > smmu->extra_count)
        return -EINVAL;
    if (first == smmu->extra_count)
        return 0;
    if (!smmu->firmware_owned) {
        struct smmu_tables *tables = driver_dma_buffer_data(smmu->tables);
        unsigned base = (SURFACE_PCIE_DMA_BASE + SURFACE_PCIE_DMA_SIZE) / BLOCK_BYTES;
        memset(&tables->blocks[base + first], 0,
               (smmu->extra_count - first) * sizeof(tables->blocks[0]));
        int rc = invalidate_tables(smmu);
        if (rc) {
            smmu->failed = true;
            return rc; /* Do not reuse memory after an uncertain invalidation. */
        }
    }
    while (smmu->extra_count > first) {
        unsigned index = --smmu->extra_count;
        struct driver_dma_buffer *buffer = smmu->extra[index];
        if (smmu->firmware_owned) {
            size_t bytes = driver_dma_buffer_size(buffer);
            smmu->direct_blocks -= (bytes + BLOCK_BYTES - 1) / BLOCK_BYTES;
        }
        smmu->extra[index] = NULL;
        driver_dma_buffer_put(buffer);
    }
    return 0;
}

static void transfer_dma(void *target, void *buffer, size_t bytes, bool to_device)
{
    if (to_device) {
        memcpy(target, buffer, bytes);
        dma_sync_for_device(target, bytes);
    } else {
        dma_sync_for_cpu(target, bytes);
        memcpy(buffer, target, bytes);
    }
}

static int copy_dma(struct surface_pcie_smmu *smmu, uint32_t iova,
                     void *data, size_t bytes, bool to_device)
{
    if (!smmu->arena_dma || smmu->failed)
        return -ENODEV;
    if (!data)
        return -EINVAL;
    if (smmu->firmware_owned) {
        for (unsigned i = 0; i < smmu->extra_count; i++) {
            struct driver_dma_buffer *region = smmu->extra[i];
            uint64_t base = driver_dma_buffer_address(region);
            size_t size = driver_dma_buffer_size(region);
            if (iova >= base && iova - base < size && bytes <= size - (iova - base)) {
                uint8_t *target = driver_dma_buffer_data(region);
                transfer_dma(target + (iova - base), data, bytes, to_device);
                return 0;
            }
        }
        return -EINVAL;
    }
    uint32_t first = SURFACE_PCIE_DMA_BASE + SURFACE_PCIE_DMA_SIZE;
    size_t mapped = (size_t)smmu->extra_count * BLOCK_BYTES;
    if (iova < first || iova - first > mapped || bytes > mapped - (iova - first))
        return -EINVAL;
    size_t offset = iova - first;
    uint8_t *buffer = data;
    while (bytes) {
        unsigned block = offset / BLOCK_BYTES;
        unsigned within = offset % BLOCK_BYTES;
        size_t count = BLOCK_BYTES - within;
        if (count > bytes)
            count = bytes;
        uint8_t *target = driver_dma_buffer_data(smmu->extra[block]);
        transfer_dma(target + within, buffer, count, to_device);
        bytes -= count;
        buffer += count;
        offset += count;
    }
    return 0;
}

int surface_pcie_smmu_write(struct surface_pcie_smmu *smmu, uint32_t iova,
                            const void *data, size_t bytes)
{
    return copy_dma(smmu, iova, (void *)data, bytes, true);
}

int surface_pcie_smmu_read(struct surface_pcie_smmu *smmu, uint32_t iova,
                           void *data, size_t bytes)
{
    return copy_dma(smmu, iova, data, bytes, false);
}

int surface_pcie_smmu_start(struct surface_pcie_smmu *smmu, struct device *dev,
                           volatile uint8_t *r, unsigned sid)
{
    if (smmu->tables || smmu->arena)
        return -EBUSY;
    unsigned bits = STREAM_SPLIT + 1;
    while (bits < MAX_SID_BITS && sid >= (1U << bits))
        bits++;
    if (sid >= (1U << bits))
        return -EINVAL;
    uint32_t id0, id1, id5, cr0, ack;
    int rc = surface_wcn_try_read32(r + IDR0, &id0);
    if (!rc)
        rc = surface_wcn_try_read32(r + IDR1, &id1);
    if (!rc)
        rc = surface_wcn_try_read32(r + IDR5, &id5);
    if (!rc)
        rc = surface_wcn_try_read32(r + CR0, &cr0);
    if (!rc)
        rc = surface_wcn_try_read32(r + CR0ACK, &ack);
    if (rc)
        return rc;
    /* Require stage 1, AArch64 tables, 2-level streams and 4 KiB granules. */
    if (!(id0 & BIT(1)) || !(id0 & BIT(3)) || ((id0 >> 27) & 3U) != 1U ||
        !(id5 & BIT(4)) || (id1 & CONFIG_PRESET) ||
        (id1 & 63U) < bits || ((id1 >> 21) & 31U) < CMDQ_LOG2)
        return -EOPNOTSUPP;
    if (cr0 || ack)
        return -EBUSY;

    smmu->regs = r;
    rc = save_tables(smmu);
    if (!rc)
        rc = dma_set_mask(dev, DMA_MASK_32BIT);
    if (!rc)
        rc = driver_dma_buffer_create(dev, sizeof(struct smmu_tables), 16384, &smmu->tables);
    if (!rc)
        rc = driver_dma_buffer_create(dev, SURFACE_PCIE_DMA_SIZE, BLOCK_BYTES, &smmu->arena);
    if (!rc)
        rc = ensure_abort(r);
    if (rc)
        goto fail;

    build_tables(smmu, sid);
    uint64_t base = driver_dma_buffer_address(smmu->tables);
    uint64_t cmdq = base + __builtin_offsetof(struct smmu_tables, cmd);
    uint32_t cfg = (1U << 16) | (STREAM_SPLIT << 6) | bits;
    smmu->programmed = true;
    rc = write_tables(r, base, cmdq | CMDQ_LOG2, cfg, CR1_WB_ISH, 6, 0, 0);
    if (!rc)
        rc = verify_tables(r, base, cmdq | CMDQ_LOG2, cfg);
    if (!rc)
        rc = set_control(r, CMDQ_ENABLE);
    if (!rc)
        rc = surface_wcn_try_write32(r + CMDQ_PROD, 3);
    if (!rc)
        rc = command_completion(r, 3);
    if (!rc)
        rc = set_control(r, SMMU_ENABLE | CMDQ_ENABLE);
    if (!rc) {
        smmu->command_prod = 3;
        smmu->arena_dma = SURFACE_PCIE_DMA_BASE;
        kinfo("[SURFACE-WCN] SMMUv3 SID=0x%x mapped DMA arena, IOVA 0x%x bytes=0x%x\n",
              sid, SURFACE_PCIE_DMA_BASE, SURFACE_PCIE_DMA_SIZE);
        return 0;
    }

fail: {
        int undo = surface_pcie_smmu_stop(smmu);
        return undo ? undo : rc;
    }
}

int surface_pcie_dma_start(struct surface_pcie_smmu *smmu, struct device *dev,
                           volatile uint8_t *regs, unsigned sid)
{
    if (smmu->tables || smmu->arena)
        return -EBUSY;
    uint32_t id0;
    int rc = surface_wcn_try_read32(regs + IDR0, &id0);
    if (!rc) {
        rc = smmu_handoff(regs, id0);
        return rc ? rc : surface_pcie_smmu_start(smmu, dev, regs, sid);
    }
    if (rc != -EIO)
        return rc;

    /* On Romulus13 under Gunyah the SMMU register window aborts accesses
     * and PCIe uses firmware-provided DMA, as in the Linux EL1 DT.
     * Only a fault on the initial, read-only ID probe selects this path. */
    rc = dma_set_mask(dev, DMA_MASK_32BIT);
    if (!rc)
        rc = driver_dma_buffer_create(dev, SURFACE_PCIE_DMA_SIZE, BLOCK_BYTES, &smmu->arena);
    if (rc)
        return rc;
    uint64_t pa = driver_dma_buffer_address(smmu->arena);
    if (!pa || pa > DMA_MASK_32BIT - (SURFACE_PCIE_DMA_SIZE - 1)) {
        surface_pcie_smmu_stop(smmu);
        return -ERANGE;
    }
    smmu->arena_dma = (uint32_t)pa;
    smmu->firmware_owned = true;
    kinfo("[SURFACE-WCN] PCIe SMMUv3 owned by firmware; DMA arena 0x%x bytes=0x%x\n",
          smmu->arena_dma, SURFACE_PCIE_DMA_SIZE);
    return 0;
}

#endif
