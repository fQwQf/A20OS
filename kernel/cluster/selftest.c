/*
 * Cluster subsystem self-check (docs/zh/cluster/03-kernel-impl.md §5 step 6).
 *
 * Boot-gated with "clxselftest=1" on the kernel command line (bootargs
 * convention, same as CHTRACE_BOOTARG): a20_clx_core_init() spawns the
 * check thread, which drives the WA1 acceptance list against the internal
 * API on one kernel with a virtual node B:
 *
 *   1. A/B echo round trip       send(ep_A) -> CALL -> export -> server
 *                                -> CALL_REPLY -> recv(ep_A)
 *   1a. deadline cleared         a completed CALL zeroes the proxy's
 *                                deadline cache; a scan leaves it alive
 *   1b. connect(self)            inbound CALL dispatches to the export
 *                                table, never to the local proxy demux
 *   1c. link_status              LOCAL (all-zero) aggregates every link;
 *                                routed node UP; unknown UNREACHABLE
 *   1d. export REPLACE           same-name export retired, fresh slot
 *   1d2. REPLACE vs old worker   old server handle released AFTER the
 *         exit                   replace: the parked old worker's exit
 *                                must not clear the new export's peer;
 *                                a remote CALL on the new slot gets a
 *                                normal REPLY, not REMOTE_CLOSED
 *   1e. connect(LOCAL)           fresh pair + handle-carrying connect
 *                                request; decoupled from the remote
 *                                reply path
 *   2. handle rejection          typed-channel refusal on the proxy pair
 *                                (raw TYPE_MISMATCH here; the ABI layer
 *                                maps it to A20_ERR_CLUSTER_UNSUPPORTED)
 *   3. in-flight over-limit      cap refuses with -A20_ERR_NO_SPACE
 *   3a. CLOSE encodes            empty-payload frames are legal on the
 *                                wire (payload == NULL, len == 0)
 *   3b. CLOSE export branch      handle release -> CLOSE(dst_slot) on the
 *                                wire -> export drops pending pairings
 *   3c. CLOSE proxy branch       remote CLOSE tears the proxy down; the
 *                                caller wakes like a local peer close
 *   4. remote CLOSE teardown     server endpoint released -> injection
 *                                fails -> ERROR(REMOTE_CLOSED) -> both-half
 *                                peer_shutdown -> caller wakes CANCELED
 *   5. deadline scan             an expired in-flight txid tears the proxy
 *                                down (the 30 s deadline itself is not
 *                                waited out)
 *
 * Every case prints "[CLX-TEST] <name>: PASS/FAIL"; the summary line is
 * "clx-selftest: <n>/<total>".
 */
#include "cluster/clx_internal.h"
#include "cluster/loopback.h"

#include "core/bootargs.h"
#include "core/klog.h"
#include "core/string.h"
#include "core/timer.h"
#include "mm/slab.h"
#include "proc/proc.h"

static int g_st_pass, g_st_total;

static void st_report(const char *name, int ok) {
    g_st_total++;
    if (ok)
        g_st_pass++;
    printf("[CLX-TEST] %s: %s\n", name, ok ? "PASS" : "FAIL");
}

/* Virtual identities; hashes are pinned in tools/cluster-ref/MANIFEST.json. */
static const a20_node_id_t st_node_a = {{0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
                                         0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c,
                                         0x0d, 0x0e, 0x0f, 0x10}};
static const a20_node_id_t st_node_b = {{0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6,
                                         0xa7, 0xa8, 0xa9, 0xaa, 0xab, 0xac,
                                         0xad, 0xae, 0xaf, 0xb0}};
static const uint8_t st_nh_b[4] = {0x02, 0, 0, 0};

/* ---- server side: the exported echo endpoint ------------------------------- */

static a20_channel_ep_t *st_server_ep; /* ep_S, owned by the server */
static volatile int st_server_done;
static volatile int st_server_should_close;

