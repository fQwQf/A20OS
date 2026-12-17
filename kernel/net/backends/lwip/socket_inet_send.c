#include "native.h"
#include "net/tun.h"
#include "net/lwip_stack.h"
#include "net/lwip_concurrency.h"
#include "proc/proc.h"
#include "core/klog.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/timer.h"

#include "lwip/udp.h"
#include "lwip/raw.h"
#include "lwip/tcp.h"
#include "lwip/pbuf.h"
#include "lwip/ip.h"

/* The values a packet from this socket would actually carry.  getsockopt has
 * to report these rather than the stored fields, because "never set" and "set
 * to 0" are different requests and only the effective value is observable on
 * the wire. */

#include "net/socket_inet_opt_state.h"

/* The send paths call this retry loop through its C name. */
static uint64_t net_inet_socket_ip_lane_lock(
    net_socket_t *s, net_inet_ip_options_snapshot_t *opts)
{
    return a20_net_inet_socket_ip_lane_lock(s, opts);
}

void net_inet_ip_options_snapshot(net_socket_t *s,
                                  net_inet_ip_options_snapshot_t *out)
{
    a20_net_inet_ip_options_snapshot(s, out);
}

void a20_lwip_transport_ip_effective(net_socket_t *s, uint8_t *ttl, uint8_t *tos,
                           uint8_t *mc_ttl)
{
    a20_net_inet_ip_effective(s, ttl, tos, mc_ttl);
}

void net_inet_ip_opts_apply_snapshot_locked(
    net_socket_t *s, const net_inet_ip_options_snapshot_t *opts)
{
    a20_net_inet_ip_opts_apply_snapshot_locked(s, opts);
}

void a20_lwip_transport_ip_options_apply(net_socket_t *s)
{
    a20_net_inet_ip_opts_apply(s);
}



#include "net/socket_inet_send_state.h"

/*
 * The UDP and raw send transactions are Rust
 * (kernel/net/backends/lwip/socket_inet_send.rs).  What is left here is the primitive set it
 * calls, and the two wrappers that keep the names the dispatcher uses.
 *
 * Rust owns the datagram ceiling, the lazy bind, the destination resolution and
 * the stale-peer drop, the namespace decision, the local-delivery choice and the
 * whole stack-path ordering.  C owns the locks, the pbuf, the address conversion,
 * the IP-option snapshot and reapply, the lwIP send calls, the enqueue and the
 * namespace tests.
 */

/* The opaque buffers Rust carries: the ip address and the option snapshot. */
_Static_assert(sizeof(ip_addr_t) <= 32,
               "kernel/net/backends/lwip/socket_inet_send.rs sizes its ip buffer for ip_addr_t");
_Static_assert(sizeof(net_inet_ip_options_snapshot_t) <= 32,
               "kernel/net/backends/lwip/socket_inet_send.rs sizes its snapshot buffer");

void a20_net_inet_send_view_init(void *sp, net_inet_send_view_t *out)
{
    net_socket_t *s = (net_socket_t *)sp;
    out->s = s;
    out->net_ns = (void **)&s->net_ns;
    out->domain = &s->domain;
    out->bound = &s->bound;
    out->connected = &s->connected;
    out->nonblock = &s->nonblock;
    out->send_timeout_ticks = &s->send_timeout_ticks;
    out->rx_count = &s->rx_count;
    out->local = s->local;
    out->local_len = &s->local_len;
    out->peer_addr = s->peer_addr;
    out->peer_len = &s->peer_len;
    out->peer = (void **)&s->peer;
    out->udp = (void **)&lw(s)->udp;
    out->raw = (void **)&lw(s)->raw;
}

void a20_net_inet_send_lock(void *s, uint64_t *flags)
{
    *flags = net_sock_lock((net_socket_t *)s);
}

void a20_net_inet_send_unlock(void *s, uint64_t flags)
{
    net_sock_unlock((net_socket_t *)s, flags);
}

void a20_net_inet_send_lock2(void *a, void *b, net_inet_send_pair_t *pair)
{
    net_sock_pair_t p = net_sock_lock2((net_socket_t *)a, (net_socket_t *)b);
    pair->lo = p.lo;
    pair->hi = p.hi;
    pair->flags = p.flags;
}

