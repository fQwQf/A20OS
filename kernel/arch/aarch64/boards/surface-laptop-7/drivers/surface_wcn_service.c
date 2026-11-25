/* SPDX-License-Identifier: Apache-2.0 */
/* The kernel owns PCIe/DMA. The station service owns 802.11, authentication
 * and keys. There are no user mappings or firmware-provided host pointers. */
#include "core/errno.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/poll.h"
#include "core/string.h"
#include "core/sync.h"
#include "fs/vfs.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/protocol.h"
#include "drvmod/drvmod.h"
#include "sys/usercopy.h"
#include "net/stack.h"
#include "uapi/a20/wcn7850.h"
#include "surface_wcn_service.h"
#include "surface_wcn_htc.h"
#include "surface_wcn_htt.h"
#include "surface_wcn_wmi.h"
#include "surface_wcn_tx.h"
#include "surface_wcn_rx.h"
#include "surface_wcn_reo.h"

#ifdef CONFIG_SURFACE_DRIVERS
#define QUEUE_SIZE 64U
#define MESSAGE_BYTES (sizeof(struct a20_wcn_message)+A20_WCN_PAYLOAD_MAX)
struct message_queue {
    uint8_t data[QUEUE_SIZE][MESSAGE_BYTES];
    uint16_t length[QUEUE_SIZE];
    unsigned head, tail;
};
static struct {
    struct device *device;
    struct surface_wcn_wmi *wmi;
    struct surface_wcn_tx *tx;
    struct surface_wcn_htt *htt;
    struct surface_wcn_reo *reo;
    struct a20_wcn_info info;
    struct vfile *owner;
    struct message_queue commands, events, ethernet;
    uint8_t work[MESSAGE_BYTES];
    uint8_t regulatory[4][A20_WCN_PAYLOAD_MAX];
    unsigned regulatory_bytes[4];
    int fault;
    bool carrier, retired, owner_dirty;
} service;
static mutex_t service_control = MUTEX_INIT;
static spinlock_t service_packets = SPINLOCK_INIT;

/* All callers hold service_packets. No queue operation sleeps. */
static int push(struct message_queue *q, unsigned type, unsigned id, const void *p, size_t n)
{
    if (n > A20_WCN_PAYLOAD_MAX)
        return -EMSGSIZE;
    unsigned next = (q->head+1) % QUEUE_SIZE;
    if (next == q->tail)
        return -EAGAIN;
    struct a20_wcn_message h = {.version=A20_WCN_ABI, .type=type, .length=n, .identifier=id};
    memcpy(q->data[q->head], &h, sizeof(h));
    if (n)
        memcpy(q->data[q->head]+sizeof(h), p, n);
    q->length[q->head] = sizeof(h)+n;
    q->head = next;
    return 0;
}

static void event(unsigned type, unsigned id, const void *p, size_t n, bool reliable)
{
    uint64_t flags = spin_lock_irqsave(&service_packets);
    if (service.owner && service.device && !service.fault) {
        unsigned used = (service.events.head+QUEUE_SIZE-service.events.tail)%QUEUE_SIZE;
        int rc = !reliable && used >= QUEUE_SIZE-16 ? -EAGAIN :
            push(&service.events, type, id, p, n);
        if (rc && reliable) {
            service.fault = -ENOBUFS;
            service.carrier = false;
        }
    }
    spin_unlock_irqrestore(&service_packets, flags);
}

static uint8_t ht20_capability(const struct surface_wcn_wmi *wmi, unsigned band)
{
    uint8_t capability = 0;
    bool found = false;
    for (unsigned i = 0; i < wmi->phy_count; i++) {
        const struct surface_wcn_wmi_phy *phy = &wmi->phy[i];
        if (phy->mode != SURFACE_WCN_WMI_MODE_DBS || !(phy->bands & (1U << band)))
            continue;
        uint8_t current = 0;
        /* WMI_HT_CAP_ENABLED, WMI_HT_CAP_HT20_SGI, WMI_HT_CAP_RX_LDPC. */
        if (phy->tx[band] && phy->rx[band] && (phy->ht[band] & 1U)) {
            current = A20_WCN_HT20;
            if (phy->ht[band] & 2U)
                current |= A20_WCN_HT20_SGI;
            if (phy->ht[band] & 0x1000U)
                current |= A20_WCN_HT20_LDPC;
        }
        capability = found ? capability & current : current;
        found = true;
    }
    return capability;
}