/* Per-connection echo threads (01-abi 落地状态 #10): a LOCAL connect shows
 * up on the exported endpoint as a zero-length message carrying one
 * A20_OBJ_CHANNEL_ENDPOINT handle; the server serves that connection on
 * the received endpoint, decoupled from the remote reply path.  proc_alloc
 * entries take no argument, so the endpoint passes through a spawn slot. */
#define ST_CONN_SLOTS 4
static a20_channel_ep_t *st_conn_spawn[ST_CONN_SLOTS];
static spinlock_t st_conn_spawn_lock = SPINLOCK_INIT;

static void st_conn_thread(void) {
    a20_channel_ep_t *ep = NULL;
    uint8_t buf[256];

    uint64_t flags = spin_lock_irqsave(&st_conn_spawn_lock);
    for (int i = 0; i < ST_CONN_SLOTS; i++) {
        if (st_conn_spawn[i]) {
            ep = st_conn_spawn[i];
            st_conn_spawn[i] = NULL;
            break;
        }
    }
    spin_unlock_irqrestore(&st_conn_spawn_lock, flags);
    if (!ep)
        return;
    proc_set_name(proc_current(), "clx-st-conn");

    for (;;) {
        uint32_t len = 0, handles = 0;
        int64_t r = a20_channel_recv_begin(ep, 0, &len, &handles);
        if (r < 0)
            break; /* caller went away */
        if (len > sizeof(buf) || handles) {
            a20_channel_recv_abort(ep);
            break;
        }
        uint32_t got = len;
        r = a20_channel_recv_finish(ep, buf, &got, NULL, &handles);
        if (r < 0)
            break;
        if (a20_channel_send(ep, buf, got, NULL, 0, NULL, 0) < 0)
            break;
    }
    a20_channel_ep_release(ep);
}

static int st_conn_queue(a20_channel_ep_t *ep) {
    uint64_t flags = spin_lock_irqsave(&st_conn_spawn_lock);
    for (int i = 0; i < ST_CONN_SLOTS; i++) {
        if (!st_conn_spawn[i]) {
            st_conn_spawn[i] = ep;
            spin_unlock_irqrestore(&st_conn_spawn_lock, flags);
            if (proc_alloc(st_conn_thread) >= 0)
                return 0;
            flags = spin_lock_irqsave(&st_conn_spawn_lock);
            st_conn_spawn[i] = NULL;
            spin_unlock_irqrestore(&st_conn_spawn_lock, flags);
            return -1;
        }
    }
    spin_unlock_irqrestore(&st_conn_spawn_lock, flags);
    return -1;
}

static void st_server_thread(void) {
    proc_set_name(proc_current(), "clx-st-srv");
    uint8_t *buf = kmalloc(2048);

    for (;;) {
        uint32_t len = 0, handles = 0;
        a20_ch_handle_info_t hinfo[1];
        /* Blocking recv on the server endpoint (03-§1: an ordinary
         * endpoint; requests were injected through its peer). */
        int64_t r = a20_channel_recv_begin(st_server_ep, 0, &len, &handles);
        if (r < 0)
            break; /* closed: stop serving */
        if (!buf || len > 2048 || handles > 1) {
            a20_channel_recv_abort(st_server_ep);
            break;
        }
        uint32_t got = len;
        uint32_t hcount = 1;
        r = a20_channel_recv_finish(st_server_ep, buf, &got, hinfo, &hcount);
        if (r < 0)
            break;
        if (hcount == 1) {
            /* LOCAL connect request (01-abi 落地状态 #10): the received
             * endpoint is a fresh connection -- serve it on its own
             * thread.  The handle reference moves to the conn thread. */
            if (hinfo[0].type != A20_OBJ_CHANNEL_ENDPOINT ||
                st_conn_queue((a20_channel_ep_t *)hinfo[0].object) < 0)
                a20_channel_ep_release((a20_channel_ep_t *)hinfo[0].object);
            continue;
        }
        /* Echo service: same bytes back.  With should_close armed the
         * check thread wants this to be the LAST exchange: echo it, then
         * release the endpoint so the export revokes and the remote
         * caller sees the CLOSE path. */
        (void)a20_channel_send(st_server_ep, buf, got, NULL, 0, NULL, 0);
        if (st_server_should_close)
            break;
    }
    /* Server "exits": release ep_S.  The export revokes on the next
     * failed injection; its reply worker sees the peer close and exits. */
    a20_channel_ep_release(st_server_ep);
    st_server_ep = NULL;
    st_server_done = 1;
    if (buf)
        kfree(buf);
}

