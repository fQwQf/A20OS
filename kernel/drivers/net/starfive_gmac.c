/*
 * A20OS StarFive EQOS GMAC driver.
 *
 * Developed for the StarFive VisionFive 2 board, referencing RocketOS (MIT)
 * board/driver bring-up.  See docs/zh/ACKNOWLEDGMENTS.md and
 * docs/zh/platforms/physical-boards.md.
 *
 * LOCK_ORDER: control_lock owns task-context initialization/MDIO. The ring
 * spinlock protects short packet operations. Managed stop closes admission
 * before trying either lock, and polls hardware only with interrupts enabled.
 * The board owns GMAC clocks/reset; they remain on for checked DMA SWR.
 * Static DMA slots survive failed probe/stop until final managed release.
 */

#include "drivers/net/starfive_gmac.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_class.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "mm/mm.h"
#include "core/defs.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/sync.h"
#include "core/timer.h"

/* ============================================================
 * EQOS (Enhanced Quality of Service) GMAC Register Offsets
 * ============================================================ */

#define MAC_BASE  0x0000
#define MTL_BASE  0x0000
#define DMA_BASE  0x1000

/* MAC registers */
#define MAC_CONFIGURATION        (MAC_BASE + 0x0000)
#define MAC_FRAME_FILTER         (MAC_BASE + 0x0008)
#define MAC_HASH_TABLE_REG0      (MAC_BASE + 0x0008)
#define MAC_MII_ADDR             (MAC_BASE + 0x0200)
#define MAC_MII_DATA             (MAC_BASE + 0x0204)
#define MAC_FLOW_CTRL            (MAC_BASE + 0x0070)
#define MAC_RXQ_CTRL0            0x00A0
#define MAC_INTERRUPT_ENABLE     0x00B4
#define MAC_VERSION              0x0110
#define MAC_DEBUG                (MAC_BASE + 0x005C)
#define MAC_HW_FEATURE0          (MAC_BASE + 0x011C)
#define MAC_HW_FEATURE1          (MAC_BASE + 0x0120)
#define MAC_HW_FEATURE2          (MAC_BASE + 0x0124)
#define MAC_MDIO_INTR_STATUS     (MAC_BASE + 0x0140)
#define MAC_ADDR0_HIGH           (MAC_BASE + 0x0300)
#define MAC_ADDR0_LOW            (MAC_BASE + 0x0304)

/* MTL registers */
#define MTL_OPERATION_MODE       0x0C00
#define MTL_TXQ0_OPERATION_MODE  0x0D00
#define MTL_RXQ0_OPERATION_MODE  0x0D30
#define MTL_RXQ0_MISSED_PKT      0x0D40

/* DMA registers */
#define DMA_MODE                 (DMA_BASE + 0x0000)
#define DMA_SYSBUS_MODE          (DMA_BASE + 0x0004)
#define DMA_STATUS                (DMA_BASE + 0x0008)
#define DMA_DEBUG_STATUS0         (DMA_BASE + 0x000C)
#define DMA_DEBUG_CH0_PROCESS     (0xFFU << 8)
#define DMA_CH0_CONTROL          (DMA_BASE + 0x0100)
#define DMA_CH0_TX_CONTROL       (DMA_BASE + 0x0104)
#define DMA_CH0_RX_CONTROL       (DMA_BASE + 0x0108)
#define DMA_CH0_TXDESC_LIST_HADDR (DMA_BASE + 0x0110)
#define DMA_CH0_TXDESC_LIST_ADDR (DMA_BASE + 0x0114)
#define DMA_CH0_RXDESC_LIST_HADDR (DMA_BASE + 0x0118)
#define DMA_CH0_RXDESC_LIST_ADDR (DMA_BASE + 0x011C)
#define DMA_CH0_TXDESC_TAIL_PTR  (DMA_BASE + 0x0120)
#define DMA_CH0_RXDESC_TAIL_PTR  (DMA_BASE + 0x0128)
#define DMA_CH0_TXDESC_RING_LEN  (DMA_BASE + 0x012C)
#define DMA_CH0_RXDESC_RING_LEN  (DMA_BASE + 0x0130)
#define DMA_CH0_INTERRUPT_ENABLE (DMA_BASE + 0x0134)
#define DMA_CH0_STATUS           (DMA_BASE + 0x0160)

/* MAC Configuration bits */
#define MAC_CONF_RE       (1U << 0)
#define MAC_CONF_TE       (1U << 1)
#define MAC_CONF_DM       (1U << 13)
#define MAC_CONF_DO       (1U << 10)
#define MAC_CONF_IPC      (1U << 27)
#define MAC_CONF_PS       (1U << 15)
#define MAC_CONF_FES      (1U << 14)

/* Clause 22: C45E[1] stays clear; GOC[3:2]=3 reads, =1 writes. GB[0]
 * covers the complete transfer. CR is the CSR-clock range selector. */
/* MII Address bits */
#define MII_ADDR_GB       (1U << 0)
#define MII_ADDR_GOC_READ (3U << 2)
#define MII_ADDR_GOC_WRITE (1U << 2)
#define MII_ADDR_CR_SHIFT 8
#define MII_ADDR_CR_MASK  (0xFU << MII_ADDR_CR_SHIFT)
#define MII_ADDR_GR_SHIFT 16
#define MII_ADDR_PA_SHIFT 21

/* MTL Operation Mode bits */
#define MTL_OP_MODE_DTXSTS  (1U << 1)
#define MTL_OP_MODE_RAA_SP  (1U << 2)

/* MTL Queue Operation Mode bits */
#define MTL_TXQ0_TSF      (1U << 1)
#define MTL_TXQ0_FTQ      (1U << 0)
#define MTL_TXQ0_TXQEN    (1U << 3)
#define MTL_TXQ0_TTC_SHIFT 4
#define MTL_TXQ0_TQS_SHIFT 16

#define MTL_RXQ0_RTC_SHIFT 3
#define MTL_RXQ0_RQS_SHIFT 20
#define MTL_RXQ0_RXQEN    (1U << 0)

