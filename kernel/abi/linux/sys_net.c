#define LINUX_SYSCALL_DECLARE_PROTOTYPES
#include "syscall_impl.h"
#include "fs/file.h"
#include "security/envelope.h"
#include "ipc/ipc.h"
#include "net/socket/socket_internal.h"

static int copy_sockaddr_from_user(uint8_t storage[NET_SOCKADDR_MAX],
                                   const void *uaddr, size_t addrlen) {
    if (!uaddr || addrlen == 0) return -EINVAL;
    if (addrlen > NET_SOCKADDR_MAX) return -EINVAL;
    if (copy_from_user(storage, uaddr, addrlen) < 0) return -EFAULT;
    return 0;
}

static int copy_sockaddr_len_from_user(void *uaddrlen, size_t *len) {
    uint32_t v;
    if (!uaddrlen || !len) return -EFAULT;
    if (copy_from_user(&v, uaddrlen, sizeof(v)) < 0) return -EFAULT;
    if (v > NET_SOCKADDR_MAX) v = NET_SOCKADDR_MAX;
    *len = v;
    return 0;
}

static int copy_sockaddr_len_to_user(void *uaddrlen, size_t len) {
    uint32_t v = (uint32_t)len;
    if (!uaddrlen) return -EFAULT;
    return copy_to_user(uaddrlen, &v, sizeof(v)) < 0 ? -EFAULT : 0;
}

int64_t sys_socket(int domain, int type, int protocol) {
    int gfd = net_socket_create(domain, type, protocol);
    if (gfd < 0)
        return gfd;
    env_kind_register(gfd, A20_OBJ_SOCKET);
    if (env_active(proc_current())) {
        /* socket acquisition mediation (05 §2.5.1 A2). */
        uint64_t rights = A20_RIGHT_CONNECT | A20_RIGHT_ACCEPT |
                          A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_STAT;
        int mr = env_mediate_acquire((uint8_t)A20_OBJ_SOCKET, rights, gfd);
        if (mr) {
            vfs_close(gfd);
            return mr;
        }
    }
    return gfd;
}

int64_t sys_socketpair(int domain, int type, int protocol, int *sv) {
    if (!sv) return -EFAULT;
    int gfds[2];
    int r = net_socketpair_create(domain, type, protocol, gfds);
    if (r < 0) return r;
    env_kind_register(gfds[0], A20_OBJ_SOCKET);
    env_kind_register(gfds[1], A20_OBJ_SOCKET);
    if (env_active(proc_current())) {
        uint64_t rights = A20_RIGHT_CONNECT | A20_RIGHT_ACCEPT |
                          A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_STAT;
        int mr = env_mediate_acquire((uint8_t)A20_OBJ_SOCKET, rights,
                                     gfds[0]);
        if (mr == 0)
            mr = env_mediate_acquire((uint8_t)A20_OBJ_SOCKET, rights,
                                     gfds[1]);
        if (mr) {
            vfs_close(gfds[0]);
            vfs_close(gfds[1]);
            return mr;
        }
    }
    int out[2] = { gfds[0], gfds[1] };
    if (copy_to_user(sv, out, sizeof(out)) < 0) {
        fdtable_close_current(gfds[0]);
        fdtable_close_current(gfds[1]);
        return -EFAULT;
    }
    return 0;
}

int64_t sys_bind(int fd, const void *addr, size_t addrlen) {
    int64_t gfd = fdtable_get_current(fd);
    if (gfd < 0) return gfd;
    if (env_active(proc_current())) {
        int mr = env_mediate_use((int)gfd, 0);
        if (mr) return mr;
    }
    uint8_t kaddr[NET_SOCKADDR_MAX];
    int r = copy_sockaddr_from_user(kaddr, addr, addrlen);
    if (r < 0) return r;
    return net_bind((int)gfd, kaddr, addrlen);
}

int64_t sys_connect(int fd, const void *addr, size_t addrlen) {
    int64_t gfd = fdtable_get_current(fd);
    if (gfd < 0) return gfd;
    if (env_active(proc_current())) {
        int mr = env_mediate_use((int)gfd, 0);
        if (mr) return mr;
    }
    uint8_t kaddr[NET_SOCKADDR_MAX];
    int r = copy_sockaddr_from_user(kaddr, addr, addrlen);
    if (r < 0) return r;
    return net_connect((int)gfd, kaddr, addrlen);
}

