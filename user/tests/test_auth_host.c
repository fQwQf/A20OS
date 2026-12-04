/*
 * Host-side unit tests for user/lib/a20auth/auth.c.
 *
 * Build (from the repository root):
 *   cc -std=gnu11 -Wall -Wextra -Werror -Iuser/lib \
 *      user/tests/test_auth_host.c user/lib/a20auth/auth.c -lcrypt \
 *      -o /tmp/a20-auth-test
 *
 * The test creates a private fake root under /tmp.  It exercises parsing,
 * verification, aging, quality, rate limiting, password updates and account
 * administration without touching the host's real /etc.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "a20auth/auth.h"

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static char g_root[256];

static void die(const char *msg)
{
    fprintf(stderr, "AUTH_HOST_TESTS: FAIL: %s\n", msg);
    exit(1);
}

static void check(int cond, const char *msg)
{
    if (!cond)
        die(msg);
}

static void mkdirs(const char *path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
                die("mkdirs");
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
        die("mkdirs leaf");
}

static void write_file(const char *rel, const char *data, mode_t mode)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", g_root, rel);
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        mkdirs(dir);
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0)
        die("open fixture");
    size_t len = strlen(data);
    if (write(fd, data, len) != (ssize_t)len)
        die("write fixture");
    close(fd);
    if (chmod(path, mode) < 0)
        die("chmod fixture");
}

static int rm_cb(const char *path, const struct stat *st, int type,
                 struct FTW *ftw)
{
    (void)st;
    (void)ftw;
    if (type == FTW_DP || type == FTW_D)
        return rmdir(path);
    return unlink(path);
}

static void seed_db(void)
{
    char hash_alice[A20_AUTH_HASH_LEN];
    char hash_ratelimit[A20_AUTH_HASH_LEN];
    if (a20_auth_make_hash("AlicePass123!", 1000, hash_alice,
                           sizeof(hash_alice)) < 0)
        die("make alice hash");
    if (a20_auth_make_hash("RatePass123!", 1000, hash_ratelimit,
                           sizeof(hash_ratelimit)) < 0)
        die("make rate hash");
    long today = (long)(time(NULL) / 86400);

    char passwd[1024];
    snprintf(passwd, sizeof(passwd),
             "root:x:0:0:root:/root:/bin/sh\n"
             "alice:x:1000:1000:Alice:/home/alice:/bin/sh\n"
             "locked:x:1001:1001:Locked:/home/locked:/bin/sh\n"
             "olduser:x:1002:1002:Old:/home/olduser:/bin/sh\n"
             "ratelimit:x:1003:1003:Rate:/home/ratelimit:/bin/sh\n");
    write_file("etc/passwd", passwd, 0644);

    char shadow[2048];
    snprintf(shadow, sizeof(shadow),
             "root:!:%ld:0:99999:7:::\n"
             "alice:%s:%ld:0:99999:7:::\n"
             "locked:!%s:%ld:0:99999:7:::\n"
             "olduser:%s:1:0:1:7:0::\n"
             "ratelimit:%s:%ld:0:99999:7:::\n",
             today, hash_alice, today, hash_alice, today, hash_alice,
             hash_ratelimit, today);
    write_file("etc/shadow", shadow, 0600);

    write_file("etc/group",
               "root:x:0:\n"
               "alice:x:1000:\n"
               "locked:x:1001:\n"
               "olduser:x:1002:\n"
               "ratelimit:x:1003:\n"
               "wheel:x:10:alice\n"
               "extra:x:11:alice\n", 0644);
    write_file("etc/login.defs",
               "UID_MIN 1000\nUID_MAX 60000\nGID_MIN 1000\nGID_MAX 60000\n"
               "UMASK 022\nHOME_MODE 0755\nSHA_CRYPT_MIN_ROUNDS 1000\n", 0644);
    write_file("etc/a20/auth.conf",
               "min_password_len = 8\nmax_failures = 3\n"
               "failure_window_secs = 900\nlockout_secs = 60\n"
               "hash_rounds = 1000\nallow_empty_password = 0\n"
               "session_cap_bounding = none\n"
               "session_rlimit_nofile = 512\n"
               "session_rlimit_nproc = 128\n"
               "session_rlimit_as = 536870912\n"
               "session_rlimit_core = 0\n"
               "session_rlimit_stack = 8388608\n"
               "session_landlock_handled = 0x2\n"
               "session_landlock_rule = /home:0x2\n"
               "session_landlock_rule = /tmp:0x2\n"
               "session_landlock_rule = /bad:0x4\n"
               "session_mls_ceiling = 2,0x1\n", 0644);
    char home[PATH_MAX];
    const char *homes[] = { "alice", "locked", "olduser", "ratelimit" };
    for (size_t i = 0; i < sizeof(homes) / sizeof(homes[0]); i++) {
        snprintf(home, sizeof(home), "%s/home/%s", g_root, homes[i]);
        mkdirs(home);
    }
    snprintf(home, sizeof(home), "%s/etc/skel", g_root);
    mkdirs(home);
    write_file("etc/skel/.profile", "# test skeleton\n", 0644);
}

static void test_lookup_and_verify(void)
{
    a20_account_t a;
    check(a20_auth_lookup(g_root, "alice", &a) == A20_AUTH_OK, "lookup alice");
    check(a.uid == 1000 && a.gid == 1000, "alice ids");
    check(strcmp(a.home, "/home/alice") == 0, "alice home");
    check(strcmp(a.shell, "/bin/sh") == 0, "alice shell");
    check(a.has_shadow && !a.locked, "alice shadow state");
    check(a.has_password, "alice has a verifier");

    check(a20_auth_lookup(g_root, "nobody", &a) == A20_AUTH_E_NO_ACCOUNT,
          "unknown account");
    check(a20_auth_lookup_uid(g_root, 1003, &a) == A20_AUTH_OK &&
              strcmp(a.name, "ratelimit") == 0, "lookup by uid");

    check(a20_auth_verify_password(g_root, "alice", "AlicePass123!", &a) ==
              A20_AUTH_OK, "alice correct password");
    check(a20_auth_verify_password(g_root, "alice", "wrong", NULL) ==
              A20_AUTH_E_DENIED, "alice wrong password");
    check(a20_auth_verify_password(g_root, "locked", "AlicePass123!", NULL) ==
              A20_AUTH_E_LOCKED, "locked account");
    check(a20_auth_verify_password(g_root, "olduser", "AlicePass123!", NULL) ==
              A20_AUTH_E_EXPIRED, "expired password");
    check(a20_auth_verify_password(g_root, "missing", "whatever", NULL) ==
              A20_AUTH_E_NO_ACCOUNT, "missing account");

    gid_t groups[A20_AUTH_MAX_GROUPS];
    int n = a20_auth_groups_for(g_root, &a, groups, A20_AUTH_MAX_GROUPS);
    (void)n;
    a20_account_t alice;
    check(a20_auth_lookup(g_root, "alice", &alice) == A20_AUTH_OK, "alice again");
    n = a20_auth_groups_for(g_root, &alice, groups, A20_AUTH_MAX_GROUPS);
    check(n == 3, "alice supplementary group count");
    int has_wheel = 0, has_extra = 0, has_primary = 0;
    for (int i = 0; i < n; i++) {
        if (groups[i] == 10) has_wheel = 1;
        if (groups[i] == 11) has_extra = 1;
        if (groups[i] == 1000) has_primary = 1;
    }
    check(has_wheel && has_extra && has_primary, "alice group values");
}

static void test_database_boundaries(void)
{
    a20_account_t acct;
    write_file("etc/passwd", "alice:x:1000:1000::/home/alice:/bin/sh\n", 0644);
    write_file("etc/shadow", "", 0600);
    write_file("etc/a20/auth.conf", "allow_empty_password=1\n", 0644);
    check(a20_auth_verify_password(g_root, "alice", "", &acct) == A20_AUTH_E_LOCKED,
          "missing shadow stays locked under empty-password policy");

    write_file("etc/shadow", "alice:::-1:-1:-1:-1:-1:\n", 0600);
    check(a20_auth_verify_password(g_root, "alice", "", &acct) == A20_AUTH_OK,
          "explicit empty verifier with legacy unset aging fields");
    write_file("etc/shadow", "alice::0:0:99999:7:::\n", 0600);
    check(a20_auth_verify_password(g_root, "alice", "", NULL) == A20_AUTH_E_NEED_CHANGE,
          "zero last change requires a new password");
    write_file("etc/shadow", "alice:::::::invalid:\n", 0600);
    check(a20_auth_lookup(g_root, "alice", &acct) == A20_AUTH_E_ERROR,
          "malformed expiry fails closed");
    write_file("etc/shadow", "alice::::::::\n", 0640);
    check(a20_auth_lookup(g_root, "alice", &acct) == A20_AUTH_E_ERROR,
          "group-readable shadow rejected");

    check(a20_auth_root_tty_allowed(g_root, NULL), "optional securetty absent");
    write_file("etc/securetty", "console\npts/2\r\n", 0644);
    check(a20_auth_root_tty_allowed(g_root, "pts/2") &&
          !a20_auth_root_tty_allowed(g_root, "2") &&
          !a20_auth_root_tty_allowed(g_root, NULL), "securetty exact terminal identity");
    write_file("etc/securetty", "console\n", 0666);
    check(!a20_auth_root_tty_allowed(g_root, "console"), "unsafe securetty denied");

    seed_db();
    check(a20_auth_lookup(g_root, "alice", &acct) == A20_AUTH_OK, "aging fixture");
    char record[512], err[160];
    snprintf(record, sizeof(record), "alice:%s:%ld:7:%ld:::%ld:\n",
             acct.hash, acct.last_change, LONG_MAX, LONG_MAX);
    write_file("etc/shadow", record, 0600);
    check(a20_auth_verify_password(g_root, "alice", "AlicePass123!", NULL) == A20_AUTH_OK,
          "large aging limits do not overflow");
    check(a20_auth_change_password(g_root, "alice", "AlicePass123!", "N3w-Sample-Pass",
                                   0, err, sizeof(err)) != A20_AUTH_OK,
          "owner cannot change password before minimum age");
    check(a20_auth_change_password(g_root, "alice", NULL, "N3w-Sample-Pass",
                                   1, err, sizeof(err)) == A20_AUTH_OK,
          "administrator can reset password during minimum age");

    snprintf(record, sizeof(record), "alice:%s:1000:1000::/home/alice:/bin/sh\n", acct.hash);
    write_file("etc/passwd", record, 0644);
    write_file("etc/shadow", "", 0600);
    check(a20_auth_verify_password(g_root, "alice", "AlicePass123!", &acct) == A20_AUTH_OK &&
          !acct.has_shadow, "legacy inline verifier preserved");
    check(a20_auth_change_password(g_root, "alice", "AlicePass123!", "N3w-Sample-Pass",
                                   0, err, sizeof(err)) == A20_AUTH_OK &&
          a20_auth_lookup(g_root, "alice", &acct) == A20_AUTH_OK && acct.has_shadow,
          "legacy verifier migrates to shadow");

    write_file("etc/group", "missing:x:0\nextra:x:10:alice\n", 0644);
    gid_t groups[4];
    check(a20_auth_groups_for(g_root, &acct, groups, 4) == 2 && groups[1] == 10,
          "incomplete group has no members");
    write_file("etc/a20/auth.conf", "session_landlock_handled = invalid\n", 0644);
    a20_auth_policy_t policy;
    check(a20_auth_policy_load(g_root, &policy) < 0, "invalid handled mask rejected");
    seed_db();
}

static void test_hashing_and_quality(void)
{
    char hash[A20_AUTH_HASH_LEN];
    check(a20_auth_make_hash("Str0ng-Pass!", 1000, hash, sizeof(hash)) == 0,
          "make hash");
    check(strncmp(hash, "$6$rounds=1000$", 15) == 0, "sha512 setting");
    check(a20_auth_verify_hash("Str0ng-Pass!", hash) == A20_AUTH_OK,
          "hash roundtrip");
    check(a20_auth_verify_hash("Str0ng-Pass", hash) == A20_AUTH_E_DENIED,
          "hash mismatch");

    a20_auth_policy_t p;
    a20_auth_policy_load(g_root, &p);
    check(p.min_password_len == 8 && p.max_failures == 3, "policy parse");
    a20_account_t alice;
    check(a20_auth_lookup(g_root, "alice", &alice) == A20_AUTH_OK,
          "policy alice lookup");
    a20_session_policy_t session;
    a20_auth_session_policy_compile(&p, &alice, &session);
    check(session.cap_bounding_set && session.cap_bounding == 0,
          "session cap bounding compiled");
    check((session.rlimit_mask & A20_SESSION_RLIMIT_ALL) ==
              A20_SESSION_RLIMIT_ALL, "session rlimit mask");
    check(session.rlimit_soft[A20_SESSION_RLIMIT_NOFILE] == 512,
          "session rlimit nofile");
    check(session.rlimit_soft[A20_SESSION_RLIMIT_NPROC] == 128,
          "session rlimit nproc");
    check(session.rlimit_soft[A20_SESSION_RLIMIT_AS] == 536870912,
          "session rlimit as");
    check(session.rlimit_soft[A20_SESSION_RLIMIT_CORE] == 0,
          "session rlimit core");
    check(session.rlimit_soft[A20_SESSION_RLIMIT_STACK] == 8388608,
          "session rlimit stack");
    check(session.landlock_handled == A20_SESSION_LL_WRITE_FILE,
          "session landlock handled");
    check(session.landlock_rule_count == 2,
          "invalid landlock rule was dropped");
    check(strcmp(session.landlock_rules[0].path, "/home") == 0 &&
              session.landlock_rules[0].access == A20_SESSION_LL_WRITE_FILE,
          "session landlock home rule");
    check(strcmp(session.landlock_rules[1].path, "/tmp") == 0,
          "session landlock tmp rule");
    check(session.mls_ceiling_set &&
              session.mls_ceiling == A20_SESSION_MLS_PACK(2, 1),
          "session mls ceiling");
    a20_account_t root_acct;
    check(a20_auth_lookup(g_root, "root", &root_acct) == A20_AUTH_OK,
          "root lookup");
    a20_session_policy_t root_session;
    a20_auth_session_policy_compile(&p, &root_acct, &root_session);
    check(root_session.landlock_handled == 0 &&
              root_session.landlock_rule_count == 0,
          "root exempt from landlock baseline");
    check(!root_session.mls_ceiling_set,
          "root exempt from mls ceiling");
    check(root_session.cap_bounding == A20_SESSION_ALL_CAPS,
          "root keeps full bounding set");
    char why[160];
    check(a20_auth_check_quality(&p, "alice", "short", why, sizeof(why)) !=
              A20_AUTH_OK, "reject short");
    check(a20_auth_check_quality(&p, "alice", "alicealice1", why,
                                 sizeof(why)) != A20_AUTH_OK,
          "reject contains name");
    check(a20_auth_check_quality(&p, "alice", "password", why, sizeof(why)) !=
              A20_AUTH_OK, "reject common");
    check(a20_auth_check_quality(&p, "alice", "A20-Strong-Pass!", why,
                                 sizeof(why)) == A20_AUTH_OK,
          "accept strong");
}

static void test_password_change_and_lock(void)
{
    char err[256];
    check(a20_auth_change_password(g_root, "alice", "wrong", "Sec0nd-Pass-456!",
                                   0, err, sizeof(err)) == A20_AUTH_E_DENIED,
          "password change rejects wrong old");
    check(a20_auth_change_password(g_root, "alice", "AlicePass123!",
                                   "Sec0nd-Pass-456!", 0, err, sizeof(err)) ==
              A20_AUTH_OK, "password change");
    check(a20_auth_verify_password(g_root, "alice", "AlicePass123!", NULL) ==
              A20_AUTH_E_DENIED, "old password stopped working");
    check(a20_auth_verify_password(g_root, "alice", "Sec0nd-Pass-456!", NULL) ==
              A20_AUTH_OK, "new password works");

    check(a20_auth_lock(g_root, "alice", 1, err, sizeof(err)) == A20_AUTH_OK,
          "lock account");
    check(a20_auth_verify_password(g_root, "alice", "Sec0nd-Pass-456!", NULL) ==
              A20_AUTH_E_LOCKED, "locked password rejected");
    check(a20_auth_lock(g_root, "alice", 0, err, sizeof(err)) == A20_AUTH_OK,
          "unlock account");
    check(a20_auth_verify_password(g_root, "alice", "Sec0nd-Pass-456!", NULL) ==
              A20_AUTH_OK, "unlocked password works");

    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/etc/shadow", g_root);
    struct stat st;
    check(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600,
          "shadow mode");
}

static void test_rate_limit(void)
{
    a20_auth_policy_t p;
    a20_auth_policy_load(g_root, &p);
    unsigned retry = 0;
    a20_auth_record_success(g_root, "ratelimit");
    for (int i = 0; i < 3; i++) {
        check(a20_auth_verify_password(g_root, "ratelimit", "bad", NULL) ==
                  A20_AUTH_E_DENIED, "rate failure verifies denied");
        a20_auth_record_failure(g_root, "ratelimit", &p, NULL);
    }
    check(a20_auth_rate_limit(g_root, "ratelimit", &p, &retry) ==
              A20_AUTH_E_LOCKED, "rate limit locks");
    check(retry > 0 && retry <= p.lockout_secs, "initial lock duration");
    int before = dup(STDERR_FILENO);
    check(before >= 0, "fd count before cleanup");
    close(before);
    a20_auth_record_success(g_root, "ratelimit");
    int after = dup(STDERR_FILENO);
    check(after == before, "successful login releases rate state descriptors");
    close(after);
    write_file("run/a20-auth/ratelimit.fail", "incomplete", 0600);
    check(a20_auth_rate_limit(g_root, "ratelimit", &p, NULL) == A20_AUTH_E_ERROR,
          "unreadable failure record denies authentication");
    a20_auth_record_success(g_root, "ratelimit");
    check(a20_auth_rate_limit(g_root, "ratelimit", &p, &retry) == A20_AUTH_OK,
          "success clears rate limit");
}

static void test_user_admin(void)
{
    a20_useradd_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.create_home = 1;
    opts.groups = "wheel";
    opts.gecos = "Bob Test";
    char err[256];
    if (a20_auth_useradd(g_root, "bob", &opts, err, sizeof(err)) !=
        A20_AUTH_OK) {
        fprintf(stderr, "useradd bob: %s\n", err);
        die("useradd bob");
    }
    a20_account_t bob;
    check(a20_auth_lookup(g_root, "bob", &bob) == A20_AUTH_OK, "lookup bob");
    check(bob.uid >= 1000 && bob.gid >= 1000, "bob ids");
    char bobhome[PATH_MAX], bobprofile[PATH_MAX];
    snprintf(bobhome, sizeof(bobhome), "%s/home/bob", g_root);
    snprintf(bobprofile, sizeof(bobprofile), "%s/home/bob/.profile", g_root);
    check(access(bobhome, F_OK) == 0 || access(bobprofile, F_OK) == 0,
          "bob home created");
    gid_t groups[A20_AUTH_MAX_GROUPS];
    int n = a20_auth_groups_for(g_root, &bob, groups, A20_AUTH_MAX_GROUPS);
    int in_wheel = 0;
    for (int i = 0; i < n; i++)
        if (groups[i] == 10) in_wheel = 1;
    check(in_wheel, "bob in wheel");

    check(a20_auth_change_password(g_root, "bob", NULL, "Str0ng-Pass-789!", 1,
                                   err, sizeof(err)) == A20_AUTH_OK,
          "set bob password");
    check(a20_auth_verify_password(g_root, "bob", "Str0ng-Pass-789!", NULL) ==
              A20_AUTH_OK, "bob password works");

    check(a20_auth_usermod_groups(g_root, "bob", "extra", 0, err,
                                  sizeof(err)) == A20_AUTH_OK,
          "bob set groups");
    n = a20_auth_groups_for(g_root, &bob, groups, A20_AUTH_MAX_GROUPS);
    in_wheel = 0;
    int in_extra = 0;
    for (int i = 0; i < n; i++) {
        if (groups[i] == 10) in_wheel = 1;
        if (groups[i] == 11) in_extra = 1;
    }
    check(!in_wheel && in_extra, "bob group replacement");

    check(a20_auth_groupadd(g_root, "testgrp", 0, 0, err, sizeof(err)) ==
              A20_AUTH_OK, "groupadd");
    gid_t tg;
    check(a20_auth_group_gid(g_root, "testgrp", &tg) == A20_AUTH_OK,
          "lookup testgrp");

    check(a20_auth_userdel(g_root, "bob", 1, err, sizeof(err)) == A20_AUTH_OK,
          "userdel bob");
    check(a20_auth_lookup(g_root, "bob", &bob) == A20_AUTH_E_NO_ACCOUNT,
          "bob gone");
    check(access(bobhome, F_OK) < 0, "bob home gone");
    check(a20_auth_group_gid(g_root, "bob", &tg) != A20_AUTH_OK,
          "bob private group gone");
}

int main(void)
{
    char tmpl[] = "/tmp/a20-auth-test.XXXXXX";
    char *dir = mkdtemp(tmpl);
    if (!dir)
        die("mkdtemp");
    snprintf(g_root, sizeof(g_root), "%s", dir);
    char sub[PATH_MAX];
    snprintf(sub, sizeof(sub), "%s/etc", g_root);
    mkdirs(sub);
    snprintf(sub, sizeof(sub), "%s/home", g_root);
    mkdirs(sub);
    snprintf(sub, sizeof(sub), "%s/run", g_root);
    mkdirs(sub);

    seed_db();
    test_lookup_and_verify();
    test_database_boundaries();
    test_hashing_and_quality();
    test_password_change_and_lock();
    test_rate_limit();
    test_user_admin();

    (void)nftw(g_root, rm_cb, 16, FTW_PHYS | FTW_DEPTH);
    printf("AUTH_HOST_TESTS: PASS\n");
    return 0;
}