/* DMA_MODE[0] SWR is a self-clearing software reset: the DMA clears it once the
 * reset has completed, and every DMA register is back at its reset value at
 * that point.  Nothing else in the block may be programmed before that clear is
 * observed, or the write is wiped by the reset that follows it. */
/* DMA bits */
#define DMA_MODE_SWR      (1U << 0)

#define DMA_SYSBUS_MODE_EAME (1U << 11)
#define DMA_SYSBUS_MODE_BLEN4 (1U << 1)
#define DMA_SYSBUS_MODE_BLEN8 (1U << 2)
#define DMA_SYSBUS_MODE_BLEN16 (1U << 3)

#define DMA_CH0_CONTROL_PBLX8 (1U << 16)
#define DMA_CH0_CONTROL_DSL_SHIFT 18
#define DMA_CH0_CONTROL_DSL_MASK (7U << DMA_CH0_CONTROL_DSL_SHIFT)
/* JH7110 AXI data bus is 64 bits: 16 bytes + 6 * 8 = 64-byte stride. */
#define DMA_CH0_CONTROL_DSL (6U << DMA_CH0_CONTROL_DSL_SHIFT)

#define DMA_CH0_TX_CONTROL_ST  (1U << 0)
#define DMA_CH0_TX_CONTROL_OSP (1U << 4)
#define DMA_CH0_TX_CONTROL_TXPBL_SHIFT 16
#define DMA_CH0_TX_CONTROL_TXPBL_MASK  (0x3FU << 16)

#define DMA_CH0_RX_CONTROL_SR  (1U << 0)
#define DMA_CH0_RX_CONTROL_RBSZ_SHIFT 1
#define DMA_CH0_RX_CONTROL_RBSZ_MASK  (0x7FFFU << 1)
#define DMA_CH0_RX_CONTROL_RXPBL_SHIFT 16
#define DMA_CH0_RX_CONTROL_RXPBL_MASK  (0x3FU << 16)

#define DMA_CH0_STATUS_TI  (1U << 0)
#define DMA_CH0_STATUS_RI  (1U << 6)
#define DMA_CH0_STATUS_AIS (1U << 14)
#define DMA_CH0_STATUS_NIS (1U << 15)

/* Descriptor bits.  For EQOS ring descriptors the TX length is programmed in
 * des2 and des3 carries OWN/FD/LD plus the frame length, matching the
 * VisionFive 2 DWMAC4 ring format. */
#define DESC3_OWN     (1U << 31)
#define DESC3_FD      (1U << 29)
#define DESC3_LD      (1U << 28)
#define DESC3_BUF1V   (1U << 24)
#define DESC3_ES      (1U << 15)
#define DESC3_CTXT    (1U << 30)
#define DESC2_IOC_BIT (1U << 31)

#define GMAC_DESC_NUM 16
#define GMAC_BUF_SIZE 1536
#define GMAC_WAIT_LOOPS 1000000U

typedef struct {
    uint32_t des0;
    uint32_t des1;
    uint32_t des2;
    uint32_t des3;
    uint32_t padding[12];
} dma_desc_t;

_Static_assert(sizeof(dma_desc_t) == 64, "EQOS descriptor cache isolation");

#define GMAC_MAX_INSTANCES 4

typedef struct {
    uintptr_t base;
    int       valid;
    device_t *owner;
    int closing;
    int ready;
    int stopped;
    int hardware_owned;
    uint32_t version;
    uint32_t feature1;
    mutex_t control_lock;
    spinlock_t lock;

    /* Rings and payload buffers are one device DMA allocation.  Descriptor
     * and tail-pointer addresses are derived from ring_dma_base plus an
     * offset instead of translating their kernel virtual addresses. */
    struct driver_dma_buffer *ring_dma;
    void      *ring_mem;
    uint64_t   ring_dma_base;
    dma_desc_t *tx_desc;
    dma_desc_t *rx_desc;
    uint8_t   (*tx_buf)[GMAC_BUF_SIZE];
    uint8_t   (*rx_buf)[GMAC_BUF_SIZE];

    uint32_t   tx_busy;
    uint32_t   tx_clean;
    uint32_t   tx_pending;
    uint32_t   rx_busy;
    uint8_t    mac[6];
} starfive_gmac_priv_t;

static starfive_gmac_priv_t g_gmac_insts[GMAC_MAX_INSTANCES];

static starfive_gmac_priv_t *gmac_instance(uintptr_t base)
{
    for (int i = 0; i < GMAC_MAX_INSTANCES; i++) {
        if (g_gmac_insts[i].valid && g_gmac_insts[i].base == base)
            return &g_gmac_insts[i];
    }
    return NULL;
}

static starfive_gmac_priv_t *gmac_alloc_instance(device_t *owner)
{
    for (int i = 0; i < GMAC_MAX_INSTANCES; i++) {
        if (!g_gmac_insts[i].valid) {
            starfive_gmac_priv_t *inst = &g_gmac_insts[i];
            memset(inst, 0, sizeof(*inst));
            inst->owner = owner;
            inst->valid = 1;
            spin_init(&inst->lock);
            mutex_init(&inst->control_lock);
            return inst;
        }
    }
    return NULL;
}

static inline uint64_t gmac_dma_addr(const starfive_gmac_priv_t *priv,
                                     const void *ptr) {
    return priv->ring_dma_base + ((const uint8_t *)ptr -
                                  (const uint8_t *)priv->ring_mem);
}

static void gmac_free_rings(starfive_gmac_priv_t *priv) {
    if (priv->ring_dma)
        driver_dma_buffer_put(priv->ring_dma);
    priv->ring_dma = NULL;
    priv->ring_mem = NULL;
    priv->ring_dma_base = 0;
    priv->tx_desc = NULL;
    priv->rx_desc = NULL;
    priv->tx_buf = NULL;
    priv->rx_buf = NULL;
}

