/*
 * Per-network-namespace interface and route instances.
 *
 * The initial network namespace owns the real protocol stack; a non-initial
 * namespace gets its own software interface table and IPv4 route table here.
 * The skeleton deliberately has no packet forwarding yet: interfaces are
 * control-plane objects whose addresses, MTU, flags, veth peer relationships
 * and routes never alias the initial namespace.  Network sockets in a
 * non-initial namespace remain restricted to its loopback data path until a
 * per-namespace protocol instance is introduced.
 */
#ifndef A20_NET_NETNS_H
#define A20_NET_NETNS_H

#include "core/types.h"
#include "net/interface.h"
#include "net/route.h"

struct netns_state;

#define A20_NETNS_MAX_IFACES 8
#define A20_NETNS_MAX_ROUTES 32
#define A20_NETNS_NAME_MAX 16

#define A20_NETNS_IF_LOOPBACK 1
#define A20_NETNS_IF_VETH 2
#define A20_NETNS_IF_DUMMY 3

typedef struct a20_netns_iface_view {
    uint32_t index;
    uint32_t flags;
    uint32_t mtu;
    uint8_t kind;
    uint8_t has_ip;
    uint8_t has_gw;
    uint8_t mac[6];
    uint8_t ip[4];
    uint8_t mask[4];
    uint8_t gw[4];
    char name[A20_NETNS_NAME_MAX];
} a20_netns_iface_view_t;

/* Create, register and destroy one namespace instance.  Destruction detaches
 * veth peers that live in another registered namespace before freeing. */
struct netns_state *a20_netns_state_create(uint64_t ino);
void a20_netns_state_destroy(struct netns_state *st);

/* Linux-style interface snapshot for rtnetlink. */
int a20_netns_snapshot(struct netns_state *st, nl_link_out_t *out, int max);

/* Create a dummy or a veth pair in @st.  A veth pair is created with both
 * endpoints initially in the same namespace; a caller can move one endpoint
 * with a20_netns_link_move(). */
int a20_netns_link_add(struct netns_state *st, const char *name, uint32_t kind,
                       const char *peer_name, uint32_t *index_out,
                       uint32_t *peer_index_out);
int a20_netns_link_del(struct netns_state *st, uint32_t index);
int a20_netns_link_move(struct netns_state *st, uint32_t index,
                        struct netns_state *to, uint32_t *new_index);
int a20_netns_link_info(struct netns_state *st, uint32_t index,
                        a20_netns_iface_view_t *out);
int a20_netns_link_find(struct netns_state *st, const char *name,
                        uint32_t *index);
int a20_netns_link_set_mtu(struct netns_state *st, uint32_t index, uint32_t mtu);
int a20_netns_link_set_flags(struct netns_state *st, uint32_t index,
                             uint32_t value, uint32_t mask);
int a20_netns_link_get_addr(struct netns_state *st, uint32_t index,
                            uint8_t *ip, uint8_t *mask, uint8_t *gw);
int a20_netns_link_set_addr(struct netns_state *st, uint32_t index,
                            const uint8_t *ip, const uint8_t *mask,
                            const uint8_t *gw);
uint32_t a20_netns_loopback_up(struct netns_state *st);
uint32_t a20_netns_loopback_mtu(struct netns_state *st);
int a20_netns_loopback_set_up(struct netns_state *st, uint32_t up);
int a20_netns_loopback_set_mtu(struct netns_state *st, uint32_t mtu);

/* Per-namespace IPv4 FIB.  Addresses keep their wire bytes, tables and
 * metrics are host order, matching net_route_v4_t. */
int a20_netns_route_update(struct netns_state *st,
                           const net_route_v4_t *route, int remove,
                           uint32_t flags);
unsigned a20_netns_route_snapshot(struct netns_state *st,
                                  net_route_v4_t *out, unsigned capacity);
int a20_netns_route_query(struct netns_state *st, uint32_t source,
                          uint32_t destination, uint32_t mark,
                          net_route_v4_t *out);

#endif /* A20_NET_NETNS_H */