static uint32_t vht5_capability(const struct surface_wcn_wmi *wmi)
{
    if (!(wmi->services[0] & (1U << 8))) /* WMI_TLV_SERVICE_11AC */
        return 0;
    uint32_t capability = 0;
    bool found = false;
    for (unsigned i = 0; i < wmi->phy_count; i++) {
        const struct surface_wcn_wmi_phy *phy = &wmi->phy[i];
        if (phy->mode != SURFACE_WCN_WMI_MODE_DBS || !(phy->bands & 2U))
            continue;
        if (!phy->tx[1] || !phy->rx[1] || !(phy->ht[1] & 1U))
            return 0;
        uint32_t current = phy->vht[1] & 0x30U; /* RX LDPC, short GI at 80 MHz */
        capability = found ? capability & current : current;
        found = true;
    }
    return found ? capability | A20_WCN_VHT5_AVAILABLE : 0;
}

static uint8_t he_capability(const struct surface_wcn_wmi *wmi, unsigned band)
{
    const unsigned service_11ax=98;
    if (!(wmi->services[service_11ax/32] & (1U << (service_11ax%32))))
        return 0;
    uint8_t capability=0;
    bool found=false;
    for (unsigned i=0;i<wmi->phy_count;i++) {
        const struct surface_wcn_wmi_phy *phy=&wmi->phy[i];
        if (phy->mode!=SURFACE_WCN_WMI_MODE_DBS || !(phy->bands&(1U<<band)))
            continue;
        if (!phy->tx[band] || !phy->rx[band] || !(phy->ht[band]&1U))
            return 0;
        uint32_t word=phy->he_phy[band][0];
        if (!(word|phy->he_phy[band][1]|phy->he_phy[band][2]))
            return 0;
        uint8_t current=A20_WCN_HE_AVAILABLE;
        if (word & (band ? 4U : 2U)) /* PHY byte 0: channel width by band. */
            current|=A20_WCN_HE_WIDE;
        if (word & (0x20U<<8)) /* PHY byte 1: LDPC in payload. */
            current|=A20_WCN_HE_LDPC;
        capability=found?capability&current:current;
        found=true;
    }
    return capability;
}

static void channel_range_6ghz(struct a20_wcn_info *info, const struct surface_wcn_wmi *wmi)
{
    const unsigned tpc_service=280, reg_service=281;
    info->min_6ghz=info->max_6ghz=0;
    if (!(info->he[1]&A20_WCN_HE_AVAILABLE) ||
        !(wmi->services[tpc_service/32]&(1U<<(tpc_service%32))) ||
        !(wmi->services[reg_service/32]&(1U<<(reg_service%32))))
        return;
    unsigned low=5935, high=7115;
    bool found=false;
    for (unsigned i=0;i<wmi->phy_count;i++) {
        const struct surface_wcn_wmi_phy *phy=&wmi->phy[i];
        if (phy->mode!=SURFACE_WCN_WMI_MODE_DBS || !(phy->bands&2U))
            continue;
        for (unsigned j=0;j<wmi->reg_count;j++) {
            const struct surface_wcn_wmi_reg *reg=&wmi->reg[j];
            if (reg->phy!=phy->phy)
                continue;
            if (reg->low[1]>low)
                low=reg->low[1];
            if (reg->high[1]<high)
                high=reg->high[1];
            found=true;
        }
    }
    if (found && low<=high) {
        info->min_6ghz=low;
        info->max_6ghz=high;
    }
}