/* ---- check thread ----------------------------------------------------------- */

static void st_sleep_ms(uint32_t ms) {
    proc_sleep_until(timer_get_ticks() + MS_TO_TICKS(ms));
}

static int st_echo_roundtrip(a20_channel_ep_t *ep, const char *req, uint32_t len, uint32_t wait_ms) {
    uint8_t rbuf[64];
    uint32_t rlen = (uint32_t)sizeof(rbuf);
    if (a20_channel_send(ep, req, len, NULL, 0, NULL, 0) != 0)
        return 0;
    st_sleep_ms(wait_ms);
    return a20_channel_recv(ep, rbuf, &rlen, NULL, NULL, NULL, 0) == 0 &&
           rlen == len && memcmp(rbuf, req, len) == 0;
}

static void st_test_routes(void) {
    st_report("set_self", a20_clx_self_set(&st_node_a, 0) == 0);
    st_report("set_self twice -> EXISTS", a20_clx_self_set(&st_node_a, 0) == -A20_ERR_EXISTS);
    st_report("route_add B", a20_clx_route_add(&st_node_b, A20_CLX_TRANSPORT_LOOPBACK, st_nh_b, 4, 0) == 0);
    st_report("route_add B twice -> EXISTS",
              a20_clx_route_add(&st_node_b, A20_CLX_TRANSPORT_LOOPBACK, st_nh_b, 4, 0) == -A20_ERR_EXISTS);
    uint32_t tid = 0xdead, nh_len = 0;
    uint8_t nh[16];
    a20_node_id_t unknown = {{0xee, 0xee, 0xee, 0xee, 0xee, 0xee, 0xee, 0xee,
                              0xee, 0xee, 0xee, 0xee, 0xee, 0xee, 0xee, 0xee}};
    st_report("route lookup B",
              a20_clx_route_lookup(&st_node_b, &tid, nh, &nh_len) == 0 && tid == A20_CLX_TRANSPORT_LOOPBACK);
    st_report("route lookup unknown -> UNREACHABLE",
              a20_clx_route_lookup(&unknown, &tid, nh, &nh_len) == -A20_ERR_NODE_UNREACHABLE);
    st_report("route lookup self -> loopback",
              a20_clx_route_lookup(&st_node_a, &tid, nh, &nh_len) == 0 && tid == A20_CLX_TRANSPORT_LOOPBACK);

    a20_node_id_t c1 = {{0xc6, 0xb0, 0x25, 0xcd, 0xda, 0x92, 0x17, 0x04,
                         0xaf, 0xa4, 0x5e, 0xb1, 0x82, 0x2b, 0xc1, 0x06}};
    a20_node_id_t c2 = {{0x8b, 0xce, 0x6c, 0xa6, 0xe8, 0x3c, 0x7e, 0x93,
                         0x0e, 0xd4, 0xec, 0x9b, 0xd7, 0x15, 0x20, 0xf6}};
    uint8_t nh1[4] = {10, 0, 0, 0}, nh2[4] = {11, 0, 0, 0}, old_nh[16];
    int first = a20_clx_route_add(&c1, A20_CLX_TRANSPORT_LOOPBACK, nh1, 4, 0);
    int second = a20_clx_route_add(&c2, A20_CLX_TRANSPORT_LOOPBACK, nh2, 4, 0);
    st_report("node hash collision rejected",
              a20_clx_node_hash(&c1) == a20_clx_node_hash(&c2) && first == 0 && second == -A20_ERR_EXISTS);
    if (!first) a20_clx_route_del(&c1);
    st_report("null route identity rejected",
              a20_clx_route_add(NULL, A20_CLX_TRANSPORT_LOOPBACK, nh1, 4, 0) == -A20_ERR_INVALID_ARGUMENT);
    uint32_t length = 0;
    int bad = a20_clx_route_replace(&st_node_b, A20_CLX_TRANSPORT_LOOPBACK, nh1, 3, 0);
    st_report("failed route replacement preserves old route",
              bad == -A20_ERR_INVALID_ARGUMENT &&
                  a20_clx_route_lookup(&st_node_b, &tid, old_nh, &length) == 0 &&
                  length == 4 && memcmp(old_nh, st_nh_b, 4) == 0);
}

