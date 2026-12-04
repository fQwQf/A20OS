/*
 * a20-userdel — remove an account and optionally its home.  Root only.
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
    fprintf(stderr, "usage: %s [-r] user\n", argv0);
}

int main(int argc, char **argv)
{
    int remove_home = 0;
    int c;
    while ((c = getopt(argc, argv, "rh")) != -1) {
        switch (c) {
        case 'r': remove_home = 1; break;
        case 'h': usage(argv[0]); return 0;
        default: usage(argv[0]); return 2;
        }
    }
    if (optind + 1 != argc) {
        usage(argv[0]);
        return 2;
    }
    if (geteuid() != 0 || getuid() != 0) {
        fprintf(stderr, "a20-userdel: root only\n");
        return 1;
    }
    int db_fd = a20_auth_db_lock("");
    if (db_fd < 0) {
        fprintf(stderr, "a20-userdel: cannot lock account database\n");
        return 1;
    }
    char err[256];
    int rc = a20_auth_userdel("", argv[optind], remove_home, err, sizeof(err));
    if (rc != A20_AUTH_OK) {
        fprintf(stderr, "a20-userdel: %s\n", err);
        a20_auth_audit(argv[optind], "userdel-failed", err);
        return 1;
    }
    close(db_fd);
    a20_auth_audit(argv[optind], "userdel",
                   remove_home ? "account and home removed" : "account removed");
    printf("userdel: removed %s\n", argv[optind]);
    return 0;
}