static int gmac_alloc_rings(device_t *dev, starfive_gmac_priv_t *priv) {
    size_t desc_bytes = sizeof(dma_desc_t) * GMAC_DESC_NUM;
    size_t buf_bytes = GMAC_BUF_SIZE * GMAC_DESC_NUM;
    size_t total = desc_bytes * 2U + buf_bytes * 2U + 64U * 4U;
    struct driver_dma_buffer *dma;
    int rc = driver_dma_buffer_create(dev, total, 64, &dma);
    if (rc)
        return rc;
    uint8_t *raw = driver_dma_buffer_data(dma);
    memset(raw, 0, total);
    priv->ring_dma = dma;
    priv->ring_mem = raw;
    priv->ring_dma_base = driver_dma_buffer_address(dma);
    uint8_t *p = raw;
    p = (uint8_t *)(((uintptr_t)p + 63U) & ~(uintptr_t)63U);
    priv->tx_desc = (dma_desc_t *)p;
    p += desc_bytes;
    priv->rx_desc = (dma_desc_t *)p;
    p += desc_bytes;
    p = (uint8_t *)(((uintptr_t)p + 63U) & ~(uintptr_t)63U);
    priv->tx_buf = (uint8_t (*)[GMAC_BUF_SIZE])p;
    p += buf_bytes;
    priv->rx_buf = (uint8_t (*)[GMAC_BUF_SIZE])p;
    return 0;
}

static inline uint32_t gmac_read(uintptr_t base, uint32_t off) {
    return readl((volatile void *)(base + off));
}

static inline void gmac_write(uintptr_t base, uint32_t off, uint32_t val) {
    writel(val, (volatile void *)(base + off));
}

/* ============================================================
 * MII / PHY Access
 * ============================================================ */
/* Both deadlines and finite loop bounds work before the clock is advancing.
 * Normal control calls observe closing; cleanup deliberately ignores it. */
static int gmac_wait_clear(starfive_gmac_priv_t *priv, uint32_t reg,
                           uint32_t mask, uint64_t timeout, int cleanup)
{
    uint64_t start = timer_get_ticks();
    for (unsigned i = 0; i < GMAC_WAIT_LOOPS; i++) {
        if (!cleanup && __atomic_load_n(&priv->closing, __ATOMIC_ACQUIRE))
            return -ESHUTDOWN;
        uint32_t value = gmac_read(priv->base, reg);
        if (value == 0xFFFFFFFFU)
            return -ENODEV;
        if (!(value & mask))
            return 0;
        if (timer_get_ticks() - start >= timeout)
            break;
    }
    return -ETIMEDOUT;
}

static int gmac_mdio_wait(starfive_gmac_priv_t *priv)
{
    return gmac_wait_clear(priv, MAC_MII_ADDR, MII_ADDR_GB,
                           clock_ticks_per_sec() / 100 + 1, 0);
}

static uint16_t gmac_mdio_read(starfive_gmac_priv_t *priv, int phy_addr, int reg)
{
    if (gmac_mdio_wait(priv))
        return 0xFFFF;
    uint32_t val = MII_ADDR_GB | MII_ADDR_GOC_READ |
                   ((uint32_t)phy_addr << MII_ADDR_PA_SHIFT) |
                   ((uint32_t)reg << MII_ADDR_GR_SHIFT) | (5U << MII_ADDR_CR_SHIFT);
    gmac_write(priv->base, MAC_MII_ADDR, val);
    if (gmac_mdio_wait(priv))
        return 0xFFFF;
    return (uint16_t)gmac_read(priv->base, MAC_MII_DATA);
}

static int gmac_mdio_write(starfive_gmac_priv_t *priv, int phy_addr, int reg,
                            uint16_t data)
{
    int ret = gmac_mdio_wait(priv);
    if (ret)
        return ret;
    gmac_write(priv->base, MAC_MII_DATA, data);
    uint32_t val = MII_ADDR_GB | MII_ADDR_GOC_WRITE |
                   ((uint32_t)phy_addr << MII_ADDR_PA_SHIFT) |
                   ((uint32_t)reg << MII_ADDR_GR_SHIFT) | (5U << MII_ADDR_CR_SHIFT);
    gmac_write(priv->base, MAC_MII_ADDR, val);
    return gmac_mdio_wait(priv);
}

static uint16_t gmac_phy_ext_read(starfive_gmac_priv_t *priv, int phy_addr,
                                  uint16_t reg)
{
    if (gmac_mdio_write(priv, phy_addr, 0x1E, reg))
        return 0xFFFF;
    return gmac_mdio_read(priv, phy_addr, 0x1F);
}

static int gmac_phy_ext_write(starfive_gmac_priv_t *priv, int phy_addr,
                               uint16_t reg, uint16_t value)
{
    int ret = gmac_mdio_write(priv, phy_addr, 0x1E, reg);
    return ret ? ret : gmac_mdio_write(priv, phy_addr, 0x1F, value);
}

/* ============================================================
 * DMA Descriptor Management
 * ============================================================ */
