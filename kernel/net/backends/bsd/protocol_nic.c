/* Non-DPDK host boundary for the real upstream ff_veth.c. No rte_* API is
 * emulated: RX tokens own copied class frames and TX uses synchronous class
 * borrow semantics. Everything here runs on the single BSD executor. */
#include <sys/ctype.h>
#include <sys/types.h>
#include <sys/param.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/eventhandler.h>
#include <sys/epoch.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/sockio.h>
#include <sys/socketvar.h>
#include <sys/proc.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_var.h>
#include <net/if_llatbl.h>
#include <net/ethernet.h>
#include <net/pfil.h>
#include <net/route.h>
#include <net/route/route_ctl.h>
#include <net/route/nhop.h>
#include <netinet6/in6_fib.h>
#include <netinet/in.h>
#include <netinet/in_var.h>
#include <netinet/in_fib.h>
#include <netinet6/in6_var.h>
#include <netinet6/nd6.h>
#include <netinet6/scope6_var.h>
#include <netinet/icmp6.h>
#include <netinet/ip.h>
#include <netinet/ip6.h>
#include <machine/in_cksum.h>
#include <netinet/ip_var.h>
#include <netinet6/ip6_var.h>
#include <net/vnet.h>
#include "ff_veth.h"
#include "ff_config.h"
#include "ff_dpdk_if.h"
#include "ff_host_interface.h"
#include "protocol_abi.h"
#include <a20_bsd_policy.h>

/* Mirror protocol.h without importing A20OS headers into the BSD namespace. */
typedef struct a20_bsd_nic_config {
    int port_id;
    char ifname[16];
    uint8_t mac[6];
    char address[16];
    char netmask[16];
    char broadcast[16];
    char gateway[16];
    int accept_ra;
    int ipv6_linklocal;
} a20_bsd_nic_config_t;
typedef struct a20_bsd_nic_stats {
    uint64_t rx_frames, tx_frames, rx_drops, tx_drops, tx_errors, rx_starved;
} a20_bsd_nic_stats_t;

#define NIC_FRAME_BYTES 1536
#define NIC_RX_TOKENS 32

extern int port_host_nic_bind(void *context, int port_id);
extern void port_host_nic_unbind(void *context);
extern int port_host_nic_recv(void *context, void *frame, int capacity);
extern int port_host_nic_send(void *context, const void *frame, int length);
extern void port_host_nic_poll(void *context);
extern void port_host_nic_token_freed(void *context);
/* A20OS policy bridge; resolves to the non-isolated common object. */
extern void a20_bsd_capture_input(const void *frame, size_t len, int ifindex);
extern int a20_bsd_netfilter_busy(void);
extern int a20_bsd_netfilter_input(void *frame, size_t len, int ifindex);
extern int a20_bsd_netfilter_output(void *frame, size_t len, int ifindex);
/* Mirror of netfilter_action_t: 0 accept, 1 drop. */
#define BSD_NETFILTER_DROP 1

typedef struct nic_token {
    struct nic_token *next;
    struct ff_dpdk_if_context *owner;
    uint8_t frame[NIC_FRAME_BYTES];
} nic_token_t;

struct ff_dpdk_if_context {
    struct ff_dpdk_if_context *next;
    void *softc;
    void *ifp;
    int port_id;
    bool rs_enabled;
    bool rs_seen;
    unsigned rs_sent;
    uint32_t rs_at;
    nic_token_t tokens[NIC_RX_TOKENS];
    nic_token_t *free_tokens;
    unsigned rx_outstanding;
    bool rx_waiting_for_token;
    uint8_t tx_frame[NIC_FRAME_BYTES];
    a20_bsd_nic_stats_t stats;
};

static struct ff_dpdk_if_context *interfaces;
int port_tun_filter_index(const struct ifnet *ifp);

static struct ff_dpdk_if_context *nic_for_ifp(const struct ifnet *ifp)
{
    for (struct ff_dpdk_if_context *ctx = interfaces; ctx; ctx = ctx->next)
        if (ctx->ifp == ifp)
            return ctx;
    return NULL;
}

/* Common policy operates on writable Ethernet frames. L2 capture already
 * happened on RX, so only the EtherType is needed here. */
static struct mbuf *filter_ipv4(struct mbuf *m, int port_id, bool output)
{
    if (!a20_bsd_netfilter_busy())
        return m;

    m = m_unshare(m, M_NOWAIT);
    if (!m)
        return NULL;

    /* NAT updates transport checksums incrementally. Materialize a delayed
     * checksum first, while the original pseudo-header is still present. */
    if (output && (m->m_pkthdr.csum_flags & CSUM_DELAY_DATA)) {
        in_delayed_cksum(m);
        m->m_pkthdr.csum_flags &= ~CSUM_DELAY_DATA;
    }

    uint8_t small_frame[NIC_FRAME_BYTES];
    int length = m->m_pkthdr.len;
    if (length < sizeof(struct ip) || length > IP_MAXPACKET) {
        m_freem(m);
        return NULL;
    }
    /* Locally generated ICMP errors reach PFIL_OUT before ip_output
     * fills the IPv4 header checksum. Conntrack validates it for RELATED. */
    if (output && m->m_len >= sizeof(struct ip)) {
        struct ip *ip = mtod(m, struct ip *);
        unsigned header = ip->ip_hl << 2;
        if (ip->ip_p == IPPROTO_ICMP && header >= sizeof(*ip) && header <= (unsigned)length) {
            ip->ip_sum = 0;
            ip->ip_sum = in_cksum(m, header);
        }
    }
    size_t frame_len = ETHER_HDR_LEN + (size_t)length;
    uint8_t *frame = small_frame;
    if (frame_len > sizeof(small_frame))
        frame = malloc(frame_len, M_TEMP, M_NOWAIT);
    if (!frame) {
        m_freem(m);
        return NULL;
    }

    memset(frame, 0, ETHER_HDR_LEN);
    frame[12] = ETHERTYPE_IP >> 8;
    frame[13] = ETHERTYPE_IP & 0xff;
    m_copydata(m, 0, length, (char *)frame + ETHER_HDR_LEN);
    int verdict = output ? a20_bsd_netfilter_output(frame, frame_len, port_id)
                         : a20_bsd_netfilter_input(frame, frame_len, port_id);
    if (verdict != BSD_NETFILTER_DROP)
        m_copyback(m, 0, length, (const char *)frame + ETHER_HDR_LEN);
    if (frame != small_frame)
        free(frame, M_TEMP);
    if (verdict == BSD_NETFILTER_DROP) {
        m_freem(m);
        return NULL;
    }
    return m;
}

#ifdef A20_BSD_ROUTER_POLICY
extern unsigned a20_bsd_policy_fibs4(uint32_t source, uint32_t destination,
                                     unsigned *fibs, unsigned capacity);
extern unsigned a20_bsd_policy_fibs6(const uint8_t source[16],
                                     const uint8_t destination[16],
                                     unsigned *fibs, unsigned capacity);

