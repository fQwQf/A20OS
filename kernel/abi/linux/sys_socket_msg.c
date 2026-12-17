#define LINUX_SYSCALL_DECLARE_PROTOTYPES
#include "syscall_impl.h"
#include "net/socket/socket_internal.h"
#include "fs/fdtable.h"
#include "fs/file.h"
#include "security/envelope.h"
#ifdef CONFIG_ENVELOPE_ACQUIRE_RACE_TEST
#include "security/envelope_acquire_race_test.h"
#endif
#include "abi/linux/scm_rights.h"
_Static_assert(LINUX_SCM_RIGHTS_MAX_FDS == NET_SCM_MAX_FDS,
               "LINUX_SCM_RIGHTS_MAX_FDS must match NET_SCM_MAX_FDS");
#ifdef CONFIG_LINUX_MMSG_TXN_RUST
#include "abi/linux/mmsg_transaction.h"
#endif

typedef struct {
    void *msg_name;
    uint32_t msg_namelen;
    void *msg_iov;
    size_t msg_iovlen;
    void *msg_control;
    size_t msg_controllen;
    int msg_flags;
} socket_msghdr_t;

typedef struct {
    socket_msghdr_t msg_hdr;
    unsigned msg_len;
} socket_mmsghdr_t;

typedef struct { int32_t tv_sec, tv_nsec; } socket_timespec32_t;
typedef struct { int64_t tv_sec, tv_nsec; } socket_timespec64_t;

STATIC_ASSERT(sizeof(socket_timespec32_t) == 8,
              linux_time32_timespec_wire_size);
STATIC_ASSERT(offsetof(socket_timespec32_t, tv_nsec) == 4,
              linux_time32_timespec_nsec_offset);
STATIC_ASSERT(sizeof(socket_timespec64_t) == 16,
              linux_time64_timespec_wire_size);
STATIC_ASSERT(offsetof(socket_timespec64_t, tv_nsec) == 8,
              linux_time64_timespec_nsec_offset);

typedef struct {
    void *base;
    size_t len;
} socket_iovec_t;

/* The Rust adapter receives a socket_msghdr_t in `[usize; 8]`; keep its
 * capacity and alignment valid on every supported 32- and 64-bit target. */
STATIC_ASSERT(sizeof(socket_msghdr_t) <= 8 * sizeof(size_t),
              mmsg_header_fits_rust_scratch);
STATIC_ASSERT(__alignof__(socket_msghdr_t) <= __alignof__(size_t),
              mmsg_header_rust_scratch_alignment);

typedef struct {
    size_t cmsg_len;
    int cmsg_level;
    int cmsg_type;
} socket_cmsghdr_t;

typedef struct {
    uint8_t ipi6_addr[16];
    unsigned ipi6_ifindex;
} socket_in6_pktinfo_t;

typedef struct {
    int32_t ifindex;
    uint8_t spec_dst[4];
    uint8_t addr[4];
} socket_in_pktinfo_t;

typedef struct {
    int has_ipv4_pktinfo;
    int has_ipv4_tos;
    int has_pktinfo;
    int has_hoplimit;
    int has_tclass;
    int has_2292_pktinfo;
    int has_2292_hoplimit;
    uint32_t pktinfo_ifindex;
    uint8_t pktinfo_addr[16];
    int hoplimit;
    int tclass;
    int has_cred;
    int32_t cred_pid;
    int32_t cred_uid;
    int32_t cred_gid;
} socket_recv_meta_t;

/* Both references belong to one fd-table resolution. Keep the vfile alive
 * until the syscall is done so close/reuse cannot run its socket close hook
 * during a blocking operation or while post-receive metadata is consumed. */
static int64_t linux_socket_unpin_result(net_socket_t *sock, vfile_t *vf,
                                         int64_t result)
{
    if (sock)
        net_socket_free(sock);
    if (vf)
        vfs_put_file(vf);
    return result;
}

/*
 * SCM_RIGHTS fds resolved from a sendmsg control buffer.  Each entry is a
 * vfile reference (dup semantics) owned by this struct until the message
 * is enqueued or the refs are dropped.
 */
#ifndef CONFIG_LINUX_SCM_RIGHTS_RUST
typedef struct {
    int nfiles;
    vfile_t *files[NET_SCM_MAX_FDS];
} scm_rights_t;
#endif

#ifdef CONFIG_LINUX_SCM_RIGHTS_RUST
typedef struct {
    net_socket_t *sock;
    const void *buf;
    size_t len;
    int flags;
    const void *addr;
    size_t addrlen;
} linux_scm_send_context_t;

static int linux_scm_acquire_send_fd(int fd, void *ctx, void **out)
{
    (void)ctx;
    if (!out)
        return -EINVAL;
    *out = NULL;
    vfile_t *vf = fdtable_get_current_file_ref(fd);
    if (!vf)
        return -EBADF;
    if (env_active(proc_current())) {
        /* The provider validates that this numeric slot still names the
         * pinned object, then checks the object's vfile-bound class and charges
         * policy at the fdtable lock linearization point. */
        int mr = env_mediate_send_vfile(fd, vf);
        if (mr) {
            vfs_put_file(vf);
            return mr;
        }
    }
    *out = vf;
    return 0;
}

static void linux_scm_release_file(void *ctx, void *file)
{
    (void)ctx;
    vfs_put_file((vfile_t *)file);
}

static int64_t linux_scm_enqueue_send(void *opaque, void **files,
                                      int count)
{
    linux_scm_send_context_t *ctx = (linux_scm_send_context_t *)opaque;
    if (!ctx || !ctx->sock || ctx->sock->domain != AF_UNIX)
        return -EOPNOTSUPP;
    return net_unix_socket_sendto_fds(
        ctx->sock, ctx->buf, ctx->len, ctx->flags, ctx->addr, ctx->addrlen,
        (vfile_t **)files, count);
}

static int linux_scm_install_recv_file(void *opaque, void *file, int cloexec,
                                       void **pinned_out)
{
    (void)opaque;
    vfile_t *vf = (vfile_t *)file;
    if (!vf || !pinned_out) {
        if (vf)
            vfs_put_file(vf);
        return -EINVAL;
    }
    *pinned_out = NULL;
    /* Keep a stable identity pin until copyout commits or rollback atomically
     * verifies and closes this precise table entry. */
    vfile_get(vf);
    int gfd = fdtable_install_current_vfile(vf, cloexec ? O_CLOEXEC : 0);
    if (gfd < 0) {
        vfs_put_file(vf);
        vfs_put_file(vf);
        return gfd;
    }
    if (env_active(proc_current())) {
        const uint64_t base_rights = A20_RIGHT_READ | A20_RIGHT_WRITE |
                                     A20_RIGHT_STAT | A20_RIGHT_SEEK;
        int mr = 0;
#ifdef CONFIG_ENVELOPE_ACQUIRE_RACE_TEST
        int injected = a20_envelope_race_test_before_mediation(
            A20_ENVELOPE_RACE_OP_SCM, gfd, vf);
        if (injected < 0)
            mr = injected;
#endif
        if (!mr)
            mr = env_mediate_acquire_vfile(gfd, vf, base_rights);
        if (mr) {
            (void)fdtable_close_current_if_file(gfd, vf);
#ifdef CONFIG_ENVELOPE_ACQUIRE_RACE_TEST
            a20_envelope_race_test_note_pin_release(
                A20_ENVELOPE_RACE_OP_SCM, vf->identity);
#endif
            vfs_put_file(vf);
            return mr;
        }
    }
    *pinned_out = vf;
    return gfd;
}

static void linux_scm_close_if_file(void *opaque, int fd, void *expected)
{
    (void)opaque;
    (void)fdtable_close_current_if_file(fd, (vfile_t *)expected);
}
#else
static void linux_scm_c_recv_abort(int *fds, vfile_t **files, int *count)
{
    while (*count > 0) {
        int i = --*count;
        (void)fdtable_close_current_if_file(fds[i], files[i]);
        vfs_put_file(files[i]);
        files[i] = NULL;
        fds[i] = -1;
    }
}

