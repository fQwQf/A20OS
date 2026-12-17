#include "net/socket/socket_internal.h"
#include "core/errno.h"
#include "net/socket_side.h"
#include "fs/file.h"
#include "mm/objcache.h"
#include "mm/slab.h"
#include "core/string.h"
#include "core/timer.h"
#include "proc/proc.h"
#include "core/stdio.h"

_Static_assert(__builtin_offsetof(net_msg_t, next) == 0,
               "Rust socket queue ABI: net_msg.next must be first");
_Static_assert(__builtin_offsetof(net_msg_t, len) == sizeof(void *),
               "Rust socket queue ABI: net_msg.len offset mismatch");
_Static_assert(__builtin_offsetof(net_msg_t, off) ==
               sizeof(void *) + sizeof(size_t),
               "Rust socket queue ABI: net_msg.off offset mismatch");
_Static_assert(sizeof(net_msg_t) < 2048,
               "net_msg_t must stay within SLAB_MAX_OBJ");
#ifdef CONFIG_LINUX_SCM_RIGHTS_RUST
#include "abi/linux/scm_rights.h"
#endif

static obj_cache_t g_net_msg_cache = OBJ_CACHE_INIT("net_msg", net_msg_t, 16);

#ifdef CONFIG_NET_SOCKET_QUEUE_RUST
extern int a20_net_rxq_check(int, int, uint32_t, uint32_t, int, int,
                             uint64_t *, void *, size_t);
extern int a20_net_rxq_link(void **, void **, int *, uint64_t *, void *, int);
extern int a20_net_rxq_take(void **, void **, int *, uint64_t *, int, size_t,
                            void **, size_t *, size_t *, void **);
extern void *a20_net_rxq_detach(void **, void **, int *, uint64_t *);
extern void a20_net_rxq_reset(uint64_t *);
extern size_t a20_net_rxq_bytes(uint64_t *, int, void *, int);
#endif

#ifdef CONFIG_LINUX_SCM_RIGHTS_RUST
static void linux_scm_queue_release(void *ctx, void *file);
#endif

/*
 * Running receive-queue byte count.
 *
 * This used to be a NET_MAX_SOCKETS-entry array indexed by registry slot --
 * 512 KiB of table on the server profile, holding one number per socket.  It
 * lives in net_socket_t now (rxq_tally) and is written only under that
 * socket's lock, which is what makes the two halves below impossible to
 * observe from two CPUs at once.  The low 32 bits are the payload bytes still
 * readable, the high 32 the message count.
 *
 * The queue is capped at NET_MAX_QUEUE messages of at most NET_MAX_PAYLOAD
 * bytes, so 32 bits of byte count has two orders of magnitude of headroom and
 * the pair fits a single load.  Answering FIONREAD by summing the queue
 * instead costs one message per entry, and NET_MAX_QUEUE is 128 on the
 * default profile and 1024 on the server one.
 *
 * Carrying the message count next to the byte count is what makes the tally
 * safe rather than merely fast.  Everything that appends to or removes from the
 * queue moves both halves together, so they agree; a teardown that empties the
 * queue without going through net_msg_link_locked() -- shutdown(SHUT_RD)
 * clears rx_head and rx_count in one step -- leaves them disagreeing, and every
 * entry point below checks the pair instead of trusting the byte half, so such
 * a teardown costs one rebuild rather than a permanently wrong total.
 */

#ifndef CONFIG_NET_SOCKET_QUEUE_RUST
static size_t net_rxq_sum_locked(const net_socket_t *s)
{
    size_t total = 0;
    for (const net_msg_t *m = s->rx_head; m; m = m->next)
        total += (s->type == SOCK_STREAM) ? (m->len - m->off) : m->len;
    return total;
}
#endif

void net_rxq_reset_locked(net_socket_t *s)
{
    if (s) {
#ifdef CONFIG_NET_SOCKET_QUEUE_RUST
        a20_net_rxq_reset(&s->rxq_tally);
#else
        s->rxq_tally = 0;
#endif
    }
}

void net_rxq_bytes_added_locked(net_socket_t *s, size_t bytes)
{
#ifdef CONFIG_NET_SOCKET_QUEUE_RUST
    (void)s;
    (void)bytes;
#else
    uint64_t t = s->rxq_tally;
    /* The queue grew by one message, so the tally must still describe the
     * pre-growth queue. */
    if ((int)(t >> 32) != s->rx_count - 1)
        t = (uint64_t)(uint32_t)net_rxq_sum_locked(s);
    s->rxq_tally = (t & 0xffffffff00000000ULL) |
                   ((uint32_t)t + (uint32_t)bytes);
#endif
}