static void gmac_init_desc(uintptr_t base, starfive_gmac_priv_t *priv) {
    memset(priv->tx_desc, 0, sizeof(dma_desc_t) * GMAC_DESC_NUM);
    memset(priv->rx_desc, 0, sizeof(dma_desc_t) * GMAC_DESC_NUM);

    uint64_t tx_desc_pa = gmac_dma_addr(priv, priv->tx_desc);
    uint64_t rx_desc_pa = gmac_dma_addr(priv, priv->rx_desc);

    for (int i = 0; i < GMAC_DESC_NUM; i++) {
        uint64_t tx_buf_pa = gmac_dma_addr(priv, priv->tx_buf[i]);
        uint64_t rx_buf_pa = gmac_dma_addr(priv, priv->rx_buf[i]);

        /* des0/des1 are the low and high halves of the buffer address.  A
         * transmit descriptor starts with OWN clear -- the CPU owns it and
         * nothing moves until OWN is set at submit time -- while FD (first) and
         * LD (last) mark it as a complete single-descriptor frame. */
        priv->tx_desc[i].des0 = (uint32_t)tx_buf_pa;
        priv->tx_desc[i].des1 = (uint32_t)((uint64_t)tx_buf_pa >> 32);
        priv->tx_desc[i].des3 = DESC3_FD | DESC3_LD;

        /* A receive descriptor is handed over the other way round: OWN set
         * means the buffer is available for the hardware to fill, and BUF1V
         * (buffer 1 valid) tells it to deposit the frame at the address in
         * des0/des1 rather than into the second buffer.  The DMA clearing OWN is
         * the only ownership notification the CPU ever gets. */
        priv->rx_desc[i].des0 = (uint32_t)rx_buf_pa;
        priv->rx_desc[i].des1 = (uint32_t)((uint64_t)rx_buf_pa >> 32);
        priv->rx_desc[i].des2 = 0;
        priv->rx_desc[i].des3 = DESC3_OWN | DESC3_BUF1V;
    }
    dma_sync_for_device(priv->rx_buf,
                        sizeof(uint8_t) * GMAC_BUF_SIZE * GMAC_DESC_NUM);
    dma_sync_for_device(priv->tx_desc,
                        sizeof(dma_desc_t) * GMAC_DESC_NUM);
    dma_sync_for_device(priv->rx_desc,
                        sizeof(dma_desc_t) * GMAC_DESC_NUM);

    /* The descriptor-list base is a 64-bit *physical* address written as a
     * low/high pair, which is why it comes from the ring allocation's DMA
     * base rather than the kernel virtual address. */
    gmac_write(base, DMA_CH0_TXDESC_LIST_ADDR, (uint32_t)tx_desc_pa);
    gmac_write(base, DMA_CH0_TXDESC_LIST_HADDR,
               (uint32_t)((uint64_t)tx_desc_pa >> 32));
    gmac_write(base, DMA_CH0_RXDESC_LIST_ADDR, (uint32_t)rx_desc_pa);
    gmac_write(base, DMA_CH0_RXDESC_LIST_HADDR,
               (uint32_t)((uint64_t)rx_desc_pa >> 32));

    /* The ring-length register holds one less than the descriptor count, so a
     * 16-entry ring is 15: writing GMAC_DESC_NUM here leaves the last
     * descriptor outside the ring the DMA walks. */
    gmac_write(base, DMA_CH0_TXDESC_RING_LEN, GMAC_DESC_NUM - 1);
    gmac_write(base, DMA_CH0_RXDESC_RING_LEN, GMAC_DESC_NUM - 1);

    /* The tail pointer is the *physical address* of a descriptor, not its
     * index: the DMA dereferences it, so handing it an index makes it fetch
     * from the ring base and every descriptor after the first goes unused. */
    /* Point the ring tail at the last descriptor (EQOS ring mode). */
    gmac_write(base, DMA_CH0_RXDESC_TAIL_PTR, (uint32_t)(rx_desc_pa +
               sizeof(dma_desc_t) * (GMAC_DESC_NUM - 1)));

    priv->tx_busy = priv->tx_clean = priv->tx_pending = 0;
    priv->rx_busy = 0;
}

/* ============================================================
 * PHY Initialization (generic; the VisionFive 2 carries a Motorcomm
 * YT8531 PHY.  A scan across 0..31 mirrors the RocketOS reference instead of
 * trusting a fixed address.)
 * ============================================================ */
static int gmac_phy_init(starfive_gmac_priv_t *priv) {
    int phy_addr = -1;

    for (int i = 0; i < 32; i++) {
        if (__atomic_load_n(&priv->closing, __ATOMIC_ACQUIRE))
            return -ESHUTDOWN;
        uint16_t id1 = gmac_mdio_read(priv, i, 2);
        uint16_t id2 = gmac_mdio_read(priv, i, 3);
        uint32_t phy_id = ((uint32_t)id1 << 16) | id2;
        if ((id1 == 0xFFFF && id2 == 0xFFFF) || (!id1 && !id2))
            continue;
        if ((phy_id & 0x1FFFFFFF) == 0x1FFFFFFF)
            continue;
        phy_addr = i;
        klog_event(KLOG_INFO, "StarFive-GMAC", "PHY 0x%02x id 0x%08x\n", i, phy_id);
        break;
    }
    if (phy_addr < 0) {
        klog_event(KLOG_INFO, "StarFive-GMAC", "no PHY on MDIO\n");
        return -ENODEV;
    }

    /* Reset PHY */
    int ret = gmac_mdio_write(priv, phy_addr, 0, 0x8000);
    if (ret)
        return ret;
    uint64_t start = timer_get_ticks();
    for (unsigned i = 0; ; i++) {
        if (__atomic_load_n(&priv->closing, __ATOMIC_ACQUIRE))
            return -ESHUTDOWN;
        uint16_t val = gmac_mdio_read(priv, phy_addr, 0);
        if (!(val & 0x8000)) break;
        if (i == GMAC_WAIT_LOOPS - 1 ||
            timer_get_ticks() - start >= clock_ticks_per_sec() * 2) {
            klog_event(KLOG_INFO, "StarFive-GMAC", "PHY reset timeout\n");
            return -1;
        }
    }

    /* The VF2 GMAC1 RGMII wiring uses the same Motorcomm YT8531 timing
     * values as the board DT: 0.30 ns RX internal delay and no TX delay. */
    uint16_t rgmii = gmac_phy_ext_read(priv, phy_addr, 0xA003);
    if (rgmii != 0xFFFF) {
        /* YT8531 RC1R: RX delay is bits [3:0], GE TX delay [15:12]. */
        rgmii &= (uint16_t)~((0xFU << 12) | 0xFU);
        rgmii |= 0x2U;
        ret = gmac_phy_ext_write(priv, phy_addr, 0xA003, rgmii);
        if (ret)
            return ret;
    }
    /* Start auto-negotiation only after the RGMII timing is programmed. */
    ret = gmac_mdio_write(priv, phy_addr, 0, 0x1200);
    if (ret)
        return ret;
    mdelay(100);

    /* Wait for link up */
    start = timer_get_ticks();
    for (unsigned i = 0; ; i++) {
        if (__atomic_load_n(&priv->closing, __ATOMIC_ACQUIRE))
            return -ESHUTDOWN;
        (void)gmac_mdio_read(priv, phy_addr, 1); /* latched-low BMSR */
        uint16_t val = gmac_mdio_read(priv, phy_addr, 1);
        if (val != 0xFFFFU && (val & 0x0004)) break;
        if (i == 499 || timer_get_ticks() - start >= clock_ticks_per_sec() * 5) {
            klog_event(KLOG_INFO, "StarFive-GMAC", "PHY link up timeout\n");
            return -1;
        }
        mdelay(10);
    }

    klog_event(KLOG_INFO, "StarFive-GMAC", "PHY link up at addr %d\n", phy_addr);
    return 0;
}