void a20_net_inet_send_unlock2(net_inet_send_pair_t *in)
{
    net_sock_pair_t p;
    p.lo = in->lo;
    p.hi = in->hi;
    p.flags = in->flags;
    net_sock_unlock2(p);
}

int a20_net_inet_send_is_live(void *s)
{
    return net_socket_is_live((const net_socket_t *)s) ? 1 : 0;
}

void a20_net_inet_send_ref(void *s)
{
    net_socket_ref((net_socket_t *)s);
}

void a20_net_inet_send_free(void *s)
{
    net_socket_free((net_socket_t *)s);
}

uint32_t a20_net_inet_send_buf_in_force(void *s)
{
    return net_socket_buf_in_force((net_socket_t *)s, 1);
}

uint16_t a20_net_inet_send_ephemeral_port(void)
{
    return net_alloc_ephemeral_port_locked();
}

static int net_udp_autobind(net_socket_t *s, uint16_t port, int v6) {
    if (!resource_ns_is_initial(s->net_ns)) {
        uint64_t flags = net_sock_lock(s);
        if (!s->bound) net_sockaddr_loopback(s, port);
        net_sock_unlock(s, flags);
        return 0;
    }
    uint8_t address[NET_SOCKADDR_MAX]; size_t length = 0;
    uint64_t flags = a20_lwip_lock();
    struct udp_pcb *pcb = lw(s) ? lw(s)->udp : NULL;
    if (!pcb) { a20_lwip_unlock(flags); return -ENOTSOCK; }
    a20_lwip_lane_enter(net_socket_lane_load(s));
    ip_addr_t any;
    if (v6) ip_addr_set_zero_ip6(&any); else ip_addr_set_zero_ip4(&any);
    /* A concurrent first send/bind may already have selected a port. Use that
     * value; never publish a second frontend port over the same live PCB. */
    /* Port zero lets the protocol owner probe/reserve atomically. A blind
     * frontend counter can pick a port already held by an explicit bind. */
    err_t error = pcb->local_port ? ERR_OK : udp_bind(pcb, &any, 0);
    if (error == ERR_OK) {
        net_socket_lane_store(s, NET_PCB_LANE_OWNER_OF_PCB(pcb));
        net_lwip_ip_to_sockaddr(&pcb->local_ip, pcb->local_port, address, &length);
    }
    a20_lwip_unlock(flags);
    if (error != ERR_OK) return error == ERR_USE ? -EADDRINUSE : -EIO;
    flags = net_sock_lock(s);
    int result = net_socket_is_live(s) ? 0 : -ENOTSOCK;
    if (result == 0 && !s->bound) {
        memcpy(s->local, address, length); s->local_len = length; s->bound = 1;
    }
    net_sock_unlock(s, flags);
    return result;
}
int a20_net_inet_send_bind_v6(void *s, uint16_t port) {
    return net_udp_autobind(s, port, 1);
}
int a20_net_inet_send_bind_v4(void *s, uint16_t port) {
    return net_udp_autobind(s, port, 0);
}

void *a20_net_inet_send_find_udp_dst(void *s, const void *addr, size_t len)
{
    return net_find_udp_dst((net_socket_t *)s, addr, len);
}

int a20_net_inet_send_namespace_target(void *s, const void *addr, size_t len)
{
    return net_namespace_target((net_socket_t *)s, addr, len);
}

int a20_net_inet_send_ns_initial(void *s)
{
    return resource_ns_is_initial(((const net_socket_t *)s)->net_ns) ? 1 : 0;
}

int a20_net_inet_send_enqueue_locked(void *dst, const void *buf, size_t len,
                                     const uint8_t *src_local, size_t src_len)
{
    return net_enqueue_msg_locked((net_socket_t *)dst, buf, len, src_local,
                                  src_len);
}

int a20_net_inet_send_enqueue_blocking(void *s, void *dst, const void *buf,
                                       size_t len, const uint8_t *src_local,
                                       size_t src_len, int dontwait,
                                       uint64_t timeout)
{
    return net_enqueue_msg_blocking((net_socket_t *)s, (net_socket_t *)dst, buf,
                                    len, src_local, src_len, dontwait, timeout);
}