/* Called before the caller drops rx_count, so the tally still describes the
 * queue the message is being taken from.  A partial read leaves the message in
 * place and only the byte half moves. */
void net_rxq_bytes_removed_locked(net_socket_t *s, size_t bytes)
{
#ifdef CONFIG_NET_SOCKET_QUEUE_RUST
    (void)s;
    (void)bytes;
#else
    uint64_t t = s->rxq_tally;
    if ((int)(t >> 32) != s->rx_count)
        t = (uint64_t)(uint32_t)net_rxq_sum_locked(s);
    uint32_t have = (uint32_t)t;
    s->rxq_tally = (t & 0xffffffff00000000ULL) |
                   (have - (uint32_t)bytes < have ? have - (uint32_t)bytes
                                                 : 0);
#endif
}

size_t net_rxq_bytes_locked(net_socket_t *s)
{
#ifdef CONFIG_NET_SOCKET_QUEUE_RUST
    return s ? a20_net_rxq_bytes(&s->rxq_tally, s->rx_count,
                                  s->rx_head, s->type == SOCK_STREAM) : 0;
#else
    uint64_t t = s->rxq_tally;
    if ((int)(t >> 32) != s->rx_count) {
        t = (uint64_t)(uint32_t)net_rxq_sum_locked(s);
        s->rxq_tally = ((uint64_t)(uint32_t)s->rx_count << 32) | (uint32_t)t;
    }
    return (size_t)(uint32_t)t;
#endif
}

net_msg_t *net_rxq_detach_locked(net_socket_t *s)
{
    if (!s)
        return NULL;
#ifdef CONFIG_NET_SOCKET_QUEUE_RUST
    return (net_msg_t *)a20_net_rxq_detach(
        (void **)&s->rx_head, (void **)&s->rx_tail, &s->rx_count,
        &s->rxq_tally);
#else
    net_msg_t *m = s->rx_head;
    s->rx_head = s->rx_tail = NULL;
    s->rx_count = 0;
    s->rxq_tally = 0;
    return m;
#endif
}

/*
 * Capture process identity for SCM_CREDENTIALS. Linux reports the thread
 * group ID, including messages sent by a worker which may exit independently.  Called under the
 * destination socket's lock while that socket is being serviced;
 * proc_current() is safe there (it is a CPU-local read).
 */
static void net_capture_sender_cred(net_msg_t *m)
{
    task_t *cur = proc_current();
    if (!cur)
        return;
    m->has_cred = 1;
    m->cred_pid = cur->tgid;
    m->cred_uid = cur->cred.uid;
    m->cred_gid = cur->cred.gid;
}

net_msg_t *net_msg_alloc(void)
{
    return (net_msg_t *)obj_cache_alloc_zero(&g_net_msg_cache);
}

void net_msg_free(net_msg_t *m)
{
    if (!m)
        return;
#ifdef CONFIG_LINUX_SCM_RIGHTS_RUST
    a20_linux_scm_queue_drop((void **)m->scm_files, &m->scm_nfiles,
                             NULL, (void (*)(void *, void *))linux_scm_queue_release);
#else
    for (int i = 0; i < m->scm_nfiles; i++)
        vfs_put_file(m->scm_files[i]);
    m->scm_nfiles = 0;
#endif
    kfree(m->overflow);
    obj_cache_free(&g_net_msg_cache, m);
}

#ifdef CONFIG_LINUX_SCM_RIGHTS_RUST
static void linux_scm_queue_release(void *ctx, void *file)
{
    (void)ctx;
    vfs_put_file((vfile_t *)file);
}
#endif

void net_scm_drop_files(vfile_t **files, int nfiles)
{
    if (!files)
        return;
    for (int i = 0; i < nfiles; i++)
        vfs_put_file(files[i]);
}

/* Returns the message's payload base, or NULL if the length is out of range or
 * the overflow allocation fails.  obj_cache_alloc_zero already zeroes the
 * object, so the inline buffer needs no further clearing. */
static uint8_t *net_msg_alloc_payload(net_msg_t **out, size_t len)
{
    if (len > NET_MAX_PAYLOAD)
        return NULL;
    net_msg_t *m = net_msg_alloc();
    if (!m)
        return NULL;
    if (len > NET_MSG_INLINE_PAYLOAD) {
        m->overflow = kmalloc(len);
        if (!m->overflow) {
            net_msg_free(m);
            return NULL;
        }
    }
    m->len = len;
    m->off = 0;
    *out = m;
    return net_msg_payload(m);
}