unsigned port_policy_fib4(const struct in_addr *source, const struct in_addr *destination,
                           unsigned base_fib, uint32_t flowid)
{
    unsigned fibs[16];
    unsigned count = a20_bsd_policy_fibs4(source->s_addr, destination->s_addr, fibs, nitems(fibs));
    uint32_t target = ntohl(destination->s_addr);
    if (!count || target == INADDR_ANY || target == INADDR_BROADCAST ||
        IN_MULTICAST(target) || IN_LINKLOCAL(target) || in_localip(*destination))
        return base_fib;
    for (unsigned i = 0; i < count; ++i) {
        if (fib4_lookup(fibs[i], *destination, 0, NHR_NONE, flowid))
            return fibs[i];
    }
    return base_fib;
}

unsigned port_policy_fib6(const struct in6_addr *source, const struct in6_addr *destination,
                           unsigned base_fib, uint32_t flowid)
{
    unsigned fibs[16];
    unsigned count = a20_bsd_policy_fibs6(source->s6_addr, destination->s6_addr, fibs, nitems(fibs));
    if (!count || IN6_IS_SCOPE_LINKLOCAL(source) || IN6_IS_SCOPE_LINKLOCAL(destination) ||
        IN6_IS_ADDR_MULTICAST(destination) || IN6_IS_ADDR_UNSPECIFIED(destination))
        return base_fib;
    struct in6_addr target = *destination;
    if (in6_localip(&target))
        return base_fib;
    for (unsigned i = 0; i < count; ++i) {
        if (fib6_lookup(fibs[i], &target, 0, NHR_NONE, flowid))
            return fibs[i];
    }
    return base_fib;
}

bool port_policy_explicit_if6(const struct ip6_pktopts *opts)
{
    return opts && (opts->ip6po_nexthop || opts->ip6po_rthdr ||
                    (opts->ip6po_pktinfo && opts->ip6po_pktinfo->ipi6_ifindex));
}

void port_ipv6_policy_input(struct mbuf *m)
{
    struct ip6_hdr *ip6 = mtod(m, struct ip6_hdr *);
    if ((m->m_flags & (M_BCAST | M_MCAST)) || IN6_IS_ADDR_UNSPECIFIED(&ip6->ip6_src))
        return;
    M_SETFIB(m, port_policy_fib6(&ip6->ip6_src, &ip6->ip6_dst, M_GETFIB(m), m->m_pkthdr.flowid));
}
#endif

struct mbuf *port_ipv4_input(struct mbuf *m)
{
    struct ifnet *ifp = m->m_pkthdr.rcvif;
    struct ff_dpdk_if_context *ctx = nic_for_ifp(ifp);
    int filter_index = ctx ? ctx->port_id : port_tun_filter_index(ifp);
    if (filter_index < 0)
        return m;

    struct ip *ip = mtod(m, struct ip *);
    if (ip->ip_off & htons(IP_MF | IP_OFFMASK)) {
        /* A long-lived fragment must not pin one of the 32 NIC RX tokens.
         * m_dup copies the data to owned BSD storage and preserves metadata. */
        if (ctx) {
            struct mbuf *owned = m_dup(m, M_NOWAIT);
            m_freem(m);
            if (!owned) {
                ctx->stats.rx_drops++;
                return NULL;
            }
            m = owned;
        }
        m = ip_reass(m);
        if (!m)
            return NULL;
        ip = mtod(m, struct ip *);
        ip->ip_off = 0;
        ip->ip_sum = 0;
        ip->ip_sum = in_cksum(m, ip->ip_hl << 2);
        m->m_pkthdr.csum_flags = 0;
    }
    m = filter_ipv4(m, filter_index, false);
    if (!m) {
        if (ctx)
            ctx->stats.rx_drops++;
        return NULL;
    }
#ifdef A20_BSD_ROUTER_POLICY
    ip = mtod(m, struct ip *);
    if (!(m->m_flags & (M_BCAST | M_MCAST))) {
        unsigned fib = port_policy_fib4(&ip->ip_src, &ip->ip_dst, M_GETFIB(m), m->m_pkthdr.flowid);
        if (fib != M_GETFIB(m) && !in_broadcast(ip->ip_dst, ifp))
            M_SETFIB(m, fib);
    }
#endif
    return m;
}

static pfil_return_t filter_ipv4_output(pfil_packet_t packet, struct ifnet *ifp,
                                       int flags, void *ruleset, struct inpcb *inp)
{
    (void)flags;
    (void)ruleset;
    (void)inp;
    struct ff_dpdk_if_context *ctx = nic_for_ifp(ifp);
    int filter_index = ctx ? ctx->port_id : port_tun_filter_index(ifp);
    if (filter_index < 0)
        return PFIL_PASS;
    *packet.m = filter_ipv4(*packet.m, filter_index, true);
    if (*packet.m)
        return PFIL_PASS;
    /* The NIC path reported a policy drop as successful consumption. */
    if (ctx)
        ctx->stats.tx_drops++;
    return PFIL_CONSUMED;
}

void port_ipv4_filter_init(pfil_head_t head)
{
    struct pfil_hook_args hook_args = {
        .pa_version = PFIL_VERSION,
        .pa_flags = PFIL_OUT,
        .pa_type = PFIL_TYPE_IP4,
        .pa_func = filter_ipv4_output,
        .pa_modname = "a20",
        .pa_rulname = "ipv4",
    };
    struct pfil_link_args link_args = {
        .pa_version = PFIL_VERSION,
        .pa_flags = PFIL_OUT | PFIL_HEADPTR | PFIL_HOOKPTR,
        .pa_head = head,
        .pa_hook = pfil_add_hook(&hook_args),
    };
    if (!head || !link_args.pa_hook || pfil_link(&link_args))
        panic("unable to install A20 IPv4 egress filter");
}

static void token_return(nic_token_t *token, int protocol_released)
{
    if (!token) return;
    struct ff_dpdk_if_context *ctx = token->owner;
    token->next = ctx->free_tokens;
    ctx->free_tokens = token;
    if (ctx->rx_outstanding) ctx->rx_outstanding--;
    /* A release only creates new RX work if the drain ran out of tokens. */
    if (protocol_released && ctx->rx_waiting_for_token) {
        ctx->rx_waiting_for_token = false;
        port_host_nic_token_freed(ctx);
    }
}

static nic_token_t *token_take(struct ff_dpdk_if_context *ctx)
{
    nic_token_t *token = ctx->free_tokens;
    if (!token) return NULL;
    ctx->free_tokens = token->next;
    token->next = NULL;
    ctx->rx_outstanding++;
    return token;
}

