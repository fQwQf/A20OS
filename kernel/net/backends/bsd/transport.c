/* Linux/A20OS socket frontend to the serialized F-Stack socket adapter. */
#include "executor.h"
#include "protocol.h"
#include "net/transport.h"
#include "net/socket/socket_internal.h"
#include "net/socket_options_state.h"
#include "core/errno.h"
#include "core/poll.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/sync.h"
#include "core/timer.h"
#include "mm/slab.h"
#include "sys/usercopy.h"
#include "proc/userns.h"
#include "net/stack.h"
#include "nic.h"
#include "net/interface.h"
#include "net/icmp_error.h"

#define BSD_KIND_TCP 1u
#define BSD_KIND_UDP 2u
#define BSD_KIND_RAW 4u
#define BSD_CONNECT_POLLS 4
/* Datagrams drained from one ready socket per progress pass.  A burst of N
 * datagrams used to cost N/4 executor passes (and 4 N/4 kevent() calls);
 * draining to EAGAIN or to this bound keeps a burst in one pass while still
 * yielding to other ready sockets. */
#define BSD_RX_DRAIN 16
#define BSD_RX_CHUNK 32768

typedef struct bsd_socket {
    net_socket_t *socket;
    struct bsd_socket *next;
    int fd;
    unsigned kind;
    int closing;
    int connecting;
    int connect_result;
    int tx_blocked;
    int loopback;
    char bound_device[16];
    unsigned bound_if; /* private BSD index, owned by the executor */
    uint8_t pmtu_mode[2]; /* Executor-owned Linux mode plus one, zero = default. */
    completion_t connect_done;
} bsd_socket_t;

/* One checksum-validated raw ICMP reader per address family, owned for the
 * lifetime of the BSD executor. Kqueue only schedules readers with data. */
static int error_readers[2] = {-1, -1};
static net_socket_t *error_targets[NET_MAX_SOCKETS];
static void receive_errors(int index);

static void options_apply(net_socket_t *s, unsigned mask);
static void connect_clear(bsd_socket_t *state);
static int ifreq_name_index(const char *name);
static void loopback_send_progress(void *argument);

static spinlock_t sockets_lock = SPINLOCK_INIT;
static bsd_socket_t *sockets;
static uint8_t *rx_stream, *rx_datagram;
static unsigned long rx_drops;
static unsigned long rx_probes;
/* Cleared while kqueue can represent every socket.  If a descriptor cannot be
 * registered the backend falls back to the historical full sweep rather than
 * silently losing readiness. */
static int readiness_broken;
/* Number of sockets with an in-flight non-blocking connect.  When zero the
 * progress sweep has no work at all, so an idle backend costs one kevent(). */
static int connecting_count;

#define BSD_INLINE_READY_BATCH 16
#define BSD_READY_BATCH 64
#define BSD_READY_ROUNDS 4

static bsd_socket_t *bsd(net_socket_t *s)
{
    return s ? (bsd_socket_t *)s->transport_private : NULL;
}

static void readiness_add(bsd_socket_t *state, int fd)
{
    if (!state || fd < 0) return;
    if (a20_bsd_port_readiness_add(fd, state) < 0)
        __atomic_store_n(&readiness_broken, 1, __ATOMIC_RELEASE);
}

static void arm_write_readiness(bsd_socket_t *state, int fd)
{
    if (__atomic_exchange_n(&state->tx_blocked, 1, __ATOMIC_ACQ_REL))
        return;
    if (!__atomic_load_n(&readiness_broken, __ATOMIC_ACQUIRE) &&
        a20_bsd_port_readiness_arm_write(fd, state) < 0)
        __atomic_store_n(&readiness_broken, 1, __ATOMIC_RELEASE);
}

static void publish_write_space(bsd_socket_t *state)
{
    if (__atomic_exchange_n(&state->tx_blocked, 0, __ATOMIC_ACQ_REL))
        wait_queue_wake_all(&state->socket->write_waitq, 0, PROC_WAKE_EVENT);
}

static int create_job(void *argument)
{
    net_socket_t *s = argument;
    int fd = a20_bsd_port_socket_create(s->domain, s->type, s->protocol);
    if (fd < 0) return fd;
    /* The domain owns emulated TLS for both socket() and these setsockopts. */
    if (s->type == SOCK_DGRAM || s->type == SOCK_RAW)
        (void)a20_bsd_port_socket_enable_pktinfo(fd, s->domain);
    readiness_add(bsd(s), fd);
    return fd;
}

static void list_add(bsd_socket_t *state)
{
    uint64_t flags = spin_lock_irqsave(&sockets_lock);
    if (!__atomic_load_n(&state->closing, __ATOMIC_ACQUIRE)) {
        state->next = sockets;
        sockets = state;
    }
    spin_unlock_irqrestore(&sockets_lock, flags);
}

static void list_remove(bsd_socket_t *state)
{
    uint64_t flags = spin_lock_irqsave(&sockets_lock);
    bsd_socket_t **at = &sockets;
    while (*at) {
        if (*at == state) {
            *at = state->next;
            state->next = NULL;
            break;
        }
        at = &(*at)->next;
    }
    spin_unlock_irqrestore(&sockets_lock, flags);
}

static bsd_socket_t *state_attach(net_socket_t *s)
{
    bsd_socket_t *state = kcalloc(1, sizeof(*state));
    if (!state) return NULL;
    state->socket = s;
    state->fd = -1;
    completion_init(&state->connect_done);
    if (s->type == SOCK_STREAM) state->kind = BSD_KIND_TCP;
    else if (s->type == SOCK_DGRAM) state->kind = BSD_KIND_UDP;
    else if (s->type == SOCK_RAW) state->kind = BSD_KIND_RAW;
    s->transport_private = state;
    return state;
}

static int socket_init(net_socket_t *s)
{
    if (!s) return -EINVAL;
    bsd_socket_t *state = state_attach(s);
    if (!state) return -ENOMEM;

    if ((s->domain != AF_INET && s->domain != AF_INET6) ||
        (s->type != SOCK_STREAM && s->type != SOCK_DGRAM &&
         s->type != SOCK_RAW)) return 0;
    int fd = a20_bsd_executor_call(create_job, s);
    if (fd < 0) return fd;
    state->fd = fd;
    list_add(state);
    return 0;
}

static int close_job(void *argument)
{
    int fd = (int)(intptr_t)argument;
    a20_bsd_port_readiness_remove(fd);
    return a20_bsd_port_socket_close(fd);
}

static void socket_destroy(net_socket_t *s)
{
    bsd_socket_t *state = bsd(s);
    if (!state) return;
    __atomic_store_n(&state->closing, 1, __ATOMIC_RELEASE);
    list_remove(state);
    if (__atomic_load_n(&state->connecting, __ATOMIC_ACQUIRE)) {
        state->connect_result = -ECANCELED;
        connect_clear(state);
        complete_all(&state->connect_done);
    }
    int fd = __atomic_exchange_n(&state->fd, -1, __ATOMIC_ACQ_REL);
    if (fd >= 0 && a20_bsd_executor_ready())
        (void)a20_bsd_executor_call(close_job, (void *)(intptr_t)fd);
}

static void state_release(net_socket_t *s)
{
    bsd_socket_t *state = bsd(s);
    if (!state) return;
    list_remove(state);
    s->transport_private = NULL;
    kfree(state);
}

static int address_has_zone(const net_sockaddr_in6_t *address)
{
    const uint8_t *a = address->sin6_addr;
    return address->sin6_family == AF_INET6 && address->sin6_scope_id != 0 &&
           ((a[0] == 0xfe && (a[1] & 0xc0) == 0x80) ||
            (a[0] == 0xff && (a[1] & 0xf) <= 2));
}

static int scope_to_bsd(const void **address, size_t *length,
                        net_sockaddr_in6_t *copy)
{
    if (!*address || *length < sizeof(*copy))
        return 0;
    memcpy(copy, *address, sizeof(*copy));
    if (!address_has_zone(copy))
        return 0;
    int index = a20_bsd_ifindex_to_bsd(copy->sin6_scope_id);
    if (index < 0)
        return index;
    copy->sin6_scope_id = index;
    *address = copy;
    *length = sizeof(*copy);
    return 0;
}

static void scope_to_public(void *address, size_t length)
{
    net_sockaddr_in6_t copy;
    if (!address || length < sizeof(copy))
        return;
    memcpy(&copy, address, sizeof(copy));
    if (!address_has_zone(&copy))
        return;
    int index = a20_bsd_ifindex_to_public(copy.sin6_scope_id);
    copy.sin6_scope_id = index < 0 ? 0 : (unsigned)index;
    memcpy(address, &copy, sizeof(copy));
}

typedef struct address_job {
    int fd;
    const void *address;
    size_t length;
} address_job_t;

