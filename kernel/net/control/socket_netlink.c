#include "proc/userns.h"
#include "net/socket/socket_internal.h"
#include "net/tun.h"

#include "core/klog.h"
#include "core/stdio.h"
#include "core/string.h"
#include "proc/proc.h"
#include "drivers/core/driver_class.h"

#include "net/interface.h"
#include "net/netns.h"
#include "net/stack.h"
#include "fs/fdtable.h"
#include "fs/procfs.h"
#include "proc/pidns.h"

#define NLMSG_DONE              3
#define NLM_F_MULTI             0x2
#define SOCK_DIAG_BY_FAMILY     20
#define TCPDIAG_GETSOCK         18

#define UEVENT_GROUP           1
/* An uevent datagram is "ACTION@DEVPATH"; the emitter's own buffer is 256 B, so
 * anything longer cannot name a device this kernel publishes. */
#define UEVENT_MSG_MAX         256

#define TCP_ESTABLISHED         1
#define TCP_CLOSE               7
#define TCP_LISTEN              10

typedef struct netlink_msghdr {
    uint32_t nlmsg_len;
    uint16_t nlmsg_type;
    uint16_t nlmsg_flags;
    uint32_t nlmsg_seq;
    uint32_t nlmsg_pid;
} netlink_msghdr_t;

typedef struct inet_diag_sockid {
    uint16_t idiag_sport;
    uint16_t idiag_dport;
    uint32_t idiag_src[4];
    uint32_t idiag_dst[4];
    uint32_t idiag_if;
    uint32_t idiag_cookie[2];
} inet_diag_sockid_t;

typedef struct inet_diag_req_v2 {
    uint8_t sdiag_family;
    uint8_t sdiag_protocol;
    uint8_t idiag_ext;
    uint8_t pad;
    uint32_t idiag_states;
    inet_diag_sockid_t id;
} inet_diag_req_v2_t;

typedef struct inet_diag_msg {
    uint8_t idiag_family;
    uint8_t idiag_state;
    uint8_t idiag_timer;
    uint8_t idiag_retrans;
    inet_diag_sockid_t id;
    uint32_t idiag_expires;
    uint32_t idiag_rqueue;
    uint32_t idiag_wqueue;
    uint32_t idiag_uid;
    uint32_t idiag_inode;
} inet_diag_msg_t;

typedef struct inet_diag_reply {
    netlink_msghdr_t nlh;
    inet_diag_msg_t diag;
} inet_diag_reply_t;

typedef struct netlink_done {
    netlink_msghdr_t nlh;
    int32_t error;
} netlink_done_t;


#include "net/socket_netlink_state.h"

/* The rtnetlink flag bits the snapshot primitive reports; the Rust module
 * carries its own copies of the values it compares against. */
#define NLRT_IF_FLAGS_UP       0x1
#define NLRT_IF_FLAGS_LOOPBACK 0x8
#define NLRT_IF_FLAGS_RUNNING  0x40

/*
 * The AF_NETLINK state machines are Rust (kernel/net/control/socket_netlink.rs): the
 * bind transaction, sock_diag, the kobject-uevent emitter and sender, and the
 * rtnetlink request/response and multicast paths.  What is left here is the
 * primitive set they call, the snapshot the rtnetlink replies are built from,
 * and the wrappers that keep the C names the rest of the tree uses.
 *
 * The per-bucket table walks live in Rust because their filter is a decision;
 * only reaching the slot and taking its locks is C's.
 */

_Static_assert(sizeof(nl_link_out_t) == 52 &&
               offsetof(nl_link_out_t, index) == 16 &&
               offsetof(nl_link_out_t, ip) == 37 &&
               offsetof(nl_link_out_t, mask) == 41 &&
               offsetof(nl_link_out_t, gw) == 45,
               "kernel/net/control/socket_netlink.rs declares NlrtLink at this layout");

void a20_net_netlink_view_init(void *sp, net_netlink_view_t *out)
{
    net_socket_t *s = (net_socket_t *)sp;
    out->s = s;
    out->net_ns = (void **)&s->net_ns;
    out->domain = &s->domain;
    out->sock_type = &s->type;
    out->protocol = &s->protocol;
    out->bound = &s->bound;
    out->connected = &s->connected;
    out->listening = &s->listening;
    out->local = s->local;
    out->local_len = &s->local_len;
    out->peer_addr = s->peer_addr;
    out->peer_len = &s->peer_len;
}

void a20_net_netlink_lock(void *s, uint64_t *flags)
{
    *flags = net_sock_lock((net_socket_t *)s);
}

