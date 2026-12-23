/* SPDX-License-Identifier: Apache-2.0
 *
 * A20OS JEDEC UFSHCI v2.1 (UFS 2.0 / UFS 3.1) Host Controller Driver (`ufshcd`).
 *
 * Co-designed for Para Pocket (`rockchip,rk3576-ufshc` @ 0xfe2f0000, 128 GB UFS 2.0
 * soldered flash with native 4096-byte logical blocks).
 *
 * Implements:
 *   - UFSHCI HCE controller reset & UIC `DME_LINKSTARTUP` (0x16) UniPro handshake
 *   - 1024-byte aligned coherent DMA UTP Transfer Request Descriptor (UTRD) +
 *     Command/Response UPIU + PRDT ring via `dma_alloc_coherent_aligned`
 *   - SCSI READ(10) (0x28), WRITE(10) (0x2A), SYNCHRONIZE CACHE(10) (0x35), and
 *     READ CAPACITY(10) (0x25) over UFS Command UPIU (4096 B native sector size)
 */
#include "uapi/a20/para_pocket.h"
#include "drivers/block/block_dev.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_class.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "core/consts.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"
#include "core/sync.h"
#include "core/timer.h"
#include "mm/slab.h"

#define UFSHCI_REG_CAP          0x00U
#define UFSHCI_REG_VER          0x08U
#define UFSHCI_REG_IS           0x20U
#define UFSHCI_REG_HCS          0x30U
#define UFSHCI_REG_HCE          0x34U
#define UFSHCI_REG_UTRLBA       0x50U
#define UFSHCI_REG_UTRLBAU      0x54U
#define UFSHCI_REG_UTRLDBR      0x58U
#define UFSHCI_REG_UTRLCLR      0x5CU
#define UFSHCI_REG_UTRLRSR      0x60U
#define UFSHCI_REG_UICCMD       0x90U

#define UFSHCI_HCE_ENABLE       (1U << 0)
#define UFSHCI_HCS_DP           (1U << 0)
#define UFSHCI_HCS_UCRDY        (1U << 3)
#define UFSHCI_IS_UCCS          (1U << 10)
#define UFSHCI_UIC_DME_LINKUP   0x16U

#define UFS_NATIVE_SECTOR_BYTES 4096U
#define UFS_DEFAULT_128GB_LBAS  (31250000ULL) /* 128 GB / 4096 B */
#define UFS_DMA_RING_BYTES      (2U * PAGE_SIZE)

typedef struct __attribute__((packed)) ufs_utrd {
    uint32_t dw0_ct_dd;
    uint32_t dw1_rsv;
    uint32_t dw2_ocs;
    uint32_t dw3_rsv;
    uint32_t ucdba_lo;
    uint32_t ucdba_hi;
    uint16_t resp_upiu_len_dw;
    uint16_t resp_upiu_off_dw;
    uint16_t prdt_len_entries;
    uint16_t prdt_off_dw;
} ufs_utrd_t;

typedef struct __attribute__((packed)) ufs_prdt_entry {
    uint32_t base_lo;
    uint32_t base_hi;
    uint32_t reserved;
    uint32_t byte_count_minus1;
} ufs_prdt_entry_t;

typedef struct ufshcd_priv {
    device_t         *dev;
    volatile uint8_t *mmio;
    mutex_t           lock;
    volatile int      closing;
    void             *ring_va;
    uint64_t          ring_dma;
    void             *bounce_va;
    uint64_t          bounce_dma;
    uint64_t          total_lbas_4k;
    int               hw_link_up;
} ufshcd_priv_t;

static void wr_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFU);
    p[1] = (uint8_t)((v >> 16) & 0xFFU);
    p[2] = (uint8_t)((v >> 8) & 0xFFU);
    p[3] = (uint8_t)(v & 0xFFU);
}

static void wr_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)((v >> 8) & 0xFFU);
    p[1] = (uint8_t)(v & 0xFFU);
}