struct ff_dpdk_if_context *ff_dpdk_register_if(void *sc, void *ifp,
                                                struct ff_port_cfg *cfg)
{
    if (!cfg || cfg->port_id >= 1024) return NULL;
    struct ff_dpdk_if_context *ctx = ff_calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->softc = sc;
    ctx->ifp = ifp;
    ctx->port_id = cfg->port_id;
    for (unsigned i = 0; i < NIC_RX_TOKENS; ++i) {
        ctx->tokens[i].owner = ctx;
        ctx->tokens[i].next = ctx->free_tokens;
        ctx->free_tokens = &ctx->tokens[i];
    }
    if (port_host_nic_bind(ctx, cfg->port_id) < 0) {
        ff_free(ctx);
        return NULL;
    }
    ctx->next = interfaces;
    interfaces = ctx;
    return ctx;
}

void ff_dpdk_deregister_if(struct ff_dpdk_if_context *ctx)
{
    if (!ctx) return;
    struct ff_dpdk_if_context **entry = &interfaces;
    while (*entry && *entry != ctx)
        entry = &(*entry)->next;
    if (*entry)
        *entry = ctx->next;
    port_host_nic_unbind(ctx);
    /* A live detach must first drain protocol-owned RX mbufs. Until such a
     * teardown exists, retain the storage rather than causing token UAF. */
    if (ctx->rx_outstanding) return;
    ff_free(ctx);
}

void ff_dpdk_pktmbuf_free(void *token)
{
    token_return((nic_token_t *)token, 1);
}

int ff_dpdk_if_send(struct ff_dpdk_if_context *ctx, void *m, int total)
{
    if (!ctx || !m || total <= 0 || total > NIC_FRAME_BYTES) {
        if (m) ff_mbuf_free(m);
        return EINVAL;
    }
    struct ff_tx_offload offload;
    memset(&offload, 0, sizeof(offload));
    ff_mbuf_tx_offload(m, &offload);
    int unsupported = offload.ip_csum || offload.tcp_csum || offload.udp_csum ||
                      offload.sctp_csum || offload.tso_seg_size;
    const void *frame = NULL;
    if (!unsupported) {
        struct mbuf *packet = m;
        if (packet->m_len >= total)
            frame = mtod(packet, const void *);
        else if (ff_mbuf_copydata(m, ctx->tx_frame, 0, total) >= 0)
            frame = ctx->tx_frame;
    }
    int result = !frame ? EOPNOTSUPP :
                 port_host_nic_send(ctx, frame, total) < 0 ? ENOBUFS : 0;
    if (result)
        ctx->stats.tx_errors++;
    else
        ctx->stats.tx_frames++;
    /* if_transmit consumes the mbuf on every return path. The class driver has
     * finished consuming the borrowed frame before host_nic_send returns. */
    ff_mbuf_free(m);
    return result;
}

static void nic_restart_rs(struct ff_dpdk_if_context *ctx)
{
    ctx->rs_seen = false;
    ctx->rs_sent = 0;
    ctx->rs_at = (uint32_t)ticks + arc4random() % (MAX_RTR_SOLICITATION_DELAY * hz);
}

void port_ipv6_router_seen(struct ifnet *ifp)
{
    struct ff_dpdk_if_context *ctx = nic_for_ifp(ifp);
    if (ctx && ctx->rs_enabled)
        ctx->rs_seen = true;
}

static void nic_send_rs(struct ifnet *ifp)
{
    struct in6_ifaddr *ia =
        in6ifa_ifpforlinklocal(ifp, IN6_IFF_NOTREADY | IN6_IFF_ANYCAST);
    struct in6_addr source = in6addr_any;
    if (ia) {
        source = ia->ia_addr.sin6_addr;
        ifa_free(&ia->ia_ifa);
    }
    struct in6_addr destination = IN6ADDR_LINKLOCAL_ALLROUTERS_INIT;
    if (in6_setscope(&destination, ifp, NULL) != 0)
        return;

    bool have_source = !IN6_IS_ADDR_UNSPECIFIED(&source);
    unsigned icmp_length = sizeof(struct nd_router_solicit) + (have_source ? 8 : 0);
    unsigned length = sizeof(struct ip6_hdr) + icmp_length;
    struct mbuf *m = max_linkhdr + length > MHLEN ?
        m_getcl(M_NOWAIT, MT_DATA, M_PKTHDR) : m_gethdr(M_NOWAIT, MT_DATA);
    if (!m)
        return;

    m->m_data += max_linkhdr;
    m->m_pkthdr.len = m->m_len = length;
    m->m_flags |= M_MCAST;
    M_SETFIB(m, ifp->if_fib);
    struct ip6_hdr *ip6 = mtod(m, struct ip6_hdr *);
    memset(ip6, 0, length);
    ip6->ip6_vfc = IPV6_VERSION;
    ip6->ip6_plen = htons(icmp_length);
    ip6->ip6_nxt = IPPROTO_ICMPV6;
    ip6->ip6_hlim = 255;
    ip6->ip6_src = source;
    ip6->ip6_dst = destination;
    struct nd_router_solicit *rs = (struct nd_router_solicit *)(ip6 + 1);
    rs->nd_rs_type = ND_ROUTER_SOLICIT;
    if (have_source) {
        struct nd_opt_hdr *option = (struct nd_opt_hdr *)(rs + 1);
        option->nd_opt_type = ND_OPT_SOURCE_LINKADDR;
        option->nd_opt_len = 1;
        memcpy(option + 1, IF_LLADDR(ifp), ETHER_ADDR_LEN);
    }
    rs->nd_rs_cksum = in6_cksum(m, IPPROTO_ICMPV6, sizeof(*ip6), icmp_length);

    struct ip6_moptions multicast = {
        .im6o_multicast_ifp = ifp,
        .im6o_multicast_hlim = 255,
    };
    ip6_output(m, NULL, NULL, have_source ? 0 : IPV6_UNSPECSRC,
               &multicast, NULL, NULL);
}

static void nic_poll_rs(struct ff_dpdk_if_context *ctx)
{
    struct ifnet *ifp = ctx->ifp;
    if (!ctx->rs_enabled || !(ifp->if_flags & IFF_UP) ||
        ifp->if_link_state == LINK_STATE_DOWN ||
        (ND_IFINFO(ifp)->flags & ND6_IFF_IFDISABLED) ||
        ctx->rs_sent >= MAX_RTR_SOLICITATIONS || (ctx->rs_sent && ctx->rs_seen))
        return;
    uint32_t now = (uint32_t)ticks;
    if ((int32_t)(now - ctx->rs_at) < 0)
        return;
    ctx->rs_sent++;
    ctx->rs_at = now + RTR_SOLICITATION_INTERVAL * hz;
    struct epoch_tracker et;
    NET_EPOCH_ENTER(et);
    nic_send_rs(ifp);
    NET_EPOCH_EXIT(et);
}