static void linux_scm_c_recv_commit(vfile_t **files, int *count)
{
    while (*count > 0) {
        vfs_put_file(files[--*count]);
        files[*count] = NULL;
    }
}
#endif

static size_t cmsg_align(size_t len)
{
    return (len + sizeof(size_t) - 1) & ~(sizeof(size_t) - 1);
}

static size_t cmsg_space(size_t len)
{
    return cmsg_align(sizeof(socket_cmsghdr_t)) + cmsg_align(len);
}

static size_t cmsg_len(size_t len)
{
    return cmsg_align(sizeof(socket_cmsghdr_t)) + len;
}

static void *cmsg_data(socket_cmsghdr_t *cmsg)
{
    return (void *)(cmsg + 1);
}

static const void *cmsg_data_const(const socket_cmsghdr_t *cmsg)
{
    return (const void *)(cmsg + 1);
}

static socket_cmsghdr_t *cmsg_firsthdr(const socket_msghdr_t *mh)
{
    return mh->msg_controllen >= sizeof(socket_cmsghdr_t) ?
           (socket_cmsghdr_t *)mh->msg_control : NULL;
}

static size_t cmsg_remaining(const socket_msghdr_t *mh,
                             const socket_cmsghdr_t *cmsg)
{
    size_t offset = (const uint8_t *)cmsg - (const uint8_t *)mh->msg_control;
    return offset <= mh->msg_controllen ? mh->msg_controllen - offset : 0;
}

static socket_cmsghdr_t *cmsg_nxthdr(const socket_msghdr_t *mh,
                                   const socket_cmsghdr_t *cmsg)
{
    size_t remaining = cmsg_remaining(mh, cmsg);
    if (cmsg->cmsg_len < sizeof(*cmsg) || cmsg->cmsg_len > remaining ||
        cmsg->cmsg_len > SIZE_MAX - (sizeof(size_t) - 1))
        return NULL;
    size_t step = cmsg_align(cmsg->cmsg_len);
    if (step > remaining || remaining - step < sizeof(*cmsg))
        return NULL;
    return (socket_cmsghdr_t *)((uint8_t *)cmsg + step);
}

static int parse_send_control(const socket_msghdr_t *mh, int *ttl, int *tclass,
    net_datagram_control_t *control, int *have_control)
{
    if (!mh->msg_control || mh->msg_controllen == 0)
        return 0;
    if (mh->msg_controllen < sizeof(socket_cmsghdr_t))
        return -EINVAL;
    socket_cmsghdr_t *cmsg = cmsg_firsthdr(mh);
    while (cmsg) {
        size_t need = cmsg_len(0);
        if (cmsg->cmsg_len < need || cmsg->cmsg_len > cmsg_remaining(mh, cmsg))
            return -EINVAL;
        if (cmsg->cmsg_level == IPPROTO_IP && cmsg->cmsg_type == 8 /* IP_PKTINFO */) {
            if (cmsg->cmsg_len != cmsg_len(sizeof(socket_in_pktinfo_t))) return -EINVAL;
            socket_in_pktinfo_t info;
            memcpy(&info, cmsg_data_const(cmsg), sizeof(info));
            if (info.ifindex < 0) return -EINVAL;
            control->ifindex = (uint32_t)info.ifindex;
            memcpy(&control->source_v4, info.spec_dst, 4);
            *have_control = 1;
        } else if (cmsg->cmsg_level == IPPROTO_IP && cmsg->cmsg_type == IP_TOS) {
            size_t length = cmsg->cmsg_len - need;
            int tos;
            if (length == 1)
                tos = *(const uint8_t *)cmsg_data_const(cmsg);
            else if (length == sizeof(tos))
                memcpy(&tos, cmsg_data_const(cmsg), sizeof(tos));
            else
                return -EINVAL;
            if (tos < 0 || tos > 255)
                return -EINVAL;
            control->has_tos = 1;
            control->tos = (uint8_t)tos;
            *have_control = 1;
        } else if (cmsg->cmsg_level == IPPROTO_IPV6 && cmsg->cmsg_type == IPV6_HOPLIMIT) {
            if (cmsg->cmsg_len < cmsg_len(sizeof(int)))
                return -EINVAL;
            memcpy(ttl, cmsg_data_const(cmsg), sizeof(int));
        } else if (cmsg->cmsg_level == IPPROTO_IPV6 && cmsg->cmsg_type == IPV6_TCLASS) {
            if (cmsg->cmsg_len < cmsg_len(sizeof(int)))
                return -EINVAL;
            memcpy(tclass, cmsg_data_const(cmsg), sizeof(int));
        } else if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_CREDENTIALS) {
            /* SCM_CREDENTIALS on sendmsg is advisory on Linux; the kernel
             * records the sending process credentials regardless.  Accept
             * the cmsg (validate shape) but do not let a caller spoof the
             * recorded pid/uid/gid. */
            if (cmsg->cmsg_len < cmsg_len(3 * sizeof(int32_t)))
                return -EINVAL;
        }
        cmsg = cmsg_nxthdr(mh, cmsg);
    }
    if (*ttl < -1 || *ttl > 255 || *tclass < -1 || *tclass > 255)
        return -EINVAL;
    if (*have_control && (*ttl >= 0 || *tclass >= 0))
        return -EINVAL;
    return 0;
}

#ifndef CONFIG_LINUX_SCM_RIGHTS_RUST
static void scm_rights_clear(scm_rights_t *scm)
{
    net_scm_drop_files(scm->files, scm->nfiles);
    scm->nfiles = 0;
}

/*
 * Resolve SCM_RIGHTS fd arrays in a send control buffer to vfile
 * references.  On error, partially resolved refs are dropped.
 */
static int parse_send_rights(const socket_msghdr_t *mh, scm_rights_t *out)
{
    out->nfiles = 0;
    if (!mh->msg_control || mh->msg_controllen == 0)
        return 0;
    if (mh->msg_controllen < sizeof(socket_cmsghdr_t))
        return -EINVAL;
    socket_cmsghdr_t *cmsg = cmsg_firsthdr(mh);
    while (cmsg) {
        size_t need = cmsg_len(0);
        if (cmsg->cmsg_len < need || cmsg->cmsg_len > cmsg_remaining(mh, cmsg)) {
            scm_rights_clear(out);
            return -EINVAL;
        }
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
            size_t payload = cmsg->cmsg_len - need;
            /* A header with no descriptors is valid (e.g. request/reply
             * messages whose optional handle list is empty). Keep parsing
             * later headers and send the ordinary payload as usual. */
            if ((payload % sizeof(int)) != 0 ||
                payload / sizeof(int) > NET_SCM_MAX_FDS) {
                scm_rights_clear(out);
                return -EINVAL;
            }
            int n = (int)(payload / sizeof(int));
            const int *fds = (const int *)cmsg_data_const(cmsg);
            for (int i = 0; i < n; i++) {
                if (out->nfiles >= NET_SCM_MAX_FDS) {
                    scm_rights_clear(out);
                    return -EINVAL;
                }
                vfile_t *vf = fdtable_get_current_file_ref(fds[i]);
                if (!vf) {
                    scm_rights_clear(out);
                    return -EBADF;
                }
                if (env_active(proc_current())) {
                    /* Revalidate (fd, pinned vfile) atomically inside the
                     * identity-bound envelope provider. A close/reuse race
                     * fails closed instead of authorizing the replacement. */
                    int ms = env_mediate_send_vfile(fds[i], vf);
                    if (ms) {
                        vfs_put_file(vf);
                        scm_rights_clear(out);
                        return ms;
                    }
                }
                out->files[out->nfiles++] = vf;
            }
        }
        cmsg = cmsg_nxthdr(mh, cmsg);
    }
    return 0;
}
#endif

static void pktinfo6_address(uint8_t *out, const net_recv_meta_t *meta)
{
    if (meta->pktinfo_family == AF_INET) {
        memset(out, 0, 16);
        out[10] = out[11] = 0xff;
        memcpy(out + 12, meta->pktinfo.ipv4.destination, 4);
    } else {
        memcpy(out, meta->pktinfo_addr, 16);
    }
}

