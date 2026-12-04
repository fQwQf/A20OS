/*
 * a20-groupadd — create a group.  Root only.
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
    fprintf(stderr, "usage: %s [-g gid] group\n", argv0);
}

int main(int argc, char **argv)
{
    gid_t gid = 0;
    int have_gid = 0;
    int c;
    while ((c = getopt(argc, argv, "g:h")) != -1) {
        switch (c) {
        case 'g':
            if (a20_parse_gid(optarg, &gid) < 0) {
                fprintf(stderr, "a20-groupadd: invalid gid\n");
                return 2;
            }
            have_gid = 1;
            break;
        case 'h': usage(argv[0]); return 0;
        default: usage(argv[0]); return 2;
        }
    }
    if (optind + 1 != argc) {
        usage(argv[0]);
        return 2;
    }
    if (geteuid() != 0 || getuid() != 0) {
        fprintf(stderr, "a20-groupadd: root only\n");
        return 1;
    }
    int db_fd = a20_auth_db_lock("");
    if (db_fd < 0) {
        fprintf(stderr, "a20-groupadd: cannot lock account database\n");
        return 1;
    }
    char err[256];
    int rc = a20_auth_groupadd("", argv[optind], gid, have_gid, err,
                               sizeof(err));
    if (rc != A20_AUTH_OK) {
        fprintf(stderr, "a20-groupadd: %s\n", err);
        a20_auth_audit(argv[optind], "groupadd-failed", err);
        return 1;
    }
    close(db_fd);
    a20_auth_audit(argv[optind], "groupadd", "group created");
    printf("groupadd: created %s\n", argv[optind]);
    return 0;
}
