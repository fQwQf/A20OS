/*
 * a20-usermod — modify supplementary groups, shell, home or lock state.
 * Root only.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "a20auth/auth.h"
#include "a20auth/auth_cli.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [-a] [-G groups] [-s shell] [-d home] [-L|-U] user\n",
            argv0);
}

int main(int argc, char **argv)
{
    int append = 0, lock = -1;
    const char *groups = NULL, *shell = NULL, *home = NULL;
    int c;
    while ((c = getopt(argc, argv, "aG:s:d:LUh")) != -1) {
        switch (c) {
        case 'a': append = 1; break;
        case 'G': groups = optarg; break;
        case 's': shell = optarg; break;
        case 'd': home = optarg; break;
        case 'L': lock = 1; break;
        case 'U': lock = 0; break;
        case 'h': usage(argv[0]); return 0;
        default: usage(argv[0]); return 2;
        }
    }
    if (append && !groups) {
        fprintf(stderr, "a20-usermod: -a requires -G\n");
        return 2;
    }
    if (optind + 1 != argc || (!groups && !shell && !home && lock < 0)) {
        usage(argv[0]);
        return 2;
    }
    if (geteuid() != 0 || getuid() != 0) {
        fprintf(stderr, "a20-usermod: root only\n");
        return 1;
    }
    const char *name = argv[optind];
    int db_fd = a20_auth_db_lock("");
    if (db_fd < 0) {
        fprintf(stderr, "a20-usermod: cannot lock account database\n");
        return 1;
    }
    char err[256];
    int rc;

    if (groups) {
        rc = a20_auth_usermod_groups("", name, groups, append, err, sizeof(err));
        if (rc != A20_AUTH_OK) {
            fprintf(stderr, "a20-usermod: %s\n", err);
            a20_auth_audit(name, "usermod-failed", err);
            return 1;
        }
    }
    if (shell || home) {
        rc = a20_auth_usermod_fields("", name, shell, home, err, sizeof(err));
        if (rc != A20_AUTH_OK) {
            fprintf(stderr, "a20-usermod: %s\n", err);
            a20_auth_audit(name, "usermod-failed", err);
            return 1;
        }
    }
    if (lock >= 0) {
        rc = a20_auth_lock("", name, lock, err, sizeof(err));
        if (rc != A20_AUTH_OK) {
            fprintf(stderr, "a20-usermod: %s\n", err);
            a20_auth_audit(name, "usermod-failed", err);
            return 1;
        }
    }
    close(db_fd);
    a20_auth_audit(name, "usermod", "account updated");
    printf("usermod: updated %s\n", name);
    return 0;
}
