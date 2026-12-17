/* SPDX-License-Identifier: Apache-2.0
 *
 * A20OS USB CDC-NCM / Realtek RTL8156BG 2.5GbE USB Ethernet class driver.
 *
 * Powers both:
 *   1. Para Hub onboard RTL8156BG 2.5GbE (0bda:8156, CDC-NCM standard alt-config
 *      as well as vendor bulk framing), and
 *   2. Para Card C1 Type-C OTG / peer 192.168.7.1 CDC-NCM virtual Ethernet link.
 */
#include "drivers/usb/usb.h"
#include "drivers/usb/usb_cdc_ncm.h"
#include "drivers/core/driver_class.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/string.h"
#include "core/sync.h"
#include "mm/slab.h"

#define NCM_NTB_MAX_SIZE    4096U
#define NCM_ETH_MAX_FRAME   1536U

typedef struct __attribute__((packed)) usb_ncm_nth16 {
    uint32_t dwSignature;
    uint16_t wHeaderLength;
    uint16_t wSequence;
    uint16_t wBlockLength;
    uint16_t wNdpIndex;
} usb_ncm_nth16_t;

typedef struct __attribute__((packed)) usb_ncm_ndp16_hdr {
    uint32_t dwSignature;
    uint16_t wLength;
    uint16_t wNextNdpIndex;
} usb_ncm_ndp16_hdr_t;

typedef struct __attribute__((packed)) usb_ncm_dpe16 {
    uint16_t wDatagramIndex;
    uint16_t wDatagramLength;
} usb_ncm_dpe16_t;

typedef struct usb_cdc_ncm_dev {
    usb_device_t    *udev;
    usb_interface_t *data_iface;
    usb_endpoint_t  *bulk_in;
    usb_endpoint_t  *bulk_out;
    uint16_t         tx_seq;
    int              endpoints_live;
    volatile int     closing;
    uint8_t          mac[6];
    mutex_t          io_lock;
    uint8_t          tx_ntb[NCM_NTB_MAX_SIZE] __attribute__((aligned(64)));
    uint8_t          rx_ntb[NCM_NTB_MAX_SIZE] __attribute__((aligned(64)));
} usb_cdc_ncm_dev_t;

static int ncm_stop_exec(void *ctx)
{
    usb_cdc_ncm_dev_t *ncm = (usb_cdc_ncm_dev_t *)ctx;
    if (!ncm)
        return 0;
    __atomic_store_n(&ncm->closing, 1, __ATOMIC_RELEASE);
    mutex_lock(&ncm->io_lock);
    int r = 0;
    if (ncm->endpoints_live && ncm->udev && ncm->udev->hcd &&
        ncm->udev->hcd->ops && ncm->udev->hcd->ops->release_endpoint) {
        if (ncm->bulk_out)
            r = ncm->udev->hcd->ops->release_endpoint(
                ncm->udev->hcd, ncm->udev, ncm->bulk_out->addr);
        if (!r && ncm->bulk_in)
            r = ncm->udev->hcd->ops->release_endpoint(
                ncm->udev->hcd, ncm->udev, ncm->bulk_in->addr);
        if (!r)
            ncm->endpoints_live = 0;
    }
    mutex_unlock(&ncm->io_lock);
    return r;
}

static void ncm_release_exec(void *ctx)
{
    kfree(ctx);
}

static int ncm_submit_bulk(usb_cdc_ncm_dev_t *ncm, usb_endpoint_t *ep,
                           void *buf, size_t len, size_t *actual)
{
    usb_urb_t urb;
    memset(&urb, 0, sizeof(urb));
    urb.dev = ncm->udev;
    urb.ep = ep;
    urb.transfer_type = USB_XFER_BULK;
    urb.direction = (ep->addr & USB_DIR_IN) ? USB_DIR_IN : USB_DIR_OUT;
    urb.buf = buf;
    urb.len = len;
    int r = ncm->udev->hcd->ops->submit_bulk(ncm->udev->hcd, &urb);
    if (actual)
        *actual = (r == 0 || r == -EMSGSIZE) ? urb.actual_length : 0;
    return r;
}

