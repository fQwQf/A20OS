/*
 * a20-login — authenticated console login.
 *
 * Runs as root from init/a20-console (installed 0700, never setuid).  It asks
 * a20-authd to verify the password; the daemon owns /etc/shadow and the
 * failure counter.  There is deliberately no local verification fallback: if
 * the daemon is unreachable the login fails closed instead of restoring a
 * second shadow parser inside a privileged binary.  After authentication the
 * tool applies the account's groups, home, umask and environment, drops all
 * ids, and execs the account shell.
 *
 * A fresh image ships root locked with /etc/a20/firstboot present, so the
 * first console login can enrol a root password without baking a known
 * credential into the image.  Once the marker is removed, a locked root
 * account can only be opened by an administrator who already has root (for
 * example the single-user development console).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "a20auth/auth.h"
#include "a20auth/auth_cli.h"
#include "a20auth/authd_client.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define MAX_ATTEMPTS 3
#define FAIL_DELAY_SECS 2

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [-f user] [--stdin] [user]\n"
            "  -f user   skip authentication (real uid 0 only)\n"
            "  --stdin   read credentials from stdin (real uid 0 only)\n",
            argv0);
}

static void delay_failure(void)
{
    struct timespec ts = { .tv_sec = FAIL_DELAY_SECS, .tv_nsec = 0 };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
        ;
}

static int root_console_allowed(int fd)
{
    const char *name = ttyname(fd);
    if (name && strncmp(name, "/dev/", 5) == 0)
        return a20_auth_root_tty_allowed("", name + 5);

    /* The early console can lack a pathname. Match its device number to
     * /dev/console before applying that entry in the allowlist. */
    struct stat input, console;
    if (fstat(fd, &input) == 0 && S_ISCHR(input.st_mode) && input.st_rdev &&
        stat("/dev/console", &console) == 0 && S_ISCHR(console.st_mode) &&
        input.st_rdev == console.st_rdev)
        name = "console";
    else
        name = NULL;
    return a20_auth_root_tty_allowed("", name);
}

static int firstboot_enroll(const char *root, const char *user, int fd,
                            int interactive)
{
    char marker[256];
    snprintf(marker, sizeof(marker), "%s/etc/a20/firstboot",
             (root && root[0]) ? root : "");
    if (strcmp(user, "root") != 0 || access(marker, F_OK) < 0)
        return 0;
    a20_account_t acct;
    char lerr[160];
    int lr = a20_authd_lookup(user, &acct, lerr, sizeof(lerr));
    if (lr != A20_AUTH_OK || acct.uid != 0)
        return 0;
    if (acct.has_password)
        return 0;
    if (!root_console_allowed(fd)) {
        fprintf(stderr, "Root enrollment is not permitted on this terminal\n");
        return -1;
    }

    if (interactive)
        fprintf(stderr,
                "\nFirst boot: the root account has no password.  Set one now.\n");
    char pw[256], err[256];
    if (a20_read_password_twice(fd, "New root password: ", pw, sizeof(pw),
                                err, sizeof(err)) < 0) {
        fprintf(stderr, "a20-login: %s\n", err);
        explicit_bzero(pw, sizeof(pw));
        return -1;
    }
    int rc = a20_authd_enroll_root(pw, err, sizeof(err));
    explicit_bzero(pw, sizeof(pw));
    if (rc != A20_AUTH_OK) {
        fprintf(stderr, "a20-login: %s\n", err);
        a20_auth_audit(user, "firstboot-failed", err);
        return -1;
    }
    a20_auth_audit(user, "firstboot", "root password enrolled");
    fprintf(stderr, "Root password set.\n");
    return 1;
}

static void close_inherited_fds(int keep)
{
    long max = sysconf(_SC_OPEN_MAX);
    if (max < 0 || max > 1024)
        max = 1024;
    for (int fd = 3; fd < max; fd++)
        if (fd != keep)
            close(fd);
}