void a20_net_netlink_unlock(void *s, uint64_t flags)
{
    net_sock_unlock((net_socket_t *)s, flags);
}

int a20_net_netlink_buckets(void)
{
    return NET_SOCK_BUCKETS;
}

int a20_net_netlink_slots_per_bucket(void)
{
    return NET_SOCK_SLOTS_PER_BUCKET;
}

void a20_net_netlink_bucket_lock(int bucket, uint64_t *flags)
{
    *flags = net_bucket_lock(bucket);
}

void a20_net_netlink_bucket_unlock(int bucket, uint64_t flags)
{
    net_bucket_unlock(bucket, flags);
}

void *a20_net_netlink_slot_socket(int bucket, int i)
{
    return g_sockets[(bucket << NET_SOCK_BUCKET_SHIFT) + i];
}

int a20_net_netlink_is_live(void *s)
{
    return net_socket_is_live((const net_socket_t *)s) ? 1 : 0;
}

int a20_net_netlink_enqueue(void *s, const uint8_t *buf, size_t len,
                            const void *src, size_t srclen)
{
    return net_enqueue_msg_locked((net_socket_t *)s, buf, len, src, srclen);
}

uint32_t a20_net_netlink_rx_bytes(void *sp)
{
    net_socket_t *s = (net_socket_t *)sp;
    uint64_t total = 0;
    for (const net_msg_t *m = s->rx_head; m; m = m->next)
        total += m->len - m->off;
    return total > 0xffffffffULL ? 0xffffffffU : (uint32_t)total;
}

uint32_t a20_net_netlink_local_pid(void *sp)
{
    net_socket_t *s = (net_socket_t *)sp;
    if (s->local_len < sizeof(net_sockaddr_nl_t))
        return 0;
    return ((const net_sockaddr_nl_t *)s->local)->nl_pid;
}

uint32_t a20_net_netlink_local_groups(void *sp)
{
    net_socket_t *s = (net_socket_t *)sp;
    if (s->local_len < sizeof(net_sockaddr_nl_t))
        return 0;
    return ((const net_sockaddr_nl_t *)s->local)->nl_groups;
}

uint32_t a20_net_netlink_host_pid(void)
{
    task_t *cur = proc_current();
    return cur ? (uint32_t)cur->pid : 0;
}

int a20_net_netlink_ns_initial(void *ns)
{
    return resource_ns_is_initial((const resource_namespace_t *)ns) ? 1 : 0;
}

void *a20_net_netlink_current_ns(void)
{
    /* Borrowed: callers already run in the task's context and never put it. */
    return resource_ns_current(PROCNS_NET);
}

int a20_net_netlink_capable(void *ns)
{
    return userns_capable(proc_current(),
                          ((resource_namespace_t *)ns)->owner,
                          CAP_NET_ADMIN) ? 1 : 0;
}

void a20_net_netlink_class_emit_all(const char *action)
{
    class_device_emit_uevents(action);
}

void *a20_net_netlink_class_get(const char *name)
{
    return class_device_get_by_name(name);
}

const char *a20_net_netlink_class_subsystem(void *cdev)
{
    return class_device_subsystem(((class_device_t *)cdev)->class_type);
}

uint64_t a20_net_netlink_class_devt(void *cdev)
{
    return ((class_device_t *)cdev)->devt;
}

void a20_net_netlink_class_put(void *cdev)
{
    class_device_put((class_device_t *)cdev);
}

/* Copy the interface list out of the namespace's own table, or out of lwIP for
 * the initial namespace.  The lock contract forbids holding g_lwip_lock
 * together with a net lock, so the snapshot is taken and the lwIP lock
 * dropped before any reply is enqueued. */
int a20_net_netlink_snapshot(void *nsp, void *outp, int max)
{
    resource_namespace_t *ns = (resource_namespace_t *)nsp;
    if (!resource_ns_is_initial(ns)) {
        if (!ns || !ns->netns)
            return 0;
        return a20_netns_snapshot(ns->netns, (nl_link_out_t *)outp, max);
    }
    return net_stack_interface_snapshot(outp, max);
}

int a20_net_netlink_addr6_snapshot(void *ns, nl_addr6_out_t *out, int max)
{
    if (!resource_ns_is_initial(ns))
        return 0;
    return net_stack_addr6_snapshot(out, max);
}

uint32_t a20_net_netlink_event_index(const void *eventsp, int i)
{
    const nlrt_link_event_t *events = (const nlrt_link_event_t *)eventsp;
    return events[i].index;
}

