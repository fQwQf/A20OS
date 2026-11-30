/* Per-network-namespace interface and route instances.
 *
 * See net/netns.h for the ownership rules.  All state mutation is serialized
 * by one registry lock: the tables are small control-plane objects, and a
 * single lock lets a veth move update both namespaces and their peer links
 * atomically without taking two locks in a caller-dependent order.
 */
#include "net/netns.h"
#include "core/errno.h"
#include "core/lock.h"
#include "core/string.h"
#include "mm/slab.h"

#define A20_NETNS_MAX_STATES 64
#define A20_NETNS_MTU_DEFAULT 1500
#define A20_NETNS_LOOPBACK_MTU 65536

typedef struct netns_iface {
    uint32_t index;
    uint32_t flags;
    uint32_t mtu;
    uint64_t peer_ino;       /* 0: no peer */
    uint32_t peer_index;
    uint8_t used;
    uint8_t kind;
    uint8_t has_ip;
    uint8_t has_gw;
    uint8_t mac[6];
    uint8_t ip[4];
    uint8_t mask[4];
    uint8_t gw[4];
    char name[A20_NETNS_NAME_MAX];
} netns_iface_t;

typedef struct netns_route {
    net_route_v4_t route;
    uint8_t used;
} netns_route_t;

struct netns_state {
    uint64_t ino;
    uint32_t next_index;
    netns_iface_t ifaces[A20_NETNS_MAX_IFACES];
    netns_route_t routes[A20_NETNS_MAX_ROUTES];
};

static spinlock_t g_netns_lock = SPINLOCK_INIT;
static struct netns_state *g_states[A20_NETNS_MAX_STATES];
static uint32_t g_mac_seq;

static netns_iface_t *iface_find_locked(struct netns_state *st, uint32_t index)
{
    if (!st || index == 0)
        return NULL;
    for (unsigned i = 0; i < A20_NETNS_MAX_IFACES; i++) {
        if (st->ifaces[i].used && st->ifaces[i].index == index)
            return &st->ifaces[i];
    }
    return NULL;
}

static netns_iface_t *iface_free_locked(struct netns_state *st)
{
    for (unsigned i = 0; i < A20_NETNS_MAX_IFACES; i++) {
        if (!st->ifaces[i].used)
            return &st->ifaces[i];
    }
    return NULL;
}

static struct netns_state *state_find_locked(uint64_t ino)
{
    if (!ino)
        return NULL;
    for (unsigned i = 0; i < A20_NETNS_MAX_STATES; i++) {
        if (g_states[i] && g_states[i]->ino == ino)
            return g_states[i];
    }
    return NULL;
}

static int iface_name_valid(const char *name)
{
    if (!name || !name[0])
        return 0;
    size_t len = strlen(name);
    return len > 0 && len < A20_NETNS_NAME_MAX;
}

static int iface_name_taken_locked(struct netns_state *st, const char *name,
                                   const netns_iface_t *except)
{
    for (unsigned i = 0; i < A20_NETNS_MAX_IFACES; i++) {
        const netns_iface_t *cur = &st->ifaces[i];
        if (!cur->used || cur == except)
            continue;
        if (!strcmp(cur->name, name))
            return 1;
    }
    return 0;
}

static uint32_t next_index_locked(struct netns_state *st)
{
    for (unsigned tries = 0; tries < 0x10000; tries++) {
        uint32_t index = st->next_index++;
        if (st->next_index == 0)
            st->next_index = 2;
        if (index < 2)
            continue;
        if (!iface_find_locked(st, index))
            return index;
    }
    return 0;
}

static void iface_mac_locked(netns_iface_t *iface)
{
    uint32_t seq = g_mac_seq++;
    iface->mac[0] = 0x02;
    iface->mac[1] = 0x00;
    iface->mac[2] = (uint8_t)(seq >> 24);
    iface->mac[3] = (uint8_t)(seq >> 16);
    iface->mac[4] = (uint8_t)(seq >> 8);
    iface->mac[5] = (uint8_t)seq;
}