int surface_wcn_service_bind(struct device *dev, struct surface_wcn_wmi *wmi,
                              struct surface_wcn_htt *htt, struct surface_wcn_tx *tx, struct surface_wcn_reo *reo)
{
    if (!wmi->ready || !htt->configured || !tx->prepared)
        return -EAGAIN;
    const uint8_t *station_mac = dev->plat_data ? dev->plat_data : wmi->mac;
    mutex_lock(&service_control);
    uint64_t flags = spin_lock_irqsave(&service_packets);
    int rc = service.device && service.device != dev ? -EBUSY : 0;
    bool attached = !service.device;
    if (!rc) {
        service.device = dev; service.wmi = wmi; service.tx = tx;
        service.htt = htt; service.reo = reo;
        service.info.version = A20_WCN_ABI;
        service.info.rf_chains = wmi->rf_chains;
        service.info.htt_major = htt->major; service.info.htt_minor = htt->minor;
        memcpy(service.info.mac, station_mac, 6);
        if (attached) {
            for (unsigned band = 0; band < 2; band++) {
                service.info.ht20[band] = ht20_capability(wmi, band);
                service.info.he[band] = he_capability(wmi, band);
            }
            service.info.vht5 = vht5_capability(wmi);
            channel_range_6ghz(&service.info,wmi);
        }
        memcpy(service.info.services, wmi->services, sizeof(wmi->services));
    }
    spin_unlock_irqrestore(&service_packets, flags);
    if (!rc && attached) {
        net_stack_attach_interfaces();
        rc = net_stack_device_hwaddr(dev, station_mac);
        kinfo("[SURFACE-WCN] station MAC=%02x:%02x:%02x:%02x:%02x:%02x source=%s\n",
              station_mac[0], station_mac[1], station_mac[2], station_mac[3],
              station_mac[4], station_mac[5], dev->plat_data ? "Surface UEFI" : "WMI ready");
        /* Some backends discover this device only in their attach pass. */
        if (rc == -ENODEV || rc == -EOPNOTSUPP)
            rc = 0;
    }
    if (!rc) {
        flags = spin_lock_irqsave(&service_packets);
        service.info.ready = 1;
        spin_unlock_irqrestore(&service_packets, flags);
    }
    mutex_unlock(&service_control);
    return rc;
}

void surface_wcn_service_unbind(struct device *dev)
{
    mutex_lock(&service_control);
    uint64_t flags = spin_lock_irqsave(&service_packets);
    if (service.device == dev) {
        service.carrier = false; service.info.ready = 0;
        service.device = NULL; service.wmi = NULL; service.tx = NULL;
        service.htt = NULL; service.reo = NULL;
        service.commands.head = service.commands.tail = 0;
        service.ethernet.head = service.ethernet.tail = 0;
        if (service.owner)
            service.fault = -ENODEV;
    }
    spin_unlock_irqrestore(&service_packets, flags);
    mutex_unlock(&service_control);
}

bool surface_wcn_service_needs_restart(struct device *dev)
{
    uint64_t flags = spin_lock_irqsave(&service_packets);
    bool restart = service.device == dev && !service.owner &&
                   (service.retired || service.fault);
    spin_unlock_irqrestore(&service_packets, flags);
    return restart;
}

/* The core has stopped the worker and drained callbacks from this binding. */
void surface_wcn_service_discard_owner(void)
{
    mutex_lock(&service_control);
    uint64_t flags = spin_lock_irqsave(&service_packets);
    memset(&service, 0, sizeof(service));
    spin_unlock_irqrestore(&service_packets, flags);
    mutex_unlock(&service_control);
}

int surface_wcn_service_new_generation(void)
{
    mutex_lock(&service_control);
    uint64_t flags = spin_lock_irqsave(&service_packets);
    int rc = service.device || service.owner ? -EBUSY : 0;
    if (!rc)
        memset(&service, 0, sizeof(service));
    spin_unlock_irqrestore(&service_packets, flags);
    mutex_unlock(&service_control);
    return rc;
}

void surface_wcn_service_wmi(const void *p, size_t n)
{
    const uint8_t *bytes=p;
    if (n>=16 && n<=A20_WCN_PAYLOAD_MAX) {
        unsigned event=bytes[0]|(unsigned)bytes[1]<<8|(unsigned)bytes[2]<<16;
        unsigned phy=bytes[12]|(unsigned)bytes[13]<<8|(unsigned)bytes[14]<<16|(unsigned)bytes[15]<<24;
        if ((event==0x3a001 || event==0x3a003) && phy<4) {
            uint64_t flags=spin_lock_irqsave(&service_packets);
            memcpy(service.regulatory[phy],p,n);service.regulatory_bytes[phy]=n;
            spin_unlock_irqrestore(&service_packets,flags);
        }
    }
    event(A20_WCN_WMI_EVENT, 0, p, n, true);
}