static int bind_job(void *argument)
{
    address_job_t *job = argument;
    net_sockaddr_in6_t scoped;
    const void *address = job->address;
    size_t length = job->length;
    int result = scope_to_bsd(&address, &length, &scoped);
    return result < 0 ? result : a20_bsd_port_socket_bind(job->fd, address, length);
}

static int bind_pcb(net_socket_t *s, const void *address, size_t length)
{
    bsd_socket_t *state = bsd(s);
    if (!state || state->fd < 0) return -EOPNOTSUPP;
    address_job_t job = {state->fd, address, length};
    return a20_bsd_executor_call(bind_job, &job);
}

static int connect_job(void *argument)
{
    address_job_t *job = argument;
    net_sockaddr_in6_t scoped;
    const void *address = job->address;
    size_t length = job->length;
    int result = scope_to_bsd(&address, &length, &scoped);
    return result < 0 ? result : a20_bsd_port_socket_connect(job->fd, address, length);
}

static void connect_clear(bsd_socket_t *state)
{
    if (__atomic_exchange_n(&state->connecting, 0, __ATOMIC_ACQ_REL))
        __atomic_sub_fetch(&connecting_count, 1, __ATOMIC_RELEASE);
}

static void connect_finish(bsd_socket_t *state, int result)
{
    net_socket_t *s = state->socket;
    uint64_t flags = net_sock_lock(s);
    s->tcp_connecting = 0;
    if (result == 0) {
        s->connected = 1;
        s->ever_connected = 1;
        s->peer_closed = 0;
    } else {
        s->pending_error = -result;
    }
    net_sock_unlock(s, flags);
    state->connect_result = result;
    connect_clear(state);
    complete_all(&state->connect_done);
    wait_queue_wake_all(&s->read_waitq, 0, PROC_WAKE_EVENT);
    wait_queue_wake_all(&s->write_waitq, 0, PROC_WAKE_EVENT);
}

static int connect_wait(bsd_socket_t *state)
{
    net_socket_t *s = state->socket;
    completion_t *done = &state->connect_done;
    uint64_t timeout = net_socket_timeout_snapshot(s, 1);
    uint64_t deadline = timeout ? timer_get_ticks() + timeout : 0;
    for (;;) {
        proc_wait_token_t token =
            proc_park_prepare(PROC_WAIT_INTERRUPTIBLE, deadline);
        if (!token.task) return -EAGAIN;
        wait_queue_entry_t entry = {0};
        uint64_t irq = spin_lock_irqsave(&done->lock);
        /* This completion only broadcasts. Its persistent predicate and
         * waiter registration share the same lock as complete_all(). */
        int result = done->done ? state->connect_result :
            net_task_has_unblocked_signal(proc_current()) ? -ERESTARTSYS :
            deadline && (int64_t)(timer_get_ticks() - deadline) >= 0 ?
                -EINPROGRESS : 0;
        if (done->done || result) {
            spin_unlock_irqrestore(&done->lock, irq);
            (void)proc_park_cancel(token);
            proc_park_finish(token);
            return result;
        }
        bool linked = wait_queue_link(&done->waiters, &entry, token, 0);
        spin_unlock_irqrestore(&done->lock, irq);
        proc_wake_reason_t reason;
        if (linked)
            reason = proc_park_commit(token);
        else {
            (void)proc_park_cancel(token);
            reason = PROC_WAKE_CANCEL;
        }
        wait_queue_unlink(&done->waiters, &entry);
        proc_park_finish(token);
        if (proc_wake_reason_is_task_interrupt(reason)) return -ERESTARTSYS;
        /* Linux SO_SNDTIMEO bounds this wait, not the connection lifetime.
         * Leave the attempt active for poll/SO_ERROR or a subsequent close. */
        if (reason == PROC_WAKE_TIMEOUT) return -EINPROGRESS;
        if (!linked) return -EAGAIN;
    }
}

static bool loopback_peer(const void *address, size_t length)
{
    const uint8_t *bytes = address;
    if (!address || length < sizeof(net_sockaddr_in_t))
        return false;
    uint16_t family;
    memcpy(&family, bytes, sizeof(family));
    if (family == AF_INET)
        return bytes[offsetof(net_sockaddr_in_t, sin_addr)] == 127;
    static const uint8_t loopback_v6[16] = { [15] = 1 };
    return family == AF_INET6 && length >= sizeof(net_sockaddr_in6_t) &&
        memcmp(bytes + offsetof(net_sockaddr_in6_t, sin6_addr),
               loopback_v6, sizeof(loopback_v6)) == 0;
}

static int connect_transport(net_socket_t *s, const void *address, size_t length,
                             const void *peer, size_t peer_length)
{
    (void)peer; (void)peer_length;
    bsd_socket_t *state = bsd(s);
    if (!state || state->fd < 0) return -EOPNOTSUPP;
    if (__atomic_load_n(&state->connecting, __ATOMIC_ACQUIRE)) return -EALREADY;
    completion_init(&state->connect_done);
    state->connect_result = -EINPROGRESS;
    __atomic_store_n(&state->connecting, 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&connecting_count, 1, __ATOMIC_RELEASE);
    uint64_t sf = net_sock_lock(s);
    s->tcp_connecting = 1;
    net_sock_unlock(s, sf);
    address_job_t job = {state->fd, address, length};
    int result = a20_bsd_executor_call(connect_job, &job);
    if (result == 0 || result == -EINPROGRESS)
        __atomic_store_n(&state->loopback, loopback_peer(address, length),
                         __ATOMIC_RELAXED);
    if (result != -EINPROGRESS) {
        connect_clear(state);
        sf = net_sock_lock(s);
        s->tcp_connecting = 0;
        net_sock_unlock(s, sf);
        return result;
    }
    if (s->nonblock) return -EINPROGRESS;
    return connect_wait(state);
}

typedef struct io_job {
    int fd, flags;
    const void *buffer;
    size_t length;
    const void *address;
    size_t address_length;
    bsd_socket_t *state;
} io_job_t;

static int send_job(void *argument)
{
    io_job_t *job = argument;
    net_sockaddr_in6_t scoped;
    const void *address = job->address;
    size_t length = job->address_length;
    int result = scope_to_bsd(&address, &length, &scoped);
    if (result < 0) return result;
    result = a20_bsd_port_socket_send(job->fd, job->buffer, job->length,
                                      job->flags, address, length);
    if (job->state && job->state->kind == BSD_KIND_TCP &&
        (result == -EAGAIN || (result >= 0 && (size_t)result < job->length)))
        arm_write_readiness(job->state, job->fd);
    return result;
}

static int getsockname_job(void *argument)
{
    address_job_t *job = argument;
    size_t length = job->length;
    int result = a20_bsd_port_socket_getsockname(job->fd, (void *)job->address, &length);
    if (result == 0)
        scope_to_public((void *)job->address, length);
    job->length = length;
    return result;
}

static void publish_local(net_socket_t *s, int fd)
{
    uint8_t address[NET_SOCKADDR_MAX];
    address_job_t job = {fd, address, sizeof(address)};
    int result = a20_bsd_executor_call(getsockname_job, &job);
    if (result < 0 || job.length > sizeof(address)) return;
    uint64_t flags = net_sock_lock(s);
    memcpy(s->local, address, job.length);
    s->local_len = job.length;
    s->bound = 1;
    net_sock_unlock(s, flags);
}

static int wait_for_write_space(net_socket_t *s, uint64_t generation,
                                 uint64_t deadline)
{
    wait_queue_t *queue = &s->write_waitq;
    proc_wait_token_t token = proc_park_prepare(PROC_WAIT_INTERRUPTIBLE, deadline);
    if (!token.task)
        return -EAGAIN;

    wait_queue_entry_t entry = {0};
    bool linked = wait_queue_link(queue, &entry, token, 0);
    proc_wake_reason_t reason = PROC_WAKE_CANCEL;
    /* A write-ready event can arrive while the backend returns EAGAIN.
     * The generation sampled before the send closes that registration race. */
    if (linked && generation == wait_queue_generation(queue))
        reason = proc_park_commit(token);
    else
        (void)proc_park_cancel(token);
    wait_queue_unlink(queue, &entry);
    proc_park_finish(token);
    if (proc_wake_reason_is_task_interrupt(reason))
        return -ERESTARTSYS;
    return !linked || reason == PROC_WAKE_TIMEOUT ? -EAGAIN : 0;
}