/* Shared tail of every enqueue: address, ancillary metadata, sender
 * credentials, then the append onto the receive queue. */
static int net_msg_link_locked(net_socket_t *dst, net_msg_t *m,
                               const void *addr, size_t addrlen,
                               const net_recv_meta_t *meta)
{
    if (addr && addrlen) {
        if (addrlen > NET_SOCKADDR_MAX)
            addrlen = NET_SOCKADDR_MAX;
        memcpy(m->addr, addr, addrlen);
        m->addrlen = addrlen;
    }
    if (meta) {
        m->has_pktinfo = meta->has_pktinfo;
        m->pktinfo_family = meta->pktinfo_family;
        m->has_hoplimit = meta->has_hoplimit;
        m->has_tclass = meta->has_tclass;
        m->pktinfo_ifindex = meta->pktinfo_ifindex;
        memcpy(m->pktinfo_addr, meta->pktinfo_addr, sizeof(m->pktinfo_addr));
        m->hoplimit = meta->hoplimit;
        m->tclass = meta->tclass;
    }
    net_capture_sender_cred(m);
#ifdef CONFIG_NET_SOCKET_QUEUE_RUST
    int r = a20_net_rxq_link((void **)&dst->rx_head, (void **)&dst->rx_tail,
                             &dst->rx_count, &dst->rxq_tally, m,
                             dst->type == SOCK_STREAM);
    if (r < 0)
        return r;
#else
    if (dst->rx_tail)
        dst->rx_tail->next = m;
    else
        dst->rx_head = m;
    dst->rx_tail = m;
    dst->rx_count++;
    net_rxq_bytes_added_locked(dst, m->len);
#endif
    return 0;
}

/*
 * Would one more message of `len` bytes still fit under this socket's
 * SO_RCVBUF?
 *
 * Only datagram sockets are bounded this way, and deliberately so.  A stream
 * socket's ceiling lives on its pcb (pcb->wnd_limit; see
 * net_inet_tcp_buf_apply()), and bounding the staging queue as well would make
 * the receive ceiling a function of how fast the application drains it, which is
 * the opposite of what the option says.  So for a stream socket the answer is
 * always yes and the message-count cap above remains the only limit, exactly as
 * before this option was accepted for datagrams.
 *
 * The default ceiling is NET_DGRAM_RCV_BUF_DEFAULT, which is the message-count
 * cap expressed in bytes, so a datagram socket that never set the option cannot
 * fail this test: the byte check only bites for a socket that asked for
 * something smaller.  That is what makes the default a real no-op rather than a
 * behaviour change discovered later as dropped datagrams.
 *
 * Returns -EAGAIN, the same answer a full message-count queue already gives: the
 * caller drops the datagram.  No ICMP port-unreachable is synthesised, which is
 * the pre-existing boundary of this path.
 *
 * Called with the destination socket's lock held, which is what makes the byte
 * tally consistent with the queue it describes.
 */
static int net_rxq_fits(net_socket_t *dst, size_t len)
{
#ifdef CONFIG_NET_SOCKET_QUEUE_RUST
    return a20_net_rxq_check(dst->type, dst->closed, dst->rcv_buf,
                             NET_DGRAM_RCV_BUF_DEFAULT, NET_MAX_QUEUE,
                             dst->rx_count, &dst->rxq_tally, dst->rx_head,
                             len);
#else
    if (dst->type == SOCK_STREAM || dst->type == SOCK_SEQPACKET)
        return 0;
    uint32_t ceiling = dst->rcv_buf ? dst->rcv_buf : NET_DGRAM_RCV_BUF_DEFAULT;
    if (ceiling >= NET_DGRAM_RCV_BUF_DEFAULT)
        return 0;
    return net_rxq_bytes_locked(dst) + len <= (size_t)ceiling ? 0 : -EAGAIN;
#endif
}

static int net_rxq_admit_locked(net_socket_t *dst, size_t len, int why)
{
    if (!dst)
        return net_notconn(why);
#ifndef CONFIG_NET_SOCKET_QUEUE_RUST
    if (dst->closed)
        return net_notconn(why);
    if (len > NET_MAX_PAYLOAD)
        return -EMSGSIZE;
    if (dst->rx_count >= NET_MAX_QUEUE)
        return -EAGAIN;
#endif
    int admission = net_rxq_fits(dst, len);
    if (admission == -ENOTCONN)
        return net_notconn(why);
    return admission;
}

