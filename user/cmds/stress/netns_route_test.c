/*
 * Per-network-namespace interface and route isolation.
 *
 * Creates a veth pair and an IPv4 route inside a fresh network namespace,
 * moves one veth endpoint into a second namespace, and verifies that neither
 * namespace nor the initial namespace observes the other's interfaces or
 * FIB entries.  The musl sysroot has no <linux/rtnetlink.h>, so the wire
 * structures this test needs are declared here (they match Linux uapi and
 * kernel/net/control/socket_netlink.rs).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x)                                                               \
    do {                                                                       \
        if (!(x)) {                                                            \
            fprintf(stderr, "NETNS_ROUTE: FAIL line=%d %s errno=%d\n",         \
                    __LINE__, #x, errno);                                      \
            return 1;                                                          \
        }                                                                      \
    } while (0)

#define NLMSG_ALIGNTO 4
#define NLMSG_ALIGN(len) (((len) + NLMSG_ALIGNTO - 1) & ~(NLMSG_ALIGNTO - 1))
#define NLMSG_HDRLEN ((int)NLMSG_ALIGN(sizeof(struct nlmsghdr)))
#define NLM_F_REQUEST 0x01
#define NLM_F_ACK 0x04
#define NLM_F_EXCL 0x200
#define NLM_F_CREATE 0x400
#define NLM_F_DUMP 0x300
#define NLMSG_ERROR 2
#define NLMSG_DONE 3
#define RTM_NEWLINK 16
#define RTM_GETLINK 18
#define RTM_SETLINK 19
#define RTM_NEWADDR 20
#define RTM_NEWROUTE 24
#define RTM_GETROUTE 26
#define IFLA_IFNAME 3
#define IFLA_LINKINFO 18
#define IFLA_NET_NS_FD 20
#define IFLA_INFO_KIND 1
#define IFLA_INFO_DATA 2
#define VETH_INFO_PEER 1
#define IFA_ADDRESS 1
#define IFA_LOCAL 2
#define RTA_DST 1
#define RTA_OIF 4
#define RT_TABLE_MAIN 254
#define RT_SCOPE_LINK 253
#define RTPROT_BOOT 3
#define RTN_UNICAST 1
#ifndef AF_NETLINK
#define AF_NETLINK 16
#endif
#ifndef NETLINK_ROUTE
#define NETLINK_ROUTE 0
#endif

struct nlmsghdr {
    uint32_t nlmsg_len;
    uint16_t nlmsg_type;
    uint16_t nlmsg_flags;
    uint32_t nlmsg_seq;
    uint32_t nlmsg_pid;
};
struct nlmsgerr {
    int error;
    struct nlmsghdr msg;
};
struct rtattr {
    uint16_t rta_len;
    uint16_t rta_type;
};
struct ifinfomsg {
    uint8_t ifi_family;
    uint8_t __ifi_pad;
    uint16_t ifi_type;
    int32_t ifi_index;
    uint32_t ifi_flags;
    uint32_t ifi_change;
};
struct ifaddrmsg {
    uint8_t ifa_family;
    uint8_t ifa_prefixlen;
    uint8_t ifa_flags;
    uint8_t ifa_scope;
    uint32_t ifa_index;
};
struct rtmsg {
    uint8_t rtm_family;
    uint8_t rtm_dst_len;
    uint8_t rtm_src_len;
    uint8_t rtm_tos;
    uint8_t rtm_table;
    uint8_t rtm_protocol;
    uint8_t rtm_scope;
    uint8_t rtm_type;
    uint32_t rtm_flags;
};
struct sockaddr_nl_local {
    sa_family_t nl_family;
    unsigned short nl_pad;
    uint32_t nl_pid;
    uint32_t nl_groups;
};

struct nl_build {
    unsigned char buf[1536];
    size_t len;
};

static void raw_attr(unsigned char *buf, size_t *used, uint16_t type,
                     const void *data, size_t len)
{
    size_t pos = NLMSG_ALIGN(*used);
    struct rtattr *a = (struct rtattr *)(buf + pos);
    a->rta_type = type;
    a->rta_len = (uint16_t)(sizeof(*a) + len);
    if (len)
        memcpy((unsigned char *)a + sizeof(*a), data, len);
    *used = pos + NLMSG_ALIGN(a->rta_len);
}

static void nl_begin(struct nl_build *b, uint16_t type, uint16_t flags)
{
    memset(b, 0, sizeof(*b));
    struct nlmsghdr *h = (struct nlmsghdr *)b->buf;
    h->nlmsg_type = type;
    h->nlmsg_flags = flags;
    h->nlmsg_seq = 1;
    b->len = NLMSG_HDRLEN;
    h->nlmsg_len = (uint32_t)b->len;
}

static void nl_attr(struct nl_build *b, uint16_t type, const void *data,
                    size_t len)
{
    raw_attr(b->buf, &b->len, type, data, len);
    ((struct nlmsghdr *)b->buf)->nlmsg_len = (uint32_t)b->len;
}

static void nl_body(struct nl_build *b, const void *body, size_t len)
{
    memcpy(b->buf + NLMSG_HDRLEN, body, len);
    b->len = NLMSG_HDRLEN + len;
    ((struct nlmsghdr *)b->buf)->nlmsg_len = (uint32_t)b->len;
}

static size_t nl_nest_begin(struct nl_build *b, uint16_t type)
{
    size_t pos = NLMSG_ALIGN(b->len);
    struct rtattr *a = (struct rtattr *)(b->buf + pos);
    a->rta_type = type;
    a->rta_len = (uint16_t)sizeof(*a);
    b->len = pos + sizeof(*a);
    ((struct nlmsghdr *)b->buf)->nlmsg_len = (uint32_t)b->len;
    return pos;
}

static void nl_nest_end(struct nl_build *b, size_t pos)
{
    struct rtattr *a = (struct rtattr *)(b->buf + pos);
    a->rta_len = (uint16_t)(b->len - pos);
    ((struct nlmsghdr *)b->buf)->nlmsg_len = (uint32_t)b->len;
}

static void nl_sendto(int fd, struct nl_build *b)
{
    struct sockaddr_nl_local sa;
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;
    (void)sendto(fd, b->buf, b->len, 0, (struct sockaddr *)&sa, sizeof(sa));
}

static int nl_open_socket(void)
{
    int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    if (fd < 0)
        return -1;
    struct sockaddr_nl_local sa;
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }
    struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

static int nl_talk(int fd, struct nl_build *b)
{
    nl_sendto(fd, b);
    unsigned char reply[4096];
    for (;;) {
        ssize_t n = recv(fd, reply, sizeof(reply), 0);
        if (n < (ssize_t)sizeof(struct nlmsghdr))
            return -1;
        for (struct nlmsghdr *h = (struct nlmsghdr *)reply;
             (unsigned char *)h + sizeof(*h) <= reply + n &&
             h->nlmsg_len >= sizeof(*h) &&
             (unsigned char *)h + h->nlmsg_len <= reply + n;
             h = (struct nlmsghdr *)((unsigned char *)h +
                                     NLMSG_ALIGN(h->nlmsg_len))) {
            if (h->nlmsg_type == NLMSG_ERROR) {
                if (h->nlmsg_len < NLMSG_HDRLEN + sizeof(int))
                    return -1;
                struct nlmsgerr *e =
                    (struct nlmsgerr *)((unsigned char *)h + NLMSG_HDRLEN);
                return e->error;
            }
            if (h->nlmsg_type == NLMSG_DONE)
                return 0;
        }
    }
}

static int nl_dump_links(int fd, char names[][16], uint32_t *indexes, int max)
{
    struct nl_build b;
    nl_begin(&b, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP);
    struct ifinfomsg ifi;
    memset(&ifi, 0, sizeof(ifi));
    nl_body(&b, &ifi, sizeof(ifi));
    nl_sendto(fd, &b);

    int count = 0;
    unsigned char reply[4096];
    for (;;) {
        ssize_t n = recv(fd, reply, sizeof(reply), 0);
        if (n < (ssize_t)sizeof(struct nlmsghdr))
            return -1;
        for (struct nlmsghdr *h = (struct nlmsghdr *)reply;
             (unsigned char *)h + sizeof(*h) <= reply + n &&
             h->nlmsg_len >= sizeof(*h) &&
             (unsigned char *)h + h->nlmsg_len <= reply + n;
             h = (struct nlmsghdr *)((unsigned char *)h +
                                     NLMSG_ALIGN(h->nlmsg_len))) {
            if (h->nlmsg_type == NLMSG_DONE)
                return count;
            if (h->nlmsg_type == NLMSG_ERROR)
                return -1;
            if (h->nlmsg_type != RTM_NEWLINK ||
                h->nlmsg_len < NLMSG_HDRLEN + sizeof(struct ifinfomsg))
                continue;
            struct ifinfomsg *ifi =
                (struct ifinfomsg *)((unsigned char *)h + NLMSG_HDRLEN);
            unsigned char *p = (unsigned char *)ifi + sizeof(*ifi);
            unsigned char *end = (unsigned char *)h + h->nlmsg_len;
            const char *name = NULL;
            while (p + sizeof(struct rtattr) <= end) {
                struct rtattr *a = (struct rtattr *)p;
                if (a->rta_len < sizeof(*a) || p + a->rta_len > end)
                    break;
                if (a->rta_type == IFLA_IFNAME)
                    name = (const char *)(p + sizeof(*a));
                p += NLMSG_ALIGN(a->rta_len);
            }
            if (!name || count >= max)
                continue;
            strncpy(names[count], name, 15);
            names[count][15] = '\0';
            indexes[count] = (uint32_t)ifi->ifi_index;
            count++;
        }
    }
}

static int nl_link_index(int fd, const char *name)
{
    char names[16][16];
    uint32_t indexes[16];
    int n = nl_dump_links(fd, names, indexes, 16);
    if (n < 0)
        return -1;
    for (int i = 0; i < n; i++)
        if (!strcmp(names[i], name))
            return (int)indexes[i];
    return -1;
}

static int nl_name_present(int fd, const char *name)
{
    return nl_link_index(fd, name) >= 0;
}

static int nl_create_veth(int fd, const char *name, const char *peer)
{
    unsigned char inner[256];
    size_t inner_len = 0;
    memset(inner, 0, sizeof(inner));
    raw_attr(inner, &inner_len, IFLA_IFNAME, peer, strlen(peer) + 1);

    unsigned char peer_blob[16 + sizeof(inner)];
    struct ifinfomsg pifi;
    memset(&pifi, 0, sizeof(pifi));
    memcpy(peer_blob, &pifi, sizeof(pifi));
    memcpy(peer_blob + sizeof(pifi), inner, inner_len);

    struct nl_build b;
    nl_begin(&b, RTM_NEWLINK,
             NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL);
    struct ifinfomsg ifi;
    memset(&ifi, 0, sizeof(ifi));
    nl_body(&b, &ifi, sizeof(ifi));
    nl_attr(&b, IFLA_IFNAME, name, strlen(name) + 1);
    size_t li = nl_nest_begin(&b, IFLA_LINKINFO);
    nl_attr(&b, IFLA_INFO_KIND, "veth", 5);
    size_t data = nl_nest_begin(&b, IFLA_INFO_DATA);
    nl_attr(&b, VETH_INFO_PEER, peer_blob, sizeof(pifi) + inner_len);
    nl_nest_end(&b, data);
    nl_nest_end(&b, li);
    return nl_talk(fd, &b);
}

static int nl_move_link(int fd, int ifindex, int target_fd)
{
    struct nl_build b;
    nl_begin(&b, RTM_SETLINK, NLM_F_REQUEST | NLM_F_ACK);
    struct ifinfomsg ifi;
    memset(&ifi, 0, sizeof(ifi));
    ifi.ifi_index = ifindex;
    nl_body(&b, &ifi, sizeof(ifi));
    nl_attr(&b, IFLA_NET_NS_FD, &target_fd, sizeof(target_fd));
    return nl_talk(fd, &b);
}

static int nl_addr_add(int fd, int ifindex, const char *address, int prefix)
{
    struct nl_build b;
    nl_begin(&b, RTM_NEWADDR,
             NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL);
    struct ifaddrmsg ifa;
    memset(&ifa, 0, sizeof(ifa));
    ifa.ifa_family = AF_INET;
    ifa.ifa_prefixlen = (uint8_t)prefix;
    ifa.ifa_index = (uint32_t)ifindex;
    nl_body(&b, &ifa, sizeof(ifa));
    struct in_addr addr;
    if (inet_aton(address, &addr) != 1)
        return -EINVAL;
    nl_attr(&b, IFA_LOCAL, &addr, sizeof(addr));
    nl_attr(&b, IFA_ADDRESS, &addr, sizeof(addr));
    return nl_talk(fd, &b);
}

static int nl_route_add(int fd, int ifindex, const char *destination, int prefix)
{
    struct nl_build b;
    nl_begin(&b, RTM_NEWROUTE,
             NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL);
    struct rtmsg rt;
    memset(&rt, 0, sizeof(rt));
    rt.rtm_family = AF_INET;
    rt.rtm_dst_len = (uint8_t)prefix;
    rt.rtm_table = RT_TABLE_MAIN;
    rt.rtm_protocol = RTPROT_BOOT;
    rt.rtm_scope = RT_SCOPE_LINK;
    rt.rtm_type = RTN_UNICAST;
    nl_body(&b, &rt, sizeof(rt));
    struct in_addr dst;
    if (inet_aton(destination, &dst) != 1)
        return -EINVAL;
    nl_attr(&b, RTA_DST, &dst, sizeof(dst));
    nl_attr(&b, RTA_OIF, &ifindex, sizeof(ifindex));
    return nl_talk(fd, &b);
}

static int nl_route_has(int fd, const char *destination, int prefix)
{
    struct nl_build b;
    nl_begin(&b, RTM_GETROUTE, NLM_F_REQUEST | NLM_F_DUMP);
    struct rtmsg rt;
    memset(&rt, 0, sizeof(rt));
    rt.rtm_family = AF_INET;
    nl_body(&b, &rt, sizeof(rt));
    nl_sendto(fd, &b);

    struct in_addr want;
    if (inet_aton(destination, &want) != 1)
        return -1;
    int found = 0;
    unsigned char reply[4096];
    for (;;) {
        ssize_t n = recv(fd, reply, sizeof(reply), 0);
        if (n < (ssize_t)sizeof(struct nlmsghdr))
            return -1;
        for (struct nlmsghdr *h = (struct nlmsghdr *)reply;
             (unsigned char *)h + sizeof(*h) <= reply + n &&
             h->nlmsg_len >= sizeof(*h) &&
             (unsigned char *)h + h->nlmsg_len <= reply + n;
             h = (struct nlmsghdr *)((unsigned char *)h +
                                     NLMSG_ALIGN(h->nlmsg_len))) {
            if (h->nlmsg_type == NLMSG_DONE)
                return found;
            if (h->nlmsg_type == NLMSG_ERROR)
                return -1;
            if (h->nlmsg_type != RTM_NEWROUTE ||
                h->nlmsg_len < NLMSG_HDRLEN + sizeof(struct rtmsg))
                continue;
            struct rtmsg *r =
                (struct rtmsg *)((unsigned char *)h + NLMSG_HDRLEN);
            unsigned char *p = (unsigned char *)r + sizeof(*r);
            unsigned char *end = (unsigned char *)h + h->nlmsg_len;
            struct in_addr dst;
            memset(&dst, 0, sizeof(dst));
            while (p + sizeof(struct rtattr) <= end) {
                struct rtattr *a = (struct rtattr *)p;
                if (a->rta_len < sizeof(*a) || p + a->rta_len > end)
                    break;
                if (a->rta_type == RTA_DST &&
                    a->rta_len >= sizeof(*a) + sizeof(dst))
                    memcpy(&dst, p + sizeof(*a), sizeof(dst));
                p += NLMSG_ALIGN(a->rta_len);
            }
            if (r->rtm_dst_len == prefix && dst.s_addr == want.s_addr)
                found = 1;
        }
    }
}

static unsigned long long ns_ino(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    char buf[64] = {0};
    int n = (int)read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return 0;
    char *p = strchr(buf, '[');
    return p ? strtoull(p + 1, NULL, 10) : 0;
}

static int file_contains(const char *path, const char *needle)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    char buf[2049];
    int n = (int)read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n < 0)
        return -1;
    buf[n] = '\0';
    return strstr(buf, needle) != NULL;
}

int main(void)
{
    int oldfd = open("/proc/self/ns/net", O_RDONLY);
    CHECK(oldfd >= 0);
    unsigned long long old_ino = ns_ino("/proc/self/ns/net");
    CHECK(old_ino > 0);

    int host_nl = nl_open_socket();
    CHECK(host_nl >= 0);
    CHECK(!nl_name_present(host_nl, "veth0"));
    CHECK(nl_route_has(host_nl, "10.42.0.0", 24) == 0);

    CHECK(unshare(CLONE_NEWNET) == 0);
    CHECK(ns_ino("/proc/self/ns/net") != old_ino);

    int nl = nl_open_socket();
    CHECK(nl >= 0);
    CHECK(!nl_name_present(nl, "veth0"));
    {
        int cr = nl_create_veth(nl, "veth0", "veth1");
        if (cr != 0)
            fprintf(stderr, "NETNS_ROUTE: veth create rc=%d errno=%d\n",
                    cr, errno);
        CHECK(cr == 0);
    }
    int v0 = nl_link_index(nl, "veth0");
    int v1 = nl_link_index(nl, "veth1");
    CHECK(v0 > 0 && v1 > 0 && v0 != v1);
    CHECK(nl_addr_add(nl, v0, "10.42.0.1", 24) == 0);
    CHECK(nl_route_add(nl, v0, "10.42.0.0", 24) == 0);
    CHECK(nl_route_has(nl, "10.42.0.0", 24) == 1);
    /* Legacy procfs net views must not leak the initial backend. */
    CHECK(file_contains("/proc/net/route", "10.42") == 0);
    CHECK(file_contains("/proc/net/dev", "veth") == 0);

    int ready[2], go[2];
    CHECK(pipe(ready) == 0 && pipe(go) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(ready[0]);
        close(go[1]);
        if (unshare(CLONE_NEWNET) != 0)
            _exit(1);
        if (write(ready[1], "r", 1) != 1)
            _exit(2);
        char c;
        if (read(go[0], &c, 1) != 1)
            _exit(3);
        int cnl = nl_open_socket();
        if (cnl < 0)
            _exit(4);
        if (nl_name_present(cnl, "veth0") || !nl_name_present(cnl, "veth1"))
            _exit(5);
        if (nl_route_has(cnl, "10.42.0.0", 24) != 0)
            _exit(6);
        close(cnl);
        _exit(0);
    }
    close(ready[1]);
    close(go[0]);
    char c;
    CHECK(read(ready[0], &c, 1) == 1);

    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/ns/net", (int)child);
    int target = open(path, O_RDONLY);
    CHECK(target >= 0);
    CHECK(nl_move_link(nl, v1, target) == 0);
    CHECK(!nl_name_present(nl, "veth1"));
    CHECK(nl_name_present(nl, "veth0"));
    CHECK(nl_route_has(nl, "10.42.0.0", 24) == 1);
    CHECK(write(go[1], "g", 1) == 1);
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
          WEXITSTATUS(status) == 0);
    close(target);
    close(go[1]);
    close(ready[0]);
    close(nl);

    CHECK(setns(oldfd, 0) == 0);
    CHECK(ns_ino("/proc/self/ns/net") == old_ino);
    CHECK(!nl_name_present(host_nl, "veth0"));
    CHECK(!nl_name_present(host_nl, "veth1"));
    CHECK(nl_route_has(host_nl, "10.42.0.0", 24) == 0);
    CHECK(file_contains("/proc/net/route", "10.42") == 0);
    close(host_nl);
    close(oldfd);

    puts("NETNS_ROUTE: PASS interfaces+routes+veth-move+initial-isolation");
    return 0;
}
