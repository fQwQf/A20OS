/* SPDX-License-Identifier: Apache-2.0
 *
 * A20OS isolated SDIO Wi-Fi 6 broker for Aicsemi AIC8800D80 (Para Card).
 *
 * Keeps Para Card's ultra-thin 6.80mm (-Z 0.50mm micro-slot) AIC8800D80 SDIO
 * hardware unchanged while following A20OS's microkernel/hybrid radio broker
 * isolation model (see rtw89_broker.c):
 *   - Kernel owns DesignWare MSHC SDIO1 CMD52/CMD53 register access & ring
 *     mediation plus the DEV_CLASS_NET publication (`wlan0`).
 *   - Firmware loading (`fmacfw_8800d80.bin`), WPA3-SAE / `Para-Setup-XXXX`
 *     SoftAP state machines run in the unprivileged `/bin/aic8800d` daemon.
 */
#include "uapi/a20/aic8800.h"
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
#include "sys/usercopy.h"

#define DW_MSHC_CTRL        0x000U
#define DW_MSHC_CLKDIV      0x008U
#define DW_MSHC_CLKENA      0x010U
#define DW_MSHC_TMOUT       0x014U
#define DW_MSHC_CMDARG      0x028U
#define DW_MSHC_CMD         0x02CU
#define DW_MSHC_RESP0       0x030U
#define DW_MSHC_RINTSTS     0x044U
#define DW_MSHC_STATUS      0x048U
#define DW_MSHC_VERID       0x06CU

#define DW_CMD_START        (1U << 31)
#define DW_CMD_USE_HOLD     (1U << 29)
#define DW_CMD_RESP_EXP     (1U << 6)
#define DW_CMD_RESP_CRC     (1U << 8)
#define DW_INT_CMD_DONE     (1U << 2)
#define DW_INT_ERR_MASK     0xB7C2U

#define AIC_QUEUE_DEPTH     32U
#define AIC_MAX_PKT         1536U

typedef struct aic_pkt_ring {
    uint8_t  buf[AIC_QUEUE_DEPTH][AIC_MAX_PKT];
    uint16_t len[AIC_QUEUE_DEPTH];
    uint32_t head;
    uint32_t tail;
} aic_pkt_ring_t;

typedef struct aic8800_priv {
    device_t         *dev;
    volatile uint8_t *sdio_mmio;
    uint64_t          mmio_phys;
    uint16_t          sdio_vendor;
    uint16_t          sdio_device;
    uint32_t          mode;
    volatile int      carrier;
    volatile int      closing;
    uint8_t           fw_loaded;
    uint8_t           mac[6];
    char              ssid[33];
    mutex_t           sdio_lock;
    spinlock_t        q_lock;
    aic_pkt_ring_t    tx_q;
    aic_pkt_ring_t    rx_q;
} aic8800_priv_t;

static int aic_ring_push(aic8800_priv_t *p, aic_pkt_ring_t *r,
                         const void *data, size_t len)
{
    if (len < 14U || len > AIC_MAX_PKT)
        return -EMSGSIZE;
    uint64_t flags = spin_lock_irqsave(&p->q_lock);
    uint32_t next = (r->head + 1U) % AIC_QUEUE_DEPTH;
    if (next == r->tail) {
        spin_unlock_irqrestore(&p->q_lock, flags);
        return -EAGAIN;
    }
    memcpy(r->buf[r->head], data, len);
    r->len[r->head] = (uint16_t)len;
    r->head = next;
    spin_unlock_irqrestore(&p->q_lock, flags);
    return (int)len;
}

static int aic_ring_pop(aic8800_priv_t *p, aic_pkt_ring_t *r,
                        void *out, size_t cap)
{
    uint64_t flags = spin_lock_irqsave(&p->q_lock);
    if (r->tail == r->head) {
        spin_unlock_irqrestore(&p->q_lock, flags);
        return 0;
    }
    uint16_t len = r->len[r->tail];
    size_t n = len < cap ? len : cap;
    if (out && n)
        memcpy(out, r->buf[r->tail], n);
    r->tail = (r->tail + 1U) % AIC_QUEUE_DEPTH;
    spin_unlock_irqrestore(&p->q_lock, flags);
    return (int)n;
}