void surface_wcn_service_peer(const struct surface_wcn_htt_peer *peer)
{
    struct a20_wcn_peer info={
        .vdev=peer->vdev,.id=peer->id,.ast_index=peer->ast_index,.ast_hash=peer->ast_hash,
        .flags=peer->ast_valid?A20_WCN_PEER_AST_VALID:0,
    };
    memcpy(info.mac,peer->mac,6);
    event(A20_WCN_PEER_READY,peer->generation,&info,sizeof(info),true);
}

void surface_wcn_service_tx(void *context, uint32_t identifier, bool acked)
{
    (void)context;
    uint32_t status = acked ? 1 : 0;
    event(A20_WCN_TX_DONE, identifier, &status, sizeof(status), true);
}

void surface_wcn_service_rx(void *context, const void *p, size_t n, const struct surface_wcn_rx_info *info)
{
    (void)context;
    uint8_t buffer[sizeof(struct a20_wcn_rx)+SURFACE_WCN_RX_REPORT_MAX];
    if (n > SURFACE_WCN_RX_REPORT_MAX)
        return;
    _Static_assert(sizeof(struct a20_wcn_rx) == __builtin_offsetof(struct surface_wcn_rx_info, sequence),
                   "RX metadata ABI");
    size_t header = sizeof(struct a20_wcn_rx);
    memcpy(buffer, info, header);
    memcpy(buffer+header, p, n);
    event(A20_WCN_RX_FRAME, info->sequence, buffer, header+n, false);
}

int surface_wcn_service_poll(void)
{
    mutex_lock(&service_control);
    uint64_t flags = spin_lock_irqsave(&service_packets);
    if (!service.device || !service.owner || service.fault || service.commands.head == service.commands.tail) {
        spin_unlock_irqrestore(&service_packets, flags);
        mutex_unlock(&service_control);
        return 0;
    }
    unsigned tail = service.commands.tail;
    memcpy(service.work, service.commands.data[tail], service.commands.length[tail]);
    spin_unlock_irqrestore(&service_packets, flags);
    struct a20_wcn_message *m = (void *)service.work;
    int rc = -EINVAL;
    if (m->type == A20_WCN_WMI_SEND)
        rc = surface_wcn_htc_send(service.wmi->htc, SURFACE_WCN_HTC_WMI, m->payload, m->length);
    else if(m->type==A20_WCN_REORDER)
        rc=surface_wcn_reo_update(service.reo,service.htt,service.tx->dp,
                                 (const void*)m->payload,m->identifier);
    else if (m->type == A20_WCN_TX_SEND) {
        const struct a20_wcn_tx *request = (void *)m->payload;
        struct surface_wcn_tx_params params = {
            .identifier=m->identifier, .ast=request->ast, .frequency=request->frequency,
            .vdev=request->vdev, .pdev=request->pdev, .mac=request->mac,
            .tid=request->tid, .hash=request->hash,
            .management=!!(request->flags&A20_WCN_TX_MANAGEMENT),
            .to_firmware=!!(request->flags&A20_WCN_TX_TO_FIRMWARE),
        };
        rc = surface_wcn_tx_send(service.tx, &params, request->frame, m->length-sizeof(*request));
    }
    if (rc != -EAGAIN) {
        flags = spin_lock_irqsave(&service_packets);
        service.commands.tail = (tail+1)%QUEUE_SIZE;
        spin_unlock_irqrestore(&service_packets, flags);
        int32_t result = rc;
        event(A20_WCN_RESULT, m->identifier, &result, sizeof(result), true);
    }
    mutex_unlock(&service_control);
    /* Bad userspace commands are reported to the service. A DMA/transport
     * fault is also observed by the normal CE/DP worker and stops the radio. */
    return rc == -EAGAIN ? 0 : 1;
}