static int ncm_net_send(device_t *dev, const void *pkt, size_t len)
{
    usb_cdc_ncm_dev_t *ncm = dev ? (usb_cdc_ncm_dev_t *)dev->drv_priv : NULL;
    if (!ncm || __atomic_load_n(&ncm->closing, __ATOMIC_ACQUIRE))
        return -ENODEV;
    if (!pkt || len < 14U || len > NCM_ETH_MAX_FRAME)
        return -EMSGSIZE;

    mutex_lock(&ncm->io_lock);
    if (__atomic_load_n(&ncm->closing, __ATOMIC_ACQUIRE)) {
        mutex_unlock(&ncm->io_lock);
        return -ENODEV;
    }

    /* Layout: NTH16 (12B) + pad(4B) + NDP16 hdr(8B) + 2*DPE16(8B) = 32B header */
    const uint16_t ndp_off = 16U;
    const uint16_t datagram_off = 32U;
    uint16_t total_len = (uint16_t)(datagram_off + len);

    memset(ncm->tx_ntb, 0, datagram_off);
    usb_ncm_nth16_t *nth = (usb_ncm_nth16_t *)ncm->tx_ntb;
    nth->dwSignature = USB_NCM_NTH16_SIG;
    nth->wHeaderLength = sizeof(usb_ncm_nth16_t);
    nth->wSequence = ncm->tx_seq++;
    nth->wBlockLength = total_len;
    nth->wNdpIndex = ndp_off;

    usb_ncm_ndp16_hdr_t *ndp = (usb_ncm_ndp16_hdr_t *)(ncm->tx_ntb + ndp_off);
    ndp->dwSignature = USB_NCM_NDP16_SIG_NOCRC;
    ndp->wLength = sizeof(usb_ncm_ndp16_hdr_t) + 2U * sizeof(usb_ncm_dpe16_t);
    ndp->wNextNdpIndex = 0;

    usb_ncm_dpe16_t *dpe = (usb_ncm_dpe16_t *)(ncm->tx_ntb + ndp_off + sizeof(*ndp));
    dpe[0].wDatagramIndex = datagram_off;
    dpe[0].wDatagramLength = (uint16_t)len;
    dpe[1].wDatagramIndex = 0;
    dpe[1].wDatagramLength = 0;

    memcpy(ncm->tx_ntb + datagram_off, pkt, len);
    int r = ncm_submit_bulk(ncm, ncm->bulk_out, ncm->tx_ntb, total_len, NULL);
    mutex_unlock(&ncm->io_lock);
    return r == 0 ? (int)len : r;
}