/* ============================================================
 * GMAC Initialization
 * ============================================================ */
static int gmac_dma_reset(starfive_gmac_priv_t *priv, int cleanup)
{
    gmac_write(priv->base, DMA_MODE, DMA_MODE_SWR);
    /* JH7110 requires at least four CSR cycles before reading SWR. */
    udelay(1);
    return gmac_wait_clear(priv, DMA_MODE, DMA_MODE_SWR,
                           clock_ticks_per_sec() / 10 + 1, cleanup);
}

static int starfive_gmac_hw_init(starfive_gmac_priv_t *priv)
{
    uintptr_t base = priv->base;
    memcpy(priv->mac, (uint8_t[]){0x00, 0x55, 0x7B, 0xB5, 0x7D, 0xF7}, 6);
    priv->hardware_owned = 1;
    int ret = gmac_dma_reset(priv, 0);
    if (ret)
        return ret;
    /* MAC reset - disable TX/RX */
    gmac_write(base, MAC_CONFIGURATION, 0);

    /* DMA system bus mode */
    /* EAME enables extended DMA addresses; descriptors still use a 32-bit
     * low tail within the high-address window supplied by the list base. */
    gmac_write(base, DMA_SYSBUS_MODE,
               DMA_SYSBUS_MODE_EAME |
               DMA_SYSBUS_MODE_BLEN4 |
               DMA_SYSBUS_MODE_BLEN8 |
               DMA_SYSBUS_MODE_BLEN16);
    uint32_t bus = gmac_read(base, DMA_SYSBUS_MODE);
    if (bus == 0xFFFFFFFFU)
        return -ENODEV;
    if (((priv->feature1 >> 14) & 3U) && !(bus & DMA_SYSBUS_MODE_EAME))
        return -EIO;

    /* Initialize descriptors */
    gmac_init_desc(base, priv);

    /* FIFO encodings report 128 << n bytes, not descriptor counts. Never
     * allocate more queue storage than the hardware implements. */
    unsigned tx_exp = (priv->feature1 >> 6) & 31U;
    unsigned rx_exp = priv->feature1 & 31U;
    if (!tx_exp || !rx_exp)
        return -EOPNOTSUPP; /* queue fields cannot represent less than 256B */
    unsigned tx_units = tx_exp > 10 ? 512U : (1U << (tx_exp - 1));
    unsigned rx_units = rx_exp > 11 ? 1024U : (1U << (rx_exp - 1));
    unsigned tx_pbl = tx_units < 8 ? tx_units : 8;
    unsigned rx_pbl = rx_units < 8 ? rx_units : 8;
    gmac_write(base, MTL_OPERATION_MODE, MTL_OP_MODE_DTXSTS | MTL_OP_MODE_RAA_SP);
    gmac_write(base, MTL_TXQ0_OPERATION_MODE,
               MTL_TXQ0_TXQEN | MTL_TXQ0_TSF | ((tx_units - 1) << MTL_TXQ0_TQS_SHIFT));
    gmac_write(base, MTL_RXQ0_OPERATION_MODE,
               (rx_units - 1) << MTL_RXQ0_RQS_SHIFT);
    gmac_write(base, MAC_RXQ_CTRL0, 2U); /* queue 0 enabled in DCB mode */

    /* MAC configuration */
    gmac_write(base, MAC_FRAME_FILTER, 0x80000001); /* promiscuous for now */
    gmac_write(base, MAC_FLOW_CTRL, 0);

    /* Set MAC address */
    /* ADDR0_HIGH[31] AE is the address-enable bit that turns the pair on for
     * receive filtering, and the six octets are stored in reverse order --
     * MAC[0] in ADDR0_LOW[7:0], MAC[5] in ADDR0_HIGH[15:8] -- so writing the MAC
     * in natural order byte for byte produces a reversed address that no switch
     * will forward to this port. */
    uint32_t high = (priv->mac[5] << 8) | priv->mac[4] | (1U << 31);
    uint32_t low  = ((uint32_t)priv->mac[3] << 24) | ((uint32_t)priv->mac[2] << 16) |
                    ((uint32_t)priv->mac[1] << 8)  | priv->mac[0];
    gmac_write(base, MAC_ADDR0_HIGH, high);
    gmac_write(base, MAC_ADDR0_LOW, low);

    /* PHY init */
    ret = gmac_phy_init(priv);
    if (ret)
        return ret;
    if (__atomic_load_n(&priv->closing, __ATOMIC_ACQUIRE))
        return -ESHUTDOWN;

    /* Enable MAC TX/RX */
    gmac_write(base, MAC_CONFIGURATION,
               MAC_CONF_RE | MAC_CONF_TE | MAC_CONF_DM | MAC_CONF_IPC);

    /* DSL isolates each 16-byte descriptor in its own cache line. PBLX8
     * multiplies AXI beats, not descriptors; bound bursts by the queue size. */
    gmac_write(base, DMA_CH0_CONTROL, DMA_CH0_CONTROL_PBLX8 | DMA_CH0_CONTROL_DSL);
    uint32_t stride = gmac_read(base, DMA_CH0_CONTROL);
    if (stride == 0xFFFFFFFFU || (stride & DMA_CH0_CONTROL_DSL_MASK) != DMA_CH0_CONTROL_DSL)
        return -EIO;
    gmac_write(base, DMA_CH0_INTERRUPT_ENABLE, 0);
    gmac_write(base, MAC_INTERRUPT_ENABLE, 0);
    ret = gmac_wait_clear(priv, DMA_CH0_INTERRUPT_ENABLE, 0xFFFFFFFFU,
                           clock_ticks_per_sec() / 10 + 1, 0);
    if (!ret)
        ret = gmac_wait_clear(priv, MAC_INTERRUPT_ENABLE, 0xFFFFFFFFU,
                               clock_ticks_per_sec() / 10 + 1, 0);
    if (ret)
        return ret;
    gmac_write(base, DMA_CH0_TX_CONTROL,
               DMA_CH0_TX_CONTROL_ST | DMA_CH0_TX_CONTROL_OSP |
               (tx_pbl << DMA_CH0_TX_CONTROL_TXPBL_SHIFT));
    gmac_write(base, DMA_CH0_RX_CONTROL,
               DMA_CH0_RX_CONTROL_SR |
               (GMAC_BUF_SIZE << DMA_CH0_RX_CONTROL_RBSZ_SHIFT) |
               (rx_pbl << DMA_CH0_RX_CONTROL_RXPBL_SHIFT));
    uint32_t tx = gmac_read(base, DMA_CH0_TX_CONTROL);
    uint32_t rx = gmac_read(base, DMA_CH0_RX_CONTROL);
    uint32_t mac = gmac_read(base, MAC_CONFIGURATION);
    if (tx == 0xFFFFFFFFU || rx == 0xFFFFFFFFU || mac == 0xFFFFFFFFU)
        return -ENODEV;
    if (!(tx & DMA_CH0_TX_CONTROL_ST) || !(rx & DMA_CH0_RX_CONTROL_SR) ||
        (mac & (MAC_CONF_RE | MAC_CONF_TE)) != (MAC_CONF_RE | MAC_CONF_TE))
        return -EIO;
    __atomic_store_n(&priv->ready, 1, __ATOMIC_RELEASE);

    klog_event(KLOG_INFO, "StarFive-GMAC", "Initialized at 0x%lx\n", (unsigned long)base);
    return 0;
}