void a20_net_inet_send_collect_read(void *dst, void *wake_q)
{
    (void)wait_queue_collect_one(&((net_socket_t *)dst)->read_waitq, 0,
                                 PROC_WAKE_EVENT, (proc_wake_q_t *)wake_q);
}

void a20_net_inet_send_wakeq_init(void *wake_q)
{
    proc_wake_q_init((proc_wake_q_t *)wake_q);
}

void a20_net_inet_send_wakeq_flush(void *wake_q)
{
    (void)proc_wake_q_flush((proc_wake_q_t *)wake_q);
}

void *a20_net_inet_send_pbuf_alloc(size_t len)
{
    return pbuf_alloc(PBUF_TRANSPORT, (u16_t)len, PBUF_RAM);
}

void a20_net_inet_send_pbuf_take(void *p, const void *buf, size_t len)
{
    (void)pbuf_take((struct pbuf *)p, buf, (u16_t)len);
}

void a20_net_inet_send_pbuf_free(void *p)
{
    pbuf_free((struct pbuf *)p);
}

int a20_net_inet_send_sockaddr_to_ip(const void *addr, size_t len, void *ip,
                                     uint16_t *port)
{
    return net_sockaddr_to_lwip_ip(addr, len, (ip_addr_t *)ip, port);
}

uint64_t a20_net_inet_send_ip_lane_lock(void *s, void *opts)
{
    return net_inet_socket_ip_lane_lock(
        (net_socket_t *)s, (net_inet_ip_options_snapshot_t *)opts);
}

void a20_net_inet_send_lane_unlock(uint64_t flags)
{
    a20_lwip_lane_unlock(flags);
}

void a20_net_inet_send_ip_opts_apply(void *s, const void *opts)
{
    net_inet_ip_opts_apply_snapshot_locked(
        (net_socket_t *)s, (const net_inet_ip_options_snapshot_t *)opts);
}

int a20_net_inet_send_udp_sendto(void *pcb, void *p, const void *ip, uint16_t port)
{
    return (int)udp_sendto((struct udp_pcb *)pcb, (struct pbuf *)p,
                           (const ip_addr_t *)ip, port);
}

int a20_net_inet_send_udp_send(void *pcb, void *p)
{
    return (int)udp_send((struct udp_pcb *)pcb, (struct pbuf *)p);
}

/* Per-call metadata never changes a shared PCB. Lane/config exclusion keeps
 * netif identities stable for the duration of this synchronous library call. */
int a20_net_inet_send_udp_control_packet(void *upcb, void *p, const void *dest,
    uint16_t port, uint32_t ifindex, uint32_t source)
{
    struct udp_pcb *pcb = upcb;
    const ip_addr_t *target = dest;
    if (!target) {
        if (!(pcb->flags & UDP_FLAGS_CONNECTED)) return -EDESTADDRREQ;
        target = &pcb->remote_ip;
        port = pcb->remote_port;
    }
    if (!IP_IS_V4(target)) return -EAFNOSUPPORT;
    if (ifindex > 255) return -ENODEV;
    if (pcb->netif_idx != NETIF_NO_INDEX) {
        if (ifindex && ifindex != pcb->netif_idx) return -EINVAL;
        ifindex = pcb->netif_idx;
    }
    ip4_addr_t src4 = {.addr = source};
    struct netif *n = ifindex ? netif_get_by_index((u8_t)ifindex) :
        ip4_route_src(source ? &src4 : NULL, ip_2_ip4(target));
    if (!n) return ifindex ? -ENODEV : -ENETUNREACH;
    if (source && !ip4_addr_cmp(&src4, netif_ip4_addr(n))) return -EADDRNOTAVAIL;
    if (!source) {
        if (IP_IS_V4(&pcb->local_ip) && !ip4_addr_isany(ip_2_ip4(&pcb->local_ip)))
            src4 = *ip_2_ip4(&pcb->local_ip);
        else src4 = *netif_ip4_addr(n);
    }
    ip_addr_t src;
    ip_addr_copy_from_ip4(src, src4);
    err_t e = udp_sendto_if_src(pcb, p, target, port, n, &src);
    return e == ERR_OK ? 0 : e == ERR_MEM ? -ENOMEM :
        e == ERR_RTE ? -ENETUNREACH : -EIO;
}