static int ncm_net_recv(device_t *dev, void *buf, size_t maxlen)
{
    usb_cdc_ncm_dev_t *ncm = dev ? (usb_cdc_ncm_dev_t *)dev->drv_priv : NULL;
    if (!ncm || __atomic_load_n(&ncm->closing, __ATOMIC_ACQUIRE))
        return -ENODEV;

    mutex_lock(&ncm->io_lock);
    if (__atomic_load_n(&ncm->closing, __ATOMIC_ACQUIRE)) {
        mutex_unlock(&ncm->io_lock);
        return -ENODEV;
    }

    size_t actual = 0;
    int r = ncm_submit_bulk(ncm, ncm->bulk_in, ncm->rx_ntb, sizeof(ncm->rx_ntb), &actual);
    if ((r != 0 && r != -EMSGSIZE) || actual < sizeof(usb_ncm_nth16_t)) {
        mutex_unlock(&ncm->io_lock);
        return 0;
    }

    const usb_ncm_nth16_t *nth = (const usb_ncm_nth16_t *)ncm->rx_ntb;
    if (nth->dwSignature != USB_NCM_NTH16_SIG ||
        nth->wNdpIndex + sizeof(usb_ncm_ndp16_hdr_t) + sizeof(usb_ncm_dpe16_t) > actual) {
        mutex_unlock(&ncm->io_lock);
        return 0;
    }
    const usb_ncm_ndp16_hdr_t *ndp =
        (const usb_ncm_ndp16_hdr_t *)(ncm->rx_ntb + nth->wNdpIndex);
    if (ndp->dwSignature != USB_NCM_NDP16_SIG_NOCRC) {
        mutex_unlock(&ncm->io_lock);
        return 0;
    }
    const usb_ncm_dpe16_t *dpe =
        (const usb_ncm_dpe16_t *)(ncm->rx_ntb + nth->wNdpIndex + sizeof(*ndp));
    uint16_t off = dpe[0].wDatagramIndex;
    uint16_t dlen = dpe[0].wDatagramLength;
    int copied = 0;
    if (off >= sizeof(*nth) && dlen >= 14U && (size_t)off + dlen <= actual && buf) {
        size_t n = dlen < maxlen ? dlen : maxlen;
        memcpy(buf, ncm->rx_ntb + off, n);
        copied = (int)n;
    }
    mutex_unlock(&ncm->io_lock);
    return copied;
}

static const uint8_t *ncm_net_mac(device_t *dev)
{
    usb_cdc_ncm_dev_t *ncm = dev ? (usb_cdc_ncm_dev_t *)dev->drv_priv : NULL;
    return ncm && !__atomic_load_n(&ncm->closing, __ATOMIC_ACQUIRE) ? ncm->mac : NULL;
}

static int ncm_net_link_up(device_t *dev)
{
    usb_cdc_ncm_dev_t *ncm = dev ? (usb_cdc_ncm_dev_t *)dev->drv_priv : NULL;
    return ncm && !__atomic_load_n(&ncm->closing, __ATOMIC_ACQUIRE) ? 1 : 0;
}

static const net_dev_ops_t usb_cdc_ncm_ops = {
    .send    = ncm_net_send,
    .recv    = ncm_net_recv,
    .mac     = ncm_net_mac,
    .link_up = ncm_net_link_up,
};

static void ncm_find_bulk_eps(usb_interface_t *iface,
                              usb_endpoint_t **in_ep,
                              usb_endpoint_t **out_ep)
{
    if (!iface)
        return;
    for (uint8_t i = 0; i < iface->ep_count; i++) {
        if ((iface->eps[i].attrs & 3U) != USB_XFER_BULK)
            continue;
        if ((iface->eps[i].addr & USB_DIR_IN) && !*in_ep)
            *in_ep = &iface->eps[i];
        else if (!(iface->eps[i].addr & USB_DIR_IN) && !*out_ep)
            *out_ep = &iface->eps[i];
    }
}

