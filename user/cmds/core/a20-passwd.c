/*
 * a20-passwd — change or lock an account password.
 *
 * Not setuid: a20-authd owns the shadow database and authenticates the
 * caller from the kernel's effective-uid peer credential.  The real uid is
 * still used locally to choose the default target account.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "a20auth/auth.h"
#include "a20auth/auth_cli.h"
#include "a20auth/authd_client.h"

#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [-l|-u] [--stdin] [user]\n"
            "  -l  lock the account (real root only)\n"
            "  -u  unlock the account (real root only)\n"
            "  --stdin  read passwords from stdin (real root only)\n",
            argv0);
}

int main(int argc, char **argv)
{
    int lock = 0, unlock = 0, use_stdin = 0;
    const char *target = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "-l") == 0) {
            lock = 1;
        } else if (strcmp(argv[i], "-u") == 0) {
            unlock = 1;
        } else if (strcmp(argv[i], "--stdin") == 0) {
            use_stdin = 1;
        } else if (argv[i][0] == '-') {
            usage(argv[0]);
            return 2;
        } else if (!target) {
            target = argv[i];
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    if (lock && unlock) {
        usage(argv[0]);
        return 2;
    }
    uid_t real_uid = getuid();
    int admin = real_uid == 0;
    if (geteuid() != real_uid || (use_stdin && !admin)) {
        fprintf(stderr, "a20-passwd: permission denied\n");
        return 1;
    }
    if (!a20_authd_available()) {
        fprintf(stderr,
                "a20-passwd: a20-authd is not running; refusing to touch "
                "the password database without the privilege boundary\n");
        return 1;
    }
    if (!target) {
        struct passwd *self = getpwuid(real_uid);
        if (!self) {
            fprintf(stderr, "a20-passwd: caller has no account\n");
            return 1;
        }
        target = self->pw_name;
    }
    if (!a20_auth_valid_name(target)) {
        fprintf(stderr, "a20-passwd: unknown account\n");
        return 1;
    }

    a20_account_t acct;
    char err[256];
    int rc = a20_authd_lookup(target, &acct, err, sizeof(err));
    if (rc != A20_AUTH_OK) {
        fprintf(stderr, "a20-passwd: %s\n", a20_auth_strerror(rc));
        return 1;
    }

    int target_self = real_uid == acct.uid;
    if (!admin && !target_self) {
        fprintf(stderr, "a20-passwd: permission denied\n");
        a20_auth_audit(target, "passwd-denied", "non-root target change");
        return 1;
    }
    if ((lock || unlock) && !admin) {
        fprintf(stderr, "a20-passwd: only root may lock or unlock accounts\n");
        return 1;
    }

    if (lock || unlock) {
        rc = a20_authd_lock(target, lock, err, sizeof(err));
        if (rc != A20_AUTH_OK) {
            fprintf(stderr, "a20-passwd: %s\n", err);
            return 1;
        }
        printf("Password for %s %s.\n", target, lock ? "locked" : "unlocked");
        return 0;
    }

    if (!use_stdin && !a20_fd_is_console(STDIN_FILENO)) {
        int tty = a20_open_console();
        if (tty < 0) {
            fprintf(stderr, "a20-passwd: no terminal: %s\n", strerror(-tty));
            return 1;
        }
        if (tty != STDIN_FILENO) {
            if (dup2(tty, STDIN_FILENO) < 0) {
                close(tty);
                fprintf(stderr, "a20-passwd: cannot open terminal input\n");
                return 1;
            }
            close(tty);
        }
    }

    int fd = STDIN_FILENO;
    char oldpw[256] = "";
    if (!admin && target_self) {
        int n = a20_read_line_fd(fd, "Current password: ", 0, oldpw,
                                 sizeof(oldpw));
        if (n < 0) {
            explicit_bzero(oldpw, sizeof(oldpw));
            fprintf(stderr, "a20-passwd: cannot read password\n");
            return 1;
        }
    }

    char newpw[256], why[160];
    if (a20_read_password_twice(fd, "New password: ", newpw, sizeof(newpw),
                                err, sizeof(err)) < 0) {
        explicit_bzero(oldpw, sizeof(oldpw));
        fprintf(stderr, "a20-passwd: %s\n", err);
        return 1;
    }
    a20_auth_policy_t policy;
    if (a20_auth_policy_load("", &policy) < 0) {
        rc = A20_AUTH_E_ERROR;
        snprintf(why, sizeof(why), "cannot load authentication policy");
    } else {
        rc = a20_auth_check_quality(&policy, target, newpw, why, sizeof(why));
    }
    if (rc != A20_AUTH_OK) {
        explicit_bzero(oldpw, sizeof(oldpw));
        explicit_bzero(newpw, sizeof(newpw));
        fprintf(stderr, "a20-passwd: %s\n", why);
        return 1;
    }

    rc = a20_authd_change(target, admin ? NULL : oldpw, newpw, err, sizeof(err));
    explicit_bzero(oldpw, sizeof(oldpw));
    explicit_bzero(newpw, sizeof(newpw));
    if (rc != A20_AUTH_OK) {
        fprintf(stderr, "a20-passwd: %s\n", err);
        return 1;
    }
    printf("Password for %s changed.\n", target);
    printf("Password updated for %s.\n", target);
    return 0;
}
