/*
 * Shared terminal, session and audit helpers for a20-login / a20-su.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "a20auth/auth_cli.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <syslog.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int g_tty_fd = -1;
static struct termios g_saved_termios;
static int g_saved_valid;
static struct sigaction g_old_int, g_old_term, g_old_hup, g_old_quit;

static void tty_signal(int sig)
{
    if (g_saved_valid && g_tty_fd >= 0)
        (void)tcsetattr(g_tty_fd, TCSANOW, &g_saved_termios);
    ssize_t unused = write(STDERR_FILENO, "\n", 1);
    (void)unused;
    signal(sig, SIG_DFL);
    raise(sig);
    _exit(128 + sig);
}

static void tty_install(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = tty_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, &g_old_int);
    sigaction(SIGTERM, &sa, &g_old_term);
    sigaction(SIGHUP, &sa, &g_old_hup);
    sigaction(SIGQUIT, &sa, &g_old_quit);
}

static void tty_restore_handlers(void)
{
    sigaction(SIGINT, &g_old_int, NULL);
    sigaction(SIGTERM, &g_old_term, NULL);
    sigaction(SIGHUP, &g_old_hup, NULL);
    sigaction(SIGQUIT, &g_old_quit, NULL);
}

static int write_str(int fd, const char *s)
{
    size_t n = strlen(s);
    while (n) {
        ssize_t w = write(fd, s, n);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        s += w;
        n -= (size_t)w;
    }
    return 0;
}

int a20_read_line_fd(int fd, const char *prompt, int echo,
                     char *buf, size_t cap)
{
    if (!buf || cap < 2 || fd < 0)
        return -EINVAL;
    int tty = isatty(fd);
    /* The early console is a character device without isatty(), and init may
     * hand a login a descriptor that is neither.  Always emit the prompt when
     * one was requested; a failed write on a read-only pipe is harmless. */
    if (prompt && prompt[0])
        (void)write_str(STDERR_FILENO, prompt);

    int changed = 0;
    if (tty && !echo) {
        if (tcgetattr(fd, &g_saved_termios) < 0)
            return -errno;
        struct termios t = g_saved_termios;
        t.c_lflag &= (tcflag_t)~ECHO;
        if (tcsetattr(fd, TCSANOW, &t) < 0)
            return -errno;
        g_tty_fd = fd;
        g_saved_valid = 1;
        tty_install();
        changed = 1;
    }

    size_t len = 0;
    int input_error = 0;
    for (;;) {
        char c;
        ssize_t n = read(fd, &c, 1);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            input_error = -errno;
            break;
        }
        if (n == 0) {
            if (len == 0) {
                input_error = -ECONNRESET;
            }
            break;
        }
        if (c == '\n')
            break;
        if (c == '\r' && tty)
            break;
        if (c == '\0') {
            input_error = -EINVAL;
        } else if (len + 1 < cap) {
            buf[len++] = c;
        } else {
            input_error = -E2BIG;
        }
    }

    if (changed) {
        (void)tcsetattr(fd, TCSANOW, &g_saved_termios);
        g_saved_valid = 0;
        g_tty_fd = -1;
        tty_restore_handlers();
        (void)write_str(STDERR_FILENO, "\n");
    }
    if (input_error) {
        explicit_bzero(buf, cap);
        return input_error;
    }
    buf[len] = '\0';
    return (int)len;
}

int a20_read_password_twice(int fd, const char *prompt, char *buf, size_t cap,
                            char *err, size_t err_cap)
{
    char second[256];
    if (cap > sizeof(second))
        cap = sizeof(second);
    int n = a20_read_line_fd(fd, prompt, 0, buf, cap);
    if (n < 0) {
        snprintf(err, err_cap, "cannot read password: %s", strerror(-n));
        return -1;
    }
    int m = a20_read_line_fd(fd, "Retype new password: ", 0, second,
                             sizeof(second));
    if (m < 0) {
        explicit_bzero(buf, cap);
        explicit_bzero(second, sizeof(second));
        snprintf(err, err_cap, "cannot read password: %s", strerror(-m));
        return -1;
    }
    if (strcmp(buf, second) != 0) {
        explicit_bzero(buf, cap);
        explicit_bzero(second, sizeof(second));
        snprintf(err, err_cap, "passwords do not match");
        return -1;
    }
    explicit_bzero(second, sizeof(second));
    return 0;
}

int a20_peer_is_root(int fd)
{
    struct ucred peer;
    socklen_t len = sizeof(peer);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 &&
           len == sizeof(peer) && peer.pid > 0 && peer.uid == 0;
}