int64_t sys_listen(int fd, int backlog) {
    int64_t gfd = fdtable_get_current(fd);
    if (gfd < 0) return gfd;
    if (env_active(proc_current())) {
        int mr = env_mediate_use((int)gfd, 0);
        if (mr) return mr;
    }
    return net_listen((int)gfd, backlog);
}

int64_t sys_accept4(int fd, void *addr, void *addrlen, int flags) {
    if (flags & ~(SOCK_CLOEXEC | SOCK_NONBLOCK)) return -EINVAL;
    int64_t gfd = fdtable_get_current(fd);
    if (gfd < 0) return gfd;
    vfile_t *vf = vfs_get_file_ref((int)gfd);
    int is_path = vf && (vf->flags & O_PATH);
    vfs_put_file_ref((int)gfd, vf);
    if (is_path)
        return -EBADF;
    uint8_t kaddr[NET_SOCKADDR_MAX];
    size_t klen = NET_SOCKADDR_MAX;
    if (addr && addrlen) {
        int r = copy_sockaddr_len_from_user(addrlen, &klen);
        if (r < 0) return r;
    }
    int new_gfd = net_accept((int)gfd, kaddr, &klen, flags);
    if (new_gfd < 0)
        return new_gfd;
    /* A2: accepted connection = new authority instance requiring
     * acquisition mediation before install into caller fd table. */
    env_kind_register(new_gfd, A20_OBJ_SOCKET);
    if (env_active(proc_current())) {
        uint64_t rights = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_STAT |
                          A20_RIGHT_CONNECT | A20_RIGHT_ACCEPT;
        int mr = env_mediate_acquire((uint8_t)A20_OBJ_SOCKET, rights, new_gfd);
        if (mr) {
            vfs_close(new_gfd);
            return mr;
        }
    }
    ktrace_syscall("[SYS] accept4: new_gfd=%d\n", new_gfd);
    if (flags & SOCK_NONBLOCK)
        net_set_nonblock(new_gfd, 1);
    int lfd = new_gfd;
    if (addr && addrlen) {
        if (copy_to_user(addr, kaddr, klen) < 0) {
            sys_close(lfd);
            return -EFAULT;
        }
        int r = copy_sockaddr_len_to_user(addrlen, klen);
        if (r < 0) {
            sys_close(lfd);
            return r;
        }
    }
    return lfd;
}

int64_t sys_accept(int fd, void *addr, void *addrlen) {
    return sys_accept4(fd, addr, addrlen, 0);
}

int64_t sys_getsockname(int fd, void *addr, void *addrlen) {
    int64_t gfd = fdtable_get_current(fd);
    if (gfd < 0) return gfd;
    uint8_t kaddr[NET_SOCKADDR_MAX];
    size_t klen;
    int r = copy_sockaddr_len_from_user(addrlen, &klen);
    if (r < 0) return r;
    size_t capacity = klen;
    r = net_getsockname((int)gfd, kaddr, &klen);
    if (r < 0)
        return r;
    if (copy_to_user(addr, kaddr, klen < capacity ? klen : capacity) < 0) return -EFAULT;
    return copy_sockaddr_len_to_user(addrlen, klen);
}

int64_t sys_getpeername(int fd, void *addr, void *addrlen) {
    if (!addr || !addrlen) return -EFAULT;
    int64_t gfd = fdtable_get_current(fd);
    if (gfd < 0) return -EBADF;
    uint8_t kaddr[NET_SOCKADDR_MAX];
    size_t klen;
    int r = copy_sockaddr_len_from_user(addrlen, &klen);
    if (r < 0) return r;
    size_t capacity = klen;
    r = net_getpeername((int)gfd, kaddr, &klen);
    if (r == -ENOTSOCK) return -ENOTSOCK;
    if (r < 0) return r;
    if (copy_to_user(addr, kaddr, klen < capacity ? klen : capacity) < 0) return -EFAULT;
    return copy_sockaddr_len_to_user(addrlen, klen);
}