static int aic_sdio_cmd52_locked(aic8800_priv_t *p, uint8_t func,
                                 uint32_t addr, int write, uint8_t *val)
{
    if (!p->sdio_mmio)
        return -ENODEV;
    uint32_t arg = (write ? (1U << 31) : 0U) |
                   ((uint32_t)(func & 7U) << 28) |
                   ((addr & 0x1FFFFU) << 9) |
                   (write ? (uint32_t)(*val) : 0U);
    writel(0xFFFFFFFFU, p->sdio_mmio + DW_MSHC_RINTSTS);
    writel(arg, p->sdio_mmio + DW_MSHC_CMDARG);
    writel(52U | DW_CMD_RESP_EXP | DW_CMD_RESP_CRC |
           DW_CMD_USE_HOLD | DW_CMD_START,
           p->sdio_mmio + DW_MSHC_CMD);
    for (unsigned i = 0; i < 4000U; i++) {
        uint32_t st = readl(p->sdio_mmio + DW_MSHC_RINTSTS);
        if (st & DW_INT_CMD_DONE) {
            if (st & DW_INT_ERR_MASK)
                return -EIO;
            uint32_t resp = readl(p->sdio_mmio + DW_MSHC_RESP0);
            if (!write && val)
                *val = (uint8_t)(resp & 0xFFU);
            return 0;
        }
        udelay(5);
    }
    return -ETIMEDOUT;
}

static int aic_net_send(device_t *dev, const void *pkt, size_t len)
{
    aic8800_priv_t *p = dev ? (aic8800_priv_t *)dev->drv_priv : NULL;
    if (!p || __atomic_load_n(&p->closing, __ATOMIC_ACQUIRE))
        return -ENODEV;
    if (!__atomic_load_n(&p->carrier, __ATOMIC_ACQUIRE))
        return -ENETDOWN;
    return aic_ring_push(p, &p->tx_q, pkt, len);
}

static int aic_net_recv(device_t *dev, void *buf, size_t maxlen)
{
    aic8800_priv_t *p = dev ? (aic8800_priv_t *)dev->drv_priv : NULL;
    if (!p || __atomic_load_n(&p->closing, __ATOMIC_ACQUIRE))
        return -ENODEV;
    return aic_ring_pop(p, &p->rx_q, buf, maxlen);
}

static const uint8_t *aic_net_mac(device_t *dev)
{
    aic8800_priv_t *p = dev ? (aic8800_priv_t *)dev->drv_priv : NULL;
    return p && !__atomic_load_n(&p->closing, __ATOMIC_ACQUIRE) ? p->mac : NULL;
}

static int aic_net_link_up(device_t *dev)
{
    aic8800_priv_t *p = dev ? (aic8800_priv_t *)dev->drv_priv : NULL;
    return p ? __atomic_load_n(&p->carrier, __ATOMIC_ACQUIRE) : 0;
}

static uint32_t aic_net_caps(device_t *dev)
{
    (void)dev;
    return NET_DEV_CAP_USER_IPV4;
}

static int aic_net_ioctl(device_t *dev, unsigned long req, void *arg)
{
    aic8800_priv_t *p = dev ? (aic8800_priv_t *)dev->drv_priv : NULL;
    if (!p || __atomic_load_n(&p->closing, __ATOMIC_ACQUIRE))
        return -ENODEV;
    if (!arg)
        return -EINVAL;

    switch (req) {
    case A20_AIC8800_IOCTL_INFO: {
        a20_aic8800_info_t info;
        memset(&info, 0, sizeof(info));
        info.abi_version = A20_AIC8800_ABI;
        info.sdio_vendor = p->sdio_vendor;
        info.sdio_device = p->sdio_device;
        info.mmio_base_lo = (uint32_t)p->mmio_phys;
        info.mode = p->mode;
        memcpy(info.mac, p->mac, 6);
        info.carrier = (uint8_t)__atomic_load_n(&p->carrier, __ATOMIC_ACQUIRE);
        info.fw_loaded = p->fw_loaded;
        return copy_to_user(arg, &info, sizeof(info)) ? -EFAULT : 0;
    }
    case A20_AIC8800_IOCTL_CMD52: {
        a20_aic8800_cmd52_t c;
        if (copy_from_user(&c, arg, sizeof(c)))
            return -EFAULT;
        mutex_lock(&p->sdio_lock);
        int r = aic_sdio_cmd52_locked(p, c.func, c.reg_addr, c.write, &c.data);
        mutex_unlock(&p->sdio_lock);
        c.status = (uint8_t)(r == 0 ? 0U : 1U);
        if (copy_to_user(arg, &c, sizeof(c)))
            return -EFAULT;
        return r;
    }
    case A20_AIC8800_IOCTL_LINK: {
        a20_aic8800_link_t lk;
        if (copy_from_user(&lk, arg, sizeof(lk)))
            return -EFAULT;
        mutex_lock(&p->sdio_lock);
        p->mode = lk.mode;
        p->fw_loaded = 1U;
        memcpy(p->ssid, lk.ssid, sizeof(p->ssid) - 1);
        p->ssid[sizeof(p->ssid) - 1] = '\0';
        __atomic_store_n(&p->carrier, lk.carrier ? 1 : 0, __ATOMIC_RELEASE);
        mutex_unlock(&p->sdio_lock);
        return 0;
    }
    case A20_AIC8800_IOCTL_HWADDR: {
        uint8_t mac[6];
        if (copy_from_user(mac, arg, 6))
            return -EFAULT;
        if ((mac[0] & 1U) || !(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]))
            return -EINVAL;
        memcpy(p->mac, mac, 6);
        return 0;
    }
    case A20_AIC8800_IOCTL_TX_POP: {
        a20_aic8800_frame_t *uf = (a20_aic8800_frame_t *)arg;
        uint8_t tmp[AIC_MAX_PKT];
        int n = aic_ring_pop(p, &p->tx_q, tmp, sizeof(tmp));
        if (n <= 0)
            return -EAGAIN;
        uint16_t ulen = (uint16_t)n;
        if (copy_to_user(&uf->len, &ulen, sizeof(ulen)) ||
            copy_to_user(uf->data, tmp, (size_t)n))
            return -EFAULT;
        return 0;
    }
    case A20_AIC8800_IOCTL_RX_PUSH: {
        a20_aic8800_frame_t *uf = (a20_aic8800_frame_t *)arg;
        uint16_t ulen = 0;
        uint8_t tmp[AIC_MAX_PKT];
        if (copy_from_user(&ulen, &uf->len, sizeof(ulen)))
            return -EFAULT;
        if (ulen < 14U || ulen > AIC_MAX_PKT)
            return -EMSGSIZE;
        if (copy_from_user(tmp, uf->data, ulen))
            return -EFAULT;
        return aic_ring_push(p, &p->rx_q, tmp, ulen) < 0 ? -EAGAIN : 0;
    }
    default:
        return -ENOTTY;
    }
}