static size_t build_recv_control(const socket_msghdr_t *mh,
                                 const net_recv_meta_t *meta,
                                 socket_recv_meta_t *out)
{
    size_t used = 0;
    uint8_t *dst = (uint8_t *)mh->msg_control;
    socket_cmsghdr_t *cmsg;

    if (!dst || mh->msg_controllen < sizeof(socket_cmsghdr_t))
        return 0;

    if (out->has_ipv4_pktinfo) {
        size_t need = cmsg_space(sizeof(socket_in_pktinfo_t));
        if (used + need > mh->msg_controllen)
            return used;
        cmsg = (socket_cmsghdr_t *)(dst + used);
        cmsg->cmsg_level = IPPROTO_IP;
        cmsg->cmsg_type = 8; /* IP_PKTINFO */
        cmsg->cmsg_len = cmsg_len(sizeof(socket_in_pktinfo_t));
        socket_in_pktinfo_t info = {0};
        if (meta->has_pktinfo && meta->pktinfo_family == AF_INET) {
            info.ifindex = (int32_t)meta->pktinfo_ifindex;
            memcpy(info.spec_dst, meta->pktinfo.ipv4.local, 4);
            memcpy(info.addr, meta->pktinfo.ipv4.destination, 4);
        }
        memcpy(cmsg_data(cmsg), &info, sizeof(info));
        used += need;
    }

    if (out->has_ipv4_tos) {
        size_t need = cmsg_space(sizeof(uint8_t));
        if (used + need > mh->msg_controllen)
            return used;
        cmsg = (socket_cmsghdr_t *)(dst + used);
        cmsg->cmsg_level = IPPROTO_IP;
        cmsg->cmsg_type = IP_TOS;
        cmsg->cmsg_len = cmsg_len(sizeof(uint8_t));
        *(uint8_t *)cmsg_data(cmsg) = meta->tclass;
        used += need;
    }

    if (out->has_pktinfo) {
        size_t need = cmsg_space(sizeof(socket_in6_pktinfo_t));
        if (used + need > mh->msg_controllen)
            return used;
        cmsg = (socket_cmsghdr_t *)(dst + used);
        cmsg->cmsg_level = IPPROTO_IPV6;
        cmsg->cmsg_type = IPV6_PKTINFO;
        cmsg->cmsg_len = cmsg_len(sizeof(socket_in6_pktinfo_t));
        socket_in6_pktinfo_t pktinfo = {0};
        if (meta->has_pktinfo) {
            pktinfo6_address(pktinfo.ipi6_addr, meta);
            pktinfo.ipi6_ifindex = meta->pktinfo_ifindex;
        }
        memcpy(cmsg_data(cmsg), &pktinfo, sizeof(pktinfo));
        used += need;
        out->has_pktinfo = 1;
    }

    if (out->has_hoplimit) {
        size_t need = cmsg_space(sizeof(int));
        if (used + need > mh->msg_controllen)
            return used;
        cmsg = (socket_cmsghdr_t *)(dst + used);
        cmsg->cmsg_level = IPPROTO_IPV6;
        cmsg->cmsg_type = IPV6_HOPLIMIT;
        cmsg->cmsg_len = cmsg_len(sizeof(int));
        int hoplimit = meta->has_hoplimit ? meta->hoplimit : 0;
        memcpy(cmsg_data(cmsg), &hoplimit, sizeof(hoplimit));
        used += need;
        out->has_hoplimit = 1;
    }

    if (out->has_tclass) {
        size_t need = cmsg_space(sizeof(int));
        if (used + need > mh->msg_controllen)
            return used;
        cmsg = (socket_cmsghdr_t *)(dst + used);
        cmsg->cmsg_level = IPPROTO_IPV6;
        cmsg->cmsg_type = IPV6_TCLASS;
        cmsg->cmsg_len = cmsg_len(sizeof(int));
        int tclass = meta->has_tclass ? meta->tclass : 0;
        memcpy(cmsg_data(cmsg), &tclass, sizeof(tclass));
        used += need;
        out->has_tclass = 1;
    }

    if (out->has_2292_pktinfo) {
        size_t need = cmsg_space(sizeof(socket_in6_pktinfo_t));
        if (used + need > mh->msg_controllen)
            return used;
        cmsg = (socket_cmsghdr_t *)(dst + used);
        cmsg->cmsg_level = IPPROTO_IPV6;
        cmsg->cmsg_type = IPV6_2292PKTINFO;
        cmsg->cmsg_len = cmsg_len(sizeof(socket_in6_pktinfo_t));
        socket_in6_pktinfo_t pktinfo = {0};
        if (meta->has_pktinfo) {
            pktinfo6_address(pktinfo.ipi6_addr, meta);
            pktinfo.ipi6_ifindex = meta->pktinfo_ifindex;
        }
        memcpy(cmsg_data(cmsg), &pktinfo, sizeof(pktinfo));
        used += need;
        out->has_2292_pktinfo = 1;
    }

    if (out->has_2292_hoplimit) {
        size_t need = cmsg_space(sizeof(int));
        if (used + need > mh->msg_controllen)
            return used;
        cmsg = (socket_cmsghdr_t *)(dst + used);
        cmsg->cmsg_level = IPPROTO_IPV6;
        cmsg->cmsg_type = IPV6_2292HOPLIMIT;
        cmsg->cmsg_len = cmsg_len(sizeof(int));
        int hoplimit = meta->has_hoplimit ? meta->hoplimit : 0;
        memcpy(cmsg_data(cmsg), &hoplimit, sizeof(hoplimit));
        used += need;
        out->has_2292_hoplimit = 1;
    }

    if (out->has_cred) {
        /* Linux struct ucred: { pid, uid, gid }. */
        size_t need = cmsg_space(3 * sizeof(int32_t));
        if (used + need > mh->msg_controllen)
            return used;
        cmsg = (socket_cmsghdr_t *)(dst + used);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_CREDENTIALS;
        cmsg->cmsg_len = cmsg_len(3 * sizeof(int32_t));
        int32_t cred[3];
        cred[0] = meta->has_cred ? out->cred_pid : 0;
        cred[1] = meta->has_cred ? out->cred_uid : 0;
        cred[2] = meta->has_cred ? out->cred_gid : 0;
        memcpy(cmsg_data(cmsg), cred, sizeof(cred));
        used += need;
    }

    return used;
}

static int socket_timespec_read(const void *timeout, int time64,
                                int64_t *sec, int64_t *nsec)
{
    int64_t s, ns;
    if (time64) {
        socket_timespec64_t ts;
        if (copy_from_user(&ts, timeout, sizeof(ts)) < 0)
            return -EFAULT;
        s = ts.tv_sec;
        ns = ts.tv_nsec;
    } else {
        socket_timespec32_t ts;
        if (copy_from_user(&ts, timeout, sizeof(ts)) < 0)
            return -EFAULT;
        s = ts.tv_sec;
        ns = ts.tv_nsec;
    }
    if (s < 0 || ns < 0 || ns >= 1000000000LL)
        return -EINVAL;
    *sec = s;
    *nsec = ns;
    return 0;
}

#ifndef CONFIG_LINUX_MMSG_TXN_RUST
static int socket_timespec_to_deadline(const void *timeout, int time64,
                                       uint64_t *deadline)
{
    int64_t sec, nsec;
    int rc = socket_timespec_read(timeout, time64, &sec, &nsec);
    if (rc < 0)
        return rc;
    uint64_t tps = TICKS_PER_SEC;
    uint64_t whole = (uint64_t)sec * tps;
    uint64_t part = (uint64_t)nsec * tps / 1000000000ULL;
    if (sec && whole / tps != (uint64_t)sec)
        return -EINVAL;
    uint64_t ticks = whole + part;
    if (ticks < whole)
        return -EINVAL;
    if (ticks == 0 && (sec || nsec))
        ticks = 1;
    uint64_t now = timer_get_ticks();
    *deadline = ticks > UINT64_MAX - now ? UINT64_MAX : now + ticks;
    return 0;
}

