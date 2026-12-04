/*
 * Host unit test for the per-network-namespace interface and route state.
 *
 * The production kernel/net/core/netns.c is compiled directly; only the
 * allocator, IRQ save and spinlock contention hook are stubbed.  The test
 * covers the loopback seed, veth/dummy creation, peer/link-state propagation,
 * address/MTU updates, route add/replace/delete, cross-namespace move and
 * teardown detaching a peer.
 */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "net/netns.h"
#include "core/lock.h"

extern long write(int fd, const void *buf, unsigned long count);

uint64_t arch_local_irq_save(void);
uint64_t arch_local_irq_save(void) { return 0; }

void spin_lock_contended(spinlock_t *lock, uintptr_t ra, bool irqs_off,
                         bool contended)
{
    (void)lock; (void)ra; (void)irqs_off; (void)contended;
}

static int g_allocs;
static int g_frees;

void *kmalloc(size_t size)
{
    g_allocs++;
    return calloc(1, size);
}
void *kcalloc(size_t nmemb, size_t size)
{
    g_allocs++;
    return calloc(nmemb, size);
}
void kfree(void *p)
{
    if (p)
        g_frees++;
    free(p);
}

static const a20_netns_iface_view_t *find_view(
    const a20_netns_iface_view_t *views, int n, const char *name)
{
    for (int i = 0; i < n; i++) {
        if (!strcmp(views[i].name, name))
            return &views[i];
    }
    return NULL;
}

static int snapshot_views(struct netns_state *st, a20_netns_iface_view_t *out,
                          int max)
{
    nl_link_out_t links[A20_NETNS_MAX_IFACES];
    int n = a20_netns_snapshot(st, links, max);
    for (int i = 0; i < n; i++) {
        memset(&out[i], 0, sizeof(out[i]));
        out[i].index = links[i].index;
        out[i].flags = links[i].flags;
        out[i].mtu = links[i].mtu;
        out[i].has_ip = links[i].has_ip;
        out[i].has_gw = links[i].has_gw;
        memcpy(out[i].mac, links[i].mac, 6);
        memcpy(out[i].ip, links[i].ip, 4);
        memcpy(out[i].mask, links[i].mask, 4);
        memcpy(out[i].gw, links[i].gw, 4);
        size_t namelen = strlen(links[i].name);
        if (namelen >= sizeof(out[i].name))
            namelen = sizeof(out[i].name) - 1;
        memcpy(out[i].name, links[i].name, namelen);
        out[i].name[namelen] = '\0';
        out[i].kind = links[i].loopback ? A20_NETNS_IF_LOOPBACK : 0;
    }
    return n;
}

static void test_loopback_seed(void)
{
    struct netns_state *a = a20_netns_state_create(100);
    assert(a);
    nl_link_out_t links[2];
    int n = a20_netns_snapshot(a, links, 2);
    assert(n == 1);
    assert(links[0].index == 1);
    assert(links[0].loopback == 1);
    assert(!strcmp(links[0].name, "lo"));
    assert(!(links[0].flags & NLRT_IF_FLAGS_UP));
    assert(links[0].mtu == 65536);
    assert(links[0].has_ip && links[0].ip[0] == 127 && links[0].ip[3] == 1);
    assert(links[0].mask[0] == 255);

    assert(a20_netns_loopback_set_up(a, 1) == 0);
    assert(a20_netns_loopback_up(a) == 1);
    assert(a20_netns_loopback_set_mtu(a, 9000) == 0);
    assert(a20_netns_loopback_mtu(a) == 9000);
    a20_netns_state_destroy(a);
}

