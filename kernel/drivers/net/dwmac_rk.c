/* SPDX-License-Identifier: Apache-2.0
 *
 * A20OS Rockchip RK3572 / RK3588 DesignWare EQOS (DWMAC 4.20a) RGMII GbE driver.
 *
 * Designed for Para Box (dual RTL8211F-CG RGMII GbE at 0xfe1b0000 / 0xfe1c0000)
 * and Rockchip RK3572/RK3588 platforms using U-Boot Retained-Handoff clocks and
 * GRF RGMII delaylines. Implements 16-entry coherent DMA TX/RX descriptor rings,
 * Clause-22 MDIO PHY link detection, and fallible A20OS managed execution stop.
 */
#include "drivers/net/dwmac_rk.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_class.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/string.h"
#include "core/sync.h"
#include "core/timer.h"
#include "mm/slab.h"

#define EQOS_MAC_CONF               0x0000U
#define EQOS_MAC_PACKET_FILTER      0x0008U
#define EQOS_MAC_Q0_TX_FLOW_CTRL    0x0070U
#define EQOS_MAC_RXQ_CTRL0          0x00A0U
#define EQOS_MAC_VERSION            0x0110U
#define EQOS_MAC_MDIO_ADDR          0x0200U
#define EQOS_MAC_MDIO_DATA          0x0204U
#define EQOS_MAC_ADDR0_HIGH         0x0300U
#define EQOS_MAC_ADDR0_LOW          0x0304U

#define EQOS_MTL_TXQ0_OP_MODE       0x0D00U
#define EQOS_MTL_RXQ0_OP_MODE       0x0D30U

#define EQOS_DMA_MODE               0x1000U
#define EQOS_DMA_SYSBUS_MODE        0x1004U
#define EQOS_DMA_CH0_CONTROL        0x1100U
#define EQOS_DMA_CH0_TX_CONTROL     0x1104U
#define EQOS_DMA_CH0_RX_CONTROL     0x1108U
#define EQOS_DMA_CH0_TXDESC_HADDR   0x1110U
#define EQOS_DMA_CH0_TXDESC_LADDR   0x1114U
#define EQOS_DMA_CH0_RXDESC_HADDR   0x1118U
#define EQOS_DMA_CH0_RXDESC_LADDR   0x111CU
#define EQOS_DMA_CH0_TXDESC_TAIL    0x1120U
#define EQOS_DMA_CH0_RXDESC_TAIL    0x1128U
#define EQOS_DMA_CH0_TXDESC_LEN     0x112CU
#define EQOS_DMA_CH0_RXDESC_LEN     0x1130U
#define EQOS_DMA_CH0_INTR_EN        0x1134U
#define EQOS_DMA_CH0_STATUS         0x1160U

#define EQOS_MAC_CONF_RE            (1U << 0)
#define EQOS_MAC_CONF_TE            (1U << 1)
#define EQOS_MAC_CONF_DO            (1U << 10)
#define EQOS_MAC_CONF_DM            (1U << 13)
#define EQOS_MAC_CONF_FES           (1U << 14)
#define EQOS_MAC_CONF_PS            (1U << 15)
#define EQOS_MAC_CONF_CST           (1U << 21)

#define EQOS_MDIO_GB                (1U << 0)
#define EQOS_MDIO_GOC_WRITE         (1U << 2)
#define EQOS_MDIO_GOC_READ          (3U << 2)
#define EQOS_MDIO_CR_250_300MHZ     (5U << 8)
#define EQOS_MDIO_RDA_SHIFT         16U
#define EQOS_MDIO_PA_SHIFT          21U

#define EQOS_DMA_MODE_SWR           (1U << 0)
#define EQOS_DMA_TX_ST              (1U << 0)
#define EQOS_DMA_TX_OSP             (1U << 4)
#define EQOS_DMA_RX_SR              (1U << 0)

#define EQOS_DESC_OWN               (1U << 31)
#define EQOS_DESC_FD                (1U << 29)
#define EQOS_DESC_LD                (1U << 28)
#define EQOS_DESC_BUF1V             (1U << 24)
#define EQOS_RX_PL_MASK             0x7FFFU