static int socket_timespec_write_remaining(void *timeout, uint64_t deadline,
                                           int time64)
{
    uint64_t tps = TICKS_PER_SEC;
    uint64_t now = timer_get_ticks();
    uint64_t remaining = deadline > now ? deadline - now : 0;
    uint64_t sec = remaining / tps;
    uint64_t nsec = ((remaining % tps) * 1000000000ULL) / tps;
    int64_t out_sec = sec > INT64_MAX ? INT64_MAX : (int64_t)sec;
    if (time64) {
        socket_timespec64_t ts = { out_sec, (int64_t)nsec };
        return copy_to_user(timeout, &ts, sizeof(ts)) < 0 ? -EFAULT : 0;
    }
    socket_timespec32_t ts = {
        out_sec > INT32_MAX ? INT32_MAX : (int32_t)out_sec,
        (int32_t)nsec,
    };
    return copy_to_user(timeout, &ts, sizeof(ts)) < 0 ? -EFAULT : 0;
}
#endif

#ifdef CONFIG_LINUX_MMSG_TXN_RUST
static int socket_timespec_write(void *timeout, int64_t sec, int64_t nsec,
                                 int time64)
{
    if (time64) {
        socket_timespec64_t ts = { sec, nsec };
        return copy_to_user(timeout, &ts, sizeof(ts)) < 0 ? -EFAULT : 0;
    }
    socket_timespec32_t ts = {
        sec > INT32_MAX ? INT32_MAX : sec < INT32_MIN ? INT32_MIN : (int32_t)sec,
        nsec > INT32_MAX ? INT32_MAX : nsec < INT32_MIN ? INT32_MIN : (int32_t)nsec,
    };
    return copy_to_user(timeout, &ts, sizeof(ts)) < 0 ? -EFAULT : 0;
}
#endif

#ifdef CONFIG_LINUX_MMSG_TXN_RUST
extern int64_t a20_linux_sendmmsg_transaction(
    void *ctx, void *user_mmsg, unsigned vlen, int flags,
    size_t header_size, const a20_linux_mmsg_ops_t *ops);
extern int64_t a20_linux_recvmmsg_transaction(
    void *ctx, void *user_mmsg, unsigned vlen, int flags,
    void *user_timeout, size_t header_size,
    const a20_linux_mmsg_ops_t *ops);

static int64_t linux_sendmsg_with_socket(int fd, const socket_msghdr_t *mh,
                                         int flags,
                                         net_socket_t *pinned_sock,
                                         vfile_t *pinned_vf);
static int64_t linux_recvmsg_with_socket_header(
    int fd, void *msg, const socket_msghdr_t *kernel_header, int flags,
    net_socket_t *pinned_sock, vfile_t *pinned_vf, uint64_t deadline);

typedef struct linux_mmsg_adapter {
    int fd;
    net_socket_t *sock;
    vfile_t *sock_vf;
    void *current_user_header;
    int timeout_time64;
} linux_mmsg_adapter_t;

static int linux_mmsg_copy_header(void *ctx, void *user_mmsg,
                                  unsigned index, void *header_out,
                                  size_t header_size)
{
    if (!user_mmsg || !header_out || header_size != sizeof(socket_msghdr_t))
        return -EFAULT;
    uintptr_t base = (uintptr_t)user_mmsg;
    size_t offset = (size_t)index * sizeof(socket_mmsghdr_t);
    if (offset > UINTPTR_MAX - base)
        return -EFAULT;
    void *src = (void *)(base + offset);
    if (copy_from_user(header_out, src, header_size) < 0)
        return -EFAULT;
    ((linux_mmsg_adapter_t *)ctx)->current_user_header = src;
    return 0;
}

static int linux_mmsg_copy_len(void *ctx, void *user_mmsg,
                               unsigned index, uint32_t msg_len)
{
    (void)ctx;
    if (!user_mmsg)
        return -EFAULT;
    uintptr_t base = (uintptr_t)user_mmsg;
    size_t offset = (size_t)index * sizeof(socket_mmsghdr_t) +
                    offsetof(socket_mmsghdr_t, msg_len);
    if (offset > UINTPTR_MAX - base)
        return -EFAULT;
    return copy_to_user((void *)(base + offset), &msg_len, sizeof(msg_len)) < 0
        ? -EFAULT : 0;
}

static int64_t linux_mmsg_send_one(void *opaque, void *header, int flags)
{
    linux_mmsg_adapter_t *ctx = opaque;
    return linux_sendmsg_with_socket(ctx->fd, header, flags,
                                     ctx->sock, ctx->sock_vf);
}

static int64_t linux_mmsg_recv_one(void *opaque, void *header, int flags,
                                  uint64_t deadline)
{
    linux_mmsg_adapter_t *ctx = opaque;
    return linux_recvmsg_with_socket_header(
        ctx->fd, ctx->current_user_header, header, flags,
        ctx->sock, ctx->sock_vf, deadline);
}

static int linux_mmsg_read_timeout(void *ctx, const void *user_timeout,
                                   int64_t *sec, int64_t *nsec)
{
    return socket_timespec_read(user_timeout,
        ((linux_mmsg_adapter_t *)ctx)->timeout_time64, sec, nsec);
}

static int linux_mmsg_write_timeout(void *ctx, void *user_timeout,
                                    int64_t sec, int64_t nsec)
{
    return socket_timespec_write(user_timeout, sec, nsec,
        ((linux_mmsg_adapter_t *)ctx)->timeout_time64);
}

static uint64_t linux_mmsg_now_ticks(void *ctx)
{
    (void)ctx;
    return timer_get_ticks();
}

static uint64_t linux_mmsg_ticks_per_sec(void *ctx)
{
    (void)ctx;
    return TICKS_PER_SEC;
}

static const a20_linux_mmsg_ops_t linux_mmsg_ops = {
    .copy_header = linux_mmsg_copy_header,
    .copy_msg_len = linux_mmsg_copy_len,
    .send_one = linux_mmsg_send_one,
    .recv_one = linux_mmsg_recv_one,
    .read_timeout = linux_mmsg_read_timeout,
    .write_timeout = linux_mmsg_write_timeout,
    .now_ticks = linux_mmsg_now_ticks,
    .ticks_per_sec = linux_mmsg_ticks_per_sec,
};
#endif

static int linux_msg_pin_socket(int fd, net_socket_t *pinned_sock,
                                vfile_t *pinned_vf,
                                net_socket_t **sock_out, vfile_t **vf_out)
{
    if (pinned_sock && pinned_vf) {
        net_socket_ref(pinned_sock);
        vfile_get(pinned_vf);
        *sock_out = pinned_sock;
        *vf_out = pinned_vf;
        return 0;
    }
    *vf_out = NULL;
    *sock_out = NULL;
    return net_socket_pin_current_fd(fd, vf_out, sock_out);
}

static int linux_msg_load_iov(const socket_msghdr_t *mh,
                              socket_iovec_t local_iov[8],
                              socket_iovec_t **iov_out, size_t *total_out)
{
    *iov_out = NULL;
    *total_out = 0;
    if (mh->msg_iovlen > 1024)
        return -EMSGSIZE;
    if (mh->msg_iovlen == 0)
        return 0;
    size_t iov_bytes = (size_t)mh->msg_iovlen * sizeof(socket_iovec_t);
    socket_iovec_t *iov = mh->msg_iovlen <= 8
                              ? local_iov : (socket_iovec_t *)kmalloc(iov_bytes);
    if (!iov)
        return -ENOMEM;
    if (copy_from_user(iov, mh->msg_iov, iov_bytes) < 0) {
        if (iov != local_iov) kfree(iov);
        return -EFAULT;
    }
    size_t total = 0;
    for (size_t i = 0; i < mh->msg_iovlen; i++) {
        if (iov[i].len > SIZE_MAX - total) {
            if (iov != local_iov) kfree(iov);
            return -EINVAL;
        }
        total += iov[i].len;
    }
    *iov_out = iov;
    *total_out = total;
    return 0;
}