/* ============================================================
 * Packet TX/RX
 * ============================================================ */
int starfive_gmac_send(uintptr_t base, const void *pkt, size_t len)
{
    starfive_gmac_priv_t *priv = gmac_instance(base);
    if (!priv || !pkt || !len || len > GMAC_BUF_SIZE - 4)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&priv->lock);
    if (__atomic_load_n(&priv->closing, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&priv->ready, __ATOMIC_ACQUIRE)) {
        spin_unlock_irqrestore(&priv->lock, flags);
        return -ESHUTDOWN;
    }
    while (priv->tx_pending) {
        dma_desc_t *old = &priv->tx_desc[priv->tx_clean];
        dma_sync_for_cpu(old, sizeof(*old));
        if (old->des3 & DESC3_OWN)
            break;
        priv->tx_clean = (priv->tx_clean + 1) % GMAC_DESC_NUM;
        priv->tx_pending--;
    }
    /* Head == tail means empty to EQOS: keep one descriptor unused. */
    if (priv->tx_pending == GMAC_DESC_NUM - 1) {
        spin_unlock_irqrestore(&priv->lock, flags);
        return -EAGAIN;
    }
    uint32_t idx = priv->tx_busy;
    dma_desc_t *desc = &priv->tx_desc[idx];
    dma_sync_for_cpu(desc, sizeof(*desc));
    if (desc->des3 & DESC3_OWN) {
        spin_unlock_irqrestore(&priv->lock, flags);
        return -EAGAIN;
    }
    memcpy(priv->tx_buf[idx], pkt, len);
    if (len < 60) {
        memset(priv->tx_buf[idx] + len, 0, 60 - len);
        len = 60;
    }
    dma_sync_for_device(priv->tx_buf[idx], len);
    /* Writeback may replace address words (e.g. timestamps). Always rebuild
     * the read format before handing the descriptor back to the DMA. */
    uint64_t buffer = gmac_dma_addr(priv, priv->tx_buf[idx]);
    desc->des0 = (uint32_t)buffer;
    desc->des1 = (uint32_t)(buffer >> 32);
    desc->des2 = (uint32_t)len;
    __sync_synchronize();
    desc->des3 = DESC3_OWN | DESC3_FD | DESC3_LD | (uint32_t)len;
    dma_sync_for_device(desc, sizeof(*desc));
    uint32_t next = (idx + 1) % GMAC_DESC_NUM;
    /* List HADDR supplies the upper bits. Probe excludes a ring that crosses
     * its 4-GiB low-tail window, not a valid ring above 4 GiB. */
    gmac_write(base, DMA_CH0_TXDESC_TAIL_PTR,
                   (uint32_t)gmac_dma_addr(priv, &priv->tx_desc[next]));
    priv->tx_pending++;
    priv->tx_busy = next;
    spin_unlock_irqrestore(&priv->lock, flags);
    return 0;
}