#define DWMAC_RING_SIZE             16U
#define DWMAC_BUF_STRIDE            2048U
#define DWMAC_MAX_FRAME             1536U

typedef struct __attribute__((aligned(16))) eqos_dma_desc {
    uint32_t des0;
    uint32_t des1;
    uint32_t des2;
    uint32_t des3;
} eqos_dma_desc_t;

typedef struct dwmac_rk_dma_arena {
    eqos_dma_desc_t tx_descs[DWMAC_RING_SIZE];
    eqos_dma_desc_t rx_descs[DWMAC_RING_SIZE];
    uint8_t         tx_bufs[DWMAC_RING_SIZE][DWMAC_BUF_STRIDE];
    uint8_t         rx_bufs[DWMAC_RING_SIZE][DWMAC_BUF_STRIDE];
} dwmac_rk_dma_arena_t;

typedef struct dwmac_rk_priv {
    device_t             *dev;
    volatile uint8_t     *mmio;
    dwmac_rk_dma_arena_t *arena;
    uint64_t              arena_dma;
    uint32_t              tx_head;
    uint32_t              rx_head;
    int                   phy_addr;
    int                   link_cached;
    int                   closing;
    int                   stopped;
    uint8_t               mac[6];
    mutex_t               ctrl_lock;
    spinlock_t            ring_lock;
} dwmac_rk_priv_t;

static inline uint32_t eqos_read(dwmac_rk_priv_t *p, uint32_t off)
{
    return readl(p->mmio + off);
}

static inline void eqos_write(dwmac_rk_priv_t *p, uint32_t off, uint32_t val)
{
    writel(val, p->mmio + off);
}

static int dwmac_rk_mdio_read(dwmac_rk_priv_t *p, int phy, int reg)
{
    for (unsigned i = 0; i < 2000U; i++) {
        if (!(eqos_read(p, EQOS_MAC_MDIO_ADDR) & EQOS_MDIO_GB))
            break;
        udelay(5);
    }
    if (eqos_read(p, EQOS_MAC_MDIO_ADDR) & EQOS_MDIO_GB)
        return -ETIMEDOUT;

    uint32_t cmd = ((uint32_t)(phy & 0x1F) << EQOS_MDIO_PA_SHIFT) |
                   ((uint32_t)(reg & 0x1F) << EQOS_MDIO_RDA_SHIFT) |
                   EQOS_MDIO_CR_250_300MHZ | EQOS_MDIO_GOC_READ | EQOS_MDIO_GB;
    eqos_write(p, EQOS_MAC_MDIO_ADDR, cmd);
    for (unsigned i = 0; i < 2000U; i++) {
        if (!(eqos_read(p, EQOS_MAC_MDIO_ADDR) & EQOS_MDIO_GB))
            return (int)(eqos_read(p, EQOS_MAC_MDIO_DATA) & 0xFFFFU);
        udelay(5);
    }
    return -ETIMEDOUT;
}

static void dwmac_rk_read_or_seed_mac(dwmac_rk_priv_t *p, uint64_t mmio_phys)
{
    const dwmac_rk_platform_data_t *pd =
        (const dwmac_rk_platform_data_t *)p->dev->plat_data;
    if (pd && (pd->mac[0] | pd->mac[1] | pd->mac[2] |
               pd->mac[3] | pd->mac[4] | pd->mac[5])) {
        memcpy(p->mac, pd->mac, 6);
        return;
    }
    uint32_t hi = eqos_read(p, EQOS_MAC_ADDR0_HIGH) & 0xFFFFU;
    uint32_t lo = eqos_read(p, EQOS_MAC_ADDR0_LOW);
    if ((lo != 0 && lo != 0xFFFFFFFFU) || (hi != 0 && hi != 0xFFFFU)) {
        p->mac[0] = (uint8_t)(lo & 0xFFU);
        p->mac[1] = (uint8_t)((lo >> 8) & 0xFFU);
        p->mac[2] = (uint8_t)((lo >> 16) & 0xFFU);
        p->mac[3] = (uint8_t)((lo >> 24) & 0xFFU);
        p->mac[4] = (uint8_t)(hi & 0xFFU);
        p->mac[5] = (uint8_t)((hi >> 8) & 0xFFU);
        if (!(p->mac[0] & 1U))
            return;
    }
    /* Locally administered Para OUI fallback keyed by GMAC aperture index */
    p->mac[0] = 0x02U;
    p->mac[1] = 0x50U; /* 'P' */
    p->mac[2] = 0x41U; /* 'A' */
    p->mac[3] = 0x52U; /* 'R' */
    p->mac[4] = 0x35U;
    p->mac[5] = (uint8_t)(((mmio_phys >> 16) & 0xFEU) | 0x01U);
}