static int linux_msg_gather_payload(const socket_iovec_t *iov, size_t iovlen,
                                    size_t total, uint8_t **buf_out)
{
    uint8_t *buf = total ? (uint8_t *)proc_scratch_buffer(total) : (uint8_t *)"";
    if (!buf)
        return -ENOMEM;
    size_t off = 0;
    for (size_t i = 0; i < iovlen; i++) {
        if (iov[i].len == 0)
            continue;
        if (!iov[i].base || copy_from_user(buf + off, iov[i].base, iov[i].len) < 0)
            return -EFAULT;
        off += iov[i].len;
    }
    *buf_out = buf;
    return 0;
}

static int linux_msg_env_charge(int fd, size_t total, int is_write)
{
    if (!env_active(proc_current()))
        return 0;
    int64_t gfd = fdtable_get_current(fd);
    if (gfd < 0)
        return (int)gfd;
    return env_mediate_use_dir((int)gfd, total, is_write);
}

static int64_t linux_sendmsg_dispatch(net_socket_t *sock,
                                      const socket_msghdr_t *cmh,
                                      const uint8_t *buf, size_t total,
                                      int flags, const void *ka,
                                      int packet_hop_limit, int packet_tclass,
                                      const net_datagram_control_t *ipv4_ctl
#ifndef CONFIG_LINUX_SCM_RIGHTS_RUST
                                      , scm_rights_t *scm
#endif
)
{
#ifdef CONFIG_LINUX_SCM_RIGHTS_RUST
    linux_scm_send_context_t ctx = {
        .sock = sock, .buf = buf, .len = total, .flags = flags, .addr = ka,
        .addrlen = cmh->msg_namelen,
    };
    int64_t sr = a20_linux_scm_rights_send(
        (const uint8_t *)cmh->msg_control, cmh->msg_controllen, &ctx,
        linux_scm_acquire_send_fd, linux_scm_release_file,
        linux_scm_enqueue_send);
    if (sr != LINUX_SCM_RIGHTS_NO_RIGHTS)
        return sr;
#else
    if (scm->nfiles > 0) {
        if (!sock || sock->domain != AF_UNIX) {
            scm_rights_clear(scm);
            return -EOPNOTSUPP;
        }
        int64_t sr = net_unix_socket_sendto_fds(sock, buf, total, flags, ka,
                                                cmh->msg_namelen,
                                                scm->files, scm->nfiles);
        if (sr < 0)
            scm_rights_clear(scm);
        return sr;
    }
#endif
    if (packet_hop_limit >= 0 || packet_tclass >= 0)
        return net_inet_send_raw_packet(sock, buf, total, ka, cmh->msg_namelen,
                                        packet_hop_limit, packet_tclass);
    return net_sendto_control(sock, buf, total, flags, ka, cmh->msg_namelen,
                              ipv4_ctl);
}

static int64_t linux_sendmsg_with_socket(int fd, const socket_msghdr_t *mh,
                                         int flags,
                                         net_socket_t *pinned_sock,
                                         vfile_t *pinned_vf)
{
    if (!mh) return -EFAULT;
    vfile_t *sock_vf = NULL;
    net_socket_t *sock = NULL;
    int pin = linux_msg_pin_socket(fd, pinned_sock, pinned_vf, &sock, &sock_vf);
    if (pin < 0)
        return pin;

    socket_iovec_t local_iov[8];
    socket_iovec_t *iov = NULL;
    size_t total = 0;
    int64_t r = linux_msg_load_iov(mh, local_iov, &iov, &total);
    if (r < 0)
        return linux_socket_unpin_result(sock, sock_vf, r);

    r = linux_msg_env_charge(fd, total, 1);
    uint8_t *buf = NULL;
    if (r == 0)
        r = linux_msg_gather_payload(iov, mh->msg_iovlen, total, &buf);
    if (iov && iov != local_iov) kfree(iov);
    if (r < 0)
        return linux_socket_unpin_result(sock, sock_vf, r);

    int64_t gfd = fdtable_get_current(fd);
    if (gfd < 0)
        return linux_socket_unpin_result(sock, sock_vf, gfd);
    int fchk = net_msg_flags_check(flags);
    if (fchk < 0)
        return linux_socket_unpin_result(sock, sock_vf, fchk);

    int packet_hop_limit = -1, packet_tclass = -1, have_ipv4_control = 0;
    net_datagram_control_t ipv4_control = {0};
    socket_msghdr_t cmh = *mh;
    uint8_t local_cbuf[256];
    void *cbuf = NULL;
#ifndef CONFIG_LINUX_SCM_RIGHTS_RUST
    scm_rights_t scm = {0};
#endif
    if (mh->msg_control && mh->msg_controllen) {
        cbuf = mh->msg_controllen <= sizeof(local_cbuf)
                   ? (void *)local_cbuf : kmalloc(mh->msg_controllen);
        if (!cbuf)
            return linux_socket_unpin_result(sock, sock_vf, -ENOMEM);
        if (copy_from_user(cbuf, mh->msg_control, mh->msg_controllen) < 0) {
            r = -EFAULT;
            goto out_send;
        }
        cmh.msg_control = cbuf;
        r = parse_send_control(&cmh, &packet_hop_limit, &packet_tclass, &ipv4_control, &have_ipv4_control);
        if (r < 0) goto out_send;
#ifndef CONFIG_LINUX_SCM_RIGHTS_RUST
        r = parse_send_rights(&cmh, &scm);
        if (r < 0) goto out_send;
#endif
    }

    uint8_t kaddr[NET_SOCKADDR_MAX];
    const void *ka = NULL;
    if (mh->msg_name) {
        if (mh->msg_namelen == 0 || mh->msg_namelen > NET_SOCKADDR_MAX ||
            copy_from_user(kaddr, mh->msg_name, mh->msg_namelen) < 0) {
            r = -EINVAL;
            goto out_send;
        }
        ka = kaddr;
    }
    r = linux_sendmsg_dispatch(sock, &cmh, buf, total, flags, ka,
                               packet_hop_limit, packet_tclass,
                               have_ipv4_control ? &ipv4_control : NULL
#ifndef CONFIG_LINUX_SCM_RIGHTS_RUST
                               , &scm
#endif
    );
    if (cbuf && cbuf != local_cbuf) kfree(cbuf);
    return linux_socket_unpin_result(sock, sock_vf, r);

out_send:
#ifndef CONFIG_LINUX_SCM_RIGHTS_RUST
    if (scm.nfiles > 0)
        scm_rights_clear(&scm);
#endif
    if (cbuf && cbuf != local_cbuf) kfree(cbuf);
    return linux_socket_unpin_result(sock, sock_vf, r);
}

int64_t sys_sendmsg(int fd, const void *msg, int flags)
{
    if (!msg) return -EFAULT;
    socket_msghdr_t mh;
    if (copy_from_user(&mh, msg, sizeof(mh)) < 0) return -EFAULT;
    return linux_sendmsg_with_socket(fd, &mh, flags, NULL, NULL);
}