int a20_fd_is_console(int fd)
{
    if (isatty(fd))
        return 1;
    struct stat st;
    if (fstat(fd, &st) < 0)
        return 0;
    return S_ISCHR(st.st_mode);
}

int a20_open_console(void)
{
    /* When stdin is already the console, keep fd 0.  It may be opened
     * read-only, and dup2()ing it over stdout/stderr would make every prompt
     * and every child write fail. */
    if (a20_fd_is_console(STDIN_FILENO))
        return STDIN_FILENO;
    int fd = open("/dev/tty", O_RDWR | O_CLOEXEC);
    if (fd >= 0)
        return fd;
    return -errno;
}

static int env_set(const char *name, const char *value)
{
    if (setenv(name, value ? value : "", 1) < 0)
        return -errno;
    return 0;
}

static int term_is_safe(const char *term)
{
    if (!term || !*term)
        return 0;
    for (const unsigned char *p = (const unsigned char *)term; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' ||
              *p == '.' || *p == '+'))
            return 0;
    return 1;
}

static int shell_is_usable(const char *shell)
{
    if (!shell || shell[0] != '/')
        return -EINVAL;
    const char *base = strrchr(shell, '/');
    base = base ? base + 1 : shell;
    if (strstr(base, "nologin") || strcmp(base, "false") == 0)
        return -EACCES;
    struct stat st;
    if (stat(shell, &st) < 0)
        return -errno;
    if (!S_ISREG(st.st_mode) || !(st.st_mode & 0111))
        return -EACCES;
    if (st.st_mode & (S_ISUID | S_ISGID))
        return -EACCES;
    if (st.st_mode & 0022)
        return -EACCES;
    return 0;
}

static int apply_session_landlock(const a20_session_policy_t *policy,
                                  char *err, size_t err_cap)
{
#ifndef SYS_landlock_create_ruleset
#define SYS_landlock_create_ruleset 444
#endif
#ifndef SYS_landlock_add_rule
#define SYS_landlock_add_rule 445
#endif
#ifndef SYS_landlock_restrict_self
#define SYS_landlock_restrict_self 446
#endif
#define A20_LANDLOCK_RULE_PATH_BENEATH 1
    struct landlock_ruleset_attr {
        uint64_t handled_access_fs;
    };
    struct landlock_path_beneath_attr {
        uint64_t allowed_access;
        int32_t parent_fd;
    } __attribute__((packed));

    if (!policy || policy->landlock_handled == 0)
        return 0;
    if (policy->landlock_rule_count == 0) {
        snprintf(err, err_cap,
                 "landlock baseline has no allowed directories");
        return -1;
    }

    struct landlock_ruleset_attr attr = {
        .handled_access_fs = policy->landlock_handled,
    };
    int ruleset = (int)syscall(SYS_landlock_create_ruleset, &attr,
                               sizeof(attr), 0);
    if (ruleset < 0) {
        snprintf(err, err_cap, "landlock_create_ruleset: %s",
                 strerror(errno));
        return -1;
    }

    uint32_t added = 0;
    for (uint32_t i = 0; i < policy->landlock_rule_count &&
                         i < A20_SESSION_LANDLOCK_MAX_RULES;
         i++) {
        const a20_session_landlock_rule_t *r = &policy->landlock_rules[i];
        if (!r->path[0] || (r->access & ~policy->landlock_handled) != 0)
            continue;
        int dirfd = open(r->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dirfd < 0) {
            if (errno == ENOENT)
                continue;
            snprintf(err, err_cap, "landlock open %s: %s", r->path,
                     strerror(errno));
            close(ruleset);
            return -1;
        }
        struct landlock_path_beneath_attr pb = {
            .allowed_access = r->access,
            .parent_fd = dirfd,
        };
        long ar = syscall(SYS_landlock_add_rule, ruleset,
                          A20_LANDLOCK_RULE_PATH_BENEATH, &pb, 0);
        close(dirfd);
        if (ar < 0) {
            snprintf(err, err_cap, "landlock_add_rule %s: %s", r->path,
                     strerror(errno));
            close(ruleset);
            return -1;
        }
        added++;
    }
    if (added == 0) {
        snprintf(err, err_cap,
                 "landlock baseline has no usable allowed directory");
        close(ruleset);
        return -1;
    }
    if (syscall(SYS_landlock_restrict_self, ruleset, 0) < 0) {
        snprintf(err, err_cap, "landlock_restrict_self: %s",
                 strerror(errno));
        close(ruleset);
        return -1;
    }
    close(ruleset);
    return 0;
}