static void nic_enable_ipv6(struct ff_dpdk_if_context *ctx, int accept_ra)
{
    struct ifnet *ifp = ctx->ifp;
    struct in6_ndireq req = {0};
    int error = nd6_ioctl(SIOCGIFINFO_IN6, (caddr_t)&req, ifp);
    if (!error) {
        req.ndi.flags |= ND6_IFF_AUTO_LINKLOCAL;
        req.ndi.flags &= ~(ND6_IFF_IFDISABLED | ND6_IFF_ACCEPT_RTADV);
        if (accept_ra) {
            req.ndi.flags |= ND6_IFF_ACCEPT_RTADV;
            req.ndi.flags &= ~ND6_IFF_NO_RADR;
        }
        error = nd6_ioctl(SIOCSIFINFO_FLAGS, (caddr_t)&req, ifp);
    }
    if (!error) {
        error = nd6_ioctl(SIOCGIFINFO_IN6, (caddr_t)&req, ifp);
        if (!error && (req.ndi.flags & ND6_IFF_IFDISABLED))
            error = EADDRNOTAVAIL;
    }
    if (error) {
        printf("[NET] BSD IPv6 setup failed on %s: %d\n", ifp->if_xname, error);
        return;
    }
    if (!accept_ra)
        return;
    /* Receive a default router on the selected WAN even while forwarding. */
    V_ip6_rfc6204w3 = 1;
    ctx->rs_enabled = true;
    nic_restart_rs(ctx);
    printf("[NET] BSD IPv6 RA enabled on %s\n", ifp->if_xname);
}

void *port_nic_attach(const a20_bsd_nic_config_t *config)
{
    if (!config) return NULL;
    struct ff_port_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.name = (char *)config->ifname;
    cfg.ifname = (char *)config->ifname;
    cfg.port_id = (uint16_t)config->port_id;
    memcpy(cfg.mac, config->mac, sizeof(cfg.mac));
    cfg.addr = (char *)config->address;
    cfg.netmask = (char *)config->netmask;
    cfg.broadcast = (char *)config->broadcast;
    cfg.gateway = (char *)config->gateway;
    /* All offload fields, addr6 and VLAN/lcore lists deliberately remain zero. */
    void *context = ff_veth_attach(&cfg);
    if (context) {
        struct ff_dpdk_if_context *ctx = context;
        if (ctx->ifp) {
            struct ifnet *ifp = ctx->ifp;
            if_up(ifp);
            if (config->accept_ra || config->ipv6_linklocal)
                nic_enable_ipv6(ctx, config->accept_ra);
        }
    }
    return context;
}

int port_nic_progress(void *context, unsigned budget)
{
    struct ff_dpdk_if_context *ctx = context;
    if (!ctx) return 0;
    port_host_nic_poll(ctx);
    nic_poll_rs(ctx);
    if (!budget) budget = 32;
    for (unsigned i = 0; i < budget; ++i) {
        nic_token_t *token = token_take(ctx);
        if (!token) {
            ctx->rx_waiting_for_token = true;
            ctx->stats.rx_starved++;
            return 0;
        }
        int length = port_host_nic_recv(ctx, token->frame, NIC_FRAME_BYTES);
        if (length <= 0) {
            token_return(token, 0);
            if (length < 0) ctx->stats.rx_drops++;
            return 0;
        }
        if (length > NIC_FRAME_BYTES) {
            ctx->stats.rx_drops++;
            token_return(token, 0);
            continue;
        }
        a20_bsd_capture_input(token->frame, (size_t)length, ctx->port_id);
        void *m = ff_mbuf_gethdr(token, (uint16_t)length, token->frame,
                                 (uint16_t)length, 0);
        if (!m) {
            ctx->stats.rx_drops++;
            token_return(token, 0);
            continue;
        }
        ctx->stats.rx_frames++;
        /* FreeBSD owns both mbuf and token after this call. */
        ff_veth_process_packet(ctx->ifp, m);
    }
    return 1;
}

void port_nic_stats(void *context, a20_bsd_nic_stats_t *out)
{
    if (!context || !out) return;
    struct ff_dpdk_if_context *ctx = context;
    *out = ctx->stats;
}


static uint32_t ipv4_word(const uint8_t address[4])
{
    uint32_t value;
    memcpy(&value, address, sizeof(value));
    return value;
}

int port_nic_send_raw(void *context, const void *frame, size_t length)
{
    struct ff_dpdk_if_context *ctx = context;
    if (!ctx || !frame || !length || length > NIC_FRAME_BYTES)
        return EMSGSIZE;
    if (port_host_nic_send(ctx, frame, length) < 0) {
        ctx->stats.tx_errors++;
        return ENOBUFS;
    }
    ctx->stats.tx_frames++;
    return 0;
}

/* Slot -1 names loopback. Ethernet and TUN share the filter slot layout. */
static int port_if_slot(const struct ifnet *ifp, int *slot)
{
    if (ifp->if_flags & IFF_LOOPBACK) {
        *slot = -1;
        return 0;
    }
    struct ff_dpdk_if_context *ctx = nic_for_ifp(ifp);
    *slot = ctx ? ctx->port_id : port_tun_filter_index(ifp);
    return *slot < 0 ? -ENODEV : 0;
}

int port_ifindex_from_slot(int slot)
{
    struct epoch_tracker et;
    struct ifnet *ifp;
    int index = -ENODEV;
    NET_EPOCH_ENTER(et);
    CK_STAILQ_FOREACH(ifp, &V_ifnet, if_link) {
        int current;
        if (port_if_slot(ifp, &current) == 0 && current == slot) {
            index = ifp->if_index;
            break;
        }
    }
    NET_EPOCH_EXIT(et);
    return index;
}

int port_ifindex_to_slot(unsigned ifindex, int *slot)
{
    struct epoch_tracker et;
    NET_EPOCH_ENTER(et);
    struct ifnet *ifp = ifnet_byindex(ifindex);
    int result = ifp ? port_if_slot(ifp, slot) : -ENODEV;
    NET_EPOCH_EXIT(et);
    return result;
}

/* The isolated port returns slot-plus-one (zero for loopback). The
 * runtime translates it to the Linux-facing interface index. */
typedef struct {
    uint32_t index;
    uint8_t address[16];
    uint8_t prefix, flags, scope, has_lifetime;
    uint32_t valid, preferred;
} port_addr6_out_t;

static uint32_t addr6_remaining(uint32_t lifetime, uint64_t age)
{
    if (lifetime == ND6_INFINITE_LIFETIME)
        return lifetime;
    return age < lifetime ? lifetime - (uint32_t)age : 0;
}