net_msg_t *net_msg_alloc_buf(size_t len, uint8_t **payload_out)
{
    net_msg_t *m = NULL;
    uint8_t *payload = net_msg_alloc_payload(&m, len);
    if (!payload)
        return NULL;
    if (payload_out)
        *payload_out = payload;
    return m;
}

int net_enqueue_msg_prealloc_locked_meta(net_socket_t *dst, net_msg_t *m,
                                         size_t len, const void *addr,
                                         size_t addrlen,
                                         const net_recv_meta_t *meta)
{
    if (!m)
        return -EINVAL;
    int admission = net_rxq_admit_locked(dst, len, NET_NOTCONN_ENQUEUE_META);
    if (admission < 0)
        return admission;
    m->len = len;
    m->off = 0;
    int link = net_msg_link_locked(dst, m, addr, addrlen, meta);
    return link < 0 ? link : (int)len;
}

int net_enqueue_msg_locked_meta(net_socket_t *dst, const void *buf, size_t len,
                                const void *addr, size_t addrlen,
                                const net_recv_meta_t *meta)
{
    int admission = net_rxq_admit_locked(dst, len, NET_NOTCONN_ENQUEUE_META);
    if (admission < 0)
        return admission;
    net_msg_t *m = NULL;
    uint8_t *payload = net_msg_alloc_payload(&m, len);
    if (!payload)
        return -EAGAIN;
    memcpy(payload, buf, len);
    int link = net_msg_link_locked(dst, m, addr, addrlen, meta);
    if (link < 0) {
        net_msg_free(m);
        return link;
    }
    return (int)len;
}

/* Enqueue straight out of a pbuf, for a bottom-half event too large to stage
 * inline.  The pbuf stays owned by the ring (see net_bh_ring_t.owned); this
 * only borrows it for the duration of the copy. */
int net_enqueue_msg_locked_reader(net_socket_t *dst, const void *p,
                                uint32_t off, size_t len,
                                const void *addr, size_t addrlen,
                                const net_recv_meta_t *meta,
                                int (*read)(const void *, void *, size_t, uint32_t))
{
    if (!dst)
        return net_notconn(NET_NOTCONN_ENQUEUE_PBUF);
    if (!p)
        return -EMSGSIZE;
    int admission = net_rxq_admit_locked(dst, len, NET_NOTCONN_ENQUEUE_PBUF);
    if (admission < 0)
        return admission;
    net_msg_t *m = NULL;
    uint8_t *payload = net_msg_alloc_payload(&m, len);
    if (!payload)
        return -EAGAIN;
    if (read(p, payload, len, off) < 0) {
        net_msg_free(m);
        return -EAGAIN;
    }
    int link = net_msg_link_locked(dst, m, addr, addrlen, meta);
    if (link < 0) {
        net_msg_free(m);
        return link;
    }
    return (int)len;
}

int net_enqueue_msg_locked(net_socket_t *dst, const void *buf, size_t len,
                           const void *addr, size_t addrlen)
{
    return net_enqueue_msg_locked_meta(dst, buf, len, addr, addrlen, NULL);
}

int net_enqueue_msg_locked_fds(net_socket_t *dst, const void *buf,
                               size_t len, const void *addr,
                               size_t addrlen,
                               vfile_t **files, int nfiles)
{
    if (nfiles < 0 || nfiles > NET_SCM_MAX_FDS)
        return -EINVAL;
    int r = net_enqueue_msg_locked(dst, buf, len, addr, addrlen);
    if (r < 0)
        return r;
    if (nfiles > 0 && files) {
        net_msg_t *m = dst->rx_tail;
#ifdef CONFIG_LINUX_SCM_RIGHTS_RUST
        m->scm_nfiles = nfiles;
        if (a20_linux_scm_queue_attach((void **)files, nfiles,
                                       (void **)m->scm_files,
                                       NET_SCM_MAX_FDS) < 0) {
            /* Preconditions above and the queue's fixed array make this
             * unreachable; retain a safe C ownership transfer if a future
             * caller violates them so no successfully queued ref leaks. */
            for (int i = 0; i < nfiles; i++) {
                m->scm_files[i] = files[i];
                files[i] = NULL;
            }
        }
#else
        m->scm_nfiles = nfiles;
        for (int i = 0; i < nfiles; i++)
            m->scm_files[i] = files[i];
#endif
    }
    return r;
}