static void reset_signals(void)
{
    for (int sig = 1; sig < NSIG; sig++)
        signal(sig, SIG_DFL);
    sigset_t set;
    sigemptyset(&set);
    sigprocmask(SIG_SETMASK, &set, NULL);
}

int main(int argc, char **argv)
{
    const char *forced_user = NULL;
    int use_stdin = 0;
    const char *arg_user = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "-f") == 0) {
            if (i + 1 >= argc) {
                usage(argv[0]);
                return 2;
            }
            forced_user = argv[++i];
        } else if (strcmp(argv[i], "--stdin") == 0) {
            use_stdin = 1;
        } else if (argv[i][0] == '-') {
            usage(argv[0]);
            return 2;
        } else if (!arg_user) {
            arg_user = argv[i];
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    uid_t real_uid = getuid();
    if (geteuid() != 0) {
        fprintf(stderr, "a20-login: must be started by init as root\n");
        return 1;
    }
    if (use_stdin && real_uid != 0) {
        fprintf(stderr, "a20-login: --stdin is restricted to real root\n");
        return 1;
    }

    int ttyfd = use_stdin ? STDIN_FILENO : a20_open_console();
    if (ttyfd < 0) {
        fprintf(stderr, "a20-login: no console: %s\n", strerror(-ttyfd));
        return 1;
    }
    int interactive = a20_fd_is_console(ttyfd);

    if (!interactive && !use_stdin) {
        fprintf(stderr, "a20-login: refusing a non-terminal login\n");
        return 1;
    }

    /* BusyBox init already owns the console session and has put the
     * respawned child in the foreground.  Calling setsid()/tcsetpgrp() here
     * would race that setup (and on the early console a failed foreground
     * transition turns the next read into SIGTTIN), so leave it alone. */

    if (forced_user) {
        if (real_uid != 0 || (arg_user && strcmp(forced_user, arg_user) != 0)) {
            fprintf(stderr, "a20-login: invalid forced login\n");
            return 1;
        }
        arg_user = forced_user;
    }
    char user[A20_AUTH_NAME_LEN + 1];
    if (arg_user) {
        if (strlen(arg_user) > A20_AUTH_NAME_LEN) {
            fprintf(stderr, "Login incorrect\n");
            return 1;
        }
        snprintf(user, sizeof(user), "%s", arg_user);
    } else {
        char line[128];
        int n = a20_read_line_fd(ttyfd,
                                 interactive ? "\nA20OS login: " : "",
                                 1, line, sizeof(line));
        if (n < 0 || n > A20_AUTH_NAME_LEN) {
            memset(line, 0, sizeof(line));
            fprintf(stderr, "Login incorrect\n");
            return 1;
        }
        memcpy(user, line, (size_t)n + 1);
        memset(line, 0, sizeof(line));
    }
    if (!a20_auth_valid_name(user)) {
        a20_auth_audit(user, "login-failed", "invalid account name");
        fprintf(stderr, "Login incorrect\n");
        return 1;
    }

    /* The daemon is the only component allowed to verify a password against
     * /etc/shadow.  A missing daemon is an image/startup failure, not a
     * reason to fall back to a privileged local shadow parser. */
    if (!a20_authd_available()) {
        fprintf(stderr,
                "a20-login: authentication daemon is not available\n");
        return 1;
    }
    int fbr = firstboot_enroll("", user, ttyfd, interactive);
    if (fbr < 0) {
        /* Keep the first-boot marker: init respawns login and the operator
         * can try again instead of facing a permanently locked root account. */
        return 1;
    }

    a20_account_t acct;
    a20_session_policy_t session_policy;
    int authenticated = 0;
    if (forced_user) {
        char err[160];
        if (a20_authd_login_session(user, NULL, &acct, &session_policy, err,
                                    sizeof(err)) != A20_AUTH_OK) {
            fprintf(stderr, "a20-login: %s\n", err);
            return 1;
        }
        authenticated = 1;
        a20_auth_audit(user, "login-forced", "by real root");
    }

    for (int attempt = 0; !authenticated && attempt < MAX_ATTEMPTS; attempt++) {
        char password[256];
        int n = a20_read_line_fd(ttyfd, "Password: ", 0,
                                 password, sizeof(password));
        if (n < 0) {
            explicit_bzero(password, sizeof(password));
            fprintf(stderr, "Login incorrect\n");
            break;
        }
        char authd_err[160];
        int vr = a20_authd_login_session(user, password, &acct, &session_policy,
                                         authd_err, sizeof(authd_err));
        if ((vr == A20_AUTH_OK || vr == A20_AUTH_E_NEED_CHANGE) &&
            acct.uid == 0 && !root_console_allowed(ttyfd)) {
            explicit_bzero(password, sizeof(password));
            a20_auth_audit(user, "login-denied", "root tty not in securetty");
            fprintf(stderr, "Root login is not permitted on this terminal\n");
            break;
        }
        if (vr == A20_AUTH_OK) {
            explicit_bzero(password, sizeof(password));
            a20_auth_audit(user, "login-ok", "password");
            authenticated = 1;
            break;
        }
        if (vr == A20_AUTH_E_NEED_CHANGE) {
            fprintf(stderr, "Password expired; choose a new password.\n");
            char newpw[256], err[256];
            if (a20_read_password_twice(ttyfd, "New password: ", newpw,
                                        sizeof(newpw), err, sizeof(err)) == 0) {
                int cr = a20_authd_change(user, password, newpw, err,
                                          sizeof(err));
                if (cr == A20_AUTH_OK)
                    cr = a20_authd_login_session(user, newpw, &acct, &session_policy,
                                                 err, sizeof(err));
                explicit_bzero(newpw, sizeof(newpw));
                explicit_bzero(password, sizeof(password));
                if (cr == A20_AUTH_OK) {
                    a20_auth_audit(user, "password-changed", "expired at login");
                    a20_auth_audit(user, "login-ok", "password changed");
                    authenticated = 1;
                    break;
                }
                fprintf(stderr, "a20-login: %s\n", err);
            } else {
                explicit_bzero(password, sizeof(password));
                fprintf(stderr, "a20-login: %s\n", err);
            }
            a20_auth_audit(user, "login-failed", "password change failed");
            delay_failure();
            continue;
        }
        explicit_bzero(password, sizeof(password));
        if (vr == A20_AUTH_E_LOCKED) {
            /* authd owns the failure record. */
            fprintf(stderr, "Account temporarily locked\n");
            a20_auth_audit(user, "login-locked", "rate limit");
            break;
        }
        a20_auth_audit(user, "login-failed",
                       vr == A20_AUTH_E_NO_ACCOUNT ? "unknown account"
                                                   : "bad password");
        fprintf(stderr, "Login incorrect\n");
        if (vr == A20_AUTH_E_EXPIRED)
            break;
        delay_failure();
    }

    if (!authenticated) {
        a20_auth_audit(user, "login-denied", "attempts exhausted");
        return 1;
    }

    if (acct.uid == 0 && !root_console_allowed(ttyfd)) {
        a20_auth_audit(user, "login-denied", "root tty not in securetty");
        fprintf(stderr, "Root login is not permitted on this terminal\n");
        return 1;
    }

    /* Publish the audit login uid while the login process is still root.
     * Best effort: a kernel without the procfs write path must not turn a
     * valid login into a failure. */
    int lfd = open("/proc/self/loginuid", O_WRONLY | O_CLOEXEC);
    if (lfd >= 0) {
        char uidbuf[32];
        int n = snprintf(uidbuf, sizeof(uidbuf), "%u\n", (unsigned)acct.uid);
        if (n > 0) {
            ssize_t w = write(lfd, uidbuf, (size_t)n);
            (void)w;
        }
        close(lfd);
    }

    close_inherited_fds(-1);
    reset_signals();

    char err[256];
    const char *term = getenv("TERM");
    if (a20_start_session("", &acct, &session_policy, 1, 1, NULL, term,
                          err, sizeof(err)) < 0)
        fprintf(stderr, "a20-login: %s\n", err);
    return 1;
}