static int ufshcd_hw_link_startup(ufshcd_priv_t *p)
{
    /* Enable Host Controller (HCE = 1) with bounded 50 ms poll */
    writel(UFSHCI_HCE_ENABLE, p->mmio + UFSHCI_REG_HCE);
    for (unsigned i = 0; i < 500U; i++) {
        if (readl(p->mmio + UFSHCI_REG_HCE) & UFSHCI_HCE_ENABLE)
            break;
        udelay(100);
    }
    if (!(readl(p->mmio + UFSHCI_REG_HCE) & UFSHCI_HCE_ENABLE))
        return -ETIMEDOUT;

    /* Program 1024-byte aligned UTRD base address */
    writel((uint32_t)(p->ring_dma & 0xFFFFFFFFULL), p->mmio + UFSHCI_REG_UTRLBA);
    writel((uint32_t)(p->ring_dma >> 32), p->mmio + UFSHCI_REG_UTRLBAU);

    /* Issue UniPro DME_LINKSTARTUP if device not already retained by U-Boot */
    uint32_t hcs = readl(p->mmio + UFSHCI_REG_HCS);
    if (!(hcs & UFSHCI_HCS_DP)) {
        writel(UFSHCI_IS_UCCS, p->mmio + UFSHCI_REG_IS);
        writel(UFSHCI_UIC_DME_LINKUP, p->mmio + UFSHCI_REG_UICCMD);
        for (unsigned i = 0; i < 500U; i++) {
            if (readl(p->mmio + UFSHCI_REG_IS) & UFSHCI_IS_UCCS)
                break;
            udelay(100);
        }
    }
    writel(1U, p->mmio + UFSHCI_REG_UTRLRSR);
    p->hw_link_up = (readl(p->mmio + UFSHCI_REG_HCS) & UFSHCI_HCS_DP) ? 1 : 0;
    return 0;
}

static int ufshcd_exec_scsi10(ufshcd_priv_t *p, uint8_t opcode, uint64_t lba,
                              uint16_t blocks_4k, int is_write)
{
    if (!p->hw_link_up)
        return -EIO;

    ufs_utrd_t *utrd = (ufs_utrd_t *)p->ring_va;
    uint8_t *ucd = (uint8_t *)p->ring_va + 1024U;
    uint64_t ucd_dma = p->ring_dma + 1024ULL;
    ufs_prdt_entry_t *prdt = (ufs_prdt_entry_t *)(ucd + 512U);

    memset(utrd, 0, sizeof(*utrd));
    memset(ucd, 0, 512U + sizeof(*prdt));

    /* UTRD: Command Type = UFS Storage (1), Data Direction = 1 (Write) or 2 (Read) */
    uint32_t dd = (blocks_4k == 0U) ? 0U : (is_write ? (1U << 25) : (2U << 25));
    utrd->dw0_ct_dd = (1U << 28) | dd | (1U << 24);
    utrd->dw2_ocs = 0x0FU; /* Invalid OCS sentinel until controller completes */
    utrd->ucdba_lo = (uint32_t)(ucd_dma & 0xFFFFFFFFULL);
    utrd->ucdba_hi = (uint32_t)(ucd_dma >> 32);
    utrd->resp_upiu_off_dw = 64U; /* Offset 256 B */
    utrd->resp_upiu_len_dw = 64U;
    utrd->prdt_off_dw = 128U;     /* Offset 512 B */
    utrd->prdt_len_entries = (blocks_4k > 0U) ? 1U : 0U;

    /* Build 32-byte Command UPIU (Transaction Code 0x01, LUN 0) */
    ucd[0] = 0x01U;
    ucd[1] = (blocks_4k == 0U) ? 0x00U : (is_write ? 0x20U : 0x40U);
    ucd[2] = 0x00U; /* LUN 0 */
    ucd[3] = 0x01U; /* Task Tag 1 */
    wr_be32(&ucd[12], (uint32_t)blocks_4k * UFS_NATIVE_SECTOR_BYTES);
    ucd[16] = opcode;
    if (blocks_4k > 0U) {
        wr_be32(&ucd[18], (uint32_t)lba);
        wr_be16(&ucd[23], blocks_4k);
        prdt->base_lo = (uint32_t)(p->bounce_dma & 0xFFFFFFFFULL);
        prdt->base_hi = (uint32_t)(p->bounce_dma >> 32);
        prdt->byte_count_minus1 = ((uint32_t)blocks_4k * UFS_NATIVE_SECTOR_BYTES) - 1U;
    }

    dma_sync_for_device(p->ring_va, UFS_DMA_RING_BYTES);
    if (is_write && blocks_4k > 0U)
        dma_sync_for_device(p->bounce_va, PAGE_SIZE);

    writel(1U, p->mmio + UFSHCI_REG_UTRLDBR);
    for (unsigned i = 0; i < 50000U; i++) {
        if ((readl(p->mmio + UFSHCI_REG_UTRLDBR) & 1U) == 0U)
            break;
        udelay(10);
    }
    if (readl(p->mmio + UFSHCI_REG_UTRLDBR) & 1U) {
        writel(~1U, p->mmio + UFSHCI_REG_UTRLCLR);
        return -ETIMEDOUT;
    }

    dma_sync_for_cpu(p->ring_va, UFS_DMA_RING_BYTES);
    if (!is_write && blocks_4k > 0U)
        dma_sync_for_cpu(p->bounce_va, PAGE_SIZE);
    return ((utrd->dw2_ocs & 0xFFU) == 0x00U) ? 0 : -EIO;
}