static void veth_sync_locked(netns_iface_t *iface)
{
    if (!iface || iface->kind != A20_NETNS_IF_VETH || !iface->peer_ino)
        return;
    struct netns_state *peer_st = state_find_locked(iface->peer_ino);
    netns_iface_t *peer =
        peer_st ? iface_find_locked(peer_st, iface->peer_index) : NULL;
    if (!peer || peer->kind != A20_NETNS_IF_VETH) {
        iface->peer_ino = 0;
        iface->peer_index = 0;
        iface->flags &= ~NLRT_IF_FLAGS_RUNNING;
        return;
    }
    if ((iface->flags & NLRT_IF_FLAGS_UP) &&
        (peer->flags & NLRT_IF_FLAGS_UP))
        iface->flags |= NLRT_IF_FLAGS_RUNNING;
    else
        iface->flags &= ~NLRT_IF_FLAGS_RUNNING;
}

static void route_remove_if_locked(struct netns_state *st, uint32_t index)
{
    for (unsigned i = 0; i < A20_NETNS_MAX_ROUTES; i++) {
        if (st->routes[i].used && st->routes[i].route.ifindex == index)
            st->routes[i].used = 0;
    }
}

static int iface_alloc_locked(struct netns_state *st, const char *name,
                              uint32_t kind, netns_iface_t **out)
{
    if (!iface_name_valid(name))
        return -EINVAL;
    if (iface_name_taken_locked(st, name, NULL))
        return -EEXIST;
    netns_iface_t *iface = iface_free_locked(st);
    if (!iface)
        return -ENOSPC;
    uint32_t index = next_index_locked(st);
    if (!index)
        return -ENOSPC;
    memset(iface, 0, sizeof(*iface));
    iface->used = 1;
    iface->kind = (uint8_t)kind;
    iface->index = index;
    iface->mtu = A20_NETNS_MTU_DEFAULT;
    strncpy(iface->name, name, A20_NETNS_NAME_MAX - 1);
    iface->name[A20_NETNS_NAME_MAX - 1] = '\0';
    iface_mac_locked(iface);
    *out = iface;
    return 0;
}

struct netns_state *a20_netns_state_create(uint64_t ino)
{
    struct netns_state *st = kcalloc(1, sizeof(*st));
    if (!st)
        return NULL;
    st->ino = ino;
    st->next_index = 2;
    netns_iface_t *lo = &st->ifaces[0];
    lo->used = 1;
    lo->kind = A20_NETNS_IF_LOOPBACK;
    lo->index = 1;
    lo->flags = NLRT_IF_FLAGS_LOOPBACK;
    lo->mtu = A20_NETNS_LOOPBACK_MTU;
    lo->has_ip = 1;
    lo->ip[0] = 127;
    lo->ip[3] = 1;
    lo->mask[0] = 255;
    strcpy(lo->name, "lo");

    uint64_t flags = spin_lock_irqsave(&g_netns_lock);
    int slot = -1;
    for (unsigned i = 0; i < A20_NETNS_MAX_STATES; i++) {
        if (!g_states[i]) {
            slot = (int)i;
            break;
        }
    }
    if (slot >= 0)
        g_states[slot] = st;
    spin_unlock_irqrestore(&g_netns_lock, flags);
    if (slot < 0) {
        kfree(st);
        return NULL;
    }
    return st;
}

void a20_netns_state_destroy(struct netns_state *st)
{
    if (!st)
        return;
    uint64_t flags = spin_lock_irqsave(&g_netns_lock);
    for (unsigned i = 0; i < A20_NETNS_MAX_STATES; i++) {
        if (g_states[i] != st)
            continue;
        g_states[i] = NULL;
        /* Detach every peer that survived in another namespace.  Its carrier
         * and peer identity must not keep pointing at a freed state. */
        for (unsigned j = 0; j < A20_NETNS_MAX_IFACES; j++) {
            netns_iface_t *iface = &st->ifaces[j];
            if (!iface->used || !iface->peer_ino)
                continue;
            struct netns_state *peer_st = state_find_locked(iface->peer_ino);
            netns_iface_t *peer =
                peer_st ? iface_find_locked(peer_st, iface->peer_index) : NULL;
            if (peer) {
                peer->peer_ino = 0;
                peer->peer_index = 0;
                peer->flags &= ~NLRT_IF_FLAGS_RUNNING;
            }
        }
        break;
    }
    spin_unlock_irqrestore(&g_netns_lock, flags);
    kfree(st);
}