int starfive_gmac_recv(uintptr_t base, void *buf, size_t maxlen)
{
    starfive_gmac_priv_t *priv = gmac_instance(base);
    if (!priv || !buf || !maxlen)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&priv->lock);
    if (__atomic_load_n(&priv->closing, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&priv->ready, __ATOMIC_ACQUIRE)) {
        spin_unlock_irqrestore(&priv->lock, flags);
        return -ESHUTDOWN;
    }
    uint32_t idx = priv->rx_busy;
    dma_desc_t *desc = &priv->rx_desc[idx];
    dma_sync_for_cpu(desc, sizeof(*desc));
    uint32_t status = desc->des3;
    if (status & DESC3_OWN) {
        spin_unlock_irqrestore(&priv->lock, flags);
        return -EAGAIN;
    }
    uint32_t frame_len = status & 0x7FFFU;
    int result = -EIO;
    if (!(status & (DESC3_ES | DESC3_CTXT)) &&
        (status & (DESC3_FD | DESC3_LD)) == (DESC3_FD | DESC3_LD) &&
        frame_len >= 4 && frame_len <= GMAC_BUF_SIZE) {
        size_t len = frame_len - 4; /* FCS stripping is disabled in MAC config */
        if (len > maxlen)
            len = maxlen;
        if (len) {
            dma_sync_for_cpu(priv->rx_buf[idx], len);
            memcpy(buf, priv->rx_buf[idx], len);
        }
        result = (int)len;
    }
    dma_sync_for_device(priv->rx_buf[idx], GMAC_BUF_SIZE);
    uint64_t buffer = gmac_dma_addr(priv, priv->rx_buf[idx]);
    desc->des0 = (uint32_t)buffer;
    desc->des1 = (uint32_t)(buffer >> 32);
    desc->des2 = 0;
    __sync_synchronize();
    desc->des3 = DESC3_OWN | DESC3_BUF1V;
    dma_sync_for_device(desc, sizeof(*desc));
    gmac_write(base, DMA_CH0_RXDESC_TAIL_PTR,
                   (uint32_t)gmac_dma_addr(priv, desc));
    priv->rx_busy = (idx + 1) % GMAC_DESC_NUM;
    spin_unlock_irqrestore(&priv->lock, flags);
    return result;
}

void starfive_gmac_get_mac(uintptr_t base, uint8_t *mac) {
    starfive_gmac_priv_t *priv = gmac_instance(base);
    if (priv && mac && !__atomic_load_n(&priv->closing, __ATOMIC_ACQUIRE))
        memcpy(mac, priv->mac, 6);
}

int starfive_gmac_poll(uintptr_t base) {
    starfive_gmac_priv_t *priv = gmac_instance(base);
    if (!priv)
        return -1;

    uint64_t flags = spin_lock_irqsave(&priv->lock);
    if (__atomic_load_n(&priv->closing, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&priv->ready, __ATOMIC_ACQUIRE)) {
        spin_unlock_irqrestore(&priv->lock, flags);
        return -ESHUTDOWN;
    }
    uint32_t status = gmac_read(base, DMA_CH0_STATUS);
    if (status == 0xFFFFFFFFU) {
        spin_unlock_irqrestore(&priv->lock, flags);
        return -ENODEV;
    }
    if (status)
        gmac_write(base, DMA_CH0_STATUS, status);
    spin_unlock_irqrestore(&priv->lock, flags);
    return 0;
}

/* ============================================================
 * driver_t integration
 * ============================================================ */

static int gmac_disable(starfive_gmac_priv_t *priv, uint32_t reg, uint32_t bits)
{
    uint32_t value = gmac_read(priv->base, reg);
    if (value == 0xFFFFFFFFU)
        return -ENODEV;
    gmac_write(priv->base, reg, value & ~bits);
    return gmac_wait_clear(priv, reg, bits, clock_ticks_per_sec() / 10 + 1, 1);
}

static int starfive_gmac_stop(void *context)
{
    starfive_gmac_priv_t *priv = context;
    __atomic_store_n(&priv->closing, 1, __ATOMIC_RELEASE);
    if (!mutex_trylock(&priv->control_lock))
        return -EBUSY;
    uint64_t flags;
    if (!spin_trylock_irqsave(&priv->lock, &flags)) {
        mutex_unlock(&priv->control_lock);
        return -EBUSY;
    }
    __atomic_store_n(&priv->ready, 0, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&priv->lock, flags);
    int ret = 0;
    if (!priv->stopped && priv->hardware_owned) {
        if (gmac_read(priv->base, MAC_VERSION) != priv->version) {
            ret = -ENODEV;
            goto out;
        }
        ret = gmac_disable(priv, DMA_CH0_INTERRUPT_ENABLE, 0xFFFFFFFFU);
        if (!ret)
            ret = gmac_disable(priv, MAC_INTERRUPT_ENABLE, 0xFFFFFFFFU);
        if (!ret)
            ret = gmac_disable(priv, DMA_CH0_TX_CONTROL, DMA_CH0_TX_CONTROL_ST);
        if (!ret)
            ret = gmac_disable(priv, MAC_CONFIGURATION, MAC_CONF_RE | MAC_CONF_TE);
        if (!ret)
            ret = gmac_disable(priv, DMA_CH0_RX_CONTROL, DMA_CH0_RX_CONTROL_SR);
        /* SWR cancels the polling rings and waits for DMA reset completion.
         * No accepted packet buffer can retire on clear enable bits alone. */
        if (!ret)
            ret = gmac_dma_reset(priv, 1);
        if (!ret)
            ret = gmac_wait_clear(priv, DMA_DEBUG_STATUS0, DMA_DEBUG_CH0_PROCESS,
                                   clock_ticks_per_sec() / 10 + 1, 1);
        if (!ret)
            ret = gmac_wait_clear(priv, DMA_CH0_INTERRUPT_ENABLE, 0xFFFFFFFFU,
                                   clock_ticks_per_sec() / 10 + 1, 1);
        if (!ret)
            ret = gmac_wait_clear(priv, MAC_INTERRUPT_ENABLE, 0xFFFFFFFFU,
                                   clock_ticks_per_sec() / 10 + 1, 1);
        if (!ret)
            ret = gmac_wait_clear(priv, DMA_CH0_TX_CONTROL, DMA_CH0_TX_CONTROL_ST,
                                   clock_ticks_per_sec() / 10 + 1, 1);
        if (!ret)
            ret = gmac_wait_clear(priv, DMA_CH0_RX_CONTROL, DMA_CH0_RX_CONTROL_SR,
                                   clock_ticks_per_sec() / 10 + 1, 1);
        if (!ret)
            ret = gmac_wait_clear(priv, MAC_CONFIGURATION, MAC_CONF_RE | MAC_CONF_TE,
                                   clock_ticks_per_sec() / 10 + 1, 1);
    }
    if (!ret)
        priv->stopped = 1;
out:
    mutex_unlock(&priv->control_lock);
    return ret;
}

