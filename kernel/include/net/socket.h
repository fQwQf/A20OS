#ifndef _NET_SOCKET_H
#define _NET_SOCKET_H

#include "core/types.h"

struct vfile;
struct net_socket;

#define AF_UNSPEC  0
#define AF_UNIX    1
#define AF_INET    2
#define AF_INET6   10
#define AF_NETLINK 16
#define AF_PACKET  17
#define AF_ALG     38

/* Values and layout frozen by Linux <linux/if_packet.h>: user space passes
 * them across the syscall ABI, so they cannot be changed unilaterally. */
#define ETH_P_ALL  0x0003
#define ETH_P_IP   0x0800
#define ETH_P_ARP  0x0806
#define ETH_P_IPV6 0x86dd
#define ARPHRD_ETHER 1
#define PACKET_HOST      0
#define PACKET_BROADCAST 1
#define PACKET_MULTICAST 2
#define PACKET_OTHERHOST 3
#define PACKET_OUTGOING  4
#define ETH_HLEN   14
#define ETH_ALEN   6

#define SOCK_STREAM 1
#define SOCK_DGRAM  2
#define SOCK_RAW    3
#define SOCK_SEQPACKET 5

#define SOCK_NONBLOCK 04000
#define SOCK_CLOEXEC  02000000

#define MSG_OOB        0x0001
#define MSG_PEEK       0x0002
#define MSG_TRUNC      0x0020
#define MSG_DONTWAIT   0x0040
#define MSG_ERRQUEUE   0x2000
#define MSG_WAITALL    0x0100
#define MSG_CTRUNC     0x0008
#define MSG_NOSIGNAL   0x4000
#define MSG_WAITFORONE 0x10000
#define MSG_CMSG_CLOEXEC 0x40000000
#define SOL_SOCKET   1
#define SOL_NETLINK  270
#define SCM_RIGHTS   1
#define SCM_CREDENTIALS 2
#define SOL_ALG      279
#define NETLINK_ROUTE        0
#define NETLINK_SOCK_DIAG 4
#define NETLINK_KOBJECT_UEVENT 15
#define NETLINK_GENERIC        16
#define IPPROTO_IP   0
#define IPPROTO_ICMP 1
#define IPPROTO_TCP  6
#define IPPROTO_UDP  17
#define IPPROTO_IPV6 41
#define IPPROTO_ICMPV6 58
#define SOL_TCP      IPPROTO_TCP
#define SO_REUSEADDR 2
#define SO_TYPE      3
#define SO_ERROR     4
#define SO_BROADCAST 6
#define SO_SNDBUF    7
#define SO_RCVBUF    8
#define SO_KEEPALIVE 9
#define SO_LINGER    13
#define SO_REUSEPORT 15
#define SO_PASSCRED  16
#define SO_PEERCRED  17
#define SO_PEERPIDFD 77
#define SO_ACCEPTCONN 30
#define SO_PROTOCOL  38
#define SO_DOMAIN    39
#define SO_ATTACH_BPF 50
#define SO_RCVTIMEO  20
#define SO_SNDTIMEO  21

#define TCP_NODELAY  1
#define TCP_MAXSEG   2
#define TCP_CORK     3
#define TCP_KEEPIDLE 4
#define TCP_KEEPINTVL 5
#define TCP_KEEPCNT  6
#define TCP_SYNCNT   7
#define TCP_LINGER2  8
#define TCP_DEFER_ACCEPT 9
#define TCP_WINDOW_CLAMP 10
#define TCP_INFO     11
#define TCP_QUICKACK 12
#define TCP_CONGESTION 13
#define TCP_USER_TIMEOUT 18

#define ICMP6_FILTER   1
#define IPV6_2292PKTINFO    2
#define IPV6_2292HOPOPTS    3
#define IPV6_2292DSTOPTS    4
#define IPV6_2292RTHDR      5
#define IPV6_2292HOPLIMIT   8
#define IPV6_CHECKSUM  7
#define IPV6_V6ONLY    26
#define IPV6_RECVPKTINFO    49
#define IPV6_PKTINFO        50
#define IPV6_ADDRFORM       1
#define IPV6_UNICAST_IF     76
#define IPV6_MULTICAST_IF   17
#define IPV6_MULTICAST_HOPS 18
#define IPV6_MULTICAST_LOOP 19
#define IPV6_JOIN_GROUP     20
#define IPV6_LEAVE_GROUP    21
#define IPV6_TCLASS         67
#define IPV6_RECVTCLASS     66
#define IPV6_HOPLIMIT       52
#define IPV6_RECVHOPLIMIT   51
#define IPV6_RECVHOPOPTS    53
#define IPV6_HOPOPTS        54
#define IPV6_RTHDRDSTOPTS   55
#define IPV6_RECVRTHDR      56
#define IPV6_RTHDR          57
#define IPV6_RECVDSTOPTS    58
#define IPV6_DSTOPTS        59
#define IPV6_FLOWINFO       11
#define IPV6_RECVERR        25
#define IPV6_MTU_DISCOVER   23
#define IPV6_ROUTER_ALERT   22

/* IPPROTO_IP options this stack actually honours.  Anything not listed here
 * is refused by setsockopt/getsockopt rather than silently accepted. */