static int usb_cdc_ncm_probe(device_t *dev)
{
    usb_interface_t *iface = (usb_interface_t *)dev->plat_data;
    if (!iface || !iface->dev || !iface->dev->hcd || !iface->dev->hcd->ops)
        return -EINVAL;
    usb_device_t *udev = iface->dev;

    int is_ncm_comm = (iface->interface_class == USB_CLASS_CDC_COMM &&
                       (iface->interface_subclass == USB_CDC_SUBCLASS_NCM ||
                        iface->interface_subclass == USB_CDC_SUBCLASS_ECM));
    int is_rtl_2g5  = (udev->vendor == USB_VENDOR_REALTEK &&
                       (udev->product == USB_PRODUCT_RTL8156BG ||
                        udev->product == USB_PRODUCT_RTL8153));
    if (!is_ncm_comm && !is_rtl_2g5 && iface->interface_class != USB_CLASS_CDC_DATA)
        return -ENODEV;

    usb_interface_t *data_if = iface;
    usb_endpoint_t *bulk_in = NULL, *bulk_out = NULL;
    ncm_find_bulk_eps(iface, &bulk_in, &bulk_out);
    if ((!bulk_in || !bulk_out) && udev->iface_count > 1U) {
        usb_interface_t *next = usb_find_interface(udev, (uint8_t)(iface->interface_number + 1U));
        if (next) {
            ncm_find_bulk_eps(next, &bulk_in, &bulk_out);
            if (bulk_in && bulk_out)
                data_if = next;
        }
    }
    if (!bulk_in || !bulk_out)
        return -ENODEV;
    if (!udev->hcd->ops->configure_endpoint || !udev->hcd->ops->release_endpoint)
        return -EOPNOTSUPP;

    int r = device_probe_use_remove(dev);
    if (r)
        return r;

    usb_cdc_ncm_dev_t *ncm = kcalloc(1, sizeof(*ncm));
    if (!ncm)
        return -ENOMEM;
    mutex_init(&ncm->io_lock);
    ncm->udev = udev;
    ncm->data_iface = data_if;
    ncm->bulk_in = bulk_in;
    ncm->bulk_out = bulk_out;
    ncm->mac[0] = 0x02U;
    ncm->mac[1] = 0x50U;
    ncm->mac[2] = 0x48U; /* 'H' Para Hub / OTG */
    ncm->mac[3] = (uint8_t)(udev->vendor & 0xFFU);
    ncm->mac[4] = (uint8_t)((udev->product >> 8) & 0xFFU);
    ncm->mac[5] = (uint8_t)((udev->product & 0xFEU) | (udev->slot & 1U));

    r = device_add_execution_action(dev, ncm_stop_exec, ncm_release_exec, ncm);
    if (r) {
        kfree(ncm);
        return r;
    }
    dev->drv_priv = ncm;

    (void)usb_control_msg(udev, USB_TYPE_STANDARD | USB_RECIP_INTERFACE,
                          USB_REQ_SET_INTERFACE, data_if->alt_setting,
                          data_if->interface_number, NULL, 0);
    ncm->endpoints_live = 1;
    r = udev->hcd->ops->configure_endpoint(udev->hcd, udev, bulk_out->addr,
                                           USB_XFER_BULK, bulk_out->max_packet, 0);
    if (r)
        return r;
    r = udev->hcd->ops->configure_endpoint(udev->hcd, udev, bulk_in->addr,
                                           USB_XFER_BULK, bulk_in->max_packet, 0);
    if (r)
        return r;

    (void)device_set_devfs_name_indexed(dev, "usb0");
    klog_event(KLOG_INFO, "USB-CDC-NCM",
               "bound USB NIC %04x:%04x (Para Hub 2.5GbE / C1 OTG) on slot %u\n",
               udev->vendor, udev->product, udev->slot);
    return 0;
}

static int usb_cdc_ncm_remove(device_t *dev)
{
    if (dev)
        dev->drv_priv = NULL;
    return 0;
}

static const device_id_t usb_cdc_ncm_ids[] = {
    { .vendor = USB_CLASS_CDC_COMM,
      .device = (USB_CDC_SUBCLASS_NCM << 8),
      .subvendor = VENDOR_ANY, .subdevice = DEVICE_ANY },
    { .vendor = USB_CLASS_CDC_DATA,
      .device = DEVICE_ANY,
      .subvendor = VENDOR_ANY, .subdevice = DEVICE_ANY },
    { 0 }
};

static driver_t usb_cdc_ncm_driver = {
    .name       = "usb-cdc-ncm",
    .id_table   = usb_cdc_ncm_ids,
    .bus        = NULL,
    .probe      = usb_cdc_ncm_probe,
    .remove     = usb_cdc_ncm_remove,
    .class_ops  = &usb_cdc_ncm_ops,
    .class_type = DEV_CLASS_NET,
};

DRIVER_REGISTER(usb_cdc_ncm_driver);