static void dwmac_rk_program_rings(dwmac_rk_priv_t *p)
{
    memset(p->arena, 0, sizeof(*p->arena));
    for (uint32_t i = 0; i < DWMAC_RING_SIZE; i++) {
        uint64_t rx_pa = p->arena_dma +
                         offsetof(dwmac_rk_dma_arena_t, rx_bufs[i][0]);
        p->arena->rx_descs[i].des0 = (uint32_t)(rx_pa & 0xFFFFFFFFULL);
        p->arena->rx_descs[i].des1 = (uint32_t)(rx_pa >> 32);
        p->arena->rx_descs[i].des2 = 0;
        p->arena->rx_descs[i].des3 = EQOS_DESC_OWN | EQOS_DESC_BUF1V;
    }
    dma_sync_for_device(p->arena, sizeof(*p->arena));

    uint64_t tx_ring_pa = p->arena_dma + offsetof(dwmac_rk_dma_arena_t, tx_descs[0]);
    uint64_t rx_ring_pa = p->arena_dma + offsetof(dwmac_rk_dma_arena_t, rx_descs[0]);
    uint64_t rx_tail_pa = p->arena_dma +
                          offsetof(dwmac_rk_dma_arena_t, rx_descs[DWMAC_RING_SIZE]);

    eqos_write(p, EQOS_DMA_SYSBUS_MODE, (1U << 12) | (1U << 3) | (1U << 1));
    eqos_write(p, EQOS_DMA_CH0_CONTROL, 0);
    eqos_write(p, EQOS_DMA_CH0_TX_CONTROL, EQOS_DMA_TX_OSP | (16U << 16));
    eqos_write(p, EQOS_DMA_CH0_RX_CONTROL, (DWMAC_MAX_FRAME << 1) | (16U << 16));

    eqos_write(p, EQOS_DMA_CH0_TXDESC_HADDR, (uint32_t)(tx_ring_pa >> 32));
    eqos_write(p, EQOS_DMA_CH0_TXDESC_LADDR, (uint32_t)tx_ring_pa);
    eqos_write(p, EQOS_DMA_CH0_TXDESC_LEN, DWMAC_RING_SIZE - 1U);

    eqos_write(p, EQOS_DMA_CH0_RXDESC_HADDR, (uint32_t)(rx_ring_pa >> 32));
    eqos_write(p, EQOS_DMA_CH0_RXDESC_LADDR, (uint32_t)rx_ring_pa);
    eqos_write(p, EQOS_DMA_CH0_RXDESC_LEN, DWMAC_RING_SIZE - 1U);
    eqos_write(p, EQOS_DMA_CH0_RXDESC_TAIL, (uint32_t)rx_tail_pa);

    /* Enable Store-and-Forward MTL queues */
    eqos_write(p, EQOS_MTL_TXQ0_OP_MODE, (1U << 1) | (2U << 2) | (7U << 16));
    eqos_write(p, EQOS_MTL_RXQ0_OP_MODE, (1U << 5) | (7U << 20));
    eqos_write(p, EQOS_MAC_RXQ_CTRL0, 2U);

    uint32_t mac_lo = (uint32_t)p->mac[0] | ((uint32_t)p->mac[1] << 8) |
                      ((uint32_t)p->mac[2] << 16) | ((uint32_t)p->mac[3] << 24);
    uint32_t mac_hi = (uint32_t)p->mac[4] | ((uint32_t)p->mac[5] << 8) | (1U << 31);
    eqos_write(p, EQOS_MAC_ADDR0_HIGH, mac_hi);
    eqos_write(p, EQOS_MAC_ADDR0_LOW, mac_lo);
    eqos_write(p, EQOS_MAC_PACKET_FILTER, 0);

    /* Default 1000M Full-Duplex RGMII */
    eqos_write(p, EQOS_MAC_CONF,
               EQOS_MAC_CONF_CST | EQOS_MAC_CONF_DM | EQOS_MAC_CONF_DO |
               EQOS_MAC_CONF_TE | EQOS_MAC_CONF_RE);
    eqos_write(p, EQOS_DMA_CH0_INTR_EN, 0);
    eqos_write(p, EQOS_DMA_CH0_RX_CONTROL,
               eqos_read(p, EQOS_DMA_CH0_RX_CONTROL) | EQOS_DMA_RX_SR);
    eqos_write(p, EQOS_DMA_CH0_TX_CONTROL,
               eqos_read(p, EQOS_DMA_CH0_TX_CONTROL) | EQOS_DMA_TX_ST);
    p->tx_head = 0;
    p->rx_head = 0;
}

