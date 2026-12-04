/*
 * Dropbear password-auth shim — route the stock Alpine binary through
 * a20-authd without rebuilding Dropbear.
 *
 * The server world's Dropbear is an Alpine binary whose password callback is
 * getspnam() + crypt() against /etc/shadow.  There is no Dropbear source in
 * this tree and no network to fetch one, so this LD_PRELOAD object interposes
 * exactly those two symbols:
 *
 *   getspnam(user) returns a synthetic shadow entry whose verifier is an
 *   internal sentinel, never the real hash;
 *
 *   crypt(password, sentinel) connects to /run/a20-authd.sock, performs the
 *   normal VERIFY request (peer euid is the Dropbear auth child, so the
 *   daemon applies its own per-account policy), and returns the sentinel only
 *   on A20_AUTH_OK.  A wrong password, locked account, rate limit, expired
 *   account or unreachable daemon all return a different string, so Dropbear's
 *   strcmp fails closed.
 *
 * The password hash never enters Dropbear, and /etc/shadow is never read by
 * the SSH path.  This is an ABI interposition, not a source-level callback:
 * keep it small, keep the symbol set to getspnam()/crypt(), and remove it once
 * Dropbear is built from source with a native authd hook.
 *
 * The object is freestanding and intentionally links no libc: its undefined
 * symbols (socket/connect/send/recv/close/memset/strcmp) resolve against the
 * host Alpine musl at load time.
 */
#include <stdint.h>

#include "a20auth/authd_protocol.h"

#define A20_SHIM_AF_UNIX   1
#define A20_SHIM_SOCK_STREAM 1
#define A20_SHIM_EINTR     4
#define A20_SHIM_OK        0
#define A20_SHIM_SOL_SOCKET 1
#define A20_SHIM_SO_PEERCRED 17
#define A20_SHIM_SO_RCVTIMEO 20
#define A20_SHIM_SO_SNDTIMEO 21
#define A20_SHIM_TIMEOUT_SEC 10

/* A syntactically valid crypt salt that no real shadow entry uses. */
#define A20_SHIM_SENTINEL  "$a20d$dropbear"
#define A20_SHIM_BAD       "*0"

struct a20_shim_sockaddr_un {
    uint16_t sun_family;
    char     sun_path[108];
};

struct a20_shim_timeval {
    long tv_sec;
    long tv_usec;
};

struct a20_shim_spwd {
    char          *sp_namp;
    char          *sp_pwdp;
    long           sp_lstchg;
    long           sp_min;
    long           sp_max;
    long           sp_warn;
    long           sp_inact;
    long           sp_expire;
    unsigned long  sp_flag;
};

extern int socket(int domain, int type, int protocol);
extern int connect(int fd, const struct a20_shim_sockaddr_un *addr,
                   unsigned int addrlen);
extern long send(int fd, const void *buf, unsigned long len, int flags);
extern long recv(int fd, void *buf, unsigned long len, int flags);
extern int close(int fd);
extern int getsockopt(int fd, int level, int optname, void *optval, unsigned int *optlen);
extern int setsockopt(int fd, int level, int optname, const void *optval,
                      unsigned int optlen);
extern void *memset(void *dst, int c, unsigned long n);
extern int strcmp(const char *a, const char *b);
/* musl's public errno is a macro over this symbol. */
extern int *__errno_location(void);
#define SHIM_ERRNO (*__errno_location())

static unsigned long str_len(const char *s)
{
    unsigned long n = 0;
    if (s) {
        while (s[n])
            n++;
    }
    return n;
}

static char g_user[A20_AUTHD_USER_LEN];
static char g_name[A20_AUTHD_USER_LEN];
static char g_ok[] = A20_SHIM_SENTINEL;
static char g_result[sizeof(A20_SHIM_SENTINEL)];
static char g_bad[] = A20_SHIM_BAD;
static struct a20_shim_spwd g_spwd;