static int sendto_transport(net_socket_t *s, const void *buffer, size_t length,
                            int flags, const void *address, size_t address_length)
{
    bsd_socket_t *state = bsd(s);
    if (!state || state->fd < 0) return -EPIPE;
    io_job_t job = {state->fd, flags, buffer, length, address, address_length, state};
    uint64_t start = timer_get_ticks();
    bool tcp = state->kind == BSD_KIND_TCP;
    bool blocking_tcp = tcp && !s->nonblock && !(flags & MSG_DONTWAIT);
    a20_bsd_executor_progress_t inline_progress =
        tcp && __atomic_load_n(&state->loopback, __ATOMIC_RELAXED) ?
        loopback_send_progress : NULL;
    for (;;) {
        uint64_t generation = blocking_tcp ? wait_queue_generation(&s->write_waitq) : 0;
        int result = tcp ?
            a20_bsd_executor_call_send(send_job, &job, inline_progress) :
            a20_bsd_executor_call(send_job, &job);
        if (result != -EAGAIN || s->nonblock || (flags & MSG_DONTWAIT)) {
            if (result >= 0 && !s->bound) publish_local(s, state->fd);
            return result;
        }
        if (net_task_has_unblocked_signal(proc_current())) return -ERESTARTSYS;
        uint64_t timeout = net_socket_timeout_snapshot(s, 1);
        uint64_t deadline = timeout ? start + timeout : 0;
        if (deadline && (int64_t)(timer_get_ticks() - deadline) >= 0)
            return -EAGAIN;
        if (blocking_tcp) {
            result = wait_for_write_space(s, generation, deadline);
            if (result < 0)
                return result;
            continue;
        }
        a20_bsd_executor_notify();
        proc_sleep_until(timer_get_ticks() + MS_TO_TICKS(1));
    }
}

static int shutdown_job(void *argument)
{
    io_job_t *job = argument;
    return a20_bsd_port_socket_shutdown(job->fd, (int)(intptr_t)job->buffer,
                                        (int)job->flags);
}

static int shutdown_transport(net_socket_t *s, int receive, int transmit)
{
    bsd_socket_t *state = bsd(s);
    if (!state || state->fd < 0) return s->domain == AF_UNIX ? 0 : -ENOTCONN;
    io_job_t job = {.fd = state->fd, .flags = transmit,
                    .buffer = (void *)(intptr_t)receive};
    return a20_bsd_executor_call(shutdown_job, &job);
}

typedef struct listen_job { int fd, backlog; } listen_job_t;
static int listen_job_run(void *argument)
{
    listen_job_t *job = argument;
    return a20_bsd_port_socket_listen(job->fd, job->backlog);
}

static int listen_transport(net_socket_t *s, int backlog)
{
    bsd_socket_t *state = bsd(s);
    if (!state || state->fd < 0 || s->type != SOCK_STREAM) return -EOPNOTSUPP;
    listen_job_t job = {state->fd, backlog};
    return a20_bsd_executor_call(listen_job_run, &job);
}

static void accept_pending(bsd_socket_t *state)
{
    net_socket_t *listener = state->socket;
    if (!listener->listening || state->kind != BSD_KIND_TCP) return;
    for (unsigned turn = 0; turn < BSD_CONNECT_POLLS; ++turn) {
        uint8_t peer[NET_SOCKADDR_MAX];
        size_t peer_len = sizeof(peer);
        int fd = a20_bsd_port_socket_accept(state->fd, peer, &peer_len);
        if (fd >= 0)
            scope_to_public(peer, peer_len);
        if (fd == -EAGAIN) return;
        if (fd < 0) {
            if (fd == -ECONNABORTED || fd == -EINTR) continue;
            return;
        }

        net_socket_t *child = net_socket_alloc();
        if (!child) {
            (void)a20_bsd_executor_call(close_job, (void *)(intptr_t)fd);
            return;
        }
        child->domain = listener->domain;
        child->type = SOCK_STREAM;
        child->protocol = listener->protocol;
        child->nonblock = 0;
        child->snd_buf = listener->snd_buf;
        child->rcv_buf = listener->rcv_buf;
        child->snd_autotune = listener->snd_autotune;
        child->rcv_autotune = listener->rcv_autotune;
        child->tcp_nodelay = listener->tcp_nodelay;
        child->tcp_congestion = listener->tcp_congestion;
        child->keepalive = listener->keepalive;
        child->keep_idle = listener->keep_idle;
        child->keep_intvl = listener->keep_intvl;
        child->keep_cnt = listener->keep_cnt;
        resource_namespace_t *net_ns = resource_ns_get(listener->net_ns);
        if (net_ns) {
            resource_ns_put(child->net_ns);
            child->net_ns = net_ns;
        }
        bsd_socket_t *child_state = state_attach(child);
        if (!child_state) {
            (void)a20_bsd_executor_call(close_job, (void *)(intptr_t)fd);
            net_socket_free(child);
            return;
        }
        child_state->fd = fd;
        __atomic_store_n(&child_state->loopback, loopback_peer(peer, peer_len),
                         __ATOMIC_RELAXED);
        readiness_add(child_state, fd);
        list_add(child_state);
        unsigned mask = (1u << 7) - 1;
        /* TCP attach enables autosizing. Set buffer sizes only for directions
         * in which the application requested a fixed size on the listener. */
        if (!child->snd_autotune) mask |= 1u << 7;
        if (!child->rcv_autotune) mask |= 1u << 8;
        options_apply(child, mask);

        uint8_t local[NET_SOCKADDR_MAX];
        size_t local_len = sizeof(local);
        if (a20_bsd_port_socket_getsockname(fd, local, &local_len) == 0) {
            memcpy(child->local, local, local_len);
            child->local_len = local_len;
            child->bound = 1;
        }
        if (peer_len <= sizeof(child->peer_addr)) {
            memcpy(child->peer_addr, peer, peer_len);
            child->peer_len = peer_len;
        }
        child->connected = 1;
        child->ever_connected = 1;

        int registered = net_register_socket_locked(child);
        if (registered < 0) {
            socket_destroy(child);
            net_socket_free(child);
            return;
        }
        uint64_t flags = net_sock_lock(listener);
        int pushed = listener->closed ? -ENOTCONN :
            net_accept_queue_push_locked(listener, child);
        net_sock_unlock(listener, flags);
        if (pushed < 0) {
            (void)net_socket_unregister(child);
            socket_destroy(child);
            net_socket_free(child);
            return;
        }
        wait_queue_wake_all(&listener->accept_waitq, 0, PROC_WAKE_EVENT);
    }
}

static unsigned transport_flags(const net_socket_t *s)
{
    bsd_socket_t *state = bsd((net_socket_t *)s);
    if (!state || state->fd < 0 || __atomic_load_n(&state->closing, __ATOMIC_ACQUIRE))
        return 0;
    return state->kind | (__atomic_load_n(&state->tx_blocked, __ATOMIC_ACQUIRE)
                          ? NET_SOCKET_TX_BLOCKED : 0);
}

static int has_transport(const net_socket_t *s) { return transport_flags(s) != 0; }
static int has_tcp(const net_socket_t *s) { return !!(transport_flags(s) & BSD_KIND_TCP); }
static uint32_t buffer_default(int send) { (void)send; return 65536; }

typedef struct {
    int fd, level, option;
    size_t length;
    uint8_t value[32];
} ipv6_option_job_t;

static int ipv6_option_run(void *argument)
{
    ipv6_option_job_t *job = argument;
    size_t index_offset = 0;
    if (job->option == IPV6_JOIN_GROUP || job->option == IPV6_LEAVE_GROUP)
        index_offset = 16;
    if (index_offset || job->option == IPV6_MULTICAST_IF) {
        unsigned index;
        memcpy(&index, job->value + index_offset, sizeof(index));
        if (index) {
            int native = a20_bsd_ifindex_to_bsd(index);
            if (native < 0)
                return native;
            index = (unsigned)native;
            memcpy(job->value + index_offset, &index, sizeof(index));
        }
    }
    return a20_bsd_port_socket_ipv6_option(job->fd, job->level, job->option,
                                           job->value, job->length);
}

static int option_validate(net_socket_t *s, int level, int option,
                           const void *value, size_t length)
{
    bsd_socket_t *state = bsd(s);
    if (s->domain != AF_INET6 || !state || state->fd < 0)
        return 0;
    size_t needed;
    if (level == IPPROTO_ICMPV6 && option == ICMP6_FILTER && s->type == SOCK_RAW)
        needed = 32;
    else if (level == IPPROTO_IPV6 &&
             (option == IPV6_JOIN_GROUP || option == IPV6_LEAVE_GROUP))
        needed = 20;
    else if (level == IPPROTO_IPV6 &&
             (option == IPV6_MULTICAST_IF || option == IPV6_MULTICAST_HOPS ||
              option == IPV6_MULTICAST_LOOP || option == IPV6_TCLASS ||
              option == IPV6_V6ONLY ||
              (option == IPV6_CHECKSUM && s->type == SOCK_RAW)))
        needed = sizeof(int);
    else
        return 0;

    if (!value || length < needed)
        return -EINVAL;
    ipv6_option_job_t job = {.fd = state->fd, .level = level, .option = option,
                             .length = needed};
    memcpy(job.value, value, needed);
    return a20_bsd_executor_call(ipv6_option_run, &job);
}

typedef struct option_job { int fd, level, option, value; } option_job_t;
static int option_job_run(void *argument)
{
    option_job_t *job = argument;
    return a20_bsd_port_socket_set_int(job->fd, job->level, job->option, job->value);
}