static const net_dev_ops_t aic8800_net_ops = {
    .send    = aic_net_send,
    .recv    = aic_net_recv,
    .mac     = aic_net_mac,
    .ioctl   = aic_net_ioctl,
    .link_up = aic_net_link_up,
    .caps    = aic_net_caps,
};

static int aic_stop_exec(void *ctx)
{
    aic8800_priv_t *p = (aic8800_priv_t *)ctx;
    if (p) {
        __atomic_store_n(&p->closing, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&p->carrier, 0, __ATOMIC_RELEASE);
    }
    return 0;
}

static void aic_release_exec(void *ctx)
{
    kfree(ctx);
}

static int aic8800_probe(device_t *dev)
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

    aic8800_priv_t *p = kcalloc(1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    p->dev = dev;
    p->sdio_mmio = (volatile uint8_t *)mmio;
    p->mmio_phys = res->start;
    p->sdio_vendor = A20_AIC8800_VENDOR_ID;
    p->sdio_device = A20_AIC8800_PRODUCT_D80;
    p->mode = A20_AIC8800_MODE_AP_SETUP;
    p->mac[0] = 0x02U;
    p->mac[1] = 0x50U;
    p->mac[2] = 0x41U;
    p->mac[3] = 0x88U;
    p->mac[4] = 0x00U;
    p->mac[5] = 0x80U;
    mutex_init(&p->sdio_lock);
    spin_init(&p->q_lock);

    ret = device_add_execution_action(dev, aic_stop_exec, aic_release_exec, p);
    if (ret) {
        kfree(p);
        return ret;
    }
    dev->drv_priv = p;
    (void)device_set_devfs_name_indexed(dev, "wlan0");
    klog_event(KLOG_INFO, "AIC8800-SDIO",
               "Para Card micro-slot Wi-Fi 6 broker ready @ 0x%llx (VID:PID %04x:%04x)\n",
               (unsigned long long)res->start, p->sdio_vendor, p->sdio_device);
    return 0;
}

static int aic8800_remove(device_t *dev)
{
    if (dev)
        dev->drv_priv = NULL;
    return 0;
}

static const device_id_t aic8800_ids[] = {
    { A20_AIC8800_VENDOR_ID, A20_AIC8800_PRODUCT_D80, VENDOR_ANY, DEVICE_ANY, 0 },
    { 0 }
};

static const firmware_device_id_t aic8800_fw_ids[] = {
    { .id = "aicsemi,aic8800d80-sdio" },
    { .id = "para,aic8800-sdio" },
    { 0 }
};

static driver_t aic8800_driver = {
    .name         = "aic8800-sdio",
    .bus          = &platform_bus,
    .id_table     = aic8800_ids,
    .firmware_ids = aic8800_fw_ids,
    .irq_optional = 1,
    .probe        = aic8800_probe,
    .remove       = aic8800_remove,
    .class_ops    = &aic8800_net_ops,
    .class_type   = DEV_CLASS_NET,
};

DRIVER_REGISTER(aic8800_driver);