int a20_net_netlink_if_set_mtu_ns(void *nsp, uint32_t ifindex, uint16_t mtu)
{
    resource_namespace_t *ns = (resource_namespace_t *)nsp;
    if (!resource_ns_is_initial(ns))
        return ns && ns->netns
                   ? a20_netns_link_set_mtu(ns->netns, ifindex, mtu)
                   : -ENODEV;
    return net_stack_if_set_mtu((unsigned)ifindex, mtu);
}

int a20_net_netlink_if_set_flags_ns(void *nsp, uint32_t ifindex,
                                    uint32_t value, uint32_t mask)
{
    resource_namespace_t *ns = (resource_namespace_t *)nsp;
    if (!resource_ns_is_initial(ns))
        return ns && ns->netns
                   ? a20_netns_link_set_flags(ns->netns, ifindex, value, mask)
                   : -ENODEV;
    return net_stack_if_set_flags((unsigned)ifindex, value, mask);
}

int a20_net_netlink_if_get_addr_ns(void *nsp, uint32_t ifindex, uint8_t *ip,
                                   uint8_t *mask, uint8_t *gw)
{
    resource_namespace_t *ns = (resource_namespace_t *)nsp;
    if (!resource_ns_is_initial(ns))
        return ns && ns->netns
                   ? a20_netns_link_get_addr(ns->netns, ifindex, ip, mask, gw)
                   : -ENODEV;
    return net_stack_if_get_addr((unsigned)ifindex, ip, mask, gw);
}

int a20_net_netlink_if_set_addr_ns(void *nsp, uint32_t ifindex,
                                   const uint8_t *ip, const uint8_t *mask,
                                   const uint8_t *gw)
{
    resource_namespace_t *ns = (resource_namespace_t *)nsp;
    if (!resource_ns_is_initial(ns))
        return ns && ns->netns
                   ? a20_netns_link_set_addr(ns->netns, ifindex, ip, mask, gw)
                   : -ENODEV;
    return net_stack_if_set_addr((unsigned)ifindex, ip, mask, gw);
}

int a20_net_netlink_if_set_mtu(uint32_t ifindex, uint16_t mtu)
{
    resource_namespace_t *ns = resource_ns_task_get(NULL, PROCNS_NET);
    int rc = a20_net_netlink_if_set_mtu_ns(ns, ifindex, mtu);
    resource_ns_put(ns);
    return rc;
}

int a20_net_netlink_if_set_flags(uint32_t ifindex, uint32_t value, uint32_t mask)
{
    resource_namespace_t *ns = resource_ns_task_get(NULL, PROCNS_NET);
    int rc = a20_net_netlink_if_set_flags_ns(ns, ifindex, value, mask);
    resource_ns_put(ns);
    return rc;
}

int a20_net_netlink_if_get_addr(uint32_t ifindex, uint8_t *ip, uint8_t *mask,
                                uint8_t *gw)
{
    resource_namespace_t *ns = resource_ns_task_get(NULL, PROCNS_NET);
    int rc = a20_net_netlink_if_get_addr_ns(ns, ifindex, ip, mask, gw);
    resource_ns_put(ns);
    return rc;
}

int a20_net_netlink_if_set_addr(uint32_t ifindex, const uint8_t *ip,
                                const uint8_t *mask, const uint8_t *gw)
{
    resource_namespace_t *ns = resource_ns_task_get(NULL, PROCNS_NET);
    int rc = a20_net_netlink_if_set_addr_ns(ns, ifindex, ip, mask, gw);
    resource_ns_put(ns);
    return rc;
}

int a20_net_netlink_link_add(void *nsp, const char *name, uint32_t kind,
                             const char *peer_name, uint32_t *index_out,
                             uint32_t *peer_index_out)
{
    resource_namespace_t *ns = (resource_namespace_t *)nsp;
    if (!ns || resource_ns_is_initial(ns) || !ns->netns)
        return -EOPNOTSUPP;
    return a20_netns_link_add(ns->netns, name, kind, peer_name, index_out,
                              peer_index_out);
}

int a20_net_netlink_link_del(void *nsp, uint32_t ifindex)
{
    resource_namespace_t *ns = (resource_namespace_t *)nsp;
    if (!ns || resource_ns_is_initial(ns) || !ns->netns)
        return -EOPNOTSUPP;
    return a20_netns_link_del(ns->netns, ifindex);
}

int a20_net_netlink_route_ns_update(void *nsp, const net_route_v4_t *route,
                                    int remove, uint32_t flags)
{
    resource_namespace_t *ns = (resource_namespace_t *)nsp;
    if (!ns || !ns->netns)
        return -ENODEV;
    return a20_netns_route_update(ns->netns, route, remove, flags);
}