int a20_netns_snapshot(struct netns_state *st, nl_link_out_t *out, int max)
{
    if (!st || !out || max <= 0)
        return 0;
    uint64_t flags = spin_lock_irqsave(&g_netns_lock);
    int n = 0;
    for (unsigned i = 0; i < A20_NETNS_MAX_IFACES && n < max; i++) {
        netns_iface_t *iface = &st->ifaces[i];
        if (!iface->used)
            continue;
        nl_link_out_t *e = &out[n++];
        memset(e, 0, sizeof(*e));
        strncpy(e->name, iface->name, sizeof(e->name) - 1);
        e->index = iface->index;
        e->mtu = iface->mtu;
        e->flags = iface->flags;
        e->loopback = iface->kind == A20_NETNS_IF_LOOPBACK;
        memcpy(e->mac, iface->mac, 6);
        if (iface->has_ip) {
            e->has_ip = 1;
            memcpy(e->ip, iface->ip, 4);
            memcpy(e->mask, iface->mask, 4);
        }
        if (iface->has_gw) {
            e->has_gw = 1;
            memcpy(e->gw, iface->gw, 4);
        }
    }
    spin_unlock_irqrestore(&g_netns_lock, flags);
    return n;
}

int a20_netns_link_add(struct netns_state *st, const char *name, uint32_t kind,
                       const char *peer_name, uint32_t *index_out,
                       uint32_t *peer_index_out)
{
    if (!st || !index_out || !peer_index_out)
        return -EINVAL;
    if (kind != A20_NETNS_IF_VETH && kind != A20_NETNS_IF_DUMMY)
        return -EOPNOTSUPP;
    if (kind == A20_NETNS_IF_VETH && !iface_name_valid(peer_name))
        return -EINVAL;

    uint64_t flags = spin_lock_irqsave(&g_netns_lock);
    netns_iface_t *first = NULL;
    int rc = iface_alloc_locked(st, name, kind, &first);
    if (rc < 0) {
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return rc;
    }
    if (kind == A20_NETNS_IF_DUMMY) {
        *index_out = first->index;
        *peer_index_out = 0;
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return 0;
    }
    netns_iface_t *peer = NULL;
    rc = iface_alloc_locked(st, peer_name, kind, &peer);
    if (rc < 0) {
        memset(first, 0, sizeof(*first));
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return rc;
    }
    first->peer_ino = st->ino;
    first->peer_index = peer->index;
    peer->peer_ino = st->ino;
    peer->peer_index = first->index;
    *index_out = first->index;
    *peer_index_out = peer->index;
    spin_unlock_irqrestore(&g_netns_lock, flags);
    return 0;
}

int a20_netns_link_del(struct netns_state *st, uint32_t index)
{
    if (!st || index == 0)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&g_netns_lock);
    netns_iface_t *iface = iface_find_locked(st, index);
    if (!iface) {
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return -ENODEV;
    }
    if (iface->kind == A20_NETNS_IF_LOOPBACK) {
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return -EPERM;
    }
    if (iface->kind == A20_NETNS_IF_VETH && iface->peer_ino) {
        struct netns_state *peer_st = state_find_locked(iface->peer_ino);
        netns_iface_t *peer =
            peer_st ? iface_find_locked(peer_st, iface->peer_index) : NULL;
        if (peer) {
            /* Linux removes both halves of a veth pair. */
            route_remove_if_locked(peer_st, peer->index);
            memset(peer, 0, sizeof(*peer));
        }
    }
    route_remove_if_locked(st, iface->index);
    memset(iface, 0, sizeof(*iface));
    spin_unlock_irqrestore(&g_netns_lock, flags);
    return 0;
}