int a20_net_inet_send_udp_connected(void *pcb)
{
    return (((struct udp_pcb *)pcb)->flags & UDP_FLAGS_CONNECTED) ? 1 : 0;
}

int a20_net_inet_send_raw_sendto(void *pcb, void *p, const void *ip)
{
    return (int)raw_sendto((struct raw_pcb *)pcb, (struct pbuf *)p,
                           (const ip_addr_t *)ip);
}

int a20_net_inet_send_raw_send(void *pcb, void *p)
{
    return (int)raw_send((struct raw_pcb *)pcb, (struct pbuf *)p);
}

int a20_net_inet_send_raw_connected(void *pcb)
{
    return (((struct raw_pcb *)pcb)->flags & RAW_FLAGS_CONNECTED) ? 1 : 0;
}

uint64_t a20_net_inet_send_shared_lock(int kind, void *pcb)
{
    return a20_lwip_shared_lock(kind == A20_NET_SEND_SHARED_UDP
                                    ? A20_LWIP_SHARED_UDP
                                    : A20_LWIP_SHARED_RAW, pcb);
}

void a20_net_inet_send_shared_unlock(int kind, void *pcb, uint64_t flags)
{
    a20_lwip_shared_unlock(kind == A20_NET_SEND_SHARED_UDP
                               ? A20_LWIP_SHARED_UDP
                               : A20_LWIP_SHARED_RAW, pcb, flags);
}

void a20_net_inet_send_poll_locked(void)
{
    a20_lwip_poll_locked();
}

static int net_inet_send_udp(net_socket_t *s, const void *buf, size_t len,
                             int flags, const void *addr, size_t addrlen)
{
    return a20_net_inet_send_udp(s, buf, len, flags, addr, addrlen,
                                 NET_MAX_QUEUE);
}

int a20_lwip_transport_send_udp_control(net_socket_t *s, const void *buf, size_t len,
    int flags, const void *addr, size_t addrlen,
    const net_datagram_control_t *control)
{
    return a20_net_inet_send_udp_control(s, buf, len, flags, addr, addrlen,
                                        NET_MAX_QUEUE, control);
}

static int net_inet_send_raw(net_socket_t *s, const void *buf, size_t len,
                             const void *addr, size_t addrlen)
{
    return a20_net_inet_send_raw(s, buf, len, addr, addrlen, NET_MAX_QUEUE);
}


#include "net/socket_inet_send_tcp_state.h"

/*
 * The TCP stream send transaction is Rust
 * (kernel/net/backends/lwip/socket_inet_send_tcp.rs): the early refusals, the local
 * socket-to-socket path, and the stack-path retry loop.  What is left here is
 * the primitive set it calls -- including the blocking wait, which is the
 * scheduler's protocol and stays in one piece -- and the wrapper.
 */

void a20_net_inet_send_tcp_view_init(void *sp, net_inet_send_tcp_view_t *out)
{
    net_socket_t *s = (net_socket_t *)sp;
    out->s = s;
    out->connected = &s->connected;
    out->closed = &s->closed;
    out->ever_connected = &s->ever_connected;
    out->shut_wr = &s->shut_wr;
    out->local_tcp = &s->local_tcp;
    out->nonblock = &s->nonblock;
    out->send_timeout_ticks = &s->send_timeout_ticks;
    out->local = s->local;
    out->local_len = &s->local_len;
    out->peer = (void **)&s->peer;
    out->tcp = (void **)&lw(s)->tcp;
}

void a20_net_inet_send_tcp_lock(void *s, uint64_t *flags)
{
    *flags = net_sock_lock((net_socket_t *)s);
}

void a20_net_inet_send_tcp_unlock(void *s, uint64_t flags)
{
    net_sock_unlock((net_socket_t *)s, flags);
}

void a20_net_inet_send_tcp_lock2(void *a, void *b,
                                 net_inet_send_tcp_pair_t *pair)
{
    net_sock_pair_t p = net_sock_lock2((net_socket_t *)a, (net_socket_t *)b);
    pair->lo = p.lo;
    pair->hi = p.hi;
    pair->flags = p.flags;
}