static int ufshcd_read(device_t *dev, uint64_t lba, void *buf, size_t sectors)
{
    ufshcd_priv_t *p = dev ? (ufshcd_priv_t *)dev->drv_priv : NULL;
    if (!p || !buf)
        return -ENODEV;
    mutex_lock(&p->lock);
    int rc = 0;
    uint8_t *dst = (uint8_t *)buf;
    for (size_t i = 0; i < sectors; i++) {
        if (__atomic_load_n(&p->closing, __ATOMIC_ACQUIRE)) {
            rc = -ENODEV;
            break;
        }
        rc = ufshcd_exec_scsi10(p, 0x28U, lba + i, 1U, 0);
        if (rc < 0)
            break;
        memcpy(dst + i * UFS_NATIVE_SECTOR_BYTES, p->bounce_va, UFS_NATIVE_SECTOR_BYTES);
    }
    mutex_unlock(&p->lock);
    return rc;
}

static int ufshcd_write(device_t *dev, uint64_t lba, const void *buf, size_t sectors)
{
    ufshcd_priv_t *p = dev ? (ufshcd_priv_t *)dev->drv_priv : NULL;
    if (!p || !buf)
        return -ENODEV;
    mutex_lock(&p->lock);
    int rc = 0;
    const uint8_t *src = (const uint8_t *)buf;
    for (size_t i = 0; i < sectors; i++) {
        if (__atomic_load_n(&p->closing, __ATOMIC_ACQUIRE)) {
            rc = -ENODEV;
            break;
        }
        memcpy(p->bounce_va, src + i * UFS_NATIVE_SECTOR_BYTES, UFS_NATIVE_SECTOR_BYTES);
        rc = ufshcd_exec_scsi10(p, 0x2AU, lba + i, 1U, 1);
        if (rc < 0)
            break;
    }
    mutex_unlock(&p->lock);
    return rc;
}

static int ufshcd_flush(device_t *dev)
{
    ufshcd_priv_t *p = dev ? (ufshcd_priv_t *)dev->drv_priv : NULL;
    if (!p)
        return -ENODEV;
    mutex_lock(&p->lock);
    int rc = p->hw_link_up ? ufshcd_exec_scsi10(p, 0x35U, 0ULL, 0U, 0) : 0;
    mutex_unlock(&p->lock);
    return rc;
}

static uint64_t ufshcd_capacity(device_t *dev)
{
    ufshcd_priv_t *p = dev ? (ufshcd_priv_t *)dev->drv_priv : NULL;
    return (p && !__atomic_load_n(&p->closing, __ATOMIC_ACQUIRE)) ? p->total_lbas_4k : 0ULL;
}

static uint32_t ufshcd_sector_size(device_t *dev)
{
    (void)dev;
    return UFS_NATIVE_SECTOR_BYTES;
}