int a20_netns_link_move(struct netns_state *st, uint32_t index,
                        struct netns_state *to, uint32_t *new_index)
{
    if (!st || !to || st == to || index == 0 || !new_index)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&g_netns_lock);
    netns_iface_t *iface = iface_find_locked(st, index);
    if (!iface) {
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return -ENODEV;
    }
    if (iface->kind != A20_NETNS_IF_VETH && iface->kind != A20_NETNS_IF_DUMMY) {
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return -EPERM;
    }
    if (iface_name_taken_locked(to, iface->name, NULL)) {
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return -EEXIST;
    }
    netns_iface_t *dst = iface_free_locked(to);
    if (!dst) {
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return -ENOSPC;
    }
    uint32_t moved_index = next_index_locked(to);
    if (!moved_index) {
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return -ENOSPC;
    }

    netns_iface_t saved = *iface;
    memset(iface, 0, sizeof(*iface));
    route_remove_if_locked(st, index);
    uint32_t old_index = saved.index;
    *dst = saved;
    dst->index = moved_index;

    /* Re-point the peer at the endpoint's new home.  A peer in the source
     * namespace keeps its own index; only its namespace identity changes. */
    if (dst->peer_ino) {
        struct netns_state *peer_st = state_find_locked(dst->peer_ino);
        netns_iface_t *peer =
            peer_st ? iface_find_locked(peer_st, dst->peer_index) : NULL;
        if (peer && peer != iface) {
            peer->peer_ino = to->ino;
            peer->peer_index = moved_index;
        } else {
            dst->peer_ino = 0;
            dst->peer_index = 0;
            dst->flags &= ~NLRT_IF_FLAGS_RUNNING;
        }
    }
    if (old_index != moved_index)
        dst->flags &= ~NLRT_IF_FLAGS_RUNNING;
    veth_sync_locked(dst);
    *new_index = moved_index;
    spin_unlock_irqrestore(&g_netns_lock, flags);
    return 0;
}

int a20_netns_link_info(struct netns_state *st, uint32_t index,
                        a20_netns_iface_view_t *out)
{
    if (!st || !out || index == 0)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&g_netns_lock);
    netns_iface_t *iface = iface_find_locked(st, index);
    if (!iface) {
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return -ENODEV;
    }
    memset(out, 0, sizeof(*out));
    out->index = iface->index;
    out->flags = iface->flags;
    out->mtu = iface->mtu;
    out->kind = iface->kind;
    out->has_ip = iface->has_ip;
    out->has_gw = iface->has_gw;
    memcpy(out->mac, iface->mac, 6);
    memcpy(out->ip, iface->ip, 4);
    memcpy(out->mask, iface->mask, 4);
    memcpy(out->gw, iface->gw, 4);
    strncpy(out->name, iface->name, sizeof(out->name) - 1);
    spin_unlock_irqrestore(&g_netns_lock, flags);
    return 0;
}

int a20_netns_link_find(struct netns_state *st, const char *name,
                        uint32_t *index)
{
    if (!st || !name || !index)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&g_netns_lock);
    for (unsigned i = 0; i < A20_NETNS_MAX_IFACES; i++) {
        if (st->ifaces[i].used && !strcmp(st->ifaces[i].name, name)) {
            *index = st->ifaces[i].index;
            spin_unlock_irqrestore(&g_netns_lock, flags);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_netns_lock, flags);
    return -ENODEV;
}

int a20_netns_link_set_mtu(struct netns_state *st, uint32_t index, uint32_t mtu)
{
    if (!st || mtu < 68 || mtu > 65536)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&g_netns_lock);
    netns_iface_t *iface = iface_find_locked(st, index);
    if (!iface) {
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return -ENODEV;
    }
    iface->mtu = mtu;
    spin_unlock_irqrestore(&g_netns_lock, flags);
    return 0;
}

int a20_netns_link_set_flags(struct netns_state *st, uint32_t index,
                             uint32_t value, uint32_t mask)
{
    if (!st)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&g_netns_lock);
    netns_iface_t *iface = iface_find_locked(st, index);
    if (!iface) {
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return -ENODEV;
    }
    uint32_t mutable = NLRT_IF_FLAGS_UP;
    if (mask & ~mutable) {
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return -EOPNOTSUPP;
    }
    uint32_t next = (iface->flags & ~mutable) | (value & mask & mutable);
    iface->flags = next;
    if (iface->kind == A20_NETNS_IF_LOOPBACK) {
        if (iface->flags & NLRT_IF_FLAGS_UP)
            iface->flags |= NLRT_IF_FLAGS_RUNNING;
        else
            iface->flags &= ~NLRT_IF_FLAGS_RUNNING;
    } else if (iface->kind == A20_NETNS_IF_VETH && iface->peer_ino) {
        struct netns_state *peer_st = state_find_locked(iface->peer_ino);
        netns_iface_t *peer =
            peer_st ? iface_find_locked(peer_st, iface->peer_index) : NULL;
        veth_sync_locked(iface);
        if (peer)
            veth_sync_locked(peer);
    }
    spin_unlock_irqrestore(&g_netns_lock, flags);
    return 0;
}