int net_enqueue_msg_blocking(net_socket_t *s, net_socket_t *dst, const void *buf, size_t len,
                              const void *addr, size_t addrlen,
                              int dontwait, uint64_t timeout_ticks)
{
    uint64_t start = timer_get_ticks();
    for (;;) {
        proc_wake_q_t wake_q;
        proc_wake_q_init(&wake_q);
        /* Two sockets, ascending by address.  Both are pinned by their caller's
         * references, so neither can be freed under us here. */
        net_sock_pair_t pair = net_sock_lock2(s, dst);
        if (!net_socket_is_live(s) || !net_socket_is_live(dst)) {
            net_sock_unlock2(pair);
            return net_notconn(NET_NOTCONN_BLOCKING_PRE_PARK_RACE);
        }
        /* UDP connect sets peer_addr but NOT s->peer, so s->peer is
           legitimately NULL — skip this check for DGRAM. */
        if (s->connected && s->peer != dst &&
            s->type != SOCK_DGRAM) {
            net_sock_unlock2(pair);
            return net_notconn(NET_NOTCONN_BLOCKING_PEER_MISMATCH);
        }
        int r = net_enqueue_msg_locked(dst, buf, len, addr, addrlen);
        if (r != -EAGAIN || dontwait) {
            if (r >= 0) {
                net_event_notify(dst, A20_EVENT_READABLE, 0, 0);
                (void)wait_queue_collect_one(
                    &dst->read_waitq, 0, PROC_WAKE_EVENT, &wake_q);
            }
            net_sock_unlock2(pair);
            (void)proc_wake_q_flush(&wake_q);
            return r;
        }
        task_t *cur = proc_current();
        if (!cur) {
            net_sock_unlock2(pair);
            return -EAGAIN;
        }
        if (net_task_has_unblocked_signal(cur)) {
            net_sock_unlock2(pair);
            return -ERESTARTSYS;
        }
        if (timeout_ticks &&
            (int64_t)(timer_get_ticks() - (start + timeout_ticks)) >= 0) {
            net_sock_unlock2(pair);
            return -EAGAIN;
        }
        if (!timeout_ticks && s->type == SOCK_DGRAM) {
            uint64_t udp_deadline = start + MS_TO_TICKS(200);
            if ((int64_t)(timer_get_ticks() - udp_deadline) >= 0) {
                net_sock_unlock2(pair);
                return -EAGAIN;
            }
        }
        if (!timeout_ticks && s->type == SOCK_STREAM) {
            uint64_t tcp_deadline = start + MS_TO_TICKS(5000);
            if ((int64_t)(timer_get_ticks() - tcp_deadline) >= 0) {
                net_sock_unlock2(pair);
                return -EAGAIN;
            }
        }
        uint64_t deadline = timeout_ticks ? start + timeout_ticks : 0;
        if (!deadline && s->type == SOCK_DGRAM)
            deadline = start + MS_TO_TICKS(200);
        if (!deadline && s->type == SOCK_STREAM)
            deadline = start + MS_TO_TICKS(5000);
        net_sock_unlock2(pair);
        proc_wait_token_t token =
            proc_park_prepare(PROC_WAIT_INTERRUPTIBLE, deadline);
        if (!token.task)
            return -EAGAIN;

        wait_queue_entry_t entry = {0};
        pair = net_sock_lock2(s, dst);
        if (!net_socket_is_live(s) || !net_socket_is_live(dst) ||
            (s->connected && s->peer != dst && s->type != SOCK_DGRAM)) {
            net_sock_unlock2(pair);
            (void)proc_park_cancel(token);
            proc_park_finish(token);
            return net_notconn(NET_NOTCONN_BLOCKING_POST_PARK_RACE);
        }
        r = net_enqueue_msg_locked(dst, buf, len, addr, addrlen);
        if (r != -EAGAIN) {
            if (r >= 0) {
                net_event_notify(dst, A20_EVENT_READABLE, 0, 0);
                (void)wait_queue_collect_one(
                    &dst->read_waitq, 0, PROC_WAKE_EVENT, &wake_q);
            }
            net_sock_unlock2(pair);
            (void)proc_park_cancel(token);
            proc_park_finish(token);
            (void)proc_wake_q_flush(&wake_q);
            return r;
        }
        if (net_task_has_unblocked_signal(cur)) {
            net_sock_unlock2(pair);
            (void)proc_park_cancel(token);
            proc_park_finish(token);
            return -ERESTARTSYS;
        }
        bool linked =
            wait_queue_link(&dst->write_waitq, &entry, token, 0);
        net_sock_unlock2(pair);
        proc_wake_reason_t reason;
        if (linked)
            reason = proc_park_commit(token);
        else {
            (void)proc_park_cancel(token);
            reason = PROC_WAKE_CANCEL;
        }
        wait_queue_unlink(&dst->write_waitq, &entry);
        proc_park_finish(token);
        if (proc_wake_reason_is_task_interrupt(reason))
            return -ERESTARTSYS;
        if (reason == PROC_WAKE_TIMEOUT)
            return -EAGAIN;
    }
}