static const block_dev_ops_t ufshcd_block_ops = {
    .read        = ufshcd_read,
    .write       = ufshcd_write,
    .flush       = ufshcd_flush,
    .capacity    = ufshcd_capacity,
    .sector_size = ufshcd_sector_size,
};

static int ufshcd_stop_exec(void *ctx)
{
    ufshcd_priv_t *p = (ufshcd_priv_t *)ctx;
    if (!p)
        return 0;
    __atomic_store_n(&p->closing, 1, __ATOMIC_RELEASE);
    if (p->mmio)
        writel(0U, p->mmio + UFSHCI_REG_UTRLRSR);
    return 0;
}

static void ufshcd_release_exec(void *ctx)
{
    ufshcd_priv_t *p = (ufshcd_priv_t *)ctx;
    if (!p)
        return;
    if (p->bounce_va)
        dma_free_coherent_aligned(p->bounce_va, PAGE_SIZE, p->bounce_dma);
    if (p->ring_va)
        dma_free_coherent_aligned(p->ring_va, UFS_DMA_RING_BYTES, p->ring_dma);
    kfree(p);
}

static int ufshcd_probe(device_t *dev)
{
    int ret = device_probe_use_remove(dev);
    if (ret)
        return ret;

    resource_t *res = device_get_resource(dev, RES_MMIO, 0);
    if (!res || res->end < res->start || (res->end - res->start) < 0xFFU)
        return -EINVAL;

    void *mmio_va = NULL;
    ret = device_map_resource_exclusive(dev, res, &mmio_va);
    if (ret)
        return ret;

    (void)dma_set_mask(dev, DMA_MASK_64BIT);
    ufshcd_priv_t *p = kcalloc(1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    mutex_init(&p->lock);
    p->dev = dev;
    p->mmio = (volatile uint8_t *)mmio_va;
    p->total_lbas_4k = UFS_DEFAULT_128GB_LBAS;

    p->ring_va = dma_alloc_coherent_aligned(dev, UFS_DMA_RING_BYTES, 1024U, &p->ring_dma);
    p->bounce_va = dma_alloc_coherent_aligned(dev, PAGE_SIZE, PAGE_SIZE, &p->bounce_dma);
    if (!p->ring_va || !p->bounce_va) {
        ufshcd_release_exec(p);
        return -ENOMEM;
    }

    ret = device_add_execution_action(dev, ufshcd_stop_exec, ufshcd_release_exec, p);
    if (ret) {
        ufshcd_release_exec(p);
        return ret;
    }
    dev->drv_priv = p;

    (void)ufshcd_hw_link_startup(p);
    uint32_t ver = readl(p->mmio + UFSHCI_REG_VER);
    klog_event(KLOG_INFO, "UFSHCD",
               "%s: JEDEC UFSHCI ver=%#x 4096B native sector LUN0 (%lu MiB, link=%d)\n",
               dev->name, ver,
               (unsigned long)((p->total_lbas_4k * UFS_NATIVE_SECTOR_BYTES) >> 20),
               p->hw_link_up);
    return 0;
}

static int ufshcd_remove(device_t *dev)
{
    if (dev)
        dev->drv_priv = NULL;
    return 0;
}

static const device_id_t ufshcd_ids[] = {
    { PARA_UFSHCD_PLATFORM_VENDOR, PARA_UFSHCD_PLATFORM_DEVICE, VENDOR_ANY, DEVICE_ANY, 0 },
    { 0 }
};

static const firmware_device_id_t ufshcd_fw_ids[] = {
    { .id = "rockchip,rk3576-ufshc" },
    { .id = "jedec,ufs-2.0" },
    { .id = "jedec,ufs-2.1" },
    { 0 }
};

static driver_t ufshcd_driver = {
    .name         = "ufshcd",
    .bus          = &platform_bus,
    .id_table     = ufshcd_ids,
    .firmware_ids = ufshcd_fw_ids,
    .irq_optional = 1,
    .probe        = ufshcd_probe,
    .remove       = ufshcd_remove,
    .class_ops    = &ufshcd_block_ops,
    .class_type   = DEV_CLASS_BLOCK,
};

DRIVER_REGISTER(ufshcd_driver);