static void test_veth_creation_and_link_state(void)
{
    struct netns_state *a = a20_netns_state_create(200);
    assert(a);
    uint32_t v0 = 0, v1 = 0, dummy = 0, none = 0;
    assert(a20_netns_link_add(a, "veth0", A20_NETNS_IF_VETH, "veth1",
                              &v0, &v1) == 0);
    assert(v0 == 2 && v1 == 3);
    assert(a20_netns_link_add(a, "dummy0", A20_NETNS_IF_DUMMY, NULL,
                              &dummy, &none) == 0);
    assert(dummy == 4 && none == 0);

    a20_netns_iface_view_t views[A20_NETNS_MAX_IFACES];
    int n = snapshot_views(a, views, A20_NETNS_MAX_IFACES);
    assert(n == 4);
    const a20_netns_iface_view_t *a0 = find_view(views, n, "veth0");
    const a20_netns_iface_view_t *a1 = find_view(views, n, "veth1");
    assert(a0 && a1);
    assert(a0->mtu == 1500 && a1->mtu == 1500);
    assert(a0->index == 2 && a1->index == 3);

    /* Carrier appears only when both veth halves are administratively up. */
    assert(a20_netns_link_set_flags(a, v0, NLRT_IF_FLAGS_UP,
                                    NLRT_IF_FLAGS_UP) == 0);
    a20_netns_iface_view_t one;
    assert(a20_netns_link_info(a, v0, &one) == 0);
    assert(!(one.flags & NLRT_IF_FLAGS_RUNNING));
    assert(a20_netns_link_set_flags(a, v1, NLRT_IF_FLAGS_UP,
                                    NLRT_IF_FLAGS_UP) == 0);
    assert(a20_netns_link_info(a, v0, &one) == 0);
    assert(one.flags & NLRT_IF_FLAGS_RUNNING);

    /* Deleting either half removes the pair. */
    assert(a20_netns_link_del(a, v1) == 0);
    assert(a20_netns_link_info(a, v0, &one) == -ENODEV);
    assert(a20_netns_link_info(a, v1, &one) == -ENODEV);
    assert(a20_netns_link_info(a, dummy, &one) == 0);
    assert(a20_netns_link_del(a, 1) == -EPERM);
    a20_netns_state_destroy(a);
}

static void test_address_and_route_isolation(void)
{
    struct netns_state *a = a20_netns_state_create(300);
    struct netns_state *b = a20_netns_state_create(301);
    assert(a && b);
    uint32_t v0 = 0, v1 = 0;
    assert(a20_netns_link_add(a, "veth0", A20_NETNS_IF_VETH, "veth1",
                              &v0, &v1) == 0);
    uint8_t ip[4] = {10, 42, 0, 1};
    uint8_t mask[4] = {255, 255, 255, 0};
    uint8_t got[4] = {0};
    assert(a20_netns_link_set_addr(a, v0, ip, mask, NULL) == 0);
    assert(a20_netns_link_get_addr(a, v0, got, NULL, NULL) == 0);
    assert(!memcmp(got, ip, 4));

    net_route_v4_t r;
    memset(&r, 0, sizeof(r));
    memcpy(&r.destination, "\x0a\x2a\x00\x00", 4); /* 10.42.0.0 wire bytes */
    r.ifindex = v0;
    r.table = 254;
    r.metric = 10;
    r.prefix = 24;
    assert(a20_netns_route_update(a, &r, 0, 0) == 0);
    net_route_v4_t out;
    /* The FIB uses byte-wise prefixes, so query with the actual wire bytes. */
    uint32_t dst;
    memcpy(&dst, "\x0a\x2a\x00\x09", 4);
    assert(a20_netns_route_query(a, 0, dst, 0, &out) == 1);
    assert(out.ifindex == v0 && out.table == 254 && out.prefix == 24);
    assert(a20_netns_route_update(a, &r, 0, 0) == -EEXIST);
    assert(a20_netns_route_update(a, &r, 1, 0) == 0);
    assert(a20_netns_route_snapshot(a, &out, 1) == 0);

    /* Same ifindex in another namespace is not a valid route target. */
    assert(a20_netns_route_update(b, &r, 0, 0) == -ENODEV);

    assert(a20_netns_link_set_flags(a, v0, NLRT_IF_FLAGS_UP,
                                    NLRT_IF_FLAGS_UP) == 0);
    assert(a20_netns_link_set_flags(a, v1, NLRT_IF_FLAGS_UP,
                                    NLRT_IF_FLAGS_UP) == 0);

    /* A route on the endpoint that moves is removed from the source FIB. */
    assert(a20_netns_route_update(a, &r, 0, 0) == 0);
    net_route_v4_t r2 = r;
    memcpy(&r2.destination, "\x0a\x2b\x00\x00", 4); /* 10.43.0.0 */
    r2.ifindex = v1;
    assert(a20_netns_route_update(a, &r2, 0, 0) == 0);
    net_route_v4_t routes[4];
    assert(a20_netns_route_snapshot(a, routes, 4) == 2);

    /* Move veth1, then delete veth0: the peer in @b is detached too. */
    uint32_t moved = 0;
    assert(a20_netns_link_move(a, v1, b, &moved) == 0);
    a20_netns_iface_view_t view;
    assert(a20_netns_link_info(b, moved, &view) == 0);
    assert(!strcmp(view.name, "veth1"));
    assert(a20_netns_link_info(a, v1, &view) == -ENODEV);
    assert(a20_netns_route_snapshot(a, routes, 4) == 1);
    assert(a20_netns_route_snapshot(b, routes, 4) == 0);

    /* Carrier follows the peer across namespaces. */
    assert(a20_netns_link_info(a, v0, &view) == 0);
    assert(view.flags & NLRT_IF_FLAGS_RUNNING);
    assert(a20_netns_link_set_flags(b, moved, 0, NLRT_IF_FLAGS_UP) == 0);
    assert(a20_netns_link_info(a, v0, &view) == 0);
    assert(!(view.flags & NLRT_IF_FLAGS_RUNNING));

    assert(a20_netns_link_del(a, v0) == 0);
    assert(a20_netns_link_info(b, moved, &view) == -ENODEV);

    a20_netns_state_destroy(a);
    a20_netns_state_destroy(b);
}