static void options_apply(net_socket_t *s, unsigned mask)
{
    bsd_socket_t *state = bsd(s);
    if (!state || state->fd < 0) return;
    option_job_t job = {.fd = state->fd};
    if (mask & (1u << 0)) {
        const char *name = s->tcp_congestion == 2 ? "cubic" : "newreno";
        (void)a20_bsd_port_socket_set_str_freebsd(state->fd, IPPROTO_TCP,
                                                  64 /* TCP_CONGESTION */,
                                                  name);
    }
    if (mask & (1u << 1)) {
        job.level = IPPROTO_TCP; job.option = TCP_NODELAY; job.value = s->tcp_nodelay;
        (void)a20_bsd_executor_call(option_job_run, &job);
    }
    if (mask & (1u << 2)) {
        job.level = SOL_SOCKET; job.option = SO_KEEPALIVE; job.value = s->keepalive;
        (void)a20_bsd_executor_call(option_job_run, &job);
    }
    if (mask & (1u << 3)) {
        job.level = SOL_SOCKET; job.option = SO_REUSEADDR; job.value = s->reuseaddr;
        (void)a20_bsd_executor_call(option_job_run, &job);
        if (state->kind == BSD_KIND_UDP) {
            /* The common layer checks that both Linux sockets set
             * SO_REUSEADDR. FreeBSD needs SO_REUSEPORT for a duplicate
             * unicast UDP bind. */
            job.option = SO_REUSEPORT;
            (void)a20_bsd_executor_call(option_job_run, &job);
        }
    }
    if (mask & (1u << 7)) {
        job.level = SOL_SOCKET; job.option = SO_SNDBUF; job.value = (int)s->snd_buf;
        (void)a20_bsd_executor_call(option_job_run, &job);
    }
    if (mask & (1u << 8)) {
        job.level = SOL_SOCKET; job.option = SO_RCVBUF; job.value = (int)s->rcv_buf;
        (void)a20_bsd_executor_call(option_job_run, &job);
    }
    if (mask & (1u << 4)) {
        job.level = IPPROTO_TCP; job.option = TCP_KEEPIDLE; job.value = s->keep_idle;
        (void)a20_bsd_executor_call(option_job_run, &job);
    }
    if (mask & (1u << 5)) {
        job.level = IPPROTO_TCP; job.option = TCP_KEEPINTVL; job.value = s->keep_intvl;
        (void)a20_bsd_executor_call(option_job_run, &job);
    }
    if (mask & (1u << 6)) {
        job.level = IPPROTO_TCP; job.option = TCP_KEEPCNT; job.value = s->keep_cnt;
        (void)a20_bsd_executor_call(option_job_run, &job);
    }
}

static uint32_t buffer_ceiling(net_socket_t *s, int is_snd)
{
    if (!s) return 0;
    if (s->type != SOCK_STREAM && s->type != SOCK_SEQPACKET)
        return is_snd ? NET_MAX_PAYLOAD : NET_DGRAM_RCV_BUF_DEFAULT;
    return 65536;
}

enum {
    PMTUDISC_DONT = 0,
    PMTUDISC_WANT = 1,
    PMTUDISC_DO = 2,
    PMTUDISC_PROBE = 3,
};
typedef struct pmtu_job {
    bsd_socket_t *state;
    int family, mode, set;
} pmtu_job_t;

static int pmtu_job_run(void *argument)
{
    pmtu_job_t *job = argument;
    bool ipv6 = job->family == AF_INET6;
    uint8_t *stored = &job->state->pmtu_mode[ipv6];
    if (job->state->fd < 0) return -ENOTSOCK;
    if (!job->set)
        return *stored ? *stored - 1 : PMTUDISC_WANT;
    if (job->mode < PMTUDISC_DONT || job->mode > 5)
        return -EINVAL;
    if (job->mode > PMTUDISC_PROBE)
        return -EOPNOTSUPP;
    int rc = a20_bsd_port_socket_set_int_freebsd(
        job->state->fd, ipv6 ? IPPROTO_IPV6 : IPPROTO_IP,
        ipv6 ? 62 /* IPV6_DONTFRAG */ : 67 /* IP_DONTFRAG */,
        job->mode >= PMTUDISC_DO);
    if (rc == 0)
        *stored = (uint8_t)(job->mode + 1);
    return rc;
}

static int pmtu_transport(net_socket_t *s, int family, int mode, int set)
{
    bsd_socket_t *state = bsd(s);
    if (!state || state->fd < 0 ||
        (s->domain != family &&
         (family != AF_INET || s->domain != AF_INET6 || s->ipv6_v6only)))
        return -EOPNOTSUPP;
    pmtu_job_t job = {state, family, mode, set};
    return a20_bsd_executor_call(pmtu_job_run, &job);
}

typedef struct raw_job {
    int fd, hdrincl;
    const void *buffer;
    size_t length;
    const void *address;
    size_t address_length;
} raw_job_t;

static int raw_job_run(void *argument)
{
    raw_job_t *job = argument;
    int one = job->hdrincl ? 1 : 0;
    (void)a20_bsd_port_socket_set_int_freebsd(job->fd, IPPROTO_IP,
                                              2 /* IP_HDRINCL */, one);
    io_job_t io = {job->fd, 0, job->buffer, job->length, job->address,
                   job->address_length, NULL};
    return send_job(&io);
}

static int raw_send_transport(net_socket_t *s, const void *buffer, size_t length,
                              const void *address, size_t address_length,
                              int hdrincl, int protocol)
{
    (void)protocol;
    bsd_socket_t *state = bsd(s);
    if (!state || state->fd < 0 || state->kind != BSD_KIND_RAW)
        return -EOPNOTSUPP;
    if (s->domain == AF_INET6) {
        io_job_t job = {state->fd, 0, buffer, length, address, address_length, NULL};
        return a20_bsd_executor_call(send_job, &job);
    }
    raw_job_t job = {state->fd, hdrincl, buffer, length, address,
                     address_length};
    return a20_bsd_executor_call(raw_job_run, &job);
}

static uint32_t buffer_in_force(net_socket_t *s, int is_snd)
{
    if (!s) return 0;
    uint32_t value = is_snd ? s->snd_buf : s->rcv_buf;
    uint32_t ceiling = buffer_ceiling(s, is_snd);
    return value < ceiling ? value : ceiling;
}

static void ip_effective(net_socket_t *s, uint8_t *ttl, uint8_t *tos,
                         uint8_t *mc_ttl)
{
    if (!s) return;
    if (ttl) *ttl = s->ip_ttl_set ? s->ip_ttl : 64;
    if (tos) *tos = s->ip_tos_set ? s->ip_tos : 0;
    if (mc_ttl) *mc_ttl = s->mc_ttl ? s->mc_ttl : 1;
}

static void ip_options_apply(net_socket_t *s)
{
    bsd_socket_t *state = bsd(s);
    if (!state || state->fd < 0 || s->domain != AF_INET) return;
    option_job_t job = {.fd = state->fd, .level = IPPROTO_IP};
    uint8_t ttl, tos, mc_ttl;
    ip_effective(s, &ttl, &tos, &mc_ttl);
    job.option = IP_TTL; job.value = ttl;
    (void)a20_bsd_executor_call(option_job_run, &job);
    job.option = IP_TOS; job.value = tos;
    (void)a20_bsd_executor_call(option_job_run, &job);
    job.option = 33; job.value = mc_ttl; /* Linux IP_MULTICAST_TTL wire value. */
    (void)a20_bsd_executor_call(option_job_run, &job);
    job.option = 34; job.value = s->mc_loop != 0;
    (void)a20_bsd_executor_call(option_job_run, &job);
}

typedef struct {
    bsd_socket_t *state;
    const char *name;
    int index;
} bind_device_job_t;

static void publish_bound_device(bsd_socket_t *state, const char *name)
{
    uint64_t flags = net_sock_lock(state->socket);
    strncpy(state->bound_device, name, sizeof(state->bound_device) - 1);
    state->bound_device[sizeof(state->bound_device) - 1] = '\0';
    net_sock_unlock(state->socket, flags);
}

static int bind_datagram_device_run(void *argument)
{
    bind_device_job_t *job = argument;
    bsd_socket_t *state = job->state;
    if (state->fd < 0)
        return -ENOTSOCK;
    int index = job->index ? a20_bsd_ifindex_to_bsd(job->index) : 0;
    if (index < 0)
        return index;
    if (state->bound_if != (unsigned)index) {
        int result = state->socket->domain == AF_INET6 ?
                     a20_bsd_port_socket_bind_if6(state->fd, index) :
                     a20_bsd_port_socket_bind_if4(state->fd, index);
        if (result < 0)
            return result;
        state->bound_if = index;
    }
    publish_bound_device(state, job->name);
    return 0;
}