static int dwmac_rk_stop_exec(void *ctx)
{
    dwmac_rk_priv_t *p = (dwmac_rk_priv_t *)ctx;
    if (!p)
        return 0;
    __atomic_store_n(&p->closing, 1, __ATOMIC_RELEASE);
    mutex_lock(&p->ctrl_lock);
    if (p->mmio && !p->stopped) {
        eqos_write(p, EQOS_DMA_CH0_INTR_EN, 0);
        eqos_write(p, EQOS_DMA_CH0_TX_CONTROL,
                   eqos_read(p, EQOS_DMA_CH0_TX_CONTROL) & ~EQOS_DMA_TX_ST);
        eqos_write(p, EQOS_DMA_CH0_RX_CONTROL,
                   eqos_read(p, EQOS_DMA_CH0_RX_CONTROL) & ~EQOS_DMA_RX_SR);
        eqos_write(p, EQOS_MAC_CONF,
                   eqos_read(p, EQOS_MAC_CONF) & ~(EQOS_MAC_CONF_TE | EQOS_MAC_CONF_RE));
        p->stopped = 1;
    }
    mutex_unlock(&p->ctrl_lock);
    return 0;
}

static void dwmac_rk_release_exec(void *ctx)
{
    dwmac_rk_priv_t *p = (dwmac_rk_priv_t *)ctx;
    if (!p)
        return;
    if (p->arena)
        dma_free_coherent_aligned(p->arena, sizeof(*p->arena), p->arena_dma);
    kfree(p);
}

static int dwmac_rk_send(device_t *dev, const void *pkt, size_t len)
{
    dwmac_rk_priv_t *p = dev ? (dwmac_rk_priv_t *)dev->drv_priv : NULL;
    if (!p || __atomic_load_n(&p->closing, __ATOMIC_ACQUIRE))
        return -ENODEV;
    if (!pkt || len < 14 || len > DWMAC_MAX_FRAME)
        return -EMSGSIZE;

    uint64_t flags = spin_lock_irqsave(&p->ring_lock);
    uint32_t idx = p->tx_head;
    eqos_dma_desc_t *d = &p->arena->tx_descs[idx];
    dma_sync_for_cpu(d, sizeof(*d));
    if (d->des3 & EQOS_DESC_OWN) {
        spin_unlock_irqrestore(&p->ring_lock, flags);
        return -EAGAIN;
    }
    memcpy(p->arena->tx_bufs[idx], pkt, len);
    dma_sync_for_device(p->arena->tx_bufs[idx], len);

    uint64_t buf_pa = p->arena_dma + offsetof(dwmac_rk_dma_arena_t, tx_bufs[idx][0]);
    d->des0 = (uint32_t)(buf_pa & 0xFFFFFFFFULL);
    d->des1 = (uint32_t)(buf_pa >> 32);
    d->des2 = (uint32_t)len & 0x3FFFU;
    d->des3 = EQOS_DESC_OWN | EQOS_DESC_FD | EQOS_DESC_LD | ((uint32_t)len & 0x7FFFU);
    dma_sync_for_device(d, sizeof(*d));

    p->tx_head = (idx + 1U) % DWMAC_RING_SIZE;
    uint64_t tail_pa = p->arena_dma +
                       offsetof(dwmac_rk_dma_arena_t, tx_descs[p->tx_head]);
    eqos_write(p, EQOS_DMA_CH0_TXDESC_TAIL, (uint32_t)tail_pa);
    spin_unlock_irqrestore(&p->ring_lock, flags);
    return (int)len;
}