#define IP_TOS                   1
#define IP_TTL                   2
#define IP_RECVTOS              13
#define IP_MULTICAST_TTL         10
#define IP_MULTICAST_LOOP        11

#define MCAST_JOIN_GROUP  42
#define MCAST_LEAVE_GROUP 45

/* Linux routes both spellings of multicast membership to one handler, and
 * musl programs reach for the IP_* names, so refusing 35/36 while accepting
 * 42/45 would break every caller that uses the common spelling. */
#define IP_ADD_MEMBERSHIP  35
#define IP_DROP_MEMBERSHIP 36

#define ALG_SET_KEY  1

#define NET_SOCKADDR_MAX 128

typedef struct net_sockaddr {
    uint16_t sa_family;
    char     sa_data[14];
} net_sockaddr_t;

typedef struct net_sockaddr_in {
    uint16_t sin_family;
    uint16_t sin_port;
    uint32_t sin_addr;
    uint8_t  sin_zero[8];
} net_sockaddr_in_t;

typedef struct net_sockaddr_in6 {
    uint16_t sin6_family;
    uint16_t sin6_port;
    uint32_t sin6_flowinfo;
    uint8_t  sin6_addr[16];
    uint32_t sin6_scope_id;
} net_sockaddr_in6_t;

typedef struct net_sockaddr_nl {
    uint16_t nl_family;
    uint16_t nl_pad;
    uint32_t nl_pid;
    uint32_t nl_groups;
} net_sockaddr_nl_t;

typedef struct net_sockaddr_ll {
    uint16_t sll_family;
    uint16_t sll_protocol;
    int32_t  sll_ifindex;
    uint16_t sll_hatype;
    uint8_t  sll_pkttype;
    uint8_t  sll_halen;
    uint8_t  sll_addr[8];
} net_sockaddr_ll_t;

void net_init(void);
int  net_format_status(char *buf, size_t bufsz);

int net_socket_create(int domain, int type, int protocol);
/* Object-side creation for the Native ABI: returns a held open reference
 * that is published as a handle, without allocating a Linux descriptor. */
int net_socket_create_vfile(int domain, int type, int protocol,
                            struct vfile **out_vf);
int net_socketpair_create(int domain, int type, int protocol, int out_gfd[2]);
int net_socketpair_create_vfile(int domain, int type, int protocol,
                                struct vfile **out0, struct vfile **out1);
int net_bind(int gfd, const void *addr, size_t addrlen);
int net_connect(int gfd, const void *addr, size_t addrlen);
int net_listen(int gfd, int backlog);
int net_accept(int gfd, void *addr, size_t *addrlen, int flags);
/* getname: *addrlen is input capacity / output full address size.
 * Only min(capacity, full size) bytes are written. */
int net_getsockname(int gfd, void *addr, size_t *addrlen);
int net_getpeername(int gfd, void *addr, size_t *addrlen);
int net_sendto(int gfd, const void *buf, size_t len, int flags,
               const void *addr, size_t addrlen);
int net_recvfrom(int gfd, void *buf, size_t len, int flags,
                 void *addr, size_t *addrlen);
int net_setsockopt(int gfd, int level, int optname, const void *optval, size_t optlen);
int net_getsockopt(int gfd, int level, int optname, void *optval, size_t *optlen);
int net_shutdown(int gfd, int how);
int net_set_nonblock(int gfd, int nonblock);
int net_set_nonblock_vfile(struct vfile *vf, int nonblock);
int net_poll_events(int gfd, short events);
int net_is_socket_vfile(struct vfile *vf);
int net_socket_set_async_owner(struct vfile *vf, int type, int pid);
struct kstat;
int net_socket_stat_vfile(struct vfile *vf, struct kstat *st);
struct net_socket *net_socket_from_vfile(struct vfile *vf);
/* Resolve a local fd under its table lock and pin both the vfile and socket.
 * Keep both references for the complete syscall; release with vfs_put_file()
 * and net_socket_free(). Returns -EBADF/-ENOTSOCK on lookup/type errors. */
int net_socket_pin_current_fd(int local_fd, struct vfile **out_vf,
                              struct net_socket **out_sock);
/* Socket-object variants for callers holding the socket directly (native
 * file handles); the fd-level wrappers resolve through the task fd table. */
int net_bind_sock(struct net_socket *s, const void *addr, size_t addrlen);
int net_connect_sock(struct net_socket *s, const void *addr, size_t addrlen);
int net_listen_sock(struct net_socket *s, int backlog);
int net_accept_sock(struct net_socket *s, void *addr, size_t *addrlen, int flags);
/* Native-accept object variant: returns a held open reference, not an fd. */
int net_accept_sock_vfile(struct net_socket *s, void *addr, size_t *addrlen,
                          int flags, struct vfile **out_vf);
int net_getsockname_sock(struct net_socket *s, void *addr, size_t *addrlen);
int net_getpeername_sock(struct net_socket *s, void *addr, size_t *addrlen);
int net_setsockopt_sock(struct net_socket *s, int level, int optname,
                        const void *optval, size_t optlen);
int net_getsockopt_sock(struct net_socket *s, int level, int optname,
                        void *optval, size_t *optlen);
int net_shutdown_sock(struct net_socket *s, int how);
int net_sendto_sock(struct net_socket *s, const void *buf, size_t len, int flags,
                    const void *addr, size_t addrlen);

#endif /* _NET_SOCKET_H */