int64_t sys_sendto(int fd, const void *buf, size_t len, int flags,
                   const void *addr, size_t addrlen) {
    if (!buf && len) return -EFAULT;
    if (env_active(proc_current())) {
        int gfd = fdtable_get_current(fd);
        if (gfd < 0) return gfd;
        int mr = env_mediate_use_dir((int)gfd, len, 1);
        if (mr) return mr;
    }
    vfile_t *file;
    net_socket_t *sock;
    int result = net_socket_pin_current_fd(fd, &file, &sock);
    if (result < 0)
        return result;

    /* An Internet stream can accept a prefix of a send. Bound its staging
     * independently of the caller's buffer and keep datagrams whole. */
    if (sock->type == SOCK_STREAM && (sock->domain == AF_INET || sock->domain == AF_INET6)) {
        result = -EFAULT;
        if (!user_buffer_range_ok(buf, len))
            goto out;
        len = MIN(len, (size_t)LINUX_IO_CHUNK_SIZE);
    }
    uint8_t *kbuf = (uint8_t *)proc_scratch_buffer(len ? len : 1);
    result = -ENOMEM;
    if (!kbuf) goto out;
    result = -EFAULT;
    if (len && copy_from_user(kbuf, buf, len) < 0) goto out;
    uint8_t kaddr[NET_SOCKADDR_MAX];
    const void *ka = NULL;
    if (addr) {
        result = copy_sockaddr_from_user(kaddr, addr, addrlen);
        if (result < 0) goto out;
        ka = kaddr;
    }
    result = net_sendto_sock(sock, kbuf, len, flags, ka, addrlen);
out:
    net_socket_free(sock);
    vfs_put_file(file);
    return result;
}

int64_t sys_recvfrom(int fd, void *buf, size_t len, int flags,
                     void *addr, void *addrlen) {
    if (!buf && len) return -EFAULT;
    int64_t gfd = fdtable_get_current(fd);
    if (gfd < 0) return gfd;
    if (env_active(proc_current())) {
        int mr = env_mediate_use_dir((int)gfd, len, 0);
        if (mr) return mr;
    }
    /* A regular stream receive may return a short read. Bound its bounce
     * buffer independently of the user buffer, while still fitting a full
     * supported datagram. MSG_WAITALL retains its blocking semantics. */
    if (!(flags & MSG_WAITALL) && len > LINUX_IO_CHUNK_SIZE)
        len = LINUX_IO_CHUNK_SIZE;
    uint8_t *kbuf = (uint8_t *)proc_scratch_buffer(len ? len : 1);
    if (!kbuf) return -ENOMEM;
    uint8_t kaddr[NET_SOCKADDR_MAX];
    size_t klen = NET_SOCKADDR_MAX;
    if (addr && addrlen) {
        int r = copy_sockaddr_len_from_user(addrlen, &klen);
        if (r < 0) return r;
    }
    size_t address_capacity = klen;
    int r = net_recvfrom((int)gfd, kbuf, len, flags,
                         addr ? kaddr : NULL, addr ? &klen : NULL);
    /* MSG_TRUNC reports the complete datagram length, which can exceed the
     * caller's buffer. Only the bytes actually received belong in user memory. */
    size_t copied = r > 0 ? (size_t)r : 0;
    if (copied > len) copied = len;
    if (r >= 0 && copied && copy_to_user(buf, kbuf, copied) < 0) {
        return -EFAULT;
    }
    if (r >= 0 && addr && addrlen) {
        if (copy_to_user(addr, kaddr, klen < address_capacity ? klen : address_capacity) < 0) return -EFAULT;
        int lr = copy_sockaddr_len_to_user(addrlen, klen);
        if (lr < 0) return lr;
    }
    return r;
}

int64_t sys_setsockopt(int fd, int level, int optname, const void *optval, size_t optlen) {
    int64_t gfd = fdtable_get_current(fd);
    if (gfd < 0) return gfd;
    uint8_t kopt[256];
    if (optlen > sizeof(kopt)) return -EINVAL;
    if (optlen && copy_from_user(kopt, optval, optlen) < 0) return -EFAULT;
    return net_setsockopt((int)gfd, level, optname, kopt, optlen);
}

int64_t sys_getsockopt(int fd, int level, int optname, void *optval, void *optlen) {
    int64_t gfd = fdtable_get_current(fd);
    if (gfd < 0) return gfd;
    uint8_t kopt[64];
    size_t klen;
    int r = copy_sockaddr_len_from_user(optlen, &klen);
    if (r < 0) return r;
    if (klen > sizeof(kopt)) klen = sizeof(kopt);
    r = net_getsockopt((int)gfd, level, optname, kopt, &klen);
    if (r < 0)
        return r;
    if (copy_to_user(optval, kopt, klen) < 0) return -EFAULT;
    return copy_sockaddr_len_to_user(optlen, klen);
}

int64_t sys_shutdown(int fd, int how) {
    int64_t gfd = fdtable_get_current(fd);
    if (gfd < 0) return gfd;
    return net_shutdown((int)gfd, how);
}