static void st_test_basic_rpc_and_links(a20_channel_ep_t *ep_a, uint32_t slot) {
    st_report("A/B echo round trip", st_echo_roundtrip(ep_a, "ping-echo", 10, 50));

    uint64_t flags = spin_lock_irqsave(&g_clx_lock);
    a20_clx_proxy_t *p = a20_clx_proxy_by_node_slot(a20_clx_node_hash(&st_node_b), slot);
    int cleared = p && p->inflight_count == 0 && p->deadline_tick == 0;
    spin_unlock_irqrestore(&g_clx_lock, flags);
    a20_clx_deadline_scan();
    st_sleep_ms(20);
    flags = spin_lock_irqsave(&g_clx_lock);
    p = a20_clx_proxy_by_node_slot(a20_clx_node_hash(&st_node_b), slot);
    int alive = p && p->in_use;
    spin_unlock_irqrestore(&g_clx_lock, flags);
    st_report("CALL done -> deadline cleared, scan keeps proxy", cleared && alive);

    int err3 = 0;
    a20_channel_ep_t *ep_self = a20_clx_proxy_create(&st_node_a, slot, 0, &err3);
    int self_ok = ep_self && st_echo_roundtrip(ep_self, "self-call", 9, 50);
    int self_alive = 0;
    if (ep_self) {
        flags = spin_lock_irqsave(&g_clx_lock);
        p = a20_clx_proxy_by_node_slot(a20_clx_node_hash(&st_node_a), slot);
        self_alive = p && p->in_use;
        spin_unlock_irqrestore(&g_clx_lock, flags);
    }
    st_report("connect(self) inbound CALL stays on export path", ep_self && self_ok && self_alive);
    if (ep_self) { a20_channel_ep_release(ep_self); st_sleep_ms(50); }

    a20_node_id_t local = {{0}};
    a20_node_id_t unknown = {{0x77, 0x77, 0x77, 0x77, 0x77, 0x77, 0x77, 0x77,
                              0x77, 0x77, 0x77, 0x77, 0x77, 0x77, 0x77, 0x77}};
    uint32_t lst = 0, lrtt = 0, bst = 0, brtt = 0, ust = 0, urtt = 0;
    uint64_t ltx = 0, lrx = 0, ltd = 0, lrd = 0, lrt = 0, llh = 0;
    uint64_t btx = 0, brx = 0, btd = 0, brd = 0, brt = 0, blh = 0;
    uint64_t utx = 0, urx = 0, utd = 0, urd = 0, urt = 0, ulh = 0;
    int64_t r_loc = a20_clx_link_status_fill(&local, &lst, &lrtt, &ltx, &lrx, &ltd, &lrd, &lrt, &llh);
    int64_t r_b = a20_clx_link_status_fill(&st_node_b, &bst, &brtt, &btx, &brx, &btd, &brd, &brt, &blh);
    int64_t r_unk = a20_clx_link_status_fill(&unknown, &ust, &urtt, &utx, &urx, &utd, &urd, &urt, &ulh);
    st_report("link_status LOCAL aggregates / B UP / unknown UNREACH",
              r_loc == 0 && ltx > 0 && lrx > 0 && lst == A20_CLX_LINK_UP &&
                  r_b == 0 && bst == A20_CLX_LINK_UP && btx > 0 &&
                  r_unk == -A20_ERR_NODE_UNREACHABLE);
}