static int send(struct device *dev, const void *p, size_t n)
{
    uint64_t flags = spin_lock_irqsave(&service_packets);
    int rc = -ENETDOWN;
    if (service.device == dev && service.carrier && !service.fault && n >= 14 && n <= 2048) {
        unsigned used = (service.events.head+QUEUE_SIZE-service.events.tail)%QUEUE_SIZE;
        rc = used >= QUEUE_SIZE-16 ? -EAGAIN : push(&service.events, A20_WCN_ETHERNET_TX, 0, p, n);
        if (!rc)
            rc = n;
    }
    spin_unlock_irqrestore(&service_packets, flags);
    return rc;
}
static int receive(struct device *dev, void *p, size_t n)
{
    uint64_t flags = spin_lock_irqsave(&service_packets);
    struct message_queue *q = &service.ethernet;
    int rc = service.device != dev || !service.carrier ? -ENETDOWN : -EAGAIN;
    if (service.device == dev && service.carrier && q->tail != q->head) {
        const struct a20_wcn_message *m = (void *)q->data[q->tail];
        rc = -EMSGSIZE;
        if (m->length <= n) {
            memcpy(p, m->payload, m->length);
            rc = m->length; q->tail = (q->tail+1)%QUEUE_SIZE;
        }
    }
    spin_unlock_irqrestore(&service_packets, flags);
    return rc;
}
static const uint8_t *mac(struct device *dev) {(void)dev; return service.info.mac;}
static int carrier(struct device *dev)
{
    uint64_t flags = spin_lock_irqsave(&service_packets);
    int up = service.device == dev && service.carrier && !service.fault;
    spin_unlock_irqrestore(&service_packets, flags);
    return up;
}
static int irq_driven(struct device *dev) {(void)dev; return 0;}
static uint32_t net_caps(struct device *dev)
{
    (void)dev;
    return NET_DEV_CAP_USER_IPV4;
}
const net_dev_ops_t surface_wcn_net_ops = {
    .send=send, .recv=receive, .mac=mac, .link_up=carrier, .rx_irq_driven=irq_driven,
    .caps=net_caps,
};