void a20_net_inet_send_tcp_unlock2(net_inet_send_tcp_pair_t *in)
{
    net_sock_pair_t p;
    p.lo = in->lo;
    p.hi = in->hi;
    p.flags = in->flags;
    net_sock_unlock2(p);
}

int a20_net_inet_send_tcp_is_live(void *s)
{
    return net_socket_is_live((const net_socket_t *)s) ? 1 : 0;
}

void a20_net_inet_send_tcp_ref(void *s)
{
    net_socket_ref((net_socket_t *)s);
}

void a20_net_inet_send_tcp_free(void *s)
{
    net_socket_free((net_socket_t *)s);
}

int a20_net_inet_send_tcp_notconn(int why)
{
    return net_notconn((net_notconn_reason_t)why);
}

int a20_net_inet_send_tcp_enqueue_blocking(void *s, void *dst, const void *buf,
                                           size_t len, const uint8_t *src_local,
                                           size_t src_len, int nonblock,
                                           uint64_t timeout)
{
    return net_enqueue_msg_blocking((net_socket_t *)s, (net_socket_t *)dst, buf,
                                    len, src_local, src_len, nonblock, timeout);
}

uint64_t a20_net_inet_send_tcp_now(void)
{
    return timer_get_ticks();
}

uint64_t a20_net_inet_send_tcp_ip_lane_lock(void *s, void *opts)
{
    return net_inet_socket_ip_lane_lock(
        (net_socket_t *)s, (net_inet_ip_options_snapshot_t *)opts);
}

void a20_net_inet_send_tcp_lane_unlock(uint64_t flags)
{
    a20_lwip_lane_unlock(flags);
}

void a20_net_inet_send_tcp_ip_opts_apply(void *s, const void *opts)
{
    net_inet_ip_opts_apply_snapshot_locked(
        (net_socket_t *)s, (const net_inet_ip_options_snapshot_t *)opts);
}

void a20_net_inet_send_tcp_poll_locked(void)
{
    a20_lwip_poll_locked();
}

uint32_t a20_net_inet_send_tcp_snd_buf_max(void)
{
    return (uint32_t)TCP_SND_BUF;
}

uint32_t a20_net_inet_send_tcp_snd_queuelen_max(void)
{
    return (uint32_t)TCP_SND_QUEUELEN;
}

uint32_t a20_net_inet_send_tcp_pcb_snd_buf(void *tcp)
{
    return (uint32_t)((struct tcp_pcb *)tcp)->snd_buf;
}

uint32_t a20_net_inet_send_tcp_pcb_snd_queuelen(void *tcp)
{
    return (uint32_t)((struct tcp_pcb *)tcp)->snd_queuelen;
}

int a20_net_inet_send_tcp_write(void *tcp, const uint8_t *buf, size_t len)
{
    return (int)tcp_write((struct tcp_pcb *)tcp, buf, (u16_t)len,
                          TCP_WRITE_FLAG_COPY);
}

int a20_net_inet_send_tcp_output(void *tcp)
{
    return (int)tcp_output((struct tcp_pcb *)tcp);
}

void a20_net_inet_send_tcp_trace_deferred(int err)
{
    /* The trace macro compiles away when tracing is off. */
    (void)err;
    ktrace_net("[NET] queued TCP output deferred: %d\n", err);
}

/*
 * The blocking wait for room: link the waiter, re-check the window with the lane
 * lock, try to wake ourselves if an ACK already landed, then park.  Kept whole
 * because it is the scheduler's protocol; returns 0 to retry the loop.
 */