static void st_test_export_replace_retire(void) {
    uint32_t slot_r1 = 0, slot_r2 = 0, slot_r3 = 0;
    a20_channel_ep_t *ep_r1 = a20_channel_create(8, NULL);
    a20_channel_ep_t *ep_r2 = a20_channel_create(8, NULL);
    a20_channel_ep_t *ep_r3 = a20_channel_create(8, NULL);
    int64_t er1 = ep_r1 ? a20_clx_export_register_owned(ep_r1, "repl-svc", 8, 0, &slot_r1) : -1;
    int64_t er2 = ep_r2 ? a20_clx_export_register_owned(ep_r2, "repl-svc", 8, 0, &slot_r2) : -1;
    int64_t er3 = ep_r3 ? a20_clx_export_register_owned(ep_r3, "repl-svc", 8, A20_EXPORT_REPLACE, &slot_r3) : -1;
    uint64_t flags = spin_lock_irqsave(&g_clx_lock);
    a20_clx_export_t *ex_name = a20_clx_export_by_name("repl-svc", 8);
    int swapped = !a20_clx_export_by_slot(slot_r1) && ex_name && ex_name->slot == slot_r3;
    spin_unlock_irqrestore(&g_clx_lock, flags);
    st_report("export REPLACE retires same-name export",
              er1 > 0 && er2 == -A20_ERR_EXISTS && er3 > 0 && slot_r3 != slot_r1 && swapped);
    if (ep_r1) a20_channel_ep_release(ep_r1);
    if (ep_r2) a20_channel_ep_release(ep_r2);
    if (ep_r3) a20_channel_ep_release(ep_r3);
}

static void st_test_export_replace(void) {
    st_test_export_replace_retire();
    uint32_t slot_w1 = 0, slot_w2 = 0;
    a20_channel_ep_t *ep_w1 = a20_channel_create(8, NULL);
    int64_t ew1 = ep_w1 ? a20_clx_export_register_owned(ep_w1, "repl-race", 9, 0, &slot_w1) : -1;
    st_sleep_ms(50);
    a20_channel_ep_t *ep_w2 = a20_channel_create(8, NULL);
    int64_t ew2 = ep_w2 ? a20_clx_export_register_owned(ep_w2, "repl-race", 9, A20_EXPORT_REPLACE, &slot_w2) : -1;
    if (ep_w1) a20_channel_ep_release(ep_w1);
    st_sleep_ms(100);
    uint64_t flags = spin_lock_irqsave(&g_clx_lock);
    a20_clx_export_t *ex_w = a20_clx_export_by_slot(slot_w2);
    int peer_ok = ex_w && ex_w->in_use && ex_w->peer;
    spin_unlock_irqrestore(&g_clx_lock, flags);
    int served = ep_w2 && st_conn_queue(ep_w2) == 0;
    int err7 = 0;
    a20_channel_ep_t *ep_c = served ? a20_clx_proxy_create(&st_node_b, slot_w2, 0, &err7) : NULL;
    int call_ok = ep_c && st_echo_roundtrip(ep_c, "race-probe", 10, 100);
    st_report("REPLACE survives old server-handle release",
              ew1 > 0 && ew2 > 0 && slot_w2 != slot_w1 && peer_ok && served && call_ok);
    if (ep_c) a20_channel_ep_release(ep_c);
    flags = spin_lock_irqsave(&g_clx_lock);
    a20_clx_export_t *ex_w2 = a20_clx_export_by_slot(slot_w2);
    spin_unlock_irqrestore(&g_clx_lock, flags);
    if (ex_w2) a20_clx_export_revoke(ex_w2, 0);
    if (served) {
        a20_channel_ep_t *wpeer = a20_channel_ep_peer_ref(ep_w2);
        if (wpeer) { a20_channel_ep_peer_shutdown(wpeer); a20_channel_ep_release(wpeer); }
    } else if (ep_w2) {
        a20_channel_ep_release(ep_w2);
    }
    st_sleep_ms(50);
}