static void starfive_gmac_release(void *context)
{
    /* Final devres release follows successful stop, class drain and remove. */
    starfive_gmac_priv_t *priv = context;
    gmac_free_rings(priv);
    memset(priv, 0, sizeof(*priv));
}

static int gmac_ring_address_ok(device_t *dev, uint64_t address, size_t bytes)
{
    if (!dma_range_ok(dev, address, bytes))
        return 0;
    return (address >> 32) == ((address + bytes - 1) >> 32);
}

static int starfive_gmac_driver_probe(device_t *dev) {
    resource_t *res = device_get_resource(dev, RES_MMIO, 0);
    if (!res || res->end < res->start || res->end - res->start < DMA_CH0_STATUS + 3)
        return -ENODEV;
    int ret = device_probe_use_remove(dev);
    if (ret)
        return ret;
    starfive_gmac_priv_t *priv = gmac_alloc_instance(dev);
    if (!priv)
        return -ENOSPC;
    dev->drv_priv = priv;
    ret = device_add_execution_action(dev, starfive_gmac_stop, starfive_gmac_release, priv);
    if (ret) {
        dev->drv_priv = NULL;
        starfive_gmac_release(priv);
        return ret;
    }

    uintptr_t base = (uintptr_t)device_map_mmio(dev, 0);
    if (!base)
        return -ENODEV;
    priv->base = base;
    priv->version = gmac_read(base, MAC_VERSION);
    if (priv->version == 0xFFFFFFFFU || (priv->version & 0xFFU) != 0x52U)
        return -ENODEV; /* JH7110 is DWMAC 5.20 */
    priv->feature1 = gmac_read(base, MAC_HW_FEATURE1);
    if (priv->feature1 == 0xFFFFFFFFU)
        return -ENODEV;
    unsigned address_encoding = (priv->feature1 >> 14) & 3U;
    if (address_encoding == 3)
        return -EOPNOTSUPP;
    unsigned address_bits = 32 + 8 * address_encoding;
    ret = dma_set_mask(dev, (1ULL << address_bits) - 1);
    if (ret)
        return ret;
    ret = gmac_alloc_rings(dev, priv);
    if (ret)
        return ret;
    if (!gmac_ring_address_ok(dev, gmac_dma_addr(priv, priv->tx_desc),
                              sizeof(dma_desc_t) * GMAC_DESC_NUM) ||
        !gmac_ring_address_ok(dev, gmac_dma_addr(priv, priv->rx_desc),
                              sizeof(dma_desc_t) * GMAC_DESC_NUM) ||
        !dma_range_ok(dev, gmac_dma_addr(priv, priv->tx_buf),
                      GMAC_BUF_SIZE * GMAC_DESC_NUM) ||
        !dma_range_ok(dev, gmac_dma_addr(priv, priv->rx_buf),
                      GMAC_BUF_SIZE * GMAC_DESC_NUM))
        return -ERANGE;
    mutex_lock(&priv->control_lock);
    ret = starfive_gmac_hw_init(priv);
    mutex_unlock(&priv->control_lock);
    if (ret)
        return ret;
    klog_event(KLOG_INFO, "StarFive-GMAC", "Probed '%s' at 0x%lx\n", dev->name, (unsigned long)base);
    return 0;
}

static int starfive_gmac_driver_remove(device_t *dev) {
    starfive_gmac_priv_t *priv = (starfive_gmac_priv_t *)dev->drv_priv;
    if (priv && !priv->stopped)
        return -EBUSY;
    dev->drv_priv = NULL;
    return 0;
}

static int starfive_gmac_class_send(struct device *dev, const void *pkt, size_t len) {
    starfive_gmac_priv_t *priv = (starfive_gmac_priv_t *)dev->drv_priv;
    if (!priv)
        return -1;
    return starfive_gmac_send(priv->base, pkt, len);
}

static int starfive_gmac_class_recv(struct device *dev, void *buf, size_t maxlen) {
    starfive_gmac_priv_t *priv = (starfive_gmac_priv_t *)dev->drv_priv;
    if (!priv)
        return -1;
    return starfive_gmac_recv(priv->base, buf, maxlen);
}

static const uint8_t *starfive_gmac_class_mac(struct device *dev) {
    starfive_gmac_priv_t *priv = (starfive_gmac_priv_t *)dev->drv_priv;
    return priv && !__atomic_load_n(&priv->closing, __ATOMIC_ACQUIRE) ? priv->mac : NULL;
}

static void starfive_gmac_class_poll(struct device *dev) {
    starfive_gmac_priv_t *priv = (starfive_gmac_priv_t *)dev->drv_priv;
    if (priv)
        starfive_gmac_poll(priv->base);
}

static net_dev_ops_t starfive_gmac_net_ops = {
    .send = starfive_gmac_class_send,
    .recv = starfive_gmac_class_recv,
    .mac  = starfive_gmac_class_mac,
    .poll = starfive_gmac_class_poll,
};


static const firmware_device_id_t starfive_gmac_firmware_ids[] = {
    { .id = "starfive,jh7110-dwmac" }, {0}
};

static driver_t starfive_gmac_driver = {
    .name       = "starfive-gmac",
    .irq_optional = 1,
    .bus        = &platform_bus,
    /* jh7110.dtsi: gmac0/gmac1 "starfive,jh7110-dwmac" */
    .firmware_ids = starfive_gmac_firmware_ids,
    .probe      = starfive_gmac_driver_probe,
    .remove     = starfive_gmac_driver_remove,
    .class_ops  = &starfive_gmac_net_ops,
    .class_type = DEV_CLASS_NET,
};

DRIVER_REGISTER(starfive_gmac_driver);