static int file_read(vfile_t *file, char *p, size_t n)
{
    uint64_t flags = spin_lock_irqsave(&service_packets);
    int rc = -EPERM;
    if (service.owner == file) {
        struct message_queue *q = &service.events;
        rc = -EAGAIN;
        if (service.fault) {
            struct {struct a20_wcn_message h; int32_t error;} error = {
                .h={.version=A20_WCN_ABI,.type=A20_WCN_ERROR,.length=4}, .error=service.fault,
            };
            rc = -EMSGSIZE;
            if (n >= sizeof(error)) {memcpy(p,&error,sizeof(error)); rc=sizeof(error);}
        } else if (q->head != q->tail) {
            rc = -EMSGSIZE;
            if (q->length[q->tail] <= n) {
                rc = q->length[q->tail]; memcpy(p,q->data[q->tail],rc);
                q->tail=(q->tail+1)%QUEUE_SIZE;
            }
        }
    }
    spin_unlock_irqrestore(&service_packets, flags);
    return rc;
}
static int file_write(vfile_t *file, const char *p, size_t n)
{
    if (n < sizeof(struct a20_wcn_message) || n > MESSAGE_BYTES)
        return -EMSGSIZE;
    struct a20_wcn_message m;
    memcpy(&m, p, sizeof(m));
    if (m.version != A20_WCN_ABI || m.length != n-sizeof(m))
        return -EINVAL;
    const void *payload = p+sizeof(m);
    if (m.type == A20_WCN_WMI_SEND) {
        if (m.length < 8 || m.length > 2040)
            return -EMSGSIZE;
    } else if (m.type == A20_WCN_TX_SEND) {
        if (m.length < sizeof(struct a20_wcn_tx)+24 || m.length > sizeof(struct a20_wcn_tx)+2304 ||
            (((const struct a20_wcn_tx *)payload)->flags & ~3U))
            return -EINVAL;
    } else if (m.type == A20_WCN_ETHERNET_RX) {
        if (m.length < 14 || m.length > 2048)
            return -EMSGSIZE;
    } else if (m.type == A20_WCN_CARRIER) {
        if (m.length != 4)
            return -EINVAL;
    } else if(m.type==A20_WCN_REORDER) {
        if(m.length!=sizeof(struct a20_wcn_reorder)||!m.identifier||!(m.identifier&1U))
            return -EINVAL;
    } else
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&service_packets);
    int rc = service.owner != file ? -EPERM : !service.device ? -ENODEV : service.fault;
    if (!rc) {
        if (m.type == A20_WCN_CARRIER) {
            uint32_t enabled; memcpy(&enabled,payload,4);
            rc = enabled > 1 ? -EINVAL : 0;
            if (!rc) service.carrier=enabled;
        } else if (m.type == A20_WCN_ETHERNET_RX)
            rc = service.carrier ? push(&service.ethernet, m.type, m.identifier, payload, m.length) : -ENETDOWN;
        else {
            rc = push(&service.commands, m.type, m.identifier, payload, m.length);
            if (!rc) service.owner_dirty=true;
        }
    }
    spin_unlock_irqrestore(&service_packets, flags);
    return rc ? rc : (int)n;
}
static int file_ioctl(vfile_t *file, unsigned long request, void *arg)
{
    if (request != A20_WCN_INFO && request != A20_WCN_INFO_EXTENDED &&
        request != A20_WCN_INFO_RADIO_BANDS)
        return -ENOTTY;
    size_t bytes = request == A20_WCN_INFO ? __builtin_offsetof(struct a20_wcn_info, vht5) :
                   request == A20_WCN_INFO_EXTENDED ? __builtin_offsetof(struct a20_wcn_info, min_6ghz) :
                                                     sizeof(struct a20_wcn_info);
    struct a20_wcn_info info;
    uint64_t flags = spin_lock_irqsave(&service_packets);
    int rc = service.owner != file ? -EPERM : !service.device ? -ENODEV : 0;
    info = service.info;
    spin_unlock_irqrestore(&service_packets, flags);
    return rc ? rc : copy_to_user(arg, &info, bytes) < 0 ? -EFAULT : 0;
}
static int file_poll(vfile_t *file, short events)
{
    uint64_t flags = spin_lock_irqsave(&service_packets);
    int result = 0;
    if (service.owner != file || !service.device) result=POLLHUP;
    else if (service.fault) result=POLLERR | (events&POLLIN);
    else {
        if (service.events.head != service.events.tail) result|=events&POLLIN;
        if ((service.commands.head+1)%QUEUE_SIZE != service.commands.tail) result|=events&POLLOUT;
    }
    spin_unlock_irqrestore(&service_packets, flags);
    return result;
}
static int file_close(vfile_t *file)
{
    mutex_lock(&service_control);
    uint64_t flags = spin_lock_irqsave(&service_packets);
    if (service.owner == file) {
        service.carrier=false; service.owner=NULL;
        /* Firmware may retain vdevs, peers and keys. A new daemon must not
         * inherit that station or reuse its outstanding packet identifiers. */
        service.retired=service.owner_dirty;
        service.owner_dirty=false;
        service.commands.head=service.commands.tail=0;
        service.events.head=service.events.tail=0;
        service.ethernet.head=service.ethernet.tail=0;
    }
    spin_unlock_irqrestore(&service_packets, flags);
    mutex_unlock(&service_control);
    return 0;
}
static const vfile_ops_t file_ops = {
    .read=file_read,.write=file_write,.ioctl=file_ioctl,.poll=file_poll,.close=file_close,
};
static int file_open(vfile_t *file)
{
    if (!drv_current_can_access_raw_io())
        return -EPERM;
    uint64_t flags = spin_lock_irqsave(&service_packets);
    int rc = !service.info.ready ? -ENODEV :
             service.owner || service.retired ? -EBUSY : service.fault;
    if (!rc) {
        service.owner=file;
        for (unsigned i=0;i<4;i++)
            if (service.regulatory_bytes[i])
                push(&service.events,A20_WCN_WMI_EVENT,0,service.regulatory[i],service.regulatory_bytes[i]);
    }
    spin_unlock_irqrestore(&service_packets, flags);
    return rc;
}

const struct driver_devfs_file_ops surface_wcn_file_ops = {
    .open = file_open,
    .file = &file_ops,
};
#endif