static void st_test_local_and_limits(a20_channel_ep_t *ep_a, uint32_t slot) {
    a20_channel_ep_t *ep_l = NULL;
    int lr = a20_clx_export_connect_local(0, "echo", 4, 0, &ep_l);
    int local_ok = 0, remote_ok = 0;
    if (lr == 0 && ep_l) {
        st_sleep_ms(50);
        local_ok = st_echo_roundtrip(ep_l, "local-echo", 10, 50);
        remote_ok = st_echo_roundtrip(ep_a, "remote-after-local", 18, 50);
    }
    st_report("LOCAL connect decoupled from remote reply path", lr == 0 && local_ok && remote_ok);
    if (ep_l) a20_channel_ep_release(ep_l);

    a20_ch_handle_info_t hi;
    memset(&hi, 0, sizeof(hi));
    hi.type = 1;
    st_report("handle rejection",
              a20_channel_send(ep_a, "x", 1, &hi, 1, NULL, 0) == -A20_ERR_TYPE_MISMATCH);

    uint64_t flags = spin_lock_irqsave(&g_clx_lock);
    a20_clx_proxy_t *p = a20_clx_proxy_by_node_slot(a20_clx_node_hash(&st_node_b), slot);
    int full_ok = 0;
    if (p) {
        int filled = 0;
        while (a20_clx_proxy_inflight_add(p, 0x1000u + (uint32_t)filled, timer_get_ticks() + 1000) == 0)
            filled++;
        full_ok = (filled == (int)p->inflight_cap);
        for (uint32_t j = 0; j < p->inflight_cap; j++) p->inflight[j].deadline_tick = 0;
        p->inflight_count = 0;
        p->deadline_tick = 0;
    }
    spin_unlock_irqrestore(&g_clx_lock, flags);
    st_report("inflight over-limit -> NO_SPACE", full_ok);

    int full_err = 0;
    a20_channel_ep_t *full_ep = a20_clx_proxy_create(&st_node_b, 0x7ffffffeu, 0, &full_err);
    flags = spin_lock_irqsave(&g_clx_lock);
    p = a20_clx_proxy_by_node_slot(a20_clx_node_hash(&st_node_b), 0x7ffffffeu);
    if (p) {
        for (uint32_t i = 0; i < p->inflight_cap; i++)
            a20_clx_proxy_inflight_add(p, 0x6000u + i, timer_get_ticks() + MS_TO_TICKS(CLX_CALL_DEADLINE_MS));
    }
    spin_unlock_irqrestore(&g_clx_lock, flags);
    full_ok = full_ep && a20_channel_send(full_ep, "full", 4, NULL, 0, NULL, 0) == 0;
    int64_t result = 0;
    for (uint32_t i = 0; full_ok && i < 100; i++) {
        uint8_t data;
        uint32_t length = 1;
        result = a20_channel_recv(full_ep, &data, &length, NULL, NULL, NULL, A20_MSG_NONBLOCK);
        if (result == -A20_ERR_CANCELED) break;
        st_sleep_ms(10);
    }
    st_report("inflight exhaustion completes caller", full_ok && result == -A20_ERR_CANCELED);
    if (full_ep) a20_channel_ep_release(full_ep);
}