static int bind_device(net_socket_t *s, const char *name)
{
    bsd_socket_t *state = bsd(s);
    if (!state) return -ENOTSOCK;
    if (!name) name = "";
    int index = name[0] ? ifreq_name_index(name) : 0;
    if (index < 0) return -ENODEV;
    if ((s->domain == AF_INET && state->kind == BSD_KIND_UDP) ||
        (s->domain == AF_INET6 && (state->kind == BSD_KIND_UDP || state->kind == BSD_KIND_RAW))) {
        bind_device_job_t job = {state, name, index};
        return a20_bsd_executor_call(bind_datagram_device_run, &job);
    }
    /* Preserve the legacy primary-device compatibility for other sockets. */
    if (index && index != net_stack_if_default_index())
        return -EOPNOTSUPP;
    publish_bound_device(state, name);
    return 0;
}

static int bound_device(net_socket_t *s, char name[16])
{
    bsd_socket_t *state = bsd(s);
    if (!state) return -ENOTSOCK;
    if (name) {
        uint64_t flags = net_sock_lock(s);
        memcpy(name, state->bound_device, sizeof(state->bound_device));
        net_sock_unlock(s, flags);
    }
    return 0;
}

typedef struct recverr_job { net_socket_t *s; int enable; } recverr_job_t;
static int recverr_run(void *argument)
{
    recverr_job_t *job = argument;
    net_socket_t *s = job->s;
    bsd_socket_t *state = bsd(s);
    if (!state || __atomic_load_n(&state->fd, __ATOMIC_ACQUIRE) < 0 ||
        __atomic_load_n(&state->closing, __ATOMIC_ACQUIRE)) return -ENOTSOCK;
    int index = s->domain == AF_INET ? 0 : 1;
    if (job->enable && error_readers[index] < 0) {
        int fd = a20_bsd_port_socket_create(s->domain, SOCK_RAW, index ? 58 : 1);
        if (fd < 0) return fd;
        error_readers[index] = fd;
        if (a20_bsd_port_readiness_add(fd, &error_readers[index]) < 0)
            __atomic_store_n(&readiness_broken, 1, __ATOMIC_RELEASE);
    }
    uint64_t flags = net_sock_lock(s);
    if (s->domain == AF_INET) s->ipv4_recv_err = job->enable;
    else s->ipv6_recv_err = job->enable;
    net_sock_unlock(s, flags);
    if (!job->enable) net_error_purge(s);
    return 0;
}

static int recverr_transport(net_socket_t *s, int enable)
{
    if (!s || s->type != SOCK_DGRAM ||
        (s->domain != AF_INET && s->domain != AF_INET6) ||
        !resource_ns_is_initial(s->net_ns)) return -EOPNOTSUPP;
    recverr_job_t job = {s, enable};
    return a20_bsd_executor_call(recverr_run, &job);
}

static int error_address_matches(const uint8_t *address, size_t length,
                                  int family, const uint8_t *ip,
                                  const uint8_t port[2], int wildcard)
{
    size_t minimum = family == AF_INET ? 16 : 28;
    size_t offset = family == AF_INET ? 4 : 8;
    size_t bytes = family == AF_INET ? 4 : 16;
    if (length < minimum || memcmp(address + 2, port, 2)) return 0;
    if (!memcmp(address + offset, ip, bytes)) return 1;
    if (!wildcard) return 0;
    for (size_t i = 0; i < bytes; i++) if (address[offset+i]) return 0;
    return 1;
}

static void deliver_error(int family, const uint8_t *packet, size_t length,
                           const uint8_t *offender, size_t offender_len,
                           const a20_bsd_pktinfo_t *pinfo)
{
    net_icmp_error_t parsed;
    if (!net_icmp_error_parse(family, packet, length, &parsed)) return;
    size_t count = 0;
    uint64_t flags = spin_lock_irqsave(&sockets_lock);
    for (bsd_socket_t *state = sockets; state && count < NET_MAX_SOCKETS;
         state = state->next) {
        net_socket_t *s = state->socket;
        if (s->domain == family && s->type == SOCK_DGRAM &&
            !__atomic_load_n(&state->closing, __ATOMIC_ACQUIRE)) {
            net_socket_t *held = net_socket_ref(s);
            if (held) error_targets[count++] = held;
        }
    }
    spin_unlock_irqrestore(&sockets_lock, flags);
    for (size_t i = 0; i < count; i++) {
        net_socket_t *s = error_targets[i];
        bsd_socket_t *state = bsd(s);
        flags = net_sock_lock(s);
        int enabled = family == AF_INET ? s->ipv4_recv_err : s->ipv6_recv_err;
        net_sock_unlock(s, flags);
        int fd = state ? __atomic_load_n(&state->fd, __ATOMIC_ACQUIRE) : -1;
        if (!enabled || !state || __atomic_load_n(&state->closing, __ATOMIC_ACQUIRE) || fd < 0 ||
            !resource_ns_is_initial(s->net_ns) ||
            (state->bound_if && pinfo->ifindex != state->bound_if)) goto next;
        uint8_t address[NET_SOCKADDR_MAX];
        size_t n = sizeof(address);
        if (a20_bsd_port_socket_getsockname(fd, address, &n) < 0 ||
            !error_address_matches(address, n, family, parsed.source,
                                   parsed.source_port, 1)) goto next;
        n = sizeof(address);
        int peer = a20_bsd_port_socket_getpeername(fd, address, &n);
        if ((peer == 0 && !error_address_matches(address, n, family,
                               parsed.destination, parsed.destination_port, 0)) ||
            (peer < 0 && peer != -ENOTCONN)) goto next;
        uint8_t destination[28] = {0}, origin[28] = {0};
        uint16_t output_family = (uint16_t)family;
        memcpy(destination, &output_family, sizeof(output_family));
        memcpy(destination + 2, parsed.destination_port, 2);
        memcpy(destination + (family == AF_INET ? 4 : 8), parsed.destination,
               family == AF_INET ? 4 : 16);
        size_t address_len = family == AF_INET ? 16 : 28;
        if (offender_len >= address_len) memcpy(origin, offender, address_len);
        origin[2] = origin[3] = 0;
        scope_to_public(origin, address_len);
        net_extended_error_t error = {
            .error = parsed.error, .origin = parsed.origin,
            .type = parsed.type, .code = parsed.code, .info = parsed.info,
        };
        if (net_error_enqueue(s, &error, destination, origin, address_len,
                              packet + parsed.payload_offset, parsed.payload_len) == 0)
            (void)a20_bsd_port_socket_error(fd);
next:
        net_socket_free(s);
        error_targets[i] = NULL;
    }
}

static void receive_errors(int index)
{
    if (error_readers[index] < 0 || !rx_datagram) return;
    for (unsigned i = 0; i < BSD_RX_DRAIN; i++) {
        uint8_t offender[NET_SOCKADDR_MAX] = {0};
        size_t n = sizeof(offender);
        a20_bsd_pktinfo_t info;
        int got = a20_bsd_port_socket_recv_meta(error_readers[index], rx_datagram,
            NET_MAX_PAYLOAD, MSG_DONTWAIT, offender, &n, &info);
        if (got <= 0) return;
        deliver_error(index ? AF_INET6 : AF_INET, rx_datagram, (size_t)got,
                       offender, n, &info);
    }
}

static void fill_recv_meta(const net_socket_t *s,
                           const a20_bsd_pktinfo_t *pinfo,
                           net_recv_meta_t *meta)
{
    memset(meta, 0, sizeof(*meta));
    meta->has_pktinfo = 1;
    meta->pktinfo_family = pinfo->family;
    uint32_t public_index = 0;
    uint8_t local_ip[4] = {0, 0, 0, 0};
    int mapped = pinfo->ifindex ?
        a20_bsd_nic_public_ifindex(pinfo->ifindex, local_ip,
                                   &public_index) : -ENODEV;
    if (mapped != 0 && pinfo->ifindex) {
        int index = a20_bsd_ifindex_to_public(pinfo->ifindex);
        if (index > 0) public_index = index;
    }
    meta->pktinfo_ifindex = public_index;
    if (pinfo->family == AF_INET) {
        memcpy(meta->pktinfo.ipv4.destination, pinfo->address, 4);
        if (mapped == 0)
            memcpy(meta->pktinfo.ipv4.local, local_ip, 4);
        else if (s->local_len >= 8)
            memcpy(meta->pktinfo.ipv4.local, s->local + 4, 4);
    } else {
        memcpy(meta->pktinfo_addr, pinfo->address, 16);
    }
    if (pinfo->hoplimit) {
        meta->has_hoplimit = 1;
        meta->hoplimit = pinfo->hoplimit;
    }
    if (pinfo->has_tclass) {
        meta->has_tclass = 1;
        meta->tclass = pinfo->tclass;
    }
}