unsigned a20_net_netlink_route_ns_snapshot(void *nsp, net_route_v4_t *out,
                                           unsigned capacity)
{
    resource_namespace_t *ns = (resource_namespace_t *)nsp;
    if (!ns || !ns->netns)
        return 0;
    return a20_netns_route_snapshot(ns->netns, out, capacity);
}

int a20_net_netlink_route_ns_query(void *nsp, uint32_t source,
                                   uint32_t destination, uint32_t mark,
                                   net_route_v4_t *out)
{
    resource_namespace_t *ns = (resource_namespace_t *)nsp;
    if (!ns || !ns->netns)
        return -ENODEV;
    return a20_netns_route_query(ns->netns, source, destination, mark, out);
}

static resource_namespace_t *netns_from_fd(int fd)
{
    vfile_t *vf = fdtable_get_current_file_ref(fd);
    if (!vf)
        return NULL;
    int kind = procfs_ns_file_kind(vf);
    resource_namespace_t *ns =
        kind == PROCNS_NET ? procfs_ns_file_resource_get(vf) : NULL;
    vfs_put_file(vf);
    return ns;
}

static resource_namespace_t *netns_from_pid(int pid)
{
    task_t *task = proc_find_get_user(pid);
    if (!task)
        return NULL;
    resource_namespace_t *ns = resource_ns_task_get(task, PROCNS_NET);
    proc_put(task);
    return ns;
}

int a20_net_netlink_link_move(void *nsp, uint32_t ifindex, int target_fd,
                              int target_pid, uint32_t *new_index)
{
    resource_namespace_t *src = (resource_namespace_t *)nsp;
    if (!src || resource_ns_is_initial(src) || !src->netns || !new_index)
        return -EOPNOTSUPP;
    resource_namespace_t *dst = target_fd >= 0 ? netns_from_fd(target_fd)
                                               : netns_from_pid(target_pid);
    if (!dst)
        return -EBADF;
    int rc = -EOPNOTSUPP;
    if (!resource_ns_is_initial(dst) && dst->netns &&
        userns_capable(proc_current(), dst->owner, CAP_SYS_ADMIN))
        rc = a20_netns_link_move(src->netns, ifindex, dst->netns, new_index);
    else if (resource_ns_is_initial(dst))
        rc = -EOPNOTSUPP; /* initial namespace has no software iface table */
    resource_ns_put(dst);
    return rc;
}

uint32_t a20_net_netlink_loopback_mtu(void *ns, uint32_t value, int set)
{
    resource_namespace_t *r = (resource_namespace_t *)ns;
    if (!r || !r->netns)
        return 65536;
    if (set)
        (void)a20_netns_loopback_set_mtu(r->netns, value);
    return a20_netns_loopback_mtu(r->netns);
}

uint32_t a20_net_netlink_loopback_up(void *ns, uint32_t value, int set)
{
    resource_namespace_t *r = (resource_namespace_t *)ns;
    if (!r || !r->netns)
        return 0;
    if (set)
        (void)a20_netns_loopback_set_up(r->netns, value);
    return a20_netns_loopback_up(r->netns);
}

int a20_net_netlink_if_set_addr6(uint32_t ifindex, const uint8_t *addr,
                                 uint8_t prefixlen, uint32_t valid, uint32_t preferred,
                                  int exclusive)
{
    return net_stack_if_set_addr6(ifindex, addr, prefixlen, valid, preferred, exclusive);
}

int a20_net_netlink_if_del_addr6(uint32_t ifindex, const uint8_t *addr)
{
    return net_stack_if_del_addr6((unsigned)ifindex, addr);
}

void a20_net_netlink_klog_uevent(const char *action, const char *subsystem,
                                 const char *name, uint32_t major,
                                 uint32_t minor, int delivered)
{
    klog_event(KLOG_INFO, "UEVENT", "%s %s/%s devt=%u:%u delivered=%d\n",
               action, subsystem, name, major, minor, delivered);
}

void a20_net_netlink_klog_drop(uint32_t group, int dropped, int delivered)
{
    klog_event(KLOG_WARN, NULL, "[RTNETLINK] multicast group 0x%x dropped for %d listener(s), delivered=%d\n",
               (unsigned)group, dropped, delivered);
}

static void netlink_autobind_locked(net_socket_t *s)
{
    if (s->local_len == sizeof(net_sockaddr_nl_t))
        return;
    uint32_t pid = a20_net_netlink_host_pid();
    net_sockaddr_nl_t local = {.nl_family = AF_NETLINK, .nl_pid = pid ? pid : 1};
    memcpy(s->local, &local, sizeof(local));
    s->local_len = sizeof(local);
    s->bound = 1;
}