static int dwmac_rk_recv(device_t *dev, void *buf, size_t maxlen)
{
    dwmac_rk_priv_t *p = dev ? (dwmac_rk_priv_t *)dev->drv_priv : NULL;
    if (!p || __atomic_load_n(&p->closing, __ATOMIC_ACQUIRE))
        return -ENODEV;

    uint64_t flags = spin_lock_irqsave(&p->ring_lock);
    uint32_t idx = p->rx_head;
    eqos_dma_desc_t *d = &p->arena->rx_descs[idx];
    dma_sync_for_cpu(d, sizeof(*d));
    if (d->des3 & EQOS_DESC_OWN) {
        spin_unlock_irqrestore(&p->ring_lock, flags);
        return 0;
    }

    uint32_t plen = d->des3 & EQOS_RX_PL_MASK;
    int copied = 0;
    if (plen >= 14U && plen <= DWMAC_MAX_FRAME && buf && maxlen > 0) {
        size_t n = plen < maxlen ? plen : maxlen;
        dma_sync_for_cpu(p->arena->rx_bufs[idx], n);
        memcpy(buf, p->arena->rx_bufs[idx], n);
        copied = (int)n;
    }

    uint64_t rx_pa = p->arena_dma + offsetof(dwmac_rk_dma_arena_t, rx_bufs[idx][0]);
    d->des0 = (uint32_t)(rx_pa & 0xFFFFFFFFULL);
    d->des1 = (uint32_t)(rx_pa >> 32);
    d->des2 = 0;
    d->des3 = EQOS_DESC_OWN | EQOS_DESC_BUF1V;
    dma_sync_for_device(d, sizeof(*d));

    uint64_t tail_pa = p->arena_dma +
                       offsetof(dwmac_rk_dma_arena_t, rx_descs[idx]);
    p->rx_head = (idx + 1U) % DWMAC_RING_SIZE;
    eqos_write(p, EQOS_DMA_CH0_RXDESC_TAIL, (uint32_t)tail_pa);
    spin_unlock_irqrestore(&p->ring_lock, flags);
    return copied;
}

static const uint8_t *dwmac_rk_mac(device_t *dev)
{
    dwmac_rk_priv_t *p = dev ? (dwmac_rk_priv_t *)dev->drv_priv : NULL;
    return p && !__atomic_load_n(&p->closing, __ATOMIC_ACQUIRE) ? p->mac : NULL;
}

static void dwmac_rk_poll(device_t *dev)
{
    dwmac_rk_priv_t *p = dev ? (dwmac_rk_priv_t *)dev->drv_priv : NULL;
    if (!p || __atomic_load_n(&p->closing, __ATOMIC_ACQUIRE))
        return;
    uint32_t st = eqos_read(p, EQOS_DMA_CH0_STATUS);
    if (st)
        eqos_write(p, EQOS_DMA_CH0_STATUS, st);
}

static int dwmac_rk_link_up(device_t *dev)
{
    dwmac_rk_priv_t *p = dev ? (dwmac_rk_priv_t *)dev->drv_priv : NULL;
    if (!p || __atomic_load_n(&p->closing, __ATOMIC_ACQUIRE))
        return 0;
    if (p->phy_addr >= 0) {
        int bmsr = dwmac_rk_mdio_read(p, p->phy_addr, 1);
        if (bmsr >= 0)
            p->link_cached = (bmsr & (1 << 2)) ? 1 : 0;
    }
    return p->link_cached;
}

static const net_dev_ops_t dwmac_rk_net_ops = {
    .send    = dwmac_rk_send,
    .recv    = dwmac_rk_recv,
    .mac     = dwmac_rk_mac,
    .poll    = dwmac_rk_poll,
    .link_up = dwmac_rk_link_up,
};