static int receive_one(bsd_socket_t *state, uint64_t stream_ready)
{
    net_socket_t *s = state->socket;
    int woke = 0;
    unsigned i;
    for (i = 0; i < BSD_RX_DRAIN; ++i) {
        if (__atomic_load_n(&state->closing, __ATOMIC_ACQUIRE) || state->fd < 0 ||
            __atomic_load_n(&state->connecting, __ATOMIC_ACQUIRE)) break;
        uint64_t flags = net_sock_lock(s);
        int full = s->closed || s->rx_count >= NET_MAX_QUEUE;
        net_sock_unlock(s, flags);
        if (full) break;

        uint8_t address[NET_SOCKADDR_MAX];
        size_t address_length = sizeof(address);
        size_t capacity = state->kind == BSD_KIND_TCP ? BSD_RX_CHUNK
                                                      : NET_MAX_PAYLOAD;
        net_msg_t *pre = NULL;
        uint8_t *pre_buf = NULL;
        void *buffer = NULL;
        if (state->kind == BSD_KIND_TCP && stream_ready > 0) {
            if (stream_ready < capacity) capacity = (size_t)stream_ready;
            pre = net_msg_alloc_buf(capacity, &pre_buf);
            buffer = pre_buf ? (void *)pre_buf : (void *)rx_stream;
        } else {
            buffer = state->kind == BSD_KIND_TCP ? (void *)rx_stream
                                                 : (void *)rx_datagram;
        }
        if (!buffer) break;
        a20_bsd_pktinfo_t pinfo;
        __atomic_add_fetch(&rx_probes, 1, __ATOMIC_RELAXED);
        int got = a20_bsd_port_socket_recv_meta(state->fd, buffer, capacity, 0,
                                                address, &address_length,
                                                &pinfo);
        if (got == -EAGAIN) {
            if (pre) net_msg_free(pre);
            break;
        }
        if (got < 0) {
            if (pre) net_msg_free(pre);
            if (got == -ENOTCONN || got == -EINVAL) break;
            flags = net_sock_lock(s);
            s->pending_error = -got;
            if (state->kind == BSD_KIND_TCP) s->peer_closed = 1;
            net_sock_unlock(s, flags);
            woke = 1;
            break;
        }
        if (state->bound_if && pinfo.ifindex != state->bound_if) {
            if (pre) net_msg_free(pre);
            continue;
        }
        if (got == 0) {
            if (pre) net_msg_free(pre);
            if (state->kind != BSD_KIND_TCP) break;
            flags = net_sock_lock(s);
            s->peer_closed = 1;
            net_sock_unlock(s, flags);
            woke = 1;
            break;
        }
        net_recv_meta_t meta;
        const net_recv_meta_t *meta_ptr = NULL;
        if (pinfo.valid) {
            fill_recv_meta(s, &pinfo, &meta);
            meta_ptr = &meta;
        }
        scope_to_public(address, address_length);
        flags = net_sock_lock(s);
        int queued = s->closed ? -ENOTCONN :
            pre ? net_enqueue_msg_prealloc_locked_meta(s, pre, (size_t)got,
                                                       address, address_length,
                                                       meta_ptr)
                : net_enqueue_msg_locked_meta(s, buffer, (size_t)got, address,
                                              address_length, meta_ptr);
        net_sock_unlock(s, flags);
        if (queued < 0) {
            if (pre) net_msg_free(pre);
            __atomic_add_fetch(&rx_drops, 1, __ATOMIC_RELAXED);
            break;
        }
        woke = 1;
        if (stream_ready != 0) {
            if ((uint64_t)got >= stream_ready) break;
            stream_ready -= (uint64_t)got;
        }
    }
    if (woke)
        wait_queue_wake_all(&s->read_waitq, 0, PROC_WAKE_EVENT);
    return i == BSD_RX_DRAIN;
}

static int progress_socket(bsd_socket_t *state, int do_io,
                           uint64_t stream_ready)
{
    if (__atomic_load_n(&state->closing, __ATOMIC_ACQUIRE) || state->fd < 0)
        return 0;
    net_socket_t *s = net_socket_ref(state->socket);
    if (!s) return 0;
    int more = 0;
    if (__atomic_load_n(&readiness_broken, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&state->tx_blocked, __ATOMIC_ACQUIRE) &&
        a20_bsd_port_socket_poll(state->fd, POLLOUT) != 0)
        publish_write_space(state);
    if (__atomic_load_n(&state->connecting, __ATOMIC_ACQUIRE)) {
        uint8_t address[NET_SOCKADDR_MAX];
        size_t length = sizeof(address);
        int peer = a20_bsd_port_socket_getpeername(state->fd, address, &length);
        int error = peer == 0 ? 0 : a20_bsd_port_socket_error(state->fd);
        if (error > 0)
            connect_finish(state, -error);
        else if (peer == 0)
            connect_finish(state, 0);
    }
    if (do_io && !__atomic_load_n(&state->connecting, __ATOMIC_ACQUIRE)) {
        if (s->listening && state->kind == BSD_KIND_TCP)
            accept_pending(state);
        else
            more = receive_one(state, stream_ready);
    }
    net_socket_free(s);
    return more;
}

/* Detach the list so a concurrent close always observes a consistent state,
 * reinsert live entries, and give pending connects their completion check.
 * The sweep is syscall-free for everything except in-flight connects. */
static void progress_sweep(int do_io)
{
    uint64_t flags = spin_lock_irqsave(&sockets_lock);
    bsd_socket_t *pending = sockets;
    sockets = NULL;
    spin_unlock_irqrestore(&sockets_lock, flags);

    while (pending) {
        bsd_socket_t *state = pending;
        pending = state->next;
        state->next = NULL;
        if (!__atomic_load_n(&state->closing, __ATOMIC_ACQUIRE))
            list_add(state);
        (void)progress_socket(state, do_io, 0);
    }
}

static int socket_progress_ready(a20_bsd_ready_t *ready, unsigned capacity,
                                 int *more_out)
{
    int count = a20_bsd_port_readiness_wait(ready, capacity);
    for (int i = 0; i < count; ++i) {
        if (ready[i].tag == &error_readers[0]) { receive_errors(0); continue; }
        if (ready[i].tag == &error_readers[1]) { receive_errors(1); continue; }
        bsd_socket_t *state = ready[i].tag;
        if (!state || state->fd != ready[i].fd)
            continue;
        if (ready[i].flags & A20_BSD_READY_WRITE)
            publish_write_space(state);
        else {
            uint64_t stream_ready = state->kind == BSD_KIND_TCP &&
                                    !(ready[i].flags & A20_BSD_READY_EOF)
                                        ? ready[i].readable_bytes : 0;
            if (progress_socket(state, 1, stream_ready) && more_out)
                *more_out = 1;
        }
    }
    return count;
}

/* A loopback packet is already in the local protocol domain. Process
 * readiness inline and flush the resulting loopback TCP ACK / window update
 * in the same domain hold so neither side waits for the worker or timer. */
static void loopback_send_progress(void *argument)
{
    (void)argument;
    if (__atomic_load_n(&readiness_broken, __ATOMIC_ACQUIRE)) {
        a20_bsd_executor_notify();
        return;
    }
    a20_bsd_ready_t ready[BSD_INLINE_READY_BATCH];
    int need_notify = 0, last_count = 0;
    for (unsigned pass = 0; pass < 2; ++pass) {
        a20_bsd_port_protocol_progress();
        int more = 0;
        last_count = socket_progress_ready(ready, ARRAY_SIZE(ready), &more);
        if (last_count < 0) {
            __atomic_store_n(&readiness_broken, 1, __ATOMIC_RELEASE);
            a20_bsd_executor_notify();
            return;
        }
        if (last_count >= (int)ARRAY_SIZE(ready) || more) need_notify = 1;
        if (last_count == 0) break;
    }
    if (last_count > 0) a20_bsd_port_protocol_progress();
    if (need_notify) a20_bsd_executor_notify();
}

void a20_bsd_socket_progress(void)
{
    if (__atomic_load_n(&readiness_broken, __ATOMIC_ACQUIRE)) {
        receive_errors(0); receive_errors(1);
        progress_sweep(1);
        return;
    }
    if (__atomic_load_n(&connecting_count, __ATOMIC_ACQUIRE))
        progress_sweep(0);

    a20_bsd_ready_t ready[BSD_READY_BATCH];
    for (unsigned round = 0; round < BSD_READY_ROUNDS; ++round) {
        int count = socket_progress_ready(ready, BSD_READY_BATCH, NULL);
        if (count < 0) {
            /* A broken kqueue must never stall the data plane. */
            __atomic_store_n(&readiness_broken, 1, __ATOMIC_RELEASE);
            progress_sweep(1);
            return;
        }
        if (count == 0) break;
        /* Flush loopback TCP ACKs / window updates generated by drains. */
        a20_bsd_port_protocol_progress();
    }
}

int a20_bsd_socket_runtime_init(void)
{
    if (!rx_stream) rx_stream = kmalloc(BSD_RX_CHUNK);
    if (!rx_datagram) rx_datagram = kmalloc(NET_MAX_PAYLOAD);
    return rx_stream && rx_datagram ? 0 : -ENOMEM;
}