int net_unix_enqueue_blocking(net_socket_t *s, net_socket_t *dst,
                              const void *buf, size_t len,
                              const void *addr, size_t addrlen,
                              vfile_t **files, int nfiles,
                              int dontwait, uint64_t timeout_ticks,
                              int have_dgram_addr)
{
    uint64_t start = timer_get_ticks();
    uint64_t deadline = 0;
    if (timeout_ticks) {
        deadline = timeout_ticks > UINT64_MAX - start
                       ? UINT64_MAX
                       : start + timeout_ticks;
    }
    for (;;) {
        proc_wake_q_t wake_q;
        proc_wake_q_init(&wake_q);
        net_sock_pair_t pair = net_sock_lock2(s, dst);
        if (!net_socket_is_live(s) || s->shut_wr) {
            net_sock_unlock2(pair);
            return -EPIPE;
        }
        if (dst->closed) {
            int err = (s->type == SOCK_STREAM || s->type == SOCK_SEQPACKET)
                          ? -EPIPE
                          : (have_dgram_addr ? -ECONNREFUSED : -EDESTADDRREQ);
            net_sock_unlock2(pair);
            return err;
        }
        if (dst->shut_rd) {
            net_sock_unlock2(pair);
            return -EPIPE;
        }
        if ((s->type == SOCK_STREAM || s->type == SOCK_SEQPACKET) &&
            (s->peer_closed || (s->connected && s->peer != dst))) {
            net_sock_unlock2(pair);
            return -EPIPE;
        }
        int r = net_enqueue_msg_locked_fds(dst, buf, len, addr, addrlen,
                                           files, nfiles);
        if (r != -EAGAIN || dontwait) {
            bool drain_read = false;
            if (r >= 0) {
                net_event_notify(dst, A20_EVENT_READABLE, 0, 0);
                drain_read = net_wait_queue_collect_all_locked(
                    &dst->read_waitq, PROC_WAKE_EVENT, &wake_q);
            }
            net_sock_unlock2(pair);
            if (r >= 0) {
                (void)proc_wake_q_flush(&wake_q);
                if (drain_read)
                    (void)wait_queue_wake_all(&dst->read_waitq, 0,
                                              PROC_WAKE_EVENT);
                a20_net_unix_notify_async(dst);
            }
            return r;
        }
        task_t *cur = proc_current();
        if (!cur) {
            net_sock_unlock2(pair);
            return -EAGAIN;
        }
        if (net_task_has_unblocked_signal(cur)) {
            net_sock_unlock2(pair);
            return -ERESTARTSYS;
        }
        if (timeout_ticks && (int64_t)(timer_get_ticks() - deadline) >= 0) {
            net_sock_unlock2(pair);
            return -EAGAIN;
        }
        net_sock_unlock2(pair);

        proc_wait_token_t token =
            proc_park_prepare(PROC_WAIT_INTERRUPTIBLE, deadline);
        if (!token.task)
            return -EAGAIN;

        wait_queue_entry_t entry = {0};
        pair = net_sock_lock2(s, dst);
        if (!net_socket_is_live(s) || s->shut_wr) {
            net_sock_unlock2(pair);
            (void)proc_park_cancel(token);
            proc_park_finish(token);
            return -EPIPE;
        }
        if (dst->closed) {
            int err = (s->type == SOCK_STREAM || s->type == SOCK_SEQPACKET)
                          ? -EPIPE
                          : (have_dgram_addr ? -ECONNREFUSED : -EDESTADDRREQ);
            net_sock_unlock2(pair);
            (void)proc_park_cancel(token);
            proc_park_finish(token);
            return err;
        }
        if (dst->shut_rd) {
            net_sock_unlock2(pair);
            (void)proc_park_cancel(token);
            proc_park_finish(token);
            return -EPIPE;
        }
        if ((s->type == SOCK_STREAM || s->type == SOCK_SEQPACKET) &&
            (s->peer_closed || (s->connected && s->peer != dst))) {
            net_sock_unlock2(pair);
            (void)proc_park_cancel(token);
            proc_park_finish(token);
            return -EPIPE;
        }
        r = net_enqueue_msg_locked_fds(dst, buf, len, addr, addrlen,
                                       files, nfiles);
        if (r != -EAGAIN) {
            bool drain_read = false;
            if (r >= 0) {
                net_event_notify(dst, A20_EVENT_READABLE, 0, 0);
                drain_read = net_wait_queue_collect_all_locked(
                    &dst->read_waitq, PROC_WAKE_EVENT, &wake_q);
            }
            net_sock_unlock2(pair);
            (void)proc_park_cancel(token);
            proc_park_finish(token);
            if (r >= 0) {
                (void)proc_wake_q_flush(&wake_q);
                if (drain_read)
                    (void)wait_queue_wake_all(&dst->read_waitq, 0,
                                              PROC_WAKE_EVENT);
                a20_net_unix_notify_async(dst);
            }
            return r;
        }
        if (net_task_has_unblocked_signal(cur)) {
            net_sock_unlock2(pair);
            (void)proc_park_cancel(token);
            proc_park_finish(token);
            return -ERESTARTSYS;
        }
        bool linked = wait_queue_link(&dst->write_waitq, &entry, token, 0);
        net_sock_unlock2(pair);
        proc_wake_reason_t reason;
        if (linked)
            reason = proc_park_commit(token);
        else {
            (void)proc_park_cancel(token);
            reason = PROC_WAKE_CANCEL;
        }
        wait_queue_unlink(&dst->write_waitq, &entry);
        proc_park_finish(token);
        if (proc_wake_reason_is_task_interrupt(reason) ||
            net_task_has_unblocked_signal(cur))
            return -ERESTARTSYS;
        if (reason == PROC_WAKE_TIMEOUT)
            return -EAGAIN;
    }
}