static void st_test_close_and_teardown(a20_channel_ep_t *ep_a, uint32_t slot) {
    uint8_t fbuf[A20_CLX_HDR_LEN + A20_CLX_CRC_LEN], rbuf[64];
    uint32_t rlen;
    a20_frame_hdr_t fh = {0}, fd;
    const uint8_t *fpl = NULL;
    fh.ver = (uint8_t)A20_CLX_WIRE_VER;
    fh.type = A20_CLX_TYPE_CLOSE;
    fh.src_hash = a20_clx_node_hash(&st_node_a);
    fh.dst_hash = a20_clx_node_hash(&st_node_b);
    fh.dst_slot = slot;
    fh.ttl = A20_CLX_TTL_DEFAULT;
    fh.csum_kind = A20_CLX_CSUM_CCITT;
    int fn = a20_frame_encode(fbuf, sizeof(fbuf), 65536, &fh, NULL);
    st_report("CLOSE frame encodes with NULL payload",
              fn == (int)sizeof(fbuf) && a20_frame_decode(fbuf, (uint32_t)fn, 65536, &fd, &fpl) == A20_FRAME_OK &&
                  fd.type == A20_CLX_TYPE_CLOSE && fd.payload_len == 0);

    uint64_t flags = spin_lock_irqsave(&g_clx_lock);
    a20_clx_export_t *ex = a20_clx_export_by_slot(slot);
    int armed = ex && a20_clx_export_push_pending(ex, &st_node_b, 0x7777u, a20_clx_node_hash(&st_node_b)) == 0;
    spin_unlock_irqrestore(&g_clx_lock, flags);
    int err4 = 0;
    a20_channel_ep_t *ep_x = a20_clx_proxy_create(&st_node_b, slot, 0, &err4);
    if (ep_x) { st_sleep_ms(20); a20_channel_ep_release(ep_x); }
    st_sleep_ms(100);
    flags = spin_lock_irqsave(&g_clx_lock);
    ex = a20_clx_export_by_slot(slot);
    int preserved = armed && ex && ex->pending_count == 1;
    if (ex) { ex->pending_head = 0; ex->pending_count = 0; }
    spin_unlock_irqrestore(&g_clx_lock, flags);
    st_report("caller CLOSE preserves unrelated pending", ep_x != NULL && preserved);

    int err5 = 0;
    a20_channel_ep_t *ep_z = a20_clx_proxy_create(&st_node_b, 77, 0, &err5);
    if (ep_z) {
        fh.src_hash = a20_clx_node_hash(&st_node_b);
        fh.dst_hash = a20_clx_node_hash(&st_node_a);
        fh.dst_slot = 77;
        fn = a20_frame_encode(fbuf, sizeof(fbuf), 65536, &fh, NULL);
        if (fn > 0) a20_clx_rx_frame(A20_CLX_TRANSPORT_LOOPBACK, st_nh_b, 4, fbuf, (uint32_t)fn);
        st_sleep_ms(100);
        flags = spin_lock_irqsave(&g_clx_lock);
        a20_clx_proxy_t *pz = a20_clx_proxy_by_node_slot(a20_clx_node_hash(&st_node_b), 77);
        int gone = !pz || !pz->in_use;
        spin_unlock_irqrestore(&g_clx_lock, flags);
        rlen = (uint32_t)sizeof(rbuf);
        st_report("CLOSE rx tears proxy down (proxy branch)",
                  fn > 0 && gone && a20_channel_recv(ep_z, rbuf, &rlen, NULL, NULL, NULL, 0) == -A20_ERR_CANCELED);
        a20_channel_ep_release(ep_z);
    } else {
        st_report("CLOSE rx tears proxy down (proxy branch)", 0);
    }

    st_server_should_close = 1;
    (void)a20_channel_send(ep_a, "last", 4, NULL, 0, NULL, 0);
    st_sleep_ms(100);
    rlen = (uint32_t)sizeof(rbuf);
    (void)a20_channel_recv(ep_a, rbuf, &rlen, NULL, NULL, NULL, 0);
    st_sleep_ms(100);
    int64_t cr = a20_channel_send(ep_a, "after-close", 11, NULL, 0, NULL, 0);
    st_sleep_ms(100);
    rlen = (uint32_t)sizeof(rbuf);
    st_report("remote CLOSE -> peer-closed wakeup",
              cr == 0 && a20_channel_recv(ep_a, rbuf, &rlen, NULL, NULL, NULL, 0) == -A20_ERR_CANCELED);

    int err2 = 0;
    a20_channel_ep_t *ep_a2 = a20_clx_proxy_create(&st_node_b, 0, 0, &err2);
    if (ep_a2) {
        flags = spin_lock_irqsave(&g_clx_lock);
        a20_clx_proxy_t *p = a20_clx_proxy_by_node_slot(a20_clx_node_hash(&st_node_b), 0);
        int armed2 = p && a20_clx_proxy_inflight_add(p, 0xBEEFu, timer_get_ticks() - 1) == 0;
        spin_unlock_irqrestore(&g_clx_lock, flags);
        a20_clx_deadline_scan();
        st_sleep_ms(20);
        flags = spin_lock_irqsave(&g_clx_lock);
        a20_clx_proxy_t *p2 = a20_clx_proxy_by_node_slot(a20_clx_node_hash(&st_node_b), 0);
        int gone = armed2 && (!p2 || !p2->in_use);
        spin_unlock_irqrestore(&g_clx_lock, flags);
        st_report("deadline scan teardown", gone);
        a20_channel_ep_release(ep_a2);
    } else {
        st_report("deadline scan teardown", 0);
    }

    int del_err = 0;
    a20_channel_ep_t *routed_ep = a20_clx_proxy_create(&st_node_b, slot, 0, &del_err);
    int deleted = a20_clx_route_del(&st_node_b);
    uint8_t data;
    uint32_t length = 1;
    int64_t res = routed_ep ? a20_channel_recv(routed_ep, &data, &length, NULL, NULL, NULL, A20_MSG_NONBLOCK) : 0;
    st_report("route removal cancels old proxies", deleted == 0 && res == -A20_ERR_CANCELED);
    if (routed_ep) a20_channel_ep_release(routed_ep);
}