int a20_bsd_socket_format_status(char *buffer, size_t size)
{
    return snprintf(buffer, size, "bsd_rx_drops: %lu\nbsd_recv_probes: %lu\n",
                    rx_drops, __atomic_load_n(&rx_probes, __ATOMIC_RELAXED));
}

static void close_pcb(net_socket_t *s) { socket_destroy(s); }
static void drop_pcb(net_socket_t *s) { socket_destroy(s); }
static void accept_child_ready(net_socket_t *s) { (void)s; }
typedef struct { uint32_t multiaddr, ifaddr; int ifindex; } bsd_ip_mreqn_t;
typedef struct multicast_job {
    int fd;
    uint32_t group, ifaddr;
    int join;
} multicast_job_t;

static int multicast_job_run(void *argument)
{
    multicast_job_t *job = argument;
    return a20_bsd_port_socket_multicast(job->fd, job->group, job->ifaddr,
                                         job->join);
}

int a20_net_option_group_membership(void *sp, const void *request, int join)
{
    net_socket_t *s = sp;
    bsd_socket_t *state = bsd(s);
    if (!state || state->fd < 0 || !request || s->domain != AF_INET)
        return -EOPNOTSUPP;
    const bsd_ip_mreqn_t *mreq = request;
    multicast_job_t job = {
        .fd = state->fd,
        .group = mreq->multiaddr,
        .ifaddr = mreq->ifaddr,
        .join = join,
    };
    if (!job.ifaddr && mreq->ifindex) {
        uint8_t mask[4], gw[4];
        if (net_stack_if_get_addr((unsigned)mreq->ifindex, (uint8_t *)&job.ifaddr,
                                  mask, gw) < 0)
            return -ENODEV;
    }
    return a20_bsd_executor_call(multicast_job_run, &job);
}

typedef struct control_job {
    int fd, flags, tos;
    const void *buffer;
    size_t length;
    const void *address;
    size_t address_length;
    uint8_t source_v4[4];
} control_job_t;

static int control_job_run(void *argument)
{
    control_job_t *job = argument;
    return a20_bsd_port_socket_send_control(
        job->fd, job->buffer, job->length, job->flags, job->address,
        job->address_length, job->source_v4, job->tos);
}

static int send_udp_control(net_socket_t *s, const void *b, size_t n, int f,
                            const void *a, size_t an,
                            const net_datagram_control_t *c)
{
    bsd_socket_t *state = bsd(s);
    if (!state || state->fd < 0 ||
        (s->domain != AF_INET && s->domain != AF_INET6) ||
        s->type != SOCK_DGRAM)
        return -EOPNOTSUPP;
    control_job_t job;
    memset(&job, 0, sizeof(job));
    job.fd = state->fd;
    job.flags = f;
    job.buffer = b;
    job.length = n;
    job.address = a;
    job.address_length = an;
    job.tos = c && c->has_tos ? c->tos : -1;
    if (c) {
        memcpy(job.source_v4, &c->source_v4, 4);
        /* FreeBSD has no per-datagram interface selector for IPv4.  Choosing
         * the interface's source address selects the same route in practice
         * and keeps the contract honest instead of silently ignoring it. */
        if (!job.source_v4[0] && !job.source_v4[1] &&
            !job.source_v4[2] && !job.source_v4[3] && c->ifindex) {
            uint8_t mask[4], gw[4];
            if (net_stack_if_get_addr(c->ifindex, job.source_v4, mask, gw) < 0)
                return -ENODEV;
        }
    }
    return a20_bsd_executor_call(control_job_run, &job);
}
#define BSD_SIOCGIFNAME     0x8910
#define BSD_SIOCGIFCONF     0x8912
#define BSD_SIOCGIFINDEX    0x8933
#define BSD_SIOCGIFFLAGS    0x8913
#define BSD_SIOCSIFFLAGS    0x8914
#define BSD_SIOCGIFADDR     0x8915
#define BSD_SIOCSIFADDR     0x8916
#define BSD_SIOCGIFDSTADDR  0x8917
#define BSD_SIOCSIFDSTADDR  0x8918
#define BSD_SIOCGIFBRDADDR  0x8919
#define BSD_SIOCSIFBRDADDR  0x891a
#define BSD_SIOCGIFNETMASK  0x891b
#define BSD_SIOCSIFNETMASK  0x891c
#define BSD_SIOCGIFMTU      0x8921
#define BSD_SIOCSIFMTU      0x8922
#define BSD_SIOCGIFHWADDR   0x8927
#define BSD_SIOCSARP        0x8955
#define BSD_SIOCGIFTXQLEN   0x8942
#define BSD_SIOCSIFTXQLEN   0x8943
#define BSD_IFNAMSIZ        16
#define BSD_IFF_UP          0x1
#define BSD_IFF_BROADCAST   0x2
#define BSD_IFF_LOOPBACK    0x8
#define BSD_IFF_RUNNING     0x40
#define BSD_ARPHRD_ETHER    1
#define BSD_ARPHRD_LOOPBACK 772

struct bsd_ifreq {
    char name[BSD_IFNAMSIZ];
    union {
        uint8_t raw[16];
        struct { uint16_t family, port; uint32_t address; uint8_t zero[8]; } addr;
        struct { unsigned long start, end; unsigned short base; uint8_t irq, dma; unsigned short port; } map;
        void *data;
        short flags;
        int value;
    } u;
};
struct bsd_ifconf { int length; void *buffer; };
_Static_assert(sizeof(struct bsd_ifreq) == 40, "Linux ifreq wire size");

static int ifreq_name_index(const char *name)
{
    if (!name[0] || !strcmp(name, "a20n0") || !strcmp(name, "en2") ||
        !strcmp(name, "eth0") || !strcmp(name, "net0"))
        return net_stack_if_default_index();
    if (!strcmp(name, "lo")) return 2;
    if (!strcmp(name, "en2")) return 1;
    nl_link_out_t links[32];
    int count = net_stack_interface_snapshot(links, 32);
    for (int i = 0; i < count; ++i)
        if (!strcmp(links[i].name, name))
            return (int)links[i].index;
    return -ENODEV;
}

static int ifreq_put_addr(void *uarg, uint16_t family, const void *bytes,
                          size_t length)
{
    uint8_t out[16];
    memset(out, 0, sizeof(out));
    out[0] = (uint8_t)(family & 0xff);
    out[1] = (uint8_t)(family >> 8);
    size_t offset = family == 2 ? 4 : 2;
    if (length > sizeof(out) - offset) length = sizeof(out) - offset;
    memcpy(out + offset, bytes, length);
    return copy_to_user((uint8_t *)uarg + BSD_IFNAMSIZ, out, sizeof(out)) < 0
           ? -EFAULT : 0;
}

static int ifconf_fill(void *uarg)
{
    struct bsd_ifconf conf;
    if (copy_from_user(&conf, uarg, sizeof(conf)) < 0) return -EFAULT;
    /* a20n0 and lo are always projected, even while the NIC is detached, which
     * is the historical SIOCGIFCONF contract.  TUN instances are appended from
     * the same snapshot if_nametoindex() uses. */
    nl_link_out_t links[32];
    int link_count = net_stack_interface_snapshot(links, 32);
    int tun_count = 0;
    for (int i = 0; i < link_count; ++i)
        if (links[i].index >= 3) tun_count++;
    int needed = (2 + tun_count) * (int)sizeof(struct bsd_ifreq);
    if (!conf.buffer) {
        conf.length = needed;
        return copy_to_user(uarg, &conf, sizeof(conf)) < 0 ? -EFAULT : 0;
    }
    int used = 0;
    for (int slot = 0; slot < 2 + tun_count; ++slot) {
        if (used + (int)sizeof(struct bsd_ifreq) > conf.length) break;
        struct bsd_ifreq row;
        memset(&row, 0, sizeof(row));
        unsigned index = slot == 0 ? 1u : slot == 1 ? 2u : 0u;
        if (slot < 2) {
            if (slot == 0) strcpy(row.name, "a20n0"); else strcpy(row.name, "lo");
        } else {
            int wanted = slot - 2, seen = 0;
            for (int i = 0; i < link_count; ++i) {
                if (links[i].index < 3) continue;
                if (seen++ != wanted) continue;
                index = links[i].index;
                strncpy(row.name, links[i].name, sizeof(row.name) - 1);
                break;
            }
        }
        if (!index) break;
        uint8_t ip[4], mask[4], gateway[4];
        if (net_stack_if_get_addr(index, ip, mask, gateway) == 0) {
            row.u.addr.family = 2;
            memcpy(&row.u.addr.address, ip, 4);
        }
        if (copy_to_user((uint8_t *)conf.buffer + used, &row, sizeof(row)) < 0)
            return -EFAULT;
        used += sizeof(row);
    }
    conf.length = used;
    return copy_to_user(uarg, &conf, sizeof(conf)) < 0 ? -EFAULT : 0;
}