static int dwmac_rk_probe(device_t *dev)
{
    resource_t *res = device_get_resource(dev, RES_MMIO, 0);
    if (!res)
        return -ENODEV;
    int ret = device_probe_use_remove(dev);
    if (ret)
        return ret;

    void *mmio = NULL;
    ret = device_map_resource_exclusive(dev, res, &mmio);
    if (ret)
        return ret;

    dwmac_rk_priv_t *p = kcalloc(1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    p->dev = dev;
    p->mmio = (volatile uint8_t *)mmio;
    p->phy_addr = -1;
    p->link_cached = 1;
    mutex_init(&p->ctrl_lock);
    spin_init(&p->ring_lock);

    ret = dma_set_mask(dev, DMA_MASK_32BIT);
    if (ret) {
        kfree(p);
        return ret;
    }
    p->arena = (dwmac_rk_dma_arena_t *)dma_alloc_coherent_aligned(
        dev, sizeof(*p->arena), 4096U, &p->arena_dma);
    if (!p->arena) {
        kfree(p);
        return -ENOMEM;
    }
    ret = device_add_execution_action(dev, dwmac_rk_stop_exec,
                                      dwmac_rk_release_exec, p);
    if (ret) {
        dma_free_coherent_aligned(p->arena, sizeof(*p->arena), p->arena_dma);
        kfree(p);
        return ret;
    }
    dev->drv_priv = p;

    uint32_t ver = eqos_read(p, EQOS_MAC_VERSION) & 0xFFU;
    if (ver == 0 || ver == 0xFFU)
        return -ENODEV;

    /* Bounded DMA software reset (retained RGMII ref_clk must be running) */
    eqos_write(p, EQOS_DMA_MODE, EQOS_DMA_MODE_SWR);
    for (unsigned i = 0; i < 5000U; i++) {
        if (!(eqos_read(p, EQOS_DMA_MODE) & EQOS_DMA_MODE_SWR))
            break;
        udelay(10);
    }
    if (eqos_read(p, EQOS_DMA_MODE) & EQOS_DMA_MODE_SWR)
        return -ETIMEDOUT;

    dwmac_rk_read_or_seed_mac(p, res->start);
    for (int phy = 0; phy < 8; phy++) {
        int id1 = dwmac_rk_mdio_read(p, phy, 2);
        if (id1 > 0 && id1 != 0xFFFF) {
            p->phy_addr = phy;
            break;
        }
    }
    dwmac_rk_program_rings(p);
    klog_event(KLOG_INFO, "DWMAC-RK",
               "bound %s @ 0x%llx ver=0x%02x phy=%d mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
               dev->name, (unsigned long long)res->start, ver, p->phy_addr,
               p->mac[0], p->mac[1], p->mac[2], p->mac[3], p->mac[4], p->mac[5]);
    return 0;
}

static int dwmac_rk_remove(device_t *dev)
{
    dwmac_rk_priv_t *p = dev ? (dwmac_rk_priv_t *)dev->drv_priv : NULL;
    if (p && !p->stopped)
        return -EBUSY;
    if (dev)
        dev->drv_priv = NULL;
    return 0;
}

static const device_id_t dwmac_rk_ids[] = {
    { DWMAC_RK_PLATFORM_VENDOR, DWMAC_RK_PLATFORM_DEVICE, VENDOR_ANY, DEVICE_ANY, 0 },
    { 0 }
};

static const firmware_device_id_t dwmac_rk_fw_ids[] = {
    { .id = "rockchip,rk3572-gmac" },
    { .id = "rockchip,rk3588-gmac" },
    { .id = "rockchip,rk3568-gmac" },
    { .id = "snps,dwmac-4.20a" },
    { 0 }
};

static driver_t dwmac_rk_driver = {
    .name         = "dwmac-rk",
    .bus          = &platform_bus,
    .id_table     = dwmac_rk_ids,
    .firmware_ids = dwmac_rk_fw_ids,
    .irq_optional = 1,
    .probe        = dwmac_rk_probe,
    .remove       = dwmac_rk_remove,
    .class_ops    = &dwmac_rk_net_ops,
    .class_type   = DEV_CLASS_NET,
};

DRIVER_REGISTER(dwmac_rk_driver);