static void copy_str(char *dst, unsigned long cap, const char *src)
{
    unsigned long i = 0;
    if (!dst || cap == 0)
        return;
    if (src) {
        while (src[i] && i + 1 < cap) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static int send_all(int fd, const void *buf, unsigned long len)
{
    const unsigned char *p = buf;
    while (len) {
        long n = send(fd, p, len, 0);
        if (n < 0 && SHIM_ERRNO == A20_SHIM_EINTR)
            continue;
        if (n <= 0)
            return -1;
        p += (unsigned long)n;
        len -= (unsigned long)n;
    }
    return 0;
}

static int recv_all(int fd, void *buf, unsigned long len)
{
    unsigned char *p = buf;
    while (len) {
        long n = recv(fd, p, len, 0);
        if (n < 0 && SHIM_ERRNO == A20_SHIM_EINTR)
            continue;
        if (n <= 0)
            return -1;
        p += (unsigned long)n;
        len -= (unsigned long)n;
    }
    return 0;
}

static int authd_verify(const char *user, const char *password)
{
    int fd = socket(A20_SHIM_AF_UNIX, A20_SHIM_SOCK_STREAM, 0);
    if (fd < 0)
        return 0;

    /* A wedged daemon must not hang the SSH auth child indefinitely. */
    struct a20_shim_timeval tv = {
        .tv_sec = A20_SHIM_TIMEOUT_SEC,
        .tv_usec = 0,
    };
    (void)setsockopt(fd, A20_SHIM_SOL_SOCKET, A20_SHIM_SO_RCVTIMEO,
                     &tv, sizeof(tv));
    (void)setsockopt(fd, A20_SHIM_SOL_SOCKET, A20_SHIM_SO_SNDTIMEO,
                     &tv, sizeof(tv));

    struct a20_shim_sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = A20_SHIM_AF_UNIX;
    copy_str(addr.sun_path, sizeof(addr.sun_path), A20_AUTHD_SOCKET);
    if (connect(fd, &addr, sizeof(addr)) < 0) {
        close(fd);
        return 0;
    }

    struct { int32_t pid; uint32_t uid, gid; } peer;
    unsigned int len = sizeof(peer);
    if (getsockopt(fd, A20_SHIM_SOL_SOCKET, A20_SHIM_SO_PEERCRED, &peer, &len) < 0 ||
        len != sizeof(peer) || peer.pid <= 0 || peer.uid != 0) {
        close(fd);
        return 0;
    }

    a20_authd_request_t req;
    memset(&req, 0, sizeof(req));
    req.magic = A20_AUTHD_MAGIC;
    req.version = A20_AUTHD_VERSION;
    req.op = A20_AUTHD_OP_VERIFY;
    copy_str(req.user, sizeof(req.user), user);
    copy_str(req.password, sizeof(req.password), password);

    a20_authd_response_t resp;
    memset(&resp, 0, sizeof(resp));
    int ok = send_all(fd, &req, sizeof(req)) == 0 &&
             recv_all(fd, &resp, sizeof(resp)) == 0;
    close(fd);
    if (!ok)
        return 0;
    if (resp.magic != A20_AUTHD_MAGIC || resp.version != A20_AUTHD_VERSION)
        return 0;
    return resp.status == A20_SHIM_OK;
}

/*
 * Dropbear's only shadow lookup in the password path.  Returning a sentinel
 * (rather than the real hash) is what keeps /etc/shadow out of the SSH
 * process; the actual account state is enforced by authd's VERIFY.
 */
struct a20_shim_spwd *getspnam(const char *name)
{
    if (!name || !*name || str_len(name) >= sizeof(g_user)) {
        g_user[0] = '\0';
        return 0;
    }
    copy_str(g_name, sizeof(g_name), name);
    copy_str(g_user, sizeof(g_user), name);

    g_spwd.sp_namp = g_name;
    g_spwd.sp_pwdp = g_ok;
    /* Do not let Dropbear's local aging pre-check reject before authd, which
     * owns the authoritative expiry/lock policy.  A non-zero lstchg avoids
     * the "password must be changed" shortcut; expire/inact are disabled. */
    g_spwd.sp_lstchg = 1;
    g_spwd.sp_min = 0;
    g_spwd.sp_max = 99999;
    g_spwd.sp_warn = 7;
    g_spwd.sp_inact = -1;
    g_spwd.sp_expire = -1;
    g_spwd.sp_flag = 0;
    return &g_spwd;
}

/*
 * Dropbear compares crypt(password, sp_pwdp) with sp_pwdp.  Only the sentinel
 * is accepted; a real shadow hash means our getspnam() was bypassed, and the
 * safe answer is a mismatch rather than a local crypt check.
 */
char *crypt(const char *key, const char *salt)
{
    if (!key || !salt || !g_user[0] || strcmp(salt, g_ok) != 0)
        return salt && strcmp(salt, g_bad) == 0 ? "*1" : g_bad;
    /* Reject rather than truncate: a longer password must not authenticate
     * because its first 255 bytes happen to match the registered one. */
    if (str_len(key) >= A20_AUTHD_PASS_LEN)
        return g_bad;
    if (!authd_verify(g_user, key))
        return g_bad;
    copy_str(g_result, sizeof(g_result), g_ok);
    return g_result;
}