static int apply_session_mls_ceiling(const a20_session_policy_t *policy,
                                     char *err, size_t err_cap)
{
    if (!policy || !policy->mls_ceiling_set)
        return 0;
    if (prctl(A20_SESSION_PR_MLS_CEILING,
              (unsigned long)policy->mls_ceiling, 0, 0, 0) < 0) {
        snprintf(err, err_cap, "mls ceiling 0x%x: %s",
                 policy->mls_ceiling, strerror(errno));
        return -1;
    }
    return 0;
}

static int apply_session_policy(const a20_session_policy_t *policy,
                                char *err, size_t err_cap)
{
    if (!policy)
        return 0;
    static const int resources[A20_SESSION_RLIMIT_COUNT] = {
        RLIMIT_NOFILE, RLIMIT_NPROC, RLIMIT_AS, RLIMIT_CORE, RLIMIT_STACK,
    };
    for (int i = 0; i < A20_SESSION_RLIMIT_COUNT; i++) {
        if (!(policy->rlimit_mask & A20_SESSION_RLIMIT_BIT(i)))
            continue;
        struct rlimit rl;
        rl.rlim_cur = (rlim_t)policy->rlimit_soft[i];
        rl.rlim_max = (rlim_t)policy->rlimit_hard[i];
        if (rl.rlim_cur > rl.rlim_max) {
            snprintf(err, err_cap, "invalid rlimit baseline");
            return -1;
        }
        if (setrlimit(resources[i], &rl) < 0) {
            snprintf(err, err_cap, "setrlimit(%d): %s", resources[i],
                     strerror(errno));
            return -1;
        }
    }

    if (apply_session_landlock(policy, err, err_cap) < 0)
        return -1;
    if (apply_session_mls_ceiling(policy, err, err_cap) < 0)
        return -1;

    if (!policy->cap_bounding_set)
        return 0;

#ifndef PR_CAPBSET_DROP
#define PR_CAPBSET_DROP 24
#endif
#ifndef PR_CAP_AMBIENT
#define PR_CAP_AMBIENT 47
#endif
#ifndef PR_CAP_AMBIENT_CLEAR_ALL
#define PR_CAP_AMBIENT_CLEAR_ALL 4
#endif
#ifndef CAP_SETPCAP
#define CAP_SETPCAP 8
#endif
    /* Drop every capability outside the baseline.  CAP_SETPCAP is dropped
     * last because it is the right required for the other drops. */
    for (int cap = 0; cap < 41; cap++) {
        if (cap == CAP_SETPCAP)
            continue;
        if (policy->cap_bounding & (1ULL << cap))
            continue;
        if (prctl(PR_CAPBSET_DROP, cap, 0, 0, 0) < 0 && errno != EINVAL) {
            snprintf(err, err_cap, "PR_CAPBSET_DROP(%d): %s", cap,
                     strerror(errno));
            return -1;
        }
    }
    if (!(policy->cap_bounding & (1ULL << CAP_SETPCAP))) {
        if (prctl(PR_CAPBSET_DROP, CAP_SETPCAP, 0, 0, 0) < 0 &&
            errno != EINVAL) {
            snprintf(err, err_cap, "PR_CAPBSET_DROP(CAP_SETPCAP): %s",
                     strerror(errno));
            return -1;
        }
    }
    (void)prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0);
    return 0;
}