int a20_netns_link_get_addr(struct netns_state *st, uint32_t index,
                            uint8_t *ip, uint8_t *mask, uint8_t *gw)
{
    if (!st)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&g_netns_lock);
    netns_iface_t *iface = iface_find_locked(st, index);
    if (!iface) {
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return -ENODEV;
    }
    if (ip)
        memcpy(ip, iface->ip, 4);
    if (mask)
        memcpy(mask, iface->mask, 4);
    if (gw)
        memcpy(gw, iface->gw, 4);
    spin_unlock_irqrestore(&g_netns_lock, flags);
    return 0;
}

int a20_netns_link_set_addr(struct netns_state *st, uint32_t index,
                            const uint8_t *ip, const uint8_t *mask,
                            const uint8_t *gw)
{
    if (!st)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&g_netns_lock);
    netns_iface_t *iface = iface_find_locked(st, index);
    if (!iface) {
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return -ENODEV;
    }
    if (iface->kind == A20_NETNS_IF_LOOPBACK) {
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return -EOPNOTSUPP;
    }
    if (!ip) {
        iface->has_ip = 0;
        memset(iface->ip, 0, 4);
        memset(iface->mask, 0, 4);
        memset(iface->gw, 0, 4);
        iface->has_gw = 0;
        spin_unlock_irqrestore(&g_netns_lock, flags);
        return 0;
    }
    memcpy(iface->ip, ip, 4);
    if (mask)
        memcpy(iface->mask, mask, 4);
    else
        memset(iface->mask, 0, 4);
    if (gw) {
        memcpy(iface->gw, gw, 4);
        iface->has_gw = iface->gw[0] || iface->gw[1] ||
                        iface->gw[2] || iface->gw[3];
    } else {
        memset(iface->gw, 0, 4);
        iface->has_gw = 0;
    }
    iface->has_ip = iface->ip[0] || iface->ip[1] ||
                    iface->ip[2] || iface->ip[3];
    spin_unlock_irqrestore(&g_netns_lock, flags);
    return 0;
}

uint32_t a20_netns_loopback_up(struct netns_state *st)
{
    if (!st)
        return 0;
    uint64_t flags = spin_lock_irqsave(&g_netns_lock);
    netns_iface_t *lo = iface_find_locked(st, 1);
    uint32_t up = lo && (lo->flags & NLRT_IF_FLAGS_UP);
    spin_unlock_irqrestore(&g_netns_lock, flags);
    return up;
}

uint32_t a20_netns_loopback_mtu(struct netns_state *st)
{
    if (!st)
        return A20_NETNS_LOOPBACK_MTU;
    uint64_t flags = spin_lock_irqsave(&g_netns_lock);
    netns_iface_t *lo = iface_find_locked(st, 1);
    uint32_t mtu = lo ? lo->mtu : A20_NETNS_LOOPBACK_MTU;
    spin_unlock_irqrestore(&g_netns_lock, flags);
    return mtu;
}

int a20_netns_loopback_set_up(struct netns_state *st, uint32_t up)
{
    return a20_netns_link_set_flags(st, 1, up ? NLRT_IF_FLAGS_UP : 0,
                                    NLRT_IF_FLAGS_UP);
}

int a20_netns_loopback_set_mtu(struct netns_state *st, uint32_t mtu)
{
    return a20_netns_link_set_mtu(st, 1, mtu);
}