int net_dequeue_msg_locked_meta(net_socket_t *s, void *buf, size_t len,
                                void *addr, size_t *addrlen,
                                net_recv_meta_t *meta)
{
    if (!s->rx_head) {
        if (s->closed || s->peer_closed || s->peer_shut_wr || s->shut_rd)
            return 0;
        return -EAGAIN;
    }
    size_t orig_avail = s->rx_head->len - s->rx_head->off;
#ifdef CONFIG_NET_SOCKET_QUEUE_RUST
    net_msg_t *m = NULL;
    net_msg_t *detached = NULL;
    size_t n = 0;
    size_t copy_off = 0;
    int take = a20_net_rxq_take((void **)&s->rx_head, (void **)&s->rx_tail,
                                &s->rx_count, &s->rxq_tally,
                                s->type == SOCK_STREAM, len, (void **)&m,
                                &n, &copy_off, (void **)&detached);
    if (take < 0 || !m)
        return -EIO;
#else
    net_msg_t *m = s->rx_head;
    size_t avail = m->len - m->off;
    size_t n = avail < len ? avail : len;
    size_t copy_off = m->off;
#endif
    memcpy(buf, net_msg_payload(m) + copy_off, n);
    if (addr && addrlen && *addrlen > 0) {
        size_t alen = m->addrlen < *addrlen ? m->addrlen : *addrlen;
        memcpy(addr, m->addr, alen);
        *addrlen = alen;
    }
    if (meta) {
        meta->has_pktinfo = m->has_pktinfo;
        meta->pktinfo_family = m->pktinfo_family;
        meta->has_hoplimit = m->has_hoplimit;
        meta->has_tclass = m->has_tclass;
        meta->pktinfo_ifindex = m->pktinfo_ifindex;
        memcpy(meta->pktinfo_addr, m->pktinfo_addr, sizeof(meta->pktinfo_addr));
        meta->hoplimit = m->hoplimit;
        meta->tclass = m->tclass;
        meta->has_cred = m->has_cred;
        meta->cred_pid = m->cred_pid;
        meta->cred_uid = m->cred_uid;
        meta->cred_gid = m->cred_gid;
        if (s->type != SOCK_STREAM && orig_avail > n)
            meta->msg_trunc = 1;
        /* SCM_RIGHTS fds attach to the first byte of the message: they
         * are delivered exactly once, with the first dequeue.  Appends to
         * any fds already collected from earlier messages in the same
         * recv; overflow stays attached and is dropped when the message
         * is freed. */
        if (copy_off == 0 && m->scm_nfiles > 0) {
#ifdef CONFIG_LINUX_SCM_RIGHTS_RUST
            (void)a20_linux_scm_queue_take(
                (void **)m->scm_files, &m->scm_nfiles,
                (void **)meta->scm_files, &meta->scm_nfiles,
                NET_SCM_MAX_FDS);
#else
            for (int i = 0; i < m->scm_nfiles; i++) {
                if (meta->scm_nfiles < NET_SCM_MAX_FDS) {
                    meta->scm_files[meta->scm_nfiles++] = m->scm_files[i];
                    m->scm_files[i] = NULL;
                }
            }
            int left = 0;
            for (int i = 0; i < m->scm_nfiles; i++) {
                if (m->scm_files[i])
                    m->scm_files[left++] = m->scm_files[i];
            }
            m->scm_nfiles = left;
#endif
        }
    }

#ifdef CONFIG_NET_SOCKET_QUEUE_RUST
    if (detached)
        net_msg_free(detached);
#else
    if (s->type == SOCK_STREAM && n < avail) {
        m->off += n;
        net_rxq_bytes_removed_locked(s, n);
        return (int)n;
    }
    net_rxq_bytes_removed_locked(s, avail);
    s->rx_head = m->next;
    if (!s->rx_head)
        s->rx_tail = NULL;
    s->rx_count--;
    net_msg_free(m);
#endif
    return (int)n;
}