int port_addr6_snapshot(port_addr6_out_t *out, int maximum)
{
    struct epoch_tracker et;
    struct ifnet *ifp;
    int count = 0;
    NET_EPOCH_ENTER(et);
    CK_STAILQ_FOREACH(ifp, &V_ifnet, if_link) {
        int slot;
        if (port_if_slot(ifp, &slot) < 0)
            continue;
        int loopback = slot == -1;
        struct ifaddr *ifa;
        CK_STAILQ_FOREACH(ifa, &ifp->if_addrhead, ifa_link) {
            if (ifa->ifa_addr->sa_family != AF_INET6)
                continue;
            if (count == maximum) {
                NET_EPOCH_EXIT(et);
                return -ENOSPC;
            }
            struct in6_ifaddr *ia = (struct in6_ifaddr *)ifa;
            struct in6_addr address = ia->ia_addr.sin6_addr;
            in6_clearscope(&address);
            port_addr6_out_t *entry = &out[count++];
            entry->index = loopback ? 0 : slot + 1;
            memcpy(entry->address, &address, sizeof(address));
            entry->prefix = in6_mask2len(&ia->ia_prefixmask.sin6_addr, NULL);
            /* Linux IFA_F_PERMANENT, TENTATIVE, DEPRECATED and DADFAILED. */
            entry->flags = ia->ia6_lifetime.ia6t_vltime == ND6_INFINITE_LIFETIME ? 0x80 : 0;
            if (ia->ia6_flags & IN6_IFF_TENTATIVE) entry->flags |= 0x40;
            if (ia->ia6_flags & IN6_IFF_DEPRECATED) entry->flags |= 0x20;
            if (ia->ia6_flags & IN6_IFF_DUPLICATED) entry->flags |= 0x08;
            entry->scope = loopback ? 254 : IN6_IS_ADDR_LINKLOCAL(&address) ? 253 : 0;
            uint64_t age = time_uptime - ia->ia6_updatetime;
            entry->has_lifetime = 1;
            entry->valid = addr6_remaining(ia->ia6_lifetime.ia6t_vltime, age);
            entry->preferred = addr6_remaining(ia->ia6_lifetime.ia6t_pltime, age);
        }
    }
    NET_EPOCH_EXIT(et);
    return count;
}

/* The manual prefix lives as long as its longest-lived address.
 * Router advertisements independently manage RA-learned prefixes. */
static void refresh_manual_prefix(struct ifnet *ifp, struct nd_prefix *prefix)
{
    if (!prefix)
        return;
    struct epoch_tracker et;
    NET_EPOCH_ENTER(et);
    ND6_WLOCK();
    if (prefix->ndpr_addrcnt && !prefix->ndpr_raf_auto &&
        LIST_EMPTY(&prefix->ndpr_advrtrs)) {
        uint32_t valid = 0, preferred = 0;
        time_t now = time_uptime;
        struct ifaddr *ifa;
        CK_STAILQ_FOREACH(ifa, &ifp->if_addrhead, ifa_link) {
            if (ifa->ifa_addr->sa_family != AF_INET6)
                continue;
            struct in6_ifaddr *ia = (struct in6_ifaddr *)ifa;
            if (ia->ia6_ndpr != prefix)
                continue;
            uint64_t age = now - ia->ia6_updatetime;
            uint32_t v = addr6_remaining(ia->ia6_lifetime.ia6t_vltime, age);
            uint32_t p = addr6_remaining(ia->ia6_lifetime.ia6t_pltime, age);
            if (v > valid) valid = v;
            if (p > preferred) preferred = p;
        }
        prefix->ndpr_vltime = valid;
        prefix->ndpr_pltime = preferred;
        prefix->ndpr_lastupdate = now;
        prefix->ndpr_expire = valid == ND6_INFINITE_LIFETIME ? 0 : now + valid;
    }
    ND6_WUNLOCK();
    NET_EPOCH_EXIT(et);
}

int port_if_set_ipv6(struct ifnet *ifp, const uint8_t address[16],
                     uint8_t prefix, int add, uint32_t valid,
                     uint32_t preferred, int exclusive)
{
    if (!ifp || !address || prefix > 128)
        return EINVAL;
    struct in6_aliasreq ifra;
    memset(&ifra, 0, sizeof(ifra));
    strlcpy(ifra.ifra_name, ifp->if_xname,
            sizeof(ifra.ifra_name));
    ifra.ifra_addr.sin6_family = AF_INET6;
    ifra.ifra_addr.sin6_len = sizeof(ifra.ifra_addr);
    memcpy(&ifra.ifra_addr.sin6_addr, address, 16);
    ifra.ifra_prefixmask.sin6_family = AF_INET6;
    ifra.ifra_prefixmask.sin6_len = sizeof(ifra.ifra_prefixmask);
    for (unsigned i = 0; i < 16; ++i) {
        unsigned bits = prefix > i * 8 ? prefix - i * 8 : 0;
        if (bits >= 8)
            ifra.ifra_prefixmask.sin6_addr.s6_addr[i] = 0xff;
        else if (bits)
            ifra.ifra_prefixmask.sin6_addr.s6_addr[i] =
                (uint8_t)(0xff << (8 - bits));
    }
    struct nd_prefix *removed_prefix = NULL;
    if (!add || exclusive) {
        struct in6_addr scoped = ifra.ifra_addr.sin6_addr;
        int error = in6_setscope(&scoped, ifp, NULL);
        if (error)
            return port_linux_errno(error);
        struct in6_ifaddr *ia = in6ifa_ifpwithaddr(ifp, &scoped);
        if (ia) {
            if (!add && ia->ia6_ndpr) {
                removed_prefix = ia->ia6_ndpr;
                nd6_prefix_ref(removed_prefix);
            }
            ifa_free(&ia->ia_ifa);
            if (add)
                return EEXIST;
        }
    }

    ifra.ifra_lifetime.ia6t_vltime = valid;
    ifra.ifra_lifetime.ia6t_pltime = preferred;
    int error = in6_control(NULL, add ? SIOCAIFADDR_IN6 : SIOCDIFADDR_IN6,
                            (caddr_t)&ifra, ifp, NULL);
    if (removed_prefix) {
        if (!error)
            refresh_manual_prefix(ifp, removed_prefix);
        nd6_prefix_rele(removed_prefix);
    } else if (add && !error) {
        struct in6_ifaddr *ia = in6ifa_ifpwithaddr(ifp, &ifra.ifra_addr.sin6_addr);
        if (ia) {
            refresh_manual_prefix(ifp, ia->ia6_ndpr);
            ifa_free(&ia->ia_ifa);
        }
    }
    return port_linux_errno(error);
}

int port_nic_set_ipv6(void *context, const uint8_t address[16],
                      uint8_t prefix, int add, uint32_t valid,
                      uint32_t preferred, int exclusive)
{
    struct ff_dpdk_if_context *ctx = context;
    if (!ctx)
        return EINVAL;
    return port_if_set_ipv6(ctx->ifp, address, prefix, add, valid, preferred, exclusive);
}

/* Returned interface is a slot plus one, with zero denoting loopback. */
typedef struct {
    uint32_t index;
    uint8_t destination[16], gateway[16];
    uint8_t prefix, has_gateway, type, scope;
    uint32_t table, metric;
} port_route6_out_t;