int a20_net_inet_send_tcp_wait(void *sp, uint64_t start, int allocation_blocked)
{
    net_socket_t *s = (net_socket_t *)sp;
    task_t *cur = proc_current();
    if (!cur)
        return -EAGAIN;
    if (net_task_has_unblocked_signal(cur))
        return -ERESTARTSYS;
    if (net_socket_wait_expired(s, start, 1))
        return -EAGAIN;
    uint64_t timeout = net_socket_timeout_snapshot(s, 1);
    uint64_t deadline = timeout ? start + timeout : 0;
    /* Allocation can fail even with an empty queue.  Retry after a tick instead
     * of waiting forever for an ACK that cannot arrive. */
    if (allocation_blocked) {
        uint64_t retry = timer_get_ticks() + 1;
        if (!deadline || retry < deadline)
            deadline = retry;
    }
    proc_wait_token_t token =
        proc_park_prepare(PROC_WAIT_INTERRUPTIBLE, deadline);
    if (!token.task)
        return -EAGAIN;

    wait_queue_entry_t entry = {0};
    uint64_t irq = net_sock_lock(s);
    bool linked = wait_queue_link(&s->write_waitq, &entry, token, 0);
    net_sock_unlock(s, irq);
    uint64_t room_flags = net_inet_socket_lane_lock(s);
    int room_now = 0;
    if (lw(s)->tcp && !s->closed && s->connected) {
        /* Has an ACK landed since we parked, and does that mean room? */
        room_now = !allocation_blocked && lw(s)->tcp->snd_buf > 0 &&
                   lw(s)->tcp->snd_queuelen < TCP_SND_QUEUELEN;
    }
    a20_lwip_lane_unlock(room_flags);
    if (room_now)
        (void)proc_try_wake(cur, token.seq, PROC_WAKE_EVENT);
    proc_wake_reason_t reason;
    if (linked)
        reason = proc_park_commit(token);
    else {
        (void)proc_park_cancel(token);
        reason = PROC_WAKE_CANCEL;
    }
    wait_queue_unlink(&s->write_waitq, &entry);
    proc_park_finish(token);
    if (proc_wake_reason_is_task_interrupt(reason))
        return -ERESTARTSYS;
    if (reason == PROC_WAKE_TIMEOUT &&
        (!allocation_blocked || net_socket_wait_expired(s, start, 1)))
        return -EAGAIN;
    return 0;
}

void a20_net_inet_send_tcp_bottom_half_all(void)
{
    net_inet_bottom_half_process_all();
}

void a20_net_inet_send_tcp_packet_bottom_half(void)
{
    net_packet_bottom_half_process();
}

static int net_inet_send_tcp(net_socket_t *s, const void *buf, size_t len)
{
    return a20_net_inet_send_tcp(s, buf, len);
}

/* Interface binding lives in the native PCB. Accepted TCP PCBs inherit this
 * index in tcp_in; keeping a second name cache on the frontend would diverge
 * after accept or a concurrent setter. The cold barrier serializes setters,
 * close, interface removal and all protocol users. */
int a20_lwip_transport_bind_device(net_socket_t *s, const char *name)
{
    uint64_t flags = a20_lwip_lock();
    struct netif *n = NULL;
    if (name[0]) {
        n = netif_find(name);
        if (!n) n = netif_get_by_index((u8_t)net_tun_interface_by_name(name));
        if (!n) { a20_lwip_unlock(flags); return -ENODEV; }
    }
    u8_t index = n ? netif_get_index(n) : NETIF_NO_INDEX;
    int result = 0;
    if (lw(s)->udp) lw(s)->udp->netif_idx = index;
    else if (lw(s)->raw) lw(s)->raw->netif_idx = index;
    else if (lw(s)->tcp) lw(s)->tcp->netif_idx = index;
    else result = -EOPNOTSUPP;
    a20_lwip_unlock(flags);
    return result;
}

int a20_lwip_transport_bound_device(net_socket_t *s, char name[16])
{
    if (!lw(s)) return -EOPNOTSUPP;
    memset(name, 0, 16);
    uint64_t flags = a20_lwip_lock();
    u8_t index = lw(s)->udp ? lw(s)->udp->netif_idx : lw(s)->raw ? lw(s)->raw->netif_idx :
        lw(s)->tcp ? lw(s)->tcp->netif_idx : NETIF_NO_INDEX;
    struct netif *n = index ? netif_get_by_index(index) : NULL;
    if (n && !net_tun_interface_name(netif_get_index(n), name, 16))
        snprintf(name, 16, "%c%c%u", n->name[0], n->name[1], n->num);
    a20_lwip_unlock(flags);
    return index && !n ? -ENODEV : 0;
}