static int64_t linux_recvmsg_error_queue(net_socket_t *sock, void *msg,
                                         socket_msghdr_t *mh,
                                         const socket_iovec_t *iov, size_t total)
{
    if ((sock->domain != AF_INET && sock->domain != AF_INET6) ||
        sock->type != SOCK_DGRAM) return -EOPNOTSUPP;
    net_error_msg_t *error = net_error_dequeue(sock);
    if (!error) return -EAGAIN;
    size_t copied = error->len < total ? error->len : total;
    int output_flags = MSG_ERRQUEUE | (copied < error->len ? MSG_TRUNC : 0);
    int64_t result = -EFAULT;
    size_t done = 0;
    for (size_t i = 0; i < mh->msg_iovlen && done < copied; i++) {
        size_t n = copied - done;
        if (n > iov[i].len) n = iov[i].len;
        if (n && copy_to_user(iov[i].base, error->payload + done, n) < 0) goto out;
        done += n;
    }
    if (mh->msg_name) {
        size_t n = mh->msg_namelen < error->address_len ?
                   mh->msg_namelen : error->address_len;
        if (n && copy_to_user(mh->msg_name, error->destination, n) < 0) goto out;
        mh->msg_namelen = error->address_len;
        if (copy_to_user(&((socket_msghdr_t *)msg)->msg_namelen,
                         &mh->msg_namelen, sizeof(mh->msg_namelen)) < 0) goto out;
    }
    union { socket_cmsghdr_t align; uint8_t bytes[128]; } control = {0};
    size_t payload_len = sizeof(error->error) + error->address_len;
    size_t full_len = cmsg_len(payload_len), used = 0;
    if (mh->msg_controllen < full_len || !mh->msg_control)
        output_flags |= MSG_CTRUNC;
    if (mh->msg_controllen >= sizeof(socket_cmsghdr_t)) {
        socket_cmsghdr_t *cmsg = (void *)control.bytes;
        cmsg->cmsg_level = sock->domain == AF_INET ? IPPROTO_IP : IPPROTO_IPV6;
        cmsg->cmsg_type = sock->domain == AF_INET ? 11 : 25;
        cmsg->cmsg_len = mh->msg_controllen < full_len ? mh->msg_controllen : full_len;
        memcpy(cmsg_data(cmsg), &error->error, sizeof(error->error));
        memcpy((uint8_t *)cmsg_data(cmsg) + sizeof(error->error),
               error->offender, error->address_len);
        used = cmsg_space(payload_len);
        if (used > mh->msg_controllen) used = mh->msg_controllen;
        if (copy_to_user(mh->msg_control, control.bytes, used) < 0) goto out;
    }
    mh->msg_controllen = used;
    mh->msg_flags = output_flags;
    if (copy_to_user(&((socket_msghdr_t *)msg)->msg_controllen,
                     &mh->msg_controllen, sizeof(mh->msg_controllen)) < 0 ||
        copy_to_user(&((socket_msghdr_t *)msg)->msg_flags,
                     &mh->msg_flags, sizeof(mh->msg_flags)) < 0) goto out;
    result = (int64_t)copied;
out:
    kfree(error);
    return result;
}

typedef struct {
#ifdef CONFIG_LINUX_SCM_RIGHTS_RUST
    linux_scm_recv_txn_t txn;
#else
    int fds[NET_SCM_MAX_FDS];
    vfile_t *files[NET_SCM_MAX_FDS];
    int count;
#endif
} linux_recv_scm_state_t;

static void linux_recv_scm_abort(linux_recv_scm_state_t *st)
{
#ifdef CONFIG_LINUX_SCM_RIGHTS_RUST
    a20_linux_scm_rights_recv_abort(&st->txn, NULL, linux_scm_close_if_file,
                                    linux_scm_release_file);
#else
    linux_scm_c_recv_abort(st->fds, st->files, &st->count);
#endif
}

static void linux_recv_scm_commit(linux_recv_scm_state_t *st)
{
#ifdef CONFIG_LINUX_SCM_RIGHTS_RUST
    a20_linux_scm_rights_recv_commit(&st->txn, NULL, linux_scm_release_file);
#else
    linux_scm_c_recv_commit(st->files, &st->count);
#endif
}

static int linux_recvmsg_collect_ancillary(net_socket_t *sock,
                                           const net_recv_meta_t *meta,
                                           socket_recv_meta_t *recv_meta)
{
    uint64_t lf = net_sock_lock(sock);
    int domain = sock->domain;
    int passcred = sock->passcred;
    int v4_pktinfo = sock->ipv4_recv_pktinfo;
    int v4_tos = sock->ipv4_recv_tos;
    int v6_pktinfo = sock->ipv6_recv_pktinfo;
    int v6_hoplimit = sock->ipv6_recv_hoplimit;
    int v6_tclass = sock->ipv6_recv_tclass;
    int v6_2292_pkt = sock->ipv6_recv_2292_pktinfo;
    int v6_2292_hop = sock->ipv6_recv_2292_hoplimit;
    net_sock_unlock(sock, lf);

    int want = meta->scm_nfiles > 0;
    if (v4_pktinfo && (domain == AF_INET || meta->pktinfo_family == AF_INET)) {
        recv_meta->has_ipv4_pktinfo = 1;
        want = 1;
    }
    if (v4_tos && meta->has_tclass && meta->pktinfo_family == AF_INET) {
        recv_meta->has_ipv4_tos = 1;
        want = 1;
    }
    if (domain == AF_INET6 && meta->pktinfo_family != AF_INET &&
        (v6_pktinfo || v6_hoplimit || v6_tclass || v6_2292_pkt || v6_2292_hop)) {
        want = 1;
        if (v6_pktinfo || v6_2292_pkt) {
            recv_meta->has_pktinfo = v6_pktinfo != 0;
            recv_meta->has_2292_pktinfo = v6_2292_pkt != 0;
            if (meta->has_pktinfo) {
                recv_meta->pktinfo_ifindex = meta->pktinfo_ifindex;
                memcpy(recv_meta->pktinfo_addr, meta->pktinfo_addr,
                       sizeof(recv_meta->pktinfo_addr));
            }
        }
        if (v6_hoplimit || v6_2292_hop) {
            recv_meta->has_hoplimit = v6_hoplimit != 0;
            recv_meta->has_2292_hoplimit = v6_2292_hop != 0;
            recv_meta->hoplimit = meta->has_hoplimit ? meta->hoplimit : 0;
        }
        if (v6_tclass) {
            recv_meta->has_tclass = 1;
            recv_meta->tclass = meta->has_tclass ? meta->tclass : 0;
        }
    }
    if (passcred && meta->has_cred) {
        want = 1;
        recv_meta->has_cred = 1;
        recv_meta->cred_pid = meta->cred_pid;
        recv_meta->cred_uid = meta->cred_uid;
        recv_meta->cred_gid = meta->cred_gid;
    }
    return want;
}

static int linux_recvmsg_deliver_scm(net_recv_meta_t *meta, uint8_t *cbuf,
                                     size_t controllen, size_t *used_p,
                                     int flags, linux_recv_scm_state_t *scm,
                                     int *ctrunc)
{
    size_t used = *used_p;
#ifdef CONFIG_LINUX_SCM_RIGHTS_RUST
    int fdout[LINUX_SCM_RIGHTS_MAX_FDS];
    size_t delivered = 0;
    int rr = a20_linux_scm_rights_recv_begin(
        (void **)meta->scm_files, meta->scm_nfiles,
        cbuf ? controllen : 0, used, (flags & MSG_CMSG_CLOEXEC) != 0, NULL,
        linux_scm_install_recv_file, linux_scm_release_file,
        &scm->txn, fdout, &delivered);
    meta->scm_nfiles = 0;
    if (rr < 0)
        return rr;
    if (rr & MSG_CTRUNC)
        *ctrunc = 1;
    if (delivered > 0) {
        socket_cmsghdr_t *cmsg = (socket_cmsghdr_t *)(cbuf + used);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = cmsg_len(delivered * sizeof(int));
        memcpy(cmsg_data(cmsg), fdout, delivered * sizeof(int));
        size_t remaining = controllen - used;
        size_t extent = cmsg_space(delivered * sizeof(int));
        *used_p = used + (extent < remaining ? extent : remaining);
    }
    return 0;
#else
    int fit = meta->scm_nfiles;
    if (!cbuf || used > controllen) {
        fit = 0;
    } else {
        while (fit > 0 &&
               cmsg_len((size_t)fit * sizeof(int)) > controllen - used)
            fit--;
    }
    if (fit == 0) {
        *ctrunc = 1;
    } else {
        socket_cmsghdr_t *cmsg = (socket_cmsghdr_t *)(cbuf + used);
        int *fdout = (int *)cmsg_data(cmsg);
        int delivered = 0;
        for (int i = 0; i < fit; i++) {
            vfile_t *vf = meta->scm_files[i];
            meta->scm_files[i] = NULL;
            if (!vf)
                continue;
            vfile_get(vf);
            int g2 = fdtable_install_current_vfile(
                vf, (flags & MSG_CMSG_CLOEXEC) ? O_CLOEXEC : 0);
            if (g2 < 0) {
                vfs_put_file(vf);
                vfs_put_file(vf);
                *ctrunc = 1;
                continue;
            }
            if (env_active(proc_current())) {
                const uint64_t base_rights = A20_RIGHT_READ | A20_RIGHT_WRITE |
                                             A20_RIGHT_STAT | A20_RIGHT_SEEK;
                int mr = 0;
#ifdef CONFIG_ENVELOPE_ACQUIRE_RACE_TEST
                int injected = a20_envelope_race_test_before_mediation(
                    A20_ENVELOPE_RACE_OP_SCM, g2, vf);
                if (injected < 0) mr = injected;
#endif
                if (!mr)
                    mr = env_mediate_acquire_vfile(g2, vf, base_rights);
                if (mr) {
                    (void)fdtable_close_current_if_file(g2, vf);
#ifdef CONFIG_ENVELOPE_ACQUIRE_RACE_TEST
                    a20_envelope_race_test_note_pin_release(
                        A20_ENVELOPE_RACE_OP_SCM, vf->identity);
#endif
                    vfs_put_file(vf);
                    *ctrunc = 1;
                    continue;
                }
            }
            scm->fds[scm->count] = g2;
            scm->files[scm->count++] = vf;
            fdout[delivered++] = g2;
        }
        if (delivered > 0) {
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = cmsg_len((size_t)delivered * sizeof(int));
            size_t remaining = controllen - used;
            size_t extent = cmsg_space((size_t)delivered * sizeof(int));
            *used_p = used + (extent < remaining ? extent : remaining);
        } else {
            *ctrunc = 1;
        }
        if (fit < meta->scm_nfiles)
            *ctrunc = 1;
        for (int i = fit; i < meta->scm_nfiles; i++) {
            vfs_put_file(meta->scm_files[i]);
            meta->scm_files[i] = NULL;
        }
    }
    net_scm_drop_files(meta->scm_files, meta->scm_nfiles);
    return 0;
#endif
}