static void st_check_thread(void) {
    proc_set_name(proc_current(), "clx-selftest");
    if (a20_clx_core_init() < 0) {
        printf("[CLX-TEST] core init failed\n");
        return;
    }
    st_sleep_ms(200);
    st_test_routes();

    a20_channel_ep_t *ep_s = a20_channel_create(8, NULL);
    uint32_t slot = 0;
    int64_t er = ep_s ? a20_clx_export_register_owned(ep_s, "echo", 4, 0, &slot) : -1;
    st_report("export register", er > 0);
    st_server_ep = ep_s;
    st_report("server thread", proc_alloc(st_server_thread) >= 0);

    int err = 0;
    a20_channel_ep_t *ep_a = a20_clx_proxy_create(&st_node_b, slot, 0, &err);
    st_report("proxy create", ep_a != NULL);
    if (ep_a) {
        st_test_basic_rpc_and_links(ep_a, slot);
        st_test_export_replace();
        st_test_local_and_limits(ep_a, slot);
        st_test_close_and_teardown(ep_a, slot);
        a20_channel_ep_release(ep_a);
    }

    for (int i = 0; i < 100 && !st_server_done; i++)
        st_sleep_ms(10);
    printf("[CLX-TEST] clx-selftest: %d/%d checks passed\n", g_st_pass, g_st_total);
}

/* ---- boot hook ------------------------------------------------------------------ */

void a20_clx_selftest_boot(void) {
    extern void a20_clx_udp_selftest_boot(void);
    a20_clx_udp_selftest_boot();
    const char *args = bootargs_get();

    if (!args || !strstr(args, "clxselftest=1"))
        return;
    if (proc_alloc(st_check_thread) < 0)
        printf("[CLX-TEST] failed to spawn check thread\n");
}