int net_netlink_connect(net_socket_t *s, const void *addr, size_t length)
{
    if (length < sizeof(uint16_t))
        return -EINVAL;
    uint16_t family;
    memcpy(&family, addr, sizeof(family));
    net_sockaddr_nl_t peer;
    if (family != AF_UNSPEC) {
        if (family != AF_NETLINK)
            return -EAFNOSUPPORT;
        if (length < sizeof(peer))
            return -EINVAL;
        memcpy(&peer, addr, sizeof(peer));
        /* Only the kernel peer is routed by this netlink implementation. */
        if (peer.nl_pid || peer.nl_groups)
            return -EOPNOTSUPP;
        peer.nl_pad = 0;
    }
    uint64_t flags = net_sock_lock(s);
    if (!net_socket_is_live(s)) {
        net_sock_unlock(s, flags);
        return -ENOTSOCK;
    }
    if (family == AF_UNSPEC) {
        s->connected = 0;
        s->peer_len = 0;
    } else {
        netlink_autobind_locked(s);
        memcpy(s->peer_addr, &peer, sizeof(peer));
        s->peer_len = sizeof(peer);
        s->connected = 1;
        s->ever_connected = 1;
    }
    net_sock_unlock(s, flags);
    return 0;
}

int net_netlink_membership(net_socket_t *s, int option, const void *value,
                           size_t length)
{
    enum { ADD_MEMBERSHIP = 1, DROP_MEMBERSHIP = 2 };
    if (option != ADD_MEMBERSHIP && option != DROP_MEMBERSHIP)
        return -ENOPROTOOPT;
    uint32_t group;
    if (!value || length < sizeof(group))
        return -EINVAL;
    memcpy(&group, value, sizeof(group));
    if (!group || group > 32)
        return -EINVAL;

    uint64_t flags = net_sock_lock(s);
    if (!net_socket_is_live(s)) {
        net_sock_unlock(s, flags);
        return -ENOTSOCK;
    }
    netlink_autobind_locked(s);
    net_sockaddr_nl_t local;
    memcpy(&local, s->local, sizeof(local));
    uint32_t mask = 1U << (group - 1);
    int coldplug = s->protocol == NETLINK_KOBJECT_UEVENT && mask == UEVENT_GROUP &&
                   option == ADD_MEMBERSHIP && !(local.nl_groups & mask);
    if (option == ADD_MEMBERSHIP)
        local.nl_groups |= mask;
    else
        local.nl_groups &= ~mask;
    memcpy(s->local, &local, sizeof(local));
    net_sock_unlock(s, flags);
    if (coldplug)
        a20_net_netlink_class_emit_all("add");
    return 0;
}

int net_netlink_bind(net_socket_t *s, const void *addr, size_t addrlen)
{
    return a20_net_netlink_bind(s, addr, addrlen);
}

int net_netlink_diag_request(net_socket_t *requester, const void *buf,
                             size_t len, const void *addr, size_t addrlen)
{
    return a20_net_netlink_diag_request(requester, buf, len, addr, addrlen);
}

void netlink_uevent_emit(const char *action, const char *subsystem,
                         const char *name, uint64_t devt)
{
    a20_net_netlink_uevent_emit(action, subsystem, name, devt);
}

int net_netlink_uevent_send(net_socket_t *requester, const void *buf,
                            size_t len, const void *addr, size_t addrlen)
{
    return a20_net_netlink_uevent_send(requester, buf, len, addr, addrlen);
}

int net_netlink_route_request(net_socket_t *requester, const void *buf,
                              size_t len, const void *addr, size_t addrlen)
{
    return a20_net_netlink_route_request(requester, buf, len, addr, addrlen);
}

void net_netlink_link_notify(const nlrt_link_event_t *events, int n)
{
    a20_net_netlink_link_notify(events, n);
}

void net_netlink_link_notify_one(unsigned index, int up)
{
    nlrt_link_event_t event = {.index = index, .want_up = up != 0};
    net_netlink_link_notify(&event, 1);
}

void net_netlink_link_removed(unsigned index, const char *name)
{
    nl_link_out_t link = {.index = index};
    strncpy(link.name, name, sizeof(link.name) - 1);
    a20_net_netlink_link_removed(&link);
}

void net_netlink_addr_notify(unsigned ifindex, const uint8_t addr[4],
                             const uint8_t mask[4])
{
    a20_net_netlink_addr_notify(ifindex, addr, mask);
}

void net_netlink_addr6_notify(unsigned ifindex, const uint8_t addr[16],
                              uint8_t prefixlen, uint16_t msg_type)
{
    a20_net_netlink_addr6_notify(ifindex, addr, prefixlen, msg_type);
}