static int linux_recv_meta_has_cmsg(const socket_recv_meta_t *rm)
{
    return rm->has_ipv4_pktinfo || rm->has_ipv4_tos || rm->has_pktinfo ||
           rm->has_hoplimit || rm->has_tclass || rm->has_2292_pktinfo ||
           rm->has_2292_hoplimit || rm->has_cred;
}

static int linux_recvmsg_write_control(net_socket_t *sock, void *msg,
                                       socket_msghdr_t *mh,
                                       net_recv_meta_t *meta, int flags,
                                       linux_recv_scm_state_t *scm,
                                       int *ctrunc)
{
    if (!mh->msg_control || mh->msg_controllen == 0) {
        if (meta->scm_nfiles > 0) {
#ifdef CONFIG_LINUX_SCM_RIGHTS_RUST
            int rr = a20_linux_scm_rights_recv_begin(
                (void **)meta->scm_files, meta->scm_nfiles, 0, 0,
                (flags & MSG_CMSG_CLOEXEC) != 0, NULL,
                linux_scm_install_recv_file, linux_scm_release_file,
                &scm->txn, NULL, &(size_t){0});
            meta->scm_nfiles = 0;
            if (rr < 0)
                return rr;
            *ctrunc = 1;
            linux_recv_scm_commit(scm);
#else
            net_scm_drop_files(meta->scm_files, meta->scm_nfiles);
            *ctrunc = 1;
#endif
        }
        return 0;
    }

    socket_recv_meta_t recv_meta = {0};
    size_t used = 0;
    uint8_t local_cbuf[256];
    uint8_t *cbuf = NULL;
    if (linux_recvmsg_collect_ancillary(sock, meta, &recv_meta)) {
        cbuf = mh->msg_controllen <= sizeof(local_cbuf)
                   ? local_cbuf : (uint8_t *)kmalloc(mh->msg_controllen);
        if (!cbuf) {
            net_scm_drop_files(meta->scm_files, meta->scm_nfiles);
            return -ENOMEM;
        }
        memset(cbuf, 0, mh->msg_controllen);
        if (linux_recv_meta_has_cmsg(&recv_meta)) {
            socket_msghdr_t cmh = *mh;
            cmh.msg_control = cbuf;
            used = build_recv_control(&cmh, meta, &recv_meta);
        }
    }
    if (meta->scm_nfiles > 0) {
        int rr = linux_recvmsg_deliver_scm(meta, cbuf, mh->msg_controllen,
                                           &used, flags, scm, ctrunc);
        if (rr < 0) {
            if (cbuf && cbuf != local_cbuf) kfree(cbuf);
            return rr;
        }
    }
    int rc = 0;
    if (cbuf) {
        if (used > 0 && copy_to_user(mh->msg_control, cbuf, used) < 0)
            rc = -EFAULT;
        if (cbuf != local_cbuf) kfree(cbuf);
        if (rc < 0)
            return rc;
    }
    mh->msg_controllen = used;
    if (copy_to_user(&((socket_msghdr_t *)msg)->msg_controllen,
                     &mh->msg_controllen, sizeof(mh->msg_controllen)) < 0)
        return -EFAULT;
    return 0;
}

static int linux_recvmsg_finish(net_socket_t *sock, void *msg,
                                socket_msghdr_t *mh, const socket_iovec_t *iov,
                                const uint8_t *buf, size_t nbytes,
                                const uint8_t *kaddr, size_t klen,
                                net_recv_meta_t *meta, int flags)
{
    size_t copied = 0;
    for (size_t i = 0; i < mh->msg_iovlen && copied < nbytes; i++) {
        size_t n = nbytes - copied;
        if (n > iov[i].len) n = iov[i].len;
        if (n && (!iov[i].base || copy_to_user(iov[i].base, buf + copied, n) < 0)) {
            net_scm_drop_files(meta->scm_files, meta->scm_nfiles);
            return -EFAULT;
        }
        copied += n;
    }
    if (mh->msg_name) {
        uint32_t namelen = (uint32_t)klen;
        if (copy_to_user(mh->msg_name, kaddr, klen) < 0 ||
            copy_to_user(&((socket_msghdr_t *)msg)->msg_namelen,
                         &namelen, sizeof(namelen)) < 0) {
            net_scm_drop_files(meta->scm_files, meta->scm_nfiles);
            return -EFAULT;
        }
    }
    linux_recv_scm_state_t scm = {0};
    int ctrunc = 0;
    int cr = linux_recvmsg_write_control(sock, msg, mh, meta, flags, &scm, &ctrunc);
    if (cr < 0) {
        linux_recv_scm_abort(&scm);
        return cr;
    }
    mh->msg_flags = (ctrunc ? MSG_CTRUNC : 0) |
                    ((sock->type != SOCK_STREAM && meta->msg_trunc) ? MSG_TRUNC : 0);
    if (copy_to_user(&((socket_msghdr_t *)msg)->msg_flags,
                     &mh->msg_flags, sizeof(mh->msg_flags)) < 0) {
        linux_recv_scm_abort(&scm);
        return -EFAULT;
    }
    linux_recv_scm_commit(&scm);
    return 0;
}