int a20_start_session(const char *root, const a20_account_t *acct,
                      const a20_session_policy_t *policy,
                      int login_shell, int chdir_home,
                      const char *command, const char *term,
                      char *err, size_t err_cap)
{
    if (!acct)
        return -1;
    int rc = shell_is_usable(acct->shell);
    if (rc < 0) {
        snprintf(err, err_cap, "account shell %s is not usable: %s",
                 acct->shell, strerror(-rc));
        return -1;
    }

    a20_auth_policy_t auth_policy;
    if (a20_auth_policy_load(root, &auth_policy) < 0) {
        snprintf(err, err_cap, "cannot load authentication policy");
        return -1;
    }
    umask(auth_policy.umask);

    if (chdir_home) {
        if (chdir(acct->home) < 0) {
            if (chdir("/") < 0) {
                snprintf(err, err_cap, "cannot chdir to home");
                return -1;
            }
        }
    }

    /* clearenv() may drop the caller's TERM storage; copy the validated
     * value before touching the environment. */
    char term_buf[64] = "vt100";
    if (term_is_safe(term))
        snprintf(term_buf, sizeof(term_buf), "%s", term);

    clearenv();
    char pwd[PATH_MAX];
    if (!chdir_home) {
        if (!getcwd(pwd, sizeof(pwd)))
            snprintf(pwd, sizeof(pwd), "%s", acct->home);
    } else {
        snprintf(pwd, sizeof(pwd), "%s", acct->home);
    }
    if (env_set("HOME", acct->home) < 0 ||
        env_set("SHELL", acct->shell) < 0 ||
        env_set("USER", acct->name) < 0 ||
        env_set("LOGNAME", acct->name) < 0 ||
        env_set("PATH", "/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin") < 0 ||
        env_set("PWD", pwd) < 0) {
        snprintf(err, err_cap, "cannot build session environment");
        return -1;
    }
    char mail[128];
    snprintf(mail, sizeof(mail), "/var/mail/%s", acct->name);
    (void)env_set("MAIL", mail);
    (void)env_set("TERM", term_buf);
    (void)env_set("LANG", "C");

    if (apply_session_policy(policy, err, err_cap) < 0)
        return -1;

    rc = a20_auth_drop_privileges(root, acct, err, err_cap);
    if (rc != A20_AUTH_OK)
        return -1;

    const char *base = strrchr(acct->shell, '/');
    base = base ? base + 1 : acct->shell;
    char argv0[320];
    char *argv[4];

    if (command) {
        snprintf(argv0, sizeof(argv0), "%s", acct->shell);
        argv[0] = argv0;
        argv[1] = (char *)"-c";
        argv[2] = (char *)command;
        argv[3] = NULL;
    } else if (login_shell) {
        snprintf(argv0, sizeof(argv0), "-%s", base);
        argv[0] = argv0;
        argv[1] = NULL;
    } else {
        snprintf(argv0, sizeof(argv0), "%s", base);
        argv[0] = argv0;
        argv[1] = NULL;
    }

    execve(acct->shell, argv, environ);
    snprintf(err, err_cap, "execve %s: %s", acct->shell, strerror(errno));
    return -1;
}

void a20_auth_audit(const char *user, const char *event, const char *detail)
{
    if (!user)
        user = "(unknown)";
    if (!event)
        event = "event";
    if (!detail)
        detail = "";
    openlog("a20-auth", LOG_PID, LOG_AUTH);
    syslog(LOG_NOTICE, "%s user=%s %s", event, user, detail);
    closelog();

    /* The sink's 0600 root-owned mode is the authority check: a caller that
     * cannot open it simply falls back to syslog.  Do not use euid==0 as a
     * stand-in for the filesystem policy. */
    int fd = open(A20_AUTH_AUDIT_LOG,
                  O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW,
                  0600);
    if (fd < 0)
        return;
    char line[512];
    time_t now = time(NULL);
    struct tm tm;
    char stamp[32] = "unknown-time";
    if (gmtime_r(&now, &tm))
        (void)strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &tm);
    char safe_user[A20_AUTH_NAME_LEN + 1];
    size_t ui = 0;
    for (; user[ui] && ui < A20_AUTH_NAME_LEN; ui++)
        safe_user[ui] = (user[ui] == '\n' || user[ui] == '\r' ||
                         user[ui] == ' ') ? '_' : user[ui];
    safe_user[ui] = '\0';
    char safe_detail[256];
    size_t di = 0;
    for (; detail[di] && di < sizeof(safe_detail) - 1; di++)
        safe_detail[di] = (detail[di] == '\n' || detail[di] == '\r')
                              ? ' ' : detail[di];
    safe_detail[di] = '\0';
    int n = snprintf(line, sizeof(line), "%s a20-auth %s user=%s %s\n",
                     stamp, event, safe_user, safe_detail);
    if (n > 0 && (size_t)n < sizeof(line)) {
        ssize_t w = write(fd, line, (size_t)n);
        (void)w;
    }
    close(fd);
}

int a20_parse_uid(const char *s, uid_t *out)
{
    if (!s || !*s || !out)
        return -1;
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || !end || *end || v > 0xFFFFFFFEUL)
        return -1;
    *out = (uid_t)v;
    return 0;
}

int a20_parse_gid(const char *s, gid_t *out)
{
    if (!s || !*s || !out)
        return -1;
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || !end || *end || v > 0xFFFFFFFEUL)
        return -1;
    *out = (gid_t)v;
    return 0;
}
