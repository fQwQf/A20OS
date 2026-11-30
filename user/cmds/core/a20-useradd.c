/*
 * a20-useradd — create an account, private group, shadow entry and optional
 * home directory.  Root only.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "a20auth/auth.h"
#include "a20auth/auth_cli.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [-r] [-m|-M] [-u uid] [-g gid|group] [-G groups]\n"
            "          [-d home] [-s shell] [-c gecos] [-P] user\n"
            "  -P  prompt for the new password after creating the account\n",
            argv0);
}

static int parse_group_arg(const char *s, gid_t *gid)
{
    if (a20_parse_gid(s, gid) == 0)
        return 0;
    return a20_auth_group_gid("", s, gid);
}

int main(int argc, char **argv)
{
    a20_useradd_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    int create_home = 0;
    int ask_password = 0;
    int c;
    while ((c = getopt(argc, argv, "rmMu:g:G:d:s:c:Ph")) != -1) {
        switch (c) {
        case 'r': opts.system_account = 1; break;
        case 'm': create_home = 1; break;
        case 'M': create_home = 0; break;
        case 'u':
            if (a20_parse_uid(optarg, &opts.uid) < 0) {
                fprintf(stderr, "a20-useradd: invalid uid\n");
                return 2;
            }
            opts.have_uid = 1;
            break;
        case 'g':
            if (parse_group_arg(optarg, &opts.gid) != 0) {
                fprintf(stderr, "a20-useradd: unknown group: %s\n", optarg);
                return 2;
            }
            opts.have_gid = 1;
            break;
        case 'G': opts.groups = optarg; break;
        case 'd': opts.home = optarg; break;
        case 's': opts.shell = optarg; break;
        case 'c': opts.gecos = optarg; break;
        case 'P': ask_password = 1; break;
        case 'h': usage(argv[0]); return 0;
        default: usage(argv[0]); return 2;
        }
    }
    if (optind + 1 != argc) {
        usage(argv[0]);
        return 2;
    }
    const char *name = argv[optind];
    if (geteuid() != 0 || getuid() != 0) {
        fprintf(stderr, "a20-useradd: root only\n");
        return 1;
    }
    opts.create_home = create_home;
    char err[256];
    int rc = a20_auth_useradd("", name, &opts, err, sizeof(err));
    if (rc != A20_AUTH_OK) {
        fprintf(stderr, "a20-useradd: %s\n", err);
        a20_auth_audit(name, "useradd-failed", err);
        return 1;
    }

    if (ask_password) {
        char pw[256], why[160];
        if (a20_read_password_twice(STDIN_FILENO, "New password: ", pw,
                                    sizeof(pw), err, sizeof(err)) < 0) {
            fprintf(stderr, "a20-useradd: %s\n", err);
            a20_auth_audit(name, "useradd", "created without password");
            return 1;
        }
        a20_auth_policy_t policy;
        a20_auth_policy_load("", &policy);
        if (a20_auth_check_quality(&policy, name, pw, why, sizeof(why)) !=
            A20_AUTH_OK) {
            memset(pw, 0, sizeof(pw));
            fprintf(stderr, "a20-useradd: %s\n", why);
            return 1;
        }
        rc = a20_auth_change_password("", name, NULL, pw, 1, err, sizeof(err));
        memset(pw, 0, sizeof(pw));
        if (rc != A20_AUTH_OK) {
            fprintf(stderr, "a20-useradd: %s\n", err);
            return 1;
        }
    }
    a20_auth_audit(name, "useradd", "account created");
    printf("useradd: created %s\n", name);
    return 0;
}