static int64_t linux_recvmsg_with_socket_header(
    int fd, void *msg, const socket_msghdr_t *kernel_header, int flags,
    net_socket_t *pinned_sock, vfile_t *pinned_vf, uint64_t deadline)
{
    if (!msg) return -EFAULT;
    socket_msghdr_t mh;
    if (kernel_header)
        mh = *kernel_header;
    else if (copy_from_user(&mh, msg, sizeof(mh)) < 0)
        return -EFAULT;
    if (mh.msg_iovlen == 0 && !(flags & MSG_ERRQUEUE)) return 0;
    if (mh.msg_iovlen > 1024) return -EMSGSIZE;

    vfile_t *sock_vf = NULL;
    net_socket_t *sock = NULL;
    int pin = linux_msg_pin_socket(fd, pinned_sock, pinned_vf, &sock, &sock_vf);
    if (pin < 0)
        return pin;

    socket_iovec_t local_iov[8];
    socket_iovec_t *iov = NULL;
    size_t total = 0;
    int64_t r = linux_msg_load_iov(&mh, local_iov, &iov, &total);
    if (r < 0)
        return linux_socket_unpin_result(sock, sock_vf, r);

    uint8_t *buf = (uint8_t *)proc_scratch_buffer(total ? total : 1);
    if (!buf) { r = -ENOMEM; goto out; }
    r = linux_msg_env_charge(fd, total, 0);
    if (r < 0) goto out;
    if (flags & MSG_ERRQUEUE) {
        r = linux_recvmsg_error_queue(sock, msg, &mh, iov, total);
        goto out;
    }

    uint8_t kaddr[NET_SOCKADDR_MAX];
    size_t klen = 0;
    void *addr = NULL;
    size_t *addrlen = NULL;
    if (mh.msg_name) {
        uint32_t namelen = 0;
        if (copy_from_user(&namelen, &((socket_msghdr_t *)msg)->msg_namelen,
                           sizeof(namelen)) < 0) {
            r = -EFAULT;
            goto out;
        }
        if (namelen > NET_SOCKADDR_MAX) { r = -EINVAL; goto out; }
        klen = namelen;
        addr = kaddr;
        addrlen = &klen;
    }

    net_recv_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    r = net_recvfrom_socket_meta_until(sock, buf, total, flags,
                                       addr, addrlen, &meta, deadline);
    if (r >= 0) {
        int fr = linux_recvmsg_finish(sock, msg, &mh, iov, buf, (size_t)r,
                                      kaddr, klen, &meta, flags);
        if (fr < 0)
            r = fr;
    }
out:
    if (iov && iov != local_iov) kfree(iov);
    return linux_socket_unpin_result(sock, sock_vf, r);
}

static int64_t linux_recvmsg_with_socket(int fd, void *msg, int flags,
                                         net_socket_t *pinned_sock,
                                         vfile_t *pinned_vf,
                                         uint64_t deadline)
{
    return linux_recvmsg_with_socket_header(fd, msg, NULL, flags,
                                            pinned_sock, pinned_vf, deadline);
}

int64_t sys_recvmsg(int fd, void *msg, int flags)
{
    return linux_recvmsg_with_socket(fd, msg, flags, NULL, NULL, 0);
}

int64_t sys_sendmmsg(int fd, void *mmsg, unsigned vlen, int flags)
{
    vfile_t *sock_vf = NULL;
    net_socket_t *sock = NULL;
    int pin = net_socket_pin_current_fd(fd, &sock_vf, &sock);
    if (pin < 0)
        return pin;
    if (vlen == 0)
        return linux_socket_unpin_result(sock, sock_vf, 0);
#ifdef CONFIG_LINUX_MMSG_TXN_RUST
    linux_mmsg_adapter_t ctx = {
        .fd = fd, .sock = sock, .sock_vf = sock_vf,
        .current_user_header = NULL,
    };
    int64_t result = a20_linux_sendmmsg_transaction(
        &ctx, mmsg, vlen, flags, sizeof(socket_msghdr_t), &linux_mmsg_ops);
    return linux_socket_unpin_result(sock, sock_vf, result);
#else
    unsigned total = vlen > 1024 ? 1024 : vlen;
    unsigned sent = 0;
    for (; sent < total; ) {
        uintptr_t base = (uintptr_t)mmsg;
        size_t offset = (size_t)sent * sizeof(socket_mmsghdr_t);
        if (offset > UINTPTR_MAX - base)
            return linux_socket_unpin_result(sock, sock_vf,
                                             sent ? (int64_t)sent : -EFAULT);
        socket_msghdr_t header;
        if (copy_from_user(&header, (void *)(base + offset), sizeof(header)) < 0)
            return linux_socket_unpin_result(sock, sock_vf,
                                             sent ? (int64_t)sent : -EFAULT);
        int64_t r = linux_sendmsg_with_socket(fd, &header, flags,
                                              sock, sock_vf);
        if (r < 0)
            return linux_socket_unpin_result(sock, sock_vf,
                                             sent ? (int64_t)sent : r);
        uint32_t msg_len = (uint32_t)r;
        size_t len_offset = offset + offsetof(socket_mmsghdr_t, msg_len);
        if (len_offset < offset || len_offset > UINTPTR_MAX - base ||
            copy_to_user((void *)(base + len_offset), &msg_len,
                         sizeof(msg_len)) < 0)
            return linux_socket_unpin_result(sock, sock_vf,
                                             sent ? (int64_t)sent : -EFAULT);
        sent++;
    }
    return linux_socket_unpin_result(sock, sock_vf, sent);
#endif
}

static int64_t linux_recvmmsg_abi(int fd, void *mmsg, unsigned vlen,
                                  int flags, void *timeout, int time64)
{
    vfile_t *sock_vf = NULL;
    net_socket_t *sock = NULL;
    int pin = net_socket_pin_current_fd(fd, &sock_vf, &sock);
    if (pin < 0)
        return pin;
#ifdef CONFIG_LINUX_MMSG_TXN_RUST
    linux_mmsg_adapter_t ctx = {
        .fd = fd, .sock = sock, .sock_vf = sock_vf,
        .current_user_header = NULL,
        .timeout_time64 = time64,
    };
    int64_t result = a20_linux_recvmmsg_transaction(
        &ctx, mmsg, vlen, flags, timeout, sizeof(socket_msghdr_t),
        &linux_mmsg_ops);
    return linux_socket_unpin_result(sock, sock_vf, result);
#else
    if (vlen == 0)
        return linux_socket_unpin_result(sock, sock_vf, 0);
    unsigned total = vlen > 1024 ? 1024 : vlen;
    uint64_t deadline = 0;
    if (timeout) {
        int tr = socket_timespec_to_deadline(timeout, time64, &deadline);
        if (tr < 0)
            return linux_socket_unpin_result(sock, sock_vf, tr);
    }
    unsigned recvd = 0;
    int64_t result = 0;
    for (; recvd < total; ) {
        int one_flags = flags;
        if (recvd > 0 && (flags & MSG_WAITFORONE))
            one_flags |= MSG_DONTWAIT;
        uintptr_t base = (uintptr_t)mmsg;
        size_t offset = (size_t)recvd * sizeof(socket_mmsghdr_t);
        if (offset > UINTPTR_MAX - base) {
            result = recvd ? (int64_t)recvd : -EFAULT;
            break;
        }
        int64_t r = linux_recvmsg_with_socket(
            fd, (void *)(base + offset), one_flags,
            sock, sock_vf, deadline);
        if (r < 0) {
            result = recvd ? (int64_t)recvd : r;
            break;
        }
        uint32_t len = (uint32_t)r;
        size_t len_offset = offset + offsetof(socket_mmsghdr_t, msg_len);
        if (len_offset < offset || len_offset > UINTPTR_MAX - base ||
            copy_to_user((void *)(base + len_offset), &len, sizeof(len)) < 0) {
            result = recvd ? (int64_t)recvd : -EFAULT;
            break;
        }
        recvd++;
        result = recvd;
        if (flags & MSG_WAITFORONE)
            flags |= MSG_DONTWAIT;
    }
    if (timeout) {
        int tr = socket_timespec_write_remaining(timeout, deadline, time64);
        if (tr < 0)
            result = tr;
    }
    return linux_socket_unpin_result(sock, sock_vf, result);
#endif
}

/* The legacy syscall uses the target's native time_t wire format. On
 * 32-bit targets that is two signed 32-bit fields; on 64-bit targets it is
 * the 64-bit timespec layout. The explicit time64 syscall always uses two
 * signed 64-bit fields. */
int64_t sys_recvmmsg(int fd, void *mmsg, unsigned vlen, int flags, void *timeout)
{
    return linux_recvmmsg_abi(fd, mmsg, vlen, flags, timeout,
                              sizeof(long) >= sizeof(int64_t));
}

int64_t sys_recvmmsg_time64(int fd, void *mmsg, unsigned vlen, int flags,
                            void *timeout)
{
    return linux_recvmmsg_abi(fd, mmsg, vlen, flags, timeout, 1);
}