/* lwIP's current output permits IPv4 fragmentation (DF clear). Expose that
 * actual mode; WANT/DO/PROBE require PMTU/DF plumbing and must not fake success. */
int a20_lwip_transport_pmtu_discover(net_socket_t *s, int family, int mode, int set)
{
    if (!s || s->domain != AF_INET || family != AF_INET) return -EOPNOTSUPP;
#if IP_FRAG
    return !set || mode == 0 ? 0 : -EOPNOTSUPP;
#else
    (void)mode; (void)set;
    return -EOPNOTSUPP;
#endif
}

int a20_lwip_transport_sendto(net_socket_t *s, const void *buf, size_t len,
                    int flags, const void *addr, size_t addrlen)
{
    if (!s || (s->domain != AF_INET && s->domain != AF_INET6))
        return -EAFNOSUPPORT;
    if (s->type == SOCK_DGRAM)
        return net_inet_send_udp(s, buf, len, flags, addr, addrlen);
    if (s->type == SOCK_RAW)
        return net_inet_send_raw(s, buf, len, addr, addrlen);
    if (s->type == SOCK_STREAM)
        return net_inet_send_tcp(s, buf, len);
    return -EOPNOTSUPP;
}

int a20_lwip_transport_send_raw_packet(net_socket_t *s, const void *buf, size_t len,
                              const void *addr, size_t addrlen, int hops, int tclass) {
    if (!s || s->domain != AF_INET6 || s->type != SOCK_RAW || !lw(s))
        return -EOPNOTSUPP;
    if (len > NET_MAX_PAYLOAD) return -EMSGSIZE;
    ip_addr_t target;
    if (addr && net_sockaddr_to_lwip_ip(addr, addrlen, &target, NULL) < 0)
        return -EINVAL;
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)len, PBUF_RAM);
    if (!p) return -ENOMEM;
    if (len) pbuf_take(p, buf, (u16_t)len);
    net_inet_ip_options_snapshot_t options;
    uint64_t flags = net_inet_socket_ip_lane_lock(s, &options);
    int result = -ENOTSOCK;
    if (lw(s)->raw) {
        net_inet_ip_opts_apply_snapshot_locked(s, &options);
        /* A synchronous raw send reads this value copy. It is never linked
         * into a PCB list and no shared PCB option is temporarily overwritten. */
        struct raw_pcb packet = *lw(s)->raw;
        if (hops >= 0) packet.ttl = (u8_t)hops;
        if (tclass >= 0) packet.tos = (u8_t)tclass;
        err_t e = addr ? raw_sendto(&packet, p, &target) : raw_send(&packet, p);
        result = e == ERR_OK ? (int)len : e == ERR_MEM ? -ENOMEM : -ENETUNREACH;
    }
    pbuf_free(p);
    a20_lwip_lane_unlock(flags);
    return result;
}

void a20_lwip_transport_accept_child_ready(net_socket_t *s)
{
    if (s && lw(s)) {
        uint64_t flags = net_inet_socket_lane_lock(s);
        /* tcp_backlog_accepted() can emit the handshake ACK, and an ACK that
         * does not fit in the send window is queued, which is a PBUF_POOL
         * allocation. */
        if (lw(s)->tcp)
            tcp_backlog_accepted(lw(s)->tcp);
        a20_lwip_lane_unlock(flags);
    }
}

void a20_lwip_transport_recved(net_socket_t *s, size_t len) {
    if (s && lw(s) && len > 0) {
        size_t consumed = len;
        uint32_t grown = 0;
        uint64_t flags = net_inet_socket_lane_lock(s);
        while (lw(s)->tcp && len > 0) {
            uint16_t n = len > 0xFFFF ? 0xFFFF : (uint16_t)len;
            tcp_recved(lw(s)->tcp, n);
            len -= n;
        }
        if (lw(s)->tcp)
            grown = net_tcp_rcv_autotune(s, lw(s)->tcp, consumed);
        a20_lwip_lane_unlock(flags);
        if (grown) {
            uint64_t sf = net_sock_lock(s);
            if (s->rcv_autotune)
                s->rcv_buf = grown;
            net_sock_unlock(s, sf);
        }
    }
}