static void test_route_cleanup_on_link_delete(void)
{
    struct netns_state *a = a20_netns_state_create(400);
    assert(a);
    uint32_t d = 0, peer = 0;
    assert(a20_netns_link_add(a, "dummy0", A20_NETNS_IF_DUMMY, NULL,
                              &d, &peer) == 0);
    net_route_v4_t r;
    memset(&r, 0, sizeof(r));
    r.ifindex = d;
    r.table = 254;
    r.prefix = 0;
    assert(a20_netns_route_update(a, &r, 0, 0) == 0);
    net_route_v4_t out;
    assert(a20_netns_route_snapshot(a, &out, 1) == 1);
    assert(a20_netns_link_del(a, d) == 0);
    assert(a20_netns_route_snapshot(a, &out, 1) == 0);
    a20_netns_state_destroy(a);
}

static void test_route_metric_identity(void)
{
    struct netns_state *a = a20_netns_state_create(450);
    assert(a);
    uint32_t d = 0, peer = 0;
    assert(a20_netns_link_add(a, "dummy0", A20_NETNS_IF_DUMMY, NULL,
                              &d, &peer) == 0);
    net_route_v4_t r;
    memset(&r, 0, sizeof(r));
    r.ifindex = d;
    r.table = 254;
    r.prefix = 0;
    r.metric = 10;
    assert(a20_netns_route_update(a, &r, 0, 0) == 0);
    net_route_v4_t r2 = r;
    r2.metric = 20;
    assert(a20_netns_route_update(a, &r2, 0, 0) == 0);
    net_route_v4_t routes[4];
    assert(a20_netns_route_snapshot(a, routes, 4) == 2);
    /* A delete without MATCH_METRIC addresses the destination, not one
     * metric; a metric-qualified delete only removes the named entry. */
    uint32_t match = NET_ROUTE_MATCH_METRIC;
    assert(a20_netns_route_update(a, &r, 1, match) == 0);
    assert(a20_netns_route_snapshot(a, routes, 4) == 1);
    assert(routes[0].metric == 20);
    assert(a20_netns_route_update(a, &r2, 1, match) == 0);
    assert(a20_netns_route_snapshot(a, routes, 4) == 0);
    a20_netns_state_destroy(a);
}

static void test_rejects_bad_names_and_kinds(void)
{
    struct netns_state *a = a20_netns_state_create(500);
    assert(a);
    uint32_t i = 0, p = 0;
    assert(a20_netns_link_add(a, "", A20_NETNS_IF_DUMMY, NULL, &i, &p) == -EINVAL);
    assert(a20_netns_link_add(a, "lo", A20_NETNS_IF_DUMMY, NULL, &i, &p) == -EEXIST);
    char long_name[32];
    memset(long_name, 'x', sizeof(long_name));
    long_name[sizeof(long_name) - 1] = 0;
    assert(a20_netns_link_add(a, long_name, A20_NETNS_IF_DUMMY, NULL,
                              &i, &p) == -EINVAL);
    assert(a20_netns_link_add(a, "x0", A20_NETNS_IF_LOOPBACK, NULL,
                              &i, &p) == -EOPNOTSUPP);
    assert(a20_netns_link_add(a, "v0", A20_NETNS_IF_VETH, NULL,
                              &i, &p) == -EINVAL);
    a20_netns_state_destroy(a);
}

int main(void)
{
    test_loopback_seed();
    test_veth_creation_and_link_state();
    test_address_and_route_isolation();
    test_route_cleanup_on_link_delete();
    test_route_metric_identity();
    test_rejects_bad_names_and_kinds();
    assert(g_allocs == g_frees);
    static const char msg[] = "NETNS_HOST: PASS\n";
    (void)write(1, msg, sizeof(msg) - 1);
    return 0;
}