int port_route_lookup_v6(unsigned fib, const uint8_t dst[16], unsigned zone,
                          port_route6_out_t *out)
{
    struct in6_addr target, prefix;
    struct route_nhop_data matched;
    struct epoch_tracker epoch;
    memcpy(&target, dst, sizeof(target));
    if (IN6_IS_SCOPE_LINKLOCAL(&target) && !zone)
        return -EINVAL;
    int slot, length, error = ENETUNREACH;
    uint32_t prefix_zone;
    NET_EPOCH_ENTER(epoch);
    struct rtentry *route = fib6_lookup_rt(fib, &target, zone, 0, &matched);
    if (!route)
        goto done;
    struct nhop_object *next = matched.rnd_nhop;
    if (NH_IS_NHGRP(next))
        next = fib6_lookup(fib, &target, zone, 0, 0);
    if (!next || !NH_IS_VALID(next) || !(next->nh_ifp->if_flags & IFF_UP) ||
        (zone && zone != next->nh_aifp->if_index))
        goto done;
    if (port_if_slot(next->nh_ifp, &slot) < 0) {
        error = ENODEV;
        goto done;
    }

    rt_get_inet6_prefix_plen(route, &prefix, &length, &prefix_zone);
    in6_clearscope(&prefix);
    memset(out, 0, sizeof(*out));
    out->index = slot + 1;
    out->prefix = length;
    memcpy(out->destination, &prefix, sizeof(prefix));
    if (next->nh_flags & NHF_GATEWAY && next->gw_sa.sa_family == AF_INET6) {
        struct in6_addr gateway = next->gw6_sa.sin6_addr;
        in6_clearscope(&gateway);
        memcpy(out->gateway, &gateway, sizeof(gateway));
        out->has_gateway = 1;
    }
    /* Linux rtnetlink route type and scope values. */
    out->type = next->nh_flags & NHF_BLACKHOLE ? 6 :
                next->nh_flags & NHF_REJECT ? 7 :
                (nhop_get_rtflags(next) & RTF_LOCAL) ? 2 : 1;
    out->scope = out->type == 2 ? 254 : out->has_gateway ? 0 : 253;
    error = 0;
done:
    NET_EPOCH_EXIT(epoch);
    return -port_linux_errno(error);
}

struct route4_owner {
    struct ifnet *ifp;
    uint32_t gateway;
};

static int route4_match(const struct rtentry *rt, const struct nhop_object *nh, void *arg)
{
    (void)rt;
    const struct route4_owner *owner = arg;
    return nh->nh_ifp == owner->ifp &&
           (!owner->gateway || ((nh->nh_flags & NHF_GATEWAY) &&
                                nh->gw4_sa.sin_addr.s_addr == owner->gateway));
}

static int route4(struct ifnet *ifp, uint32_t destination, uint8_t prefix,
                  uint32_t gateway, int add)
{
    struct rt_addrinfo info;
    struct rib_cmd_info rci;
    struct sockaddr_in gw, dst, mask;
    uint32_t mask_word = prefix == 0 ? 0 :
                         prefix >= 32 ? 0xffffffffU :
                         htonl(~((1u << (32 - prefix)) - 1));

    struct sockaddr_dl link = {.sdl_len = sizeof(link), .sdl_family = AF_LINK};
    struct route4_owner owner = {ifp, gateway};
    struct epoch_tracker epoch;
    bzero(&info, sizeof(info));
    bzero(&gw, sizeof(gw));
    bzero(&dst, sizeof(dst));
    bzero(&mask, sizeof(mask));
    gw.sin_len = dst.sin_len = mask.sin_len = sizeof(struct sockaddr_in);
    gw.sin_family = dst.sin_family = mask.sin_family = AF_INET;
    gw.sin_addr.s_addr = gateway;
    dst.sin_addr.s_addr = destination;
    mask.sin_addr.s_addr = mask_word;
    if (prefix == 32) info.rti_flags |= RTF_HOST;
    if (gateway) {
        info.rti_flags |= RTF_GATEWAY;
        info.rti_info[RTAX_GATEWAY] = (struct sockaddr *)&gw;
    }
    info.rti_info[RTAX_DST] = (struct sockaddr *)&dst;
    if (prefix != 32)
        info.rti_info[RTAX_NETMASK] = (struct sockaddr *)&mask;
    if (ifp && add) {
        link.sdl_index = ifp->if_index;
        link.sdl_type = ifp->if_type;
        info.rti_info[RTAX_IFP] = (struct sockaddr *)&link;
    } else if (ifp) {
        info.rti_filter = route4_match;
        info.rti_filterdata = &owner;
    }
    NET_EPOCH_ENTER(epoch);
    int error = rib_action(RT_DEFAULT_FIB, add ? RTM_ADD : RTM_DELETE, &info, &rci);
    NET_EPOCH_EXIT(epoch);
    return error;
}

int port_policy_route4(unsigned fib, unsigned index, uint32_t destination,
                       uint8_t prefix, uint32_t gateway, int replace, int remove,
                       int check_only)
{
    if (!fib || fib >= rt_numfibs || prefix > 32)
        return -port_linux_errno(EINVAL);
    struct sockaddr_in dst = {.sin_len = sizeof(dst), .sin_family = AF_INET};
    struct sockaddr_in mask = {.sin_len = sizeof(mask), .sin_family = AF_INET};
    struct sockaddr_in gw = {.sin_len = sizeof(gw), .sin_family = AF_INET};
    dst.sin_addr.s_addr = destination;
    mask.sin_addr.s_addr = htonl(prefix ? UINT32_MAX << (32 - prefix) : 0);
    gw.sin_addr.s_addr = gateway;
    struct sockaddr_dl link = {.sdl_len = sizeof(link), .sdl_family = AF_LINK};
    struct rt_addrinfo info = {.rti_flags = RTF_STATIC | (prefix == 32 ? RTF_HOST : 0)};
    info.rti_info[RTAX_DST] = (struct sockaddr *)&dst;
    if (prefix != 32)
        info.rti_info[RTAX_NETMASK] = (struct sockaddr *)&mask;

    struct epoch_tracker et;
    struct rib_cmd_info result;
    int error = 0;
    NET_EPOCH_ENTER(et);
    if (!remove) {
        struct ifnet *ifp = ifnet_byindex(index);
        if (!ifp) {
            error = ENODEV;
            goto done;
        }
        struct ifaddr *ifa = ifaof_ifpforaddr((struct sockaddr *)(gateway ? &gw : &dst), ifp);
        if (!ifa || ifa->ifa_addr->sa_family != AF_INET) {
            error = EADDRNOTAVAIL;
            goto done;
        }
        link.sdl_index = ifp->if_index;
        link.sdl_type = ifp->if_type;
        /* The RIB selects and references the ifaddr on this interface even
         * when its FIB has no connected route for the gateway. */
        info.rti_info[RTAX_IFP] = (struct sockaddr *)&link;
        info.rti_info[RTAX_GATEWAY] = (struct sockaddr *)&link;
        if (gateway) {
            const struct sockaddr_in *local = (const void *)ifa->ifa_addr;
            const struct sockaddr_in *subnet = (const void *)ifa->ifa_netmask;
            const struct sockaddr_in *peer = (const void *)ifa->ifa_dstaddr;
            bool on_link = subnet && !((local->sin_addr.s_addr ^ gateway) & subnet->sin_addr.s_addr);
            bool point_to_point = (ifp->if_flags & IFF_POINTOPOINT) && peer &&
                                  peer->sin_family == AF_INET && peer->sin_addr.s_addr == gateway;
            if (!on_link && !point_to_point) {
                error = EHOSTUNREACH;
                goto done;
            }
            info.rti_flags |= RTF_GATEWAY;
            info.rti_info[RTAX_GATEWAY] = (struct sockaddr *)&gw;
        }
    }
    if (!check_only)
        error = rib_action(fib, remove ? RTM_DELETE : replace ? RTM_CHANGE : RTM_ADD, &info, &result);
done:
    NET_EPOCH_EXIT(et);
    return -port_linux_errno(error);
}