static int ifname_for_index(int index, char *out, size_t size)
{
    if (index == 1) { strncpy(out, "en2", size - 1); out[size - 1] = 0; return 0; }
    if (index == 2) { strncpy(out, "lo", size - 1); out[size - 1] = 0; return 0; }
    nl_link_out_t links[32];
    int count = net_stack_interface_snapshot(links, 32);
    for (int i = 0; i < count; ++i) {
        if ((int)links[i].index != index) continue;
        strncpy(out, links[i].name, size - 1);
        out[size - 1] = 0;
        return 0;
    }
    return -ENODEV;
}

/*
 * SIOCSARP: pre-load a neighbour entry for an address that cannot answer ARP
 * yet.  dnsmasq does this before unicasting a DHCP OFFER/ACK to a client that
 * has not configured the offered address.  Only complete Ethernet entries are
 * accepted (ATF_COM), matching what a DHCP server asks for.
 */
static int interface_set_arp(net_socket_t *s, void *argument)
{
    struct {
        uint8_t protocol[16];
        uint8_t hardware[16];
        int flags;
        uint8_t netmask[16];
        char device[BSD_IFNAMSIZ];
    } request;
    if (!s) return -ENOTSOCK;
    if (!userns_capable(proc_current(), s->net_ns->owner, CAP_NET_ADMIN))
        return -EPERM;
    if (!resource_ns_is_initial(s->net_ns)) return -EOPNOTSUPP;
    if (copy_from_user(&request, argument, sizeof(request)) < 0) return -EFAULT;
    uint16_t family, hardware;
    uint32_t address;
    memcpy(&family, request.protocol, sizeof(family));
    memcpy(&hardware, request.hardware, sizeof(hardware));
    memcpy(&address, request.protocol + 4, sizeof(address));
    if (family != 2 /* AF_INET */ || hardware != BSD_ARPHRD_ETHER) return -EINVAL;
    if (request.flags != 2 /* ATF_COM */) return -EOPNOTSUPP;
    request.device[BSD_IFNAMSIZ - 1] = 0;
    if (!request.device[0]) return -ENODEV;
    int index = ifreq_name_index(request.device);
    if (index < 0) return index;
    return net_stack_neighbor_update_v4((uint32_t)index, address,
                                        request.hardware + 2);
}

static int interface_ioctl(net_socket_t *s, unsigned long request, void *argument)
{
    if (!argument) return -EFAULT;
    /* Every S* request changes host interface state.  The BSD backend has no
     * per-netns device set, so authority is CAP_NET_ADMIN in the initial user
     * namespace; the G* requests remain readable to everyone. */
    switch (request) {
    case BSD_SIOCSIFMTU: case BSD_SIOCSIFFLAGS: case BSD_SIOCSIFADDR:
    case BSD_SIOCSIFNETMASK: case BSD_SIOCSIFTXQLEN:
        if (!proc_has_cap(proc_current(), CAP_NET_ADMIN))
            return -EPERM;
        break;
    default:
        break;
    }
    if (request == BSD_SIOCGIFCONF) return ifconf_fill(argument);
    if (request == BSD_SIOCSARP) return interface_set_arp(s, argument);
    struct bsd_ifreq ifr;
    if (copy_from_user(&ifr, argument, sizeof(ifr)) < 0) return -EFAULT;
    ifr.name[BSD_IFNAMSIZ - 1] = 0;
    int index = request == BSD_SIOCGIFNAME
        ? ifr.u.value : ifreq_name_index(ifr.name);
    if (index < 0) return index;

    switch (request) {
    case BSD_SIOCGIFNAME:
        if (ifname_for_index(index, ifr.name, sizeof(ifr.name)) < 0)
            return -ENODEV;
        return copy_to_user(argument, &ifr, sizeof(ifr)) < 0 ? -EFAULT : 0;
    case BSD_SIOCGIFINDEX:
    case BSD_SIOCGIFMTU:
    case BSD_SIOCGIFTXQLEN: {
        int value = request == BSD_SIOCGIFINDEX ? index :
                    request == BSD_SIOCGIFTXQLEN ? 1000 :
                    net_stack_if_mtu((unsigned)index);
        if (value < 0) return value;
        return copy_to_user((uint8_t *)argument + BSD_IFNAMSIZ, &value,
                            sizeof(value)) < 0 ? -EFAULT : 0;
    }
    case BSD_SIOCSIFMTU:
        if (ifr.u.value < 0 || ifr.u.value > 65535) return -EINVAL;
        return net_stack_if_set_mtu((unsigned)index, (uint16_t)ifr.u.value);
    case BSD_SIOCSIFTXQLEN:
        return 0;
    case BSD_SIOCGIFFLAGS: {
        short value = BSD_IFF_BROADCAST;
        if (index == 2) value |= BSD_IFF_LOOPBACK;
        if (net_stack_if_up((unsigned)index)) {
            value |= BSD_IFF_UP;
            if (a20_bsd_if_carrier((unsigned)index))
                value |= BSD_IFF_RUNNING;
        }
        return copy_to_user((uint8_t *)argument + BSD_IFNAMSIZ, &value,
                            sizeof(value)) < 0 ? -EFAULT : 0;
    }
    case BSD_SIOCSIFFLAGS: {
        uint32_t value = (ifr.u.flags & BSD_IFF_UP) ? NLRT_IF_FLAGS_UP : 0;
        return net_stack_if_set_flags((unsigned)index, value,
                                      NLRT_IF_FLAGS_UP);
    }
    case BSD_SIOCGIFHWADDR: {
        uint8_t mac[6];
        if (index == 2) memset(mac, 0, sizeof(mac));
        else {
            int result = net_stack_if_hwaddr((unsigned)index, mac);
            if (result < 0) return result;
        }
        return ifreq_put_addr(argument,
                              index == 2 ? BSD_ARPHRD_LOOPBACK : BSD_ARPHRD_ETHER,
                              mac, sizeof(mac));
    }
    case BSD_SIOCGIFADDR:
    case BSD_SIOCGIFNETMASK:
    case BSD_SIOCGIFDSTADDR:
    case BSD_SIOCGIFBRDADDR: {
        uint8_t ip[4], mask[4], gateway[4];
        int result = net_stack_if_get_addr((unsigned)index, ip, mask, gateway);
        if (result < 0) return result;
        if (request == BSD_SIOCGIFADDR)
            return ifreq_put_addr(argument, 2, ip, 4);
        if (request == BSD_SIOCGIFNETMASK)
            return ifreq_put_addr(argument, 2, mask, 4);
        uint8_t broadcast[4];
        for (unsigned i = 0; i < 4; ++i) broadcast[i] = ip[i] | (uint8_t)~mask[i];
        return ifreq_put_addr(argument, 2, broadcast, 4);
    }
    case BSD_SIOCSIFADDR:
    case BSD_SIOCSIFNETMASK: {
        uint8_t ip[4], mask[4], gateway[4];
        int result = net_stack_if_get_addr((unsigned)index, ip, mask, gateway);
        if (result < 0) return result;
        if (ifr.u.addr.family != 2) return -EINVAL;
        if (request == BSD_SIOCSIFADDR)
            memcpy(ip, &ifr.u.addr.address, 4);
        else
            memcpy(mask, &ifr.u.addr.address, 4);
        return net_stack_if_set_addr((unsigned)index, ip, mask, gateway);
    }
    case BSD_SIOCSIFDSTADDR:
    case BSD_SIOCSIFBRDADDR:
        return -EOPNOTSUPP;
    default:
        return -EOPNOTSUPP;
    }
}

const net_socket_ops_t a20_bsd_socket_ops = {
    .open = socket_init,
    .close = socket_destroy,
    .release = state_release,
    .bind = bind_pcb,
    .connect = connect_transport,
    .listen = listen_transport,
    .send = sendto_transport,
    .shutdown = shutdown_transport,
    .accept_ready = accept_child_ready,
    .rx_space = a20_bsd_executor_notify,
    .close_pcb = close_pcb,
    .drop_pcb = drop_pcb,
    .has_transport = has_transport,
    .has_stream = has_tcp,
    .flags = transport_flags,
};

const net_socket_opt_ops_t a20_bsd_socket_opt_ops = {
    .apply = options_apply,
    .validate = option_validate,
    .buf_default = buffer_default,
    .buf_ceiling = buffer_ceiling,
    .buf_in_force = buffer_in_force,
    .ip_apply = ip_options_apply,
    .ip_effective = ip_effective,
};

const net_endpoint_ops_t a20_bsd_endpoint_ops = {
    .bind_device = bind_device,
    .bound_device = bound_device,
    .udp_control = send_udp_control,
    .pmtu = pmtu_transport,
    .recverr = recverr_transport,
    .raw_send = raw_send_transport,
    .ioctl = interface_ioctl,
};