static netns_route_t *route_find_locked(struct netns_state *st,
                                        const net_route_v4_t *r, int remove,
                                        uint32_t flags)
{
    for (unsigned i = 0; i < A20_NETNS_MAX_ROUTES; i++) {
        netns_route_t *slot = &st->routes[i];
        if (!slot->used)
            continue;
        if (slot->route.table != r->table || slot->route.prefix != r->prefix)
            continue;
        if (slot->route.destination != r->destination)
            continue;
        if ((!remove || (flags & NET_ROUTE_MATCH_METRIC)) &&
            slot->route.metric != r->metric)
            continue;
        if (remove && r->ifindex && slot->route.ifindex != r->ifindex)
            continue;
        if (remove && r->gateway && slot->route.gateway != r->gateway)
            continue;
        return slot;
    }
    return NULL;
}

int a20_netns_route_update(struct netns_state *st,
                           const net_route_v4_t *route, int remove,
                           uint32_t flags)
{
    if (!st || !route || route->prefix > 32 || route->table == 0)
        return -EINVAL;
    net_route_v4_t r = *route;
    for (unsigned bit = r.prefix; bit < 32; bit++)
        ((uint8_t *)&r.destination)[bit / 8] &= (uint8_t)~(0x80u >> (bit % 8));

    uint64_t irq = spin_lock_irqsave(&g_netns_lock);
    netns_route_t *slot = route_find_locked(st, &r, remove, flags);
    if (remove) {
        if (!slot) {
            spin_unlock_irqrestore(&g_netns_lock, irq);
            return -ESRCH;
        }
        slot->used = 0;
        spin_unlock_irqrestore(&g_netns_lock, irq);
        return 0;
    }
    if (!iface_find_locked(st, r.ifindex)) {
        spin_unlock_irqrestore(&g_netns_lock, irq);
        return -ENODEV;
    }
    if (slot) {
        if (!(flags & 0x100 /* NLM_F_REPLACE */)) {
            spin_unlock_irqrestore(&g_netns_lock, irq);
            return -EEXIST;
        }
    } else {
        for (unsigned i = 0; i < A20_NETNS_MAX_ROUTES; i++) {
            if (!st->routes[i].used) {
                slot = &st->routes[i];
                break;
            }
        }
        if (!slot) {
            spin_unlock_irqrestore(&g_netns_lock, irq);
            return -ENOSPC;
        }
    }
    slot->route = r;
    slot->used = 1;
    spin_unlock_irqrestore(&g_netns_lock, irq);
    return 0;
}

unsigned a20_netns_route_snapshot(struct netns_state *st,
                                  net_route_v4_t *out, unsigned capacity)
{
    if (!st || !out)
        return 0;
    uint64_t irq = spin_lock_irqsave(&g_netns_lock);
    unsigned n = 0;
    for (unsigned i = 0; i < A20_NETNS_MAX_ROUTES && n < capacity; i++) {
        if (!st->routes[i].used)
            continue;
        out[n++] = st->routes[i].route;
    }
    spin_unlock_irqrestore(&g_netns_lock, irq);
    return n;
}

static uint32_t route_mask(uint8_t prefix)
{
    uint8_t bytes[4] = {0, 0, 0, 0};
    for (unsigned i = 0; i < prefix; i++)
        bytes[i / 8] |= (uint8_t)(0x80u >> (i % 8));
    uint32_t mask;
    memcpy(&mask, bytes, 4);
    return mask;
}

int a20_netns_route_query(struct netns_state *st, uint32_t source,
                          uint32_t destination, uint32_t mark,
                          net_route_v4_t *out)
{
    (void)source;
    (void)mark;
    if (!st || !out)
        return -EINVAL;
    uint64_t irq = spin_lock_irqsave(&g_netns_lock);
    const net_route_v4_t *best = NULL;
    for (unsigned i = 0; i < A20_NETNS_MAX_ROUTES; i++) {
        const net_route_v4_t *r = &st->routes[i].route;
        if (!st->routes[i].used || r->table != 254)
            continue;
        uint32_t mask = route_mask(r->prefix);
        if ((destination & mask) != (r->destination & mask))
            continue;
        if (!best || r->prefix > best->prefix ||
            (r->prefix == best->prefix && r->metric < best->metric))
            best = r;
    }
    if (!best) {
        spin_unlock_irqrestore(&g_netns_lock, irq);
        return 0;
    }
    *out = *best;
    spin_unlock_irqrestore(&g_netns_lock, irq);
    return 1;
}