#ifdef A20_BSD_ROUTER_POLICY
int port_policy_route6(unsigned fib, unsigned index, const uint8_t destination[16],
                       uint8_t prefix, const uint8_t gateway[16], int replace,
                       int remove, int check_only)
{
    if (fib >= rt_numfibs || prefix > 128)
        return -port_linux_errno(EINVAL);
    struct sockaddr_in6 dst = {.sin6_len = sizeof(dst), .sin6_family = AF_INET6};
    struct sockaddr_in6 mask = {.sin6_len = sizeof(mask), .sin6_family = AF_INET6};
    struct sockaddr_in6 gw = {.sin6_len = sizeof(gw), .sin6_family = AF_INET6};
    memcpy(&dst.sin6_addr, destination, 16);
    memcpy(&gw.sin6_addr, gateway, 16);
    for (unsigned bit = 0; bit < prefix; ++bit)
        mask.sin6_addr.s6_addr[bit / 8] |= 0x80 >> (bit % 8);

    struct sockaddr_dl link = {.sdl_len = sizeof(link), .sdl_family = AF_LINK};
    struct rt_addrinfo info = {.rti_flags = RTF_STATIC | (prefix == 128 ? RTF_HOST : 0)};
    info.rti_info[RTAX_DST] = (struct sockaddr *)&dst;
    if (prefix != 128)
        info.rti_info[RTAX_NETMASK] = (struct sockaddr *)&mask;

    struct epoch_tracker et;
    struct rib_cmd_info result;
    int error = 0;
    NET_EPOCH_ENTER(et);
    struct ifnet *ifp = ifnet_byindex(index);
    if (!ifp) {
        error = ENODEV;
        goto done;
    }
    error = in6_setscope(&dst.sin6_addr, ifp, NULL);
    if (error)
        goto done;
    if (!remove) {
        link.sdl_index = ifp->if_index;
        link.sdl_type = ifp->if_type;
        info.rti_info[RTAX_IFP] = (struct sockaddr *)&link;
        info.rti_info[RTAX_GATEWAY] = (struct sockaddr *)&link;
        bool have_gateway = !IN6_IS_ADDR_UNSPECIFIED(&gw.sin6_addr);
        if (have_gateway) {
            error = in6_setscope(&gw.sin6_addr, ifp, NULL);
            if (error)
                goto done;
            if (IN6_IS_ADDR_MULTICAST(&gw.sin6_addr) || !nd6_is_addr_neighbor(&gw, ifp)) {
                error = EHOSTUNREACH;
                goto done;
            }
            info.rti_flags |= RTF_GATEWAY;
            info.rti_info[RTAX_GATEWAY] = (struct sockaddr *)&gw;
        }
        struct ifaddr *ifa = ifaof_ifpforaddr((struct sockaddr *)(have_gateway ? &gw : &dst), ifp);
        if (!ifa || ifa->ifa_addr->sa_family != AF_INET6) {
            error = EADDRNOTAVAIL;
            goto done;
        }
    }
    if (!check_only)
        error = rib_action(fib, remove ? RTM_DELETE : replace ? RTM_CHANGE : RTM_ADD, &info, &result);
done:
    NET_EPOCH_EXIT(et);
    return -port_linux_errno(error);
}
#endif

static int route_default(uint32_t gateway, int add)
{
    return route4(NULL, 0, 0, gateway, add);
}

static int v4_addr_ctl(struct ifnet *ifp, uint32_t address, uint32_t mask,
                       uint32_t broadcast, int add)
{
    struct socket *so = NULL;
    int error = socreate(AF_INET, &so, SOCK_DGRAM, 0,
                         curthread->td_ucred, curthread);
    if (error) return error;

    if (add) {
        struct in_aliasreq req;
        bzero(&req, sizeof(req));
        strlcpy(req.ifra_name, ifp->if_xname, IFNAMSIZ);
        req.ifra_addr.sin_len = sizeof(req.ifra_addr);
        req.ifra_addr.sin_family = AF_INET;
        req.ifra_addr.sin_addr.s_addr = address;
        req.ifra_mask.sin_len = sizeof(req.ifra_mask);
        req.ifra_mask.sin_family = AF_INET;
        req.ifra_mask.sin_addr.s_addr = mask;
        req.ifra_broadaddr.sin_len = sizeof(req.ifra_broadaddr);
        req.ifra_broadaddr.sin_family = AF_INET;
        req.ifra_broadaddr.sin_addr.s_addr = broadcast;
        error = ifioctl(so, SIOCAIFADDR, (caddr_t)&req, curthread);
    } else {
        struct ifreq ifr;
        bzero(&ifr, sizeof(ifr));
        strlcpy(ifr.ifr_name, ifp->if_xname, IFNAMSIZ);
        struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
        sin->sin_len = sizeof(*sin);
        sin->sin_family = AF_INET;
        sin->sin_addr.s_addr = address;
        error = ifioctl(so, SIOCDIFADDR, (caddr_t)&ifr, curthread);
    }
    soclose(so);
    return error;
}

int port_nic_ifindex(void *context)
{
    struct ff_dpdk_if_context *ctx = context;
    if (!ctx || !ctx->ifp) return -ENODEV;
    return (int)((struct ifnet *)ctx->ifp)->if_index;
}

int port_nic_set_mtu(void *context, int mtu)
{
    struct ff_dpdk_if_context *ctx = context;
    struct ifnet *ifp;
    if (!ctx || !ctx->ifp || mtu < 576 || mtu > NIC_FRAME_BYTES - 18)
        return EINVAL;
    ifp = ctx->ifp;
    return if_setmtu(ifp, mtu);
}

int port_nic_set_hwaddr(void *context, const uint8_t mac[6])
{
    struct ff_dpdk_if_context *ctx = context;
    if (!ctx || !ctx->ifp || !mac)
        return ENODEV;
    return if_setlladdr(ctx->ifp, mac, ETHER_ADDR_LEN);
}

/*
 * Static ARP injection (Linux SIOCSARP / ATF_COM).
 *
 * dnsmasq answers a DHCP DISCOVER by unicasting the OFFER to the address it
 * just offered.  The client has not configured that address yet, so it cannot
 * answer an ARP request; dnsmasq therefore pre-loads the MAC with SIOCSARP.
 * Without this the OFFER sits in FreeBSD's ARP hold queue until it is dropped
 * and the lease never completes.
 *
 * The entry is inserted the same way arp_add_ifa_lle() does it, with
 * lltable_calc_llheader()/lltable_set_entry_addr() so the cached link header
 * (r_linkdata/r_hdrlen) is valid; arpresolve() copies that, not ll_addr.
 */