int net_dequeue_msg_locked(net_socket_t *s, void *buf, size_t len,
                           void *addr, size_t *addrlen)
{
    return net_dequeue_msg_locked_meta(s, buf, len, addr, addrlen, NULL);
}

int net_accept_queue_push_locked(net_socket_t *listener, net_socket_t *child)
{
    if (!listener || !child || !listener->listening)
        return -EINVAL;
    if (listener->accept_count >= NET_MAX_QUEUE)
        return -EAGAIN;

    child->accept_next = NULL;
    if (listener->accept_tail)
        listener->accept_tail->accept_next = child;
    else
        listener->accept_head = child;
    listener->accept_tail = child;
    listener->accept_count++;
    return 0;
}

net_socket_t *net_accept_queue_pop_locked(net_socket_t *listener)
{
    if (!listener)
        return NULL;

    net_socket_t *child = listener->accept_head;
    if (!child)
        return NULL;

    listener->accept_head = child->accept_next;
    if (!listener->accept_head)
        listener->accept_tail = NULL;
    listener->accept_count--;
    child->accept_next = NULL;
    return child;
}

/* Error records are bounded independently of the normal datagram queue. The
 * charge includes metadata, so zero-length ICMP quotations remain bounded. */
int net_error_enqueue(net_socket_t *s, const net_extended_error_t *error,
                      const void *destination, const void *offender,
                      size_t address_len, const void *payload, size_t len)
{
    if (!s || !error || address_len > 28 || len > NET_MAX_PAYLOAD)
        return -EINVAL;
    size_t charge = sizeof(net_error_msg_t) + len;
    net_error_msg_t *m = kmalloc(charge);
    if (!m) return -ENOMEM;
    memset(m, 0, sizeof(*m));
    m->error = *error;
    m->address_len = address_len;
    m->len = len;
    memcpy(m->destination, destination, address_len);
    memcpy(m->offender, offender, address_len);
    if (len) memcpy(m->payload, payload, len);
    uint64_t flags = net_sock_lock(s);
    int enabled = s->domain == AF_INET ? s->ipv4_recv_err : s->ipv6_recv_err;
    if (s->closed || !enabled || s->error_count >= 8 ||
        charge > s->rcv_buf || s->error_bytes > s->rcv_buf - charge) {
        net_sock_unlock(s, flags);
        kfree(m);
        return -ENOBUFS;
    }
    if (s->error_tail) s->error_tail->next = m;
    else s->error_head = m;
    s->error_tail = m;
    s->error_count++;
    s->error_bytes += charge;
    s->pending_error = (int)error->error;
    net_sock_unlock(s, flags);
    wait_queue_wake_all(&s->read_waitq, 0, PROC_WAKE_EVENT);
    return 0;
}

net_error_msg_t *net_error_dequeue(net_socket_t *s)
{
    uint64_t flags = net_sock_lock(s);
    net_error_msg_t *m = s->error_head;
    if (m) {
        s->error_head = m->next;
        if (!s->error_head) s->error_tail = NULL;
        s->error_count--;
        s->error_bytes -= sizeof(*m) + m->len;
        s->pending_error = s->error_head ? (int)s->error_head->error.error : 0;
        m->next = NULL;
    }
    net_sock_unlock(s, flags);
    return m;
}

void net_error_purge(net_socket_t *s)
{
    uint64_t flags = net_sock_lock(s);
    net_error_msg_t *m = s->error_head;
    s->error_head = s->error_tail = NULL;
    s->error_count = 0;
    s->error_bytes = 0;
    net_sock_unlock(s, flags);
    while (m) {
        net_error_msg_t *next = m->next;
        kfree(m);
        m = next;
    }
}