int port_nic_set_neighbor(void *context, uint32_t address, const uint8_t mac[6])
{
    struct ff_dpdk_if_context *ctx = context;
    struct ifnet *ifp;
    struct lltable *llt;
    struct llentry *lle, *old;
    struct sockaddr_in dst;
    u_char linkhdr[LLE_MAX_LINKHDR];
    size_t linkhdrsize = sizeof(linkhdr);
    int lladdr_off = 0;

    if (!ctx || !ctx->ifp || !mac) return EINVAL;
    ifp = ctx->ifp;
    if (ifp->if_addrlen != ETHER_ADDR_LEN) return EOPNOTSUPP;
    if (address == 0) return EINVAL;
    llt = LLTABLE(ifp);
    if (!llt) return EOPNOTSUPP;
    if (lltable_calc_llheader(ifp, AF_INET, (char *)mac, linkhdr,
                              &linkhdrsize, &lladdr_off) != 0) {
        printf("[NET] arp inject: calc_llheader failed on %s\n", ifp->if_xname);
        return EOPNOTSUPP;
    }

    memset(&dst, 0, sizeof(dst));
    dst.sin_len = sizeof(dst);
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = address;

    lle = lltable_alloc_entry(llt, LLE_STATIC, (struct sockaddr *)&dst);
    if (!lle) {
        printf("[NET] arp inject: alloc failed on %s addr=%08x fib=%d\n",
               ifp->if_xname, address, ifp->if_fib);
        return ENOMEM;
    }

    IF_AFDATA_WLOCK(ifp);
    LLE_WLOCK(lle);
    old = lla_lookup(llt, LLE_EXCLUSIVE, (struct sockaddr *)&dst);
    if (old)
        lltable_unlink_entry(llt, old);
    lltable_set_entry_addr(ifp, lle, linkhdr, linkhdrsize, lladdr_off);
    lle->la_flags |= LLE_STATIC;
    lltable_link_entry(llt, lle);
    IF_AFDATA_WUNLOCK(ifp);
    EVENTHANDLER_INVOKE(lle_event, lle, LLENTRY_RESOLVED);
    LLE_WUNLOCK(lle);
    if (old)
        lltable_free_entry(llt, old);
    return 0;
}

void port_nic_set_forwarding(int ipv4, int ipv6)
{
    /* This port builds without VIMAGE, so the accessors are plain globals. */
    V_ipforwarding = ipv4 ? 1 : 0;
#ifdef INET6
    V_ip6_forwarding = ipv6 ? 1 : 0;
#else
    (void)ipv6;
#endif
    printf("[NET] BSD forwarding ipv4=%d ipv6=%d\n", ipv4, ipv6);
}

void port_nic_set_carrier(void *context, int carrier)
{
    struct ff_dpdk_if_context *ctx = context;
    struct ifnet *ifp = ctx->ifp;
    if_link_state_change(ifp, carrier ? LINK_STATE_UP : LINK_STATE_DOWN);
    if (carrier && ctx->rs_enabled && (ifp->if_flags & IFF_UP))
        nic_restart_rs(ctx);
}

int port_nic_set_up(void *context, int up)
{
    struct ff_dpdk_if_context *ctx = context;
    struct ifnet *ifp;
    if (!ctx || !ctx->ifp) return ENODEV;
    ifp = ctx->ifp;
    if (up) {
        if_up(ifp);
        if (ctx->rs_enabled)
            nic_restart_rs(ctx);
    } else {
        if_down(ifp);
    }
    return 0;
}

int port_nic_route4(void *context, const uint8_t destination[4],
                    uint8_t prefix, const uint8_t gateway[4], int remove, int scoped)
{
    struct ff_dpdk_if_context *ctx = context;
    if (!ctx || !ctx->ifp || !destination || prefix > 32) return EINVAL;
    return route4(scoped ? ctx->ifp : NULL, ipv4_word(destination), prefix,
                  gateway ? ipv4_word(gateway) : 0, !remove);
}

int port_nic_set_ipv4(void *context,
                              const uint8_t address[4],
                              const uint8_t mask[4],
                              const uint8_t gateway[4],
                              const uint8_t old_address[4],
                              const uint8_t old_mask[4],
                              const uint8_t old_gateway[4])
{
    struct ff_dpdk_if_context *ctx = context;
    struct ifnet *ifp;
    uint32_t addr, netmask, gw = 0, old_gw = 0;
    if (!ctx || !ctx->ifp || !address || !mask) return EINVAL;
    ifp = ctx->ifp;
    addr = ipv4_word(address);
    netmask = ipv4_word(mask);
    if (gateway) gw = ipv4_word(gateway);
    if (old_gateway) old_gw = ipv4_word(old_gateway);
    uint32_t broadcast = addr | ~netmask;
    uint32_t prev_addr = old_address ? ipv4_word(old_address) : 0;
    uint32_t prev_mask = old_mask ? ipv4_word(old_mask) : 0;
    uint32_t prev_broadcast = prev_addr | ~prev_mask;

    int gateway_changed = gateway && gw != old_gw;
    if (addr == 0) {
        /* RTM_DELADDR passes an all-zero address.  Remove the configured
         * address (and its connected route) without installing 0.0.0.0. */
        if (prev_addr) {
            int error = v4_addr_ctl(ifp, prev_addr, prev_mask, prev_broadcast, 0);
            if (error && error != EADDRNOTAVAIL)
                return error;
        }
        if (gateway_changed && old_gw)
            (void)route_default(old_gw, 0);
        return 0;
    }
    if (gateway_changed && old_gw)
        (void)route_default(old_gw, 0);
    if (prev_addr)
        (void)v4_addr_ctl(ifp, prev_addr, prev_mask, prev_broadcast, 0);

    int error = v4_addr_ctl(ifp, addr, netmask, broadcast, 1);
    if (error) {
        if (prev_addr)
            (void)v4_addr_ctl(ifp, prev_addr, prev_mask, prev_broadcast, 1);
        if (gateway_changed && old_gw)
            (void)route_default(old_gw, 1);
        return error;
    }
    if (gw) {
        /* SIOCDIFADDR removes routes that depended on the old address.  The
         * default route is not part of the ifaddr transaction, so restore it
         * even when the gateway value itself did not change. */
        (void)route_default(gw, 0);
        error = route_default(gw, 1);
        if (error) {
            (void)v4_addr_ctl(ifp, addr, netmask, broadcast, 0);
            if (prev_addr)
                (void)v4_addr_ctl(ifp, prev_addr, prev_mask, prev_broadcast, 1);
            if (old_gw)
                (void)route_default(old_gw, 1);
            return error;
        }
    }
    return 0;
}
