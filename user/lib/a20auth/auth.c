/*
 * A20OS userland account and authentication library — read/verify half.
 *
 * Security invariants:
 *  - Account files are opened O_NOFOLLOW and must be regular, root-owned (or
 *    owned by the caller in a test root) and not group/world writable.
 *  - /etc/shadow must be private to its owner.
 *  - Password comparisons use crypt(3) and a constant-time string compare.
 *  - Unknown accounts and locked accounts still pay for one crypt operation,
 *    so the login prompt cannot be used as a cheap account oracle.
 *  - Rate-limit state lives under /run (never in a user-writable directory).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "a20auth/auth.h"

#include <crypt.h>
#include <ftw.h>
#include <grp.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef A20_AUTH_STATE_DIR
#define A20_AUTH_STATE_DIR "/run/a20-auth"
#endif

#define SHADOW_MODE 0600
#define PASSWD_MODE 0644
#define GROUP_MODE  0644

struct db_line {
    const char *p;
    size_t n;
};

struct db_iter {
    const char *p;
    const char *end;
};

struct field {
    const char *p;
    size_t n;
};

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (!cap)
        return;
    if (!src)
        src = "";
    size_t n = strlen(src);
    if (n >= cap)
        n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int fail(char *err, size_t cap, const char *fmt, ...)
{
    if (err && cap) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, cap, fmt, ap);
        va_end(ap);
    }
    return A20_AUTH_E_ERROR;
}

int a20_auth_valid_name(const char *name)
{
    if (!name || !name[0])
        return 0;
    size_t n = strlen(name);
    if (n > A20_AUTH_NAME_LEN)
        return 0;
    if (name[0] == '-' || name[0] == '.')
        return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
            return 0;
    }
    return 1;
}

static int path_join(const char *root, const char *rel, char *out, size_t cap)
{
    if (!out || !cap)
        return -EINVAL;
    if (root && root[0]) {
        size_t rn = strlen(root);
        while (rn > 1 && root[rn - 1] == '/')
            rn--;
        int n = snprintf(out, cap, "%.*s/%s", (int)rn, root,
                         rel[0] == '/' ? rel + 1 : rel);
        if (n < 0 || (size_t)n >= cap)
            return -ENAMETOOLONG;
    } else {
        int n = snprintf(out, cap, "%s", rel);
        if (n < 0 || (size_t)n >= cap)
            return -ENAMETOOLONG;
    }
    return 0;
}

/* Read a complete database file.  `shadow` enables the stricter checks. */
static int read_db(const char *root, const char *rel, int shadow,
                   char **out, size_t *out_len)
{
    char path[PATH_MAX];
    if (path_join(root, rel, path, sizeof(path)) < 0)
        return -ENAMETOOLONG;

    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return -errno;

    struct stat st;
    if (fstat(fd, &st) < 0) {
        int e = -errno;
        close(fd);
        return e;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        return -EINVAL;
    }
    if (st.st_size < 0 || (uint64_t)st.st_size > A20_AUTH_MAX_FILE) {
        close(fd);
        return -EFBIG;
    }
    if (st.st_uid != 0 && !(root && root[0] && st.st_uid == geteuid())) {
        close(fd);
        return -EPERM;
    }
    if (st.st_mode & 0022) {
        close(fd);
        return -EPERM;
    }
    if (shadow && (st.st_mode & 0077)) {
        close(fd);
        return -EPERM;
    }

    size_t cap = (size_t)st.st_size + 1;
    char *buf = malloc(cap);
    if (!buf) {
        close(fd);
        return -ENOMEM;
    }
    size_t len = 0;
    for (;;) {
        if (len == cap) {
            /* The file grew while we were reading it: retry with a larger
             * bounded buffer rather than returning a torn database. */
            if (len > A20_AUTH_MAX_FILE) {
                free(buf);
                close(fd);
                return -EFBIG;
            }
            size_t ncap = cap * 2;
            if (ncap > A20_AUTH_MAX_FILE + 1)
                ncap = A20_AUTH_MAX_FILE + 1;
            char *nb = realloc(buf, ncap);
            if (!nb) {
                free(buf);
                close(fd);
                return -ENOMEM;
            }
            buf = nb;
            cap = ncap;
        }
        ssize_t n = read(fd, buf + len, cap - len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            int e = -errno;
            free(buf);
            close(fd);
            return e;
        }
        if (n == 0)
            break;
        len += (size_t)n;
    }
    close(fd);
    if (memchr(buf, '\0', len)) {
        free(buf);
        return -EINVAL;
    }
    buf[len] = '\0';
    *out = buf;
    *out_len = len;
    return 0;
}

static void iter_init(struct db_iter *it, const char *buf, size_t len)
{
    it->p = buf;
    it->end = buf + len;
}

/* Returns 1 for a line (without the newline), 0 at end. */
static int iter_next(struct db_iter *it, struct db_line *line)
{
    if (it->p >= it->end)
        return 0;
    const char *start = it->p;
    const char *nl = memchr(start, '\n', (size_t)(it->end - start));
    const char *end = nl ? nl : it->end;
    it->p = nl ? nl + 1 : it->end;
    if (end > start && end[-1] == '\r')
        end--;
    line->p = start;
    line->n = (size_t)(end - start);
    return 1;
}

static int split_fields(const struct db_line *line, struct field *fields, int max)
{
    int n = 0;
    const char *p = line->p;
    const char *end = line->p + line->n;
    while (n < max) {
        const char *colon = memchr(p, ':', (size_t)(end - p));
        fields[n].p = p;
        fields[n].n = (size_t)((colon ? colon : end) - p);
        n++;
        if (!colon)
            break;
        p = colon + 1;
    }
    return n;
}

static int field_is(const struct field *f, const char *s)
{
    size_t n = strlen(s);
    return f->n == n && memcmp(f->p, s, n) == 0;
}

static int copy_field(char *dst, size_t cap, const struct field *f)
{
    if (f->n >= cap)
        return -ENAMETOOLONG;
    memcpy(dst, f->p, f->n);
    dst[f->n] = '\0';
    return 0;
}

static int parse_ulong_field(const struct field *f, unsigned long long *out,
                             int allow_empty, unsigned long long empty_value)
{
    char tmp[32];
    if (f->n == 0) {
        if (!allow_empty)
            return -EINVAL;
        *out = empty_value;
        return 0;
    }
    if (f->n >= sizeof(tmp))
        return -EINVAL;
    memcpy(tmp, f->p, f->n);
    tmp[f->n] = '\0';
    if (tmp[0] < '0' || tmp[0] > '9')
        return -EINVAL;
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(tmp, &end, 10);
    if (errno || !end || *end)
        return -EINVAL;
    *out = v;
    return 0;
}

static int field_to_uid(const struct field *f, uid_t *out)
{
    unsigned long long v;
    if (parse_ulong_field(f, &v, 0, 0) < 0 || v > 0xFFFFFFFEULL)
        return -EINVAL;
    *out = (uid_t)v;
    return 0;
}

static int field_to_gid(const struct field *f, gid_t *out)
{
    unsigned long long v;
    if (parse_ulong_field(f, &v, 0, 0) < 0 || v > 0xFFFFFFFEULL)
        return -EINVAL;
    *out = (gid_t)v;
    return 0;
}

static int parse_passwd_line(const struct db_line *line, a20_account_t *acct)
{
    struct field f[8];
    int n = split_fields(line, f, 8);
    if (n != 7)
        return -EINVAL;
    memset(acct, 0, sizeof(*acct));
    if (copy_field(acct->name, sizeof(acct->name), &f[0]) < 0)
        return -EINVAL;
    /* Keep the shadow placeholder locked until a matching record is read.
     * Legacy inline verifiers come from the same row as the uid and gid. */
    if (field_is(&f[1], "x")) {
        acct->locked = 1;
    } else {
        if (copy_field(acct->hash, sizeof(acct->hash), &f[1]) < 0)
            return -EINVAL;
        acct->locked = acct->hash[0] == '!' || acct->hash[0] == '*';
    }
    if (field_to_uid(&f[2], &acct->uid) < 0)
        return -EINVAL;
    if (field_to_gid(&f[3], &acct->gid) < 0)
        return -EINVAL;
    if (copy_field(acct->gecos, sizeof(acct->gecos), &f[4]) < 0 ||
        copy_field(acct->home, sizeof(acct->home), &f[5]) < 0 ||
        copy_field(acct->shell, sizeof(acct->shell), &f[6]) < 0)
        return -EINVAL;
    acct->last_change = -1;
    acct->min_days = 0;
    acct->max_days = -1;
    acct->warn_days = -1;
    acct->inactive_days = -1;
    acct->expire_days = -1;
    return 0;
}

/* Older A20OS writers used -1 for an unset aging field. */
static int shadow_days(const struct field *f, long fallback, long *out)
{
    if (!f->n || field_is(f, "-1")) {
        *out = fallback;
        return 0;
    }
    unsigned long long v;
    if (parse_ulong_field(f, &v, 0, 0) < 0 || v > LONG_MAX)
        return -EINVAL;
    *out = (long)v;
    return 0;
}

static int parse_shadow_line(const struct db_line *line, a20_account_t *acct)
{
    struct field f[10] = {0};
    int n = split_fields(line, f, 10);
    if (n < 2 || n > 9)
        return -EINVAL;
    if (copy_field(acct->name, sizeof(acct->name), &f[0]) < 0 ||
        copy_field(acct->hash, sizeof(acct->hash), &f[1]) < 0)
        return -EINVAL;

    if (shadow_days(&f[2], -1, &acct->last_change) < 0 ||
        shadow_days(&f[3], 0, &acct->min_days) < 0 ||
        shadow_days(&f[4], -1, &acct->max_days) < 0 ||
        shadow_days(&f[5], -1, &acct->warn_days) < 0 ||
        shadow_days(&f[6], -1, &acct->inactive_days) < 0 ||
        shadow_days(&f[7], -1, &acct->expire_days) < 0)
        return -EINVAL;
    acct->locked = acct->hash[0] == '!' || acct->hash[0] == '*';
    acct->has_shadow = 1;
    return 0;
}

int a20_auth_root_tty_allowed(const char *root, const char *tty)
{
    char *buf;
    size_t len;
    int rc = read_db(root, "/etc/securetty", 0, &buf, &len);
    if (rc < 0)
        return rc == -ENOENT;
    struct db_iter it;
    struct db_line line;
    iter_init(&it, buf, len);
    int allowed = 0;
    while (tty && *tty && iter_next(&it, &line)) {
        if (line.n == strlen(tty) && memcmp(line.p, tty, line.n) == 0) {
            allowed = 1;
            break;
        }
    }
    free(buf);
    return allowed;
}

static int find_passwd_entry(const char *root, const char *name,
                             a20_account_t *acct, int *found)
{
    char *buf = NULL;
    size_t len = 0;
    int rc = read_db(root, "/etc/passwd", 0, &buf, &len);
    if (rc < 0)
        return rc;
    struct db_iter it;
    struct db_line line;
    iter_init(&it, buf, len);
    *found = 0;
    while (iter_next(&it, &line)) {
        struct field first;
        if (line.n == 0 || line.p[0] == '#')
            continue;
        if (split_fields(&line, &first, 1) < 1 || !field_is(&first, name))
            continue;
        if (parse_passwd_line(&line, acct) < 0) {
            free(buf);
            return -EINVAL;
        }
        *found = 1;
        break;
    }
    free(buf);
    return 0;
}

static int find_shadow_entry(const char *root, const char *name,
                             a20_account_t *acct)
{
    char *buf = NULL;
    size_t len = 0;
    int rc = read_db(root, "/etc/shadow", 1, &buf, &len);
    if (rc == -ENOENT)
        return 0;
    if (rc < 0)
        return rc;
    struct db_iter it;
    struct db_line line;
    iter_init(&it, buf, len);
    while (iter_next(&it, &line)) {
        struct field first;
        if (line.n == 0 || line.p[0] == '#')
            continue;
        if (split_fields(&line, &first, 1) < 1 || !field_is(&first, name))
            continue;
        if (parse_shadow_line(&line, acct) < 0) {
            free(buf);
            return -EINVAL;
        }
        break;
    }
    free(buf);
    return 0;
}

int a20_auth_lookup(const char *root, const char *name, a20_account_t *out)
{
    if (!out || !a20_auth_valid_name(name))
        return A20_AUTH_E_NO_ACCOUNT;
    a20_account_t acct;
    int found = 0;
    int rc = find_passwd_entry(root, name, &acct, &found);
    if (rc < 0)
        return A20_AUTH_E_ERROR;
    if (!found)
        return A20_AUTH_E_NO_ACCOUNT;

    if (find_shadow_entry(root, name, &acct) < 0)
        return A20_AUTH_E_ERROR;
    acct.has_password = acct.hash[0] != '\0' && !acct.locked;
    *out = acct;
    return A20_AUTH_OK;
}

int a20_auth_lookup_uid(const char *root, uid_t uid, a20_account_t *out)
{
    if (!out)
        return A20_AUTH_E_NO_ACCOUNT;
    char *buf = NULL;
    size_t len = 0;
    int rc = read_db(root, "/etc/passwd", 0, &buf, &len);
    if (rc < 0)
        return A20_AUTH_E_ERROR;
    struct db_iter it;
    struct db_line line;
    iter_init(&it, buf, len);
    int found = 0;
    char name[A20_AUTH_NAME_LEN + 1];
    while (iter_next(&it, &line)) {
        struct field f[8];
        if (split_fields(&line, f, 8) < 7)
            continue;
        uid_t candidate;
        if (field_to_uid(&f[2], &candidate) < 0 || candidate != uid)
            continue;
        if (copy_field(name, sizeof(name), &f[0]) < 0)
            break;
        found = 1;
        break;
    }
    free(buf);
    if (!found)
        return A20_AUTH_E_NO_ACCOUNT;
    return a20_auth_lookup(root, name, out);
}

int a20_auth_group_gid(const char *root, const char *name, gid_t *gid)
{
    if (!gid || !a20_auth_valid_name(name))
        return A20_AUTH_E_NO_ACCOUNT;
    char *buf = NULL;
    size_t len = 0;
    int rc = read_db(root, "/etc/group", 0, &buf, &len);
    if (rc < 0)
        return A20_AUTH_E_ERROR;
    struct db_iter it;
    struct db_line line;
    iter_init(&it, buf, len);
    int found = 0;
    while (iter_next(&it, &line)) {
        struct field f[4];
        if (split_fields(&line, f, 4) < 3)
            continue;
        if (field_is(&f[0], name)) {
            if (field_to_gid(&f[2], gid) < 0)
                break;
            found = 1;
            break;
        }
    }
    free(buf);
    return found ? A20_AUTH_OK : A20_AUTH_E_NO_ACCOUNT;
}

/* Internal: does any group use this gid? */
int a20_auth_gid_exists(const char *root, gid_t gid)
{
    char *buf = NULL;
    size_t len = 0;
    if (read_db(root, "/etc/group", 0, &buf, &len) < 0)
        return 0;
    struct db_iter it;
    struct db_line line;
    iter_init(&it, buf, len);
    int found = 0;
    while (iter_next(&it, &line)) {
        struct field f[4];
        if (split_fields(&line, f, 3) < 3)
            continue;
        gid_t g;
        if (field_to_gid(&f[2], &g) == 0 && g == gid) {
            found = 1;
            break;
        }
    }
    free(buf);
    return found;
}

static int group_members_contains(const struct field *members, const char *name)
{
    const char *p = members->p;
    const char *end = members->p + members->n;
    size_t nlen = strlen(name);
    while (p < end) {
        const char *comma = memchr(p, ',', (size_t)(end - p));
        const char *e = comma ? comma : end;
        if ((size_t)(e - p) == nlen && memcmp(p, name, nlen) == 0)
            return 1;
        if (!comma)
            break;
        p = comma + 1;
    }
    return 0;
}

int a20_auth_groups_for(const char *root, const a20_account_t *acct,
                        gid_t *out, size_t cap)
{
    if (!acct || !out || !cap)
        return A20_AUTH_E_ERROR;
    size_t n = 0;
    out[n++] = acct->gid;

    char *buf = NULL;
    size_t len = 0;
    int rc = read_db(root, "/etc/group", 0, &buf, &len);
    if (rc == -ENOENT)
        return (int)n;
    if (rc < 0)
        return A20_AUTH_E_ERROR;

    struct db_iter it;
    struct db_line line;
    iter_init(&it, buf, len);
    while (iter_next(&it, &line)) {
        struct field f[4];
        if (split_fields(&line, f, 4) != 4 || !group_members_contains(&f[3], acct->name))
            continue;
        gid_t g;
        if (field_to_gid(&f[2], &g) < 0)
            continue;
        int dup = 0;
        for (size_t i = 0; i < n; i++)
            if (out[i] == g)
                dup = 1;
        if (dup)
            continue;
        if (n >= cap) {
            free(buf);
            return A20_AUTH_E_ERROR;
        }
        out[n++] = g;
    }
    free(buf);
    return (int)n;
}

/* ---- policy ---------------------------------------------------------- */

int a20_auth_policy_defaults(a20_auth_policy_t *p)
{
    if (!p)
        return -EINVAL;
    memset(p, 0, sizeof(*p));
    p->min_password_len = 10;
    p->max_failures = 5;
    p->failure_window_secs = 900;
    p->lockout_secs = 300;
    p->hash_rounds = 10000;
    p->root_lockout = 0;
    p->allow_empty_password = 0;
    p->uid_min = 1000;
    p->uid_max = 60000;
    p->gid_min = 1000;
    p->gid_max = 60000;
    p->home_mode = 0755;
    p->umask = 022;
    return 0;
}

static int parse_mode_field(const char *s, mode_t *out)
{
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 8);
    if (errno || end == s || *end || v > 0777)
        return -EINVAL;
    *out = (mode_t)v;
    return 0;
}

static int parse_u64_or_unlimited(const char *s, uint64_t *out)
{
    if (!s || !*s)
        return -EINVAL;
    if (strcmp(s, "unlimited") == 0 || strcmp(s, "infinity") == 0 ||
        strcmp(s, "-1") == 0) {
        *out = A20_SESSION_RLIMIT_UNLIMITED;
        return 0;
    }
    if (*s < '0' || *s > '9')
        return -EINVAL;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 0);
    if (errno || !end || end == s || *end)
        return -EINVAL;
    *out = (uint64_t)v;
    return 0;
}

static int parse_mls_ceiling(const char *s, uint32_t *out)
{
    if (!s || !*s)
        return -EINVAL;
    if (strcmp(s, "top") == 0 || strcmp(s, "max") == 0) {
        *out = A20_SESSION_MLS_PACK(7, 0xFFFF);
        return 0;
    }
    if (strcmp(s, "none") == 0) {
        *out = 0;
        return 0;
    }
    errno = 0;
    char *end = NULL;
    unsigned long level = strtoul(s, &end, 0);
    if (errno || end == s || level > 7)
        return -EINVAL;
    uint32_t categories = 0;
    if (*end == ',' || *end == ':') {
        const char *cat = end + 1;
        errno = 0;
        char *cend = NULL;
        categories = (uint32_t)strtoul(cat, &cend, 0);
        if (errno || cend == cat || *cend || categories > 0xFFFF)
            return -EINVAL;
    } else if (*end) {
        return -EINVAL;
    }
    *out = A20_SESSION_MLS_PACK(level, categories);
    return 0;
}

static int policy_apply_kv(a20_auth_policy_t *p, const char *key,
                           const char *value)
{
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(value, &end, 10);
    int numeric = end && end != value && *end == '\0' && !errno;
    if (strcmp(key, "min_password_len") == 0) {
        if (!numeric || v < 6 || v > 256)
            return -EINVAL;
        p->min_password_len = (unsigned)v;
    } else if (strcmp(key, "max_failures") == 0) {
        if (!numeric || v > 1000)
            return -EINVAL;
        p->max_failures = (unsigned)v;
    } else if (strcmp(key, "failure_window_secs") == 0) {
        if (!numeric || v < 1 || v > 86400)
            return -EINVAL;
        p->failure_window_secs = (unsigned)v;
    } else if (strcmp(key, "lockout_secs") == 0) {
        if (!numeric || v > 86400)
            return -EINVAL;
        p->lockout_secs = (unsigned)v;
    } else if (strcmp(key, "hash_rounds") == 0) {
        if (!numeric || v < 1000 || v > 1000000)
            return -EINVAL;
        p->hash_rounds = (unsigned)v;
    } else if (strcmp(key, "root_lockout") == 0 ||
               strcmp(key, "allow_empty_password") == 0) {
        int enabled = strcmp(value, "1") == 0 || strcasecmp(value, "y") == 0 ||
                      strcasecmp(value, "yes") == 0 || strcasecmp(value, "true") == 0;
        if (!enabled && strcmp(value, "0") && strcasecmp(value, "n") &&
            strcasecmp(value, "no") && strcasecmp(value, "false"))
            return -EINVAL;
        if (strcmp(key, "root_lockout") == 0)
            p->root_lockout = enabled;
        else
            p->allow_empty_password = enabled;
    } else if (strcmp(key, "session_cap_bounding") == 0) {
        uint64_t mask = 0;
        if (strcmp(value, "all") == 0) {
            mask = A20_SESSION_ALL_CAPS;
        } else if (strcmp(value, "none") == 0) {
            mask = 0;
        } else if (parse_u64_or_unlimited(value, &mask) < 0) {
            return -EINVAL;
        }
        p->session.cap_bounding = mask & A20_SESSION_ALL_CAPS;
        p->session.cap_bounding_set = 1;
    } else if (strncmp(key, "session_rlimit_", 15) == 0) {
        const char *name = key + 15;
        int idx = -1;
        if (strcmp(name, "nofile") == 0) idx = A20_SESSION_RLIMIT_NOFILE;
        else if (strcmp(name, "nproc") == 0) idx = A20_SESSION_RLIMIT_NPROC;
        else if (strcmp(name, "as") == 0) idx = A20_SESSION_RLIMIT_AS;
        else if (strcmp(name, "core") == 0) idx = A20_SESSION_RLIMIT_CORE;
        else if (strcmp(name, "stack") == 0) idx = A20_SESSION_RLIMIT_STACK;
        if (idx < 0)
            return 0;
        uint64_t limit;
        if (parse_u64_or_unlimited(value, &limit) < 0)
            return -EINVAL;
        p->session.rlimit_soft[idx] = limit;
        p->session.rlimit_hard[idx] = limit;
        p->session.rlimit_mask |= A20_SESSION_RLIMIT_BIT(idx);
    } else if (strcmp(key, "session_landlock_handled") == 0) {
        errno = 0;
        char *lend = NULL;
        unsigned long long mask = strtoull(value, &lend, 0);
        if (errno || lend == value || *lend || mask > A20_SESSION_LL_ALL)
            return -EINVAL;
        p->session.landlock_handled = (uint64_t)mask;
    } else if (strcmp(key, "session_landlock_rule") == 0) {
        const char *sep = strrchr(value, ':');
        if (!sep || sep == value)
            return -EINVAL;
        size_t path_len = (size_t)(sep - value);
        if (path_len == 0 || path_len >= A20_SESSION_LANDLOCK_PATH_MAX ||
            value[0] != '/')
            return -EINVAL;
        errno = 0;
        char *aend = NULL;
        unsigned long long access = strtoull(sep + 1, &aend, 0);
        if (errno || aend == sep + 1 || *aend ||
            access > A20_SESSION_LL_ALL)
            return -EINVAL;
        if (p->session.landlock_rule_count <
            A20_SESSION_LANDLOCK_MAX_RULES) {
            a20_session_landlock_rule_t *r =
                &p->session.landlock_rules[p->session.landlock_rule_count++];
            memcpy(r->path, value, path_len);
            r->path[path_len] = '\0';
            r->access = (uint64_t)access;
        }
    } else if (strcmp(key, "session_mls_ceiling") == 0) {
        uint32_t ceiling = 0;
        if (parse_mls_ceiling(value, &ceiling) < 0)
            return -EINVAL;
        p->session.mls_ceiling = ceiling;
        p->session.mls_ceiling_set = 1;
    } else {
        return 0; /* unknown keys are ignored for forward compatibility */
    }
    return 0;
}

static void parse_login_defs(a20_auth_policy_t *p, const char *buf, size_t len)
{
    struct db_iter it;
    struct db_line line;
    iter_init(&it, buf, len);
    while (iter_next(&it, &line)) {
        const char *s = line.p;
        size_t n = line.n;
        while (n && (*s == ' ' || *s == '\t')) { s++; n--; }
        if (!n || *s == '#')
            continue;
        const char *sep = s;
        while ((size_t)(sep - line.p) < line.n && *sep != ' ' && *sep != '\t' &&
               *sep != '=')
            sep++;
        if (sep == s)
            continue;
        size_t klen = (size_t)(sep - s);
        while ((size_t)(sep - line.p) < line.n &&
               (*sep == ' ' || *sep == '\t' || *sep == '='))
            sep++;
        const char *ve = line.p + line.n;
        while (ve > sep && (ve[-1] == ' ' || ve[-1] == '\t'))
            ve--;
        char key[64], value[64];
        if (klen >= sizeof(key) || (size_t)(ve - sep) >= sizeof(value))
            continue;
        memcpy(key, s, klen);
        key[klen] = '\0';
        memcpy(value, sep, (size_t)(ve - sep));
        value[ve - sep] = '\0';

        char *end = NULL;
        errno = 0;
        unsigned long v = strtoul(value, &end, 10);
        int num = end && end != value && *end == '\0' && !errno;
        if (strcmp(key, "UID_MIN") == 0 && num) p->uid_min = (uid_t)v;
        else if (strcmp(key, "UID_MAX") == 0 && num) p->uid_max = (uid_t)v;
        else if (strcmp(key, "GID_MIN") == 0 && num) p->gid_min = (gid_t)v;
        else if (strcmp(key, "GID_MAX") == 0 && num) p->gid_max = (gid_t)v;
        else if (strcmp(key, "SHA_CRYPT_MIN_ROUNDS") == 0 && num &&
                 v >= 1000 && v <= 1000000)
            p->hash_rounds = (unsigned)v;
        else if (strcmp(key, "UMASK") == 0)
            (void)parse_mode_field(value, &p->umask);
        else if (strcmp(key, "HOME_MODE") == 0)
            (void)parse_mode_field(value, &p->home_mode);
    }
}

int a20_auth_policy_load(const char *root, a20_auth_policy_t *p)
{
    if (!p)
        return -EINVAL;
    a20_auth_policy_defaults(p);

    char *buf = NULL;
    size_t len = 0;
    int rc = read_db(root, "/etc/login.defs", 0, &buf, &len);
    if (rc < 0 && rc != -ENOENT)
        return rc;
    if (rc == 0) {
        parse_login_defs(p, buf, len);
        free(buf);
    }
    buf = NULL;
    len = 0;
    rc = read_db(root, "/etc/a20/auth.conf", 0, &buf, &len);
    if (rc < 0 && rc != -ENOENT)
        return rc;
    if (rc == 0) {
        struct db_iter it;
        struct db_line line;
        iter_init(&it, buf, len);
        while (iter_next(&it, &line)) {
            const char *s = line.p;
            size_t n = line.n;
            while (n && (*s == ' ' || *s == '\t')) { s++; n--; }
            if (!n || *s == '#')
                continue;
            const char *eq = memchr(s, '=', n);
            if (!eq) {
                free(buf);
                return -EINVAL;
            }
            const char *ke = eq;
            while (ke > s && (ke[-1] == ' ' || ke[-1] == '\t'))
                ke--;
            const char *vs = eq + 1;
            const char *ve = line.p + line.n;
            while (vs < ve && (*vs == ' ' || *vs == '\t'))
                vs++;
            while (ve > vs && (ve[-1] == ' ' || ve[-1] == '\t'))
                ve--;
            char key[64], value[192];
            if ((size_t)(ke - s) >= sizeof(key) ||
                (size_t)(ve - vs) >= sizeof(value)) {
                free(buf);
                return -EINVAL;
            }
            memcpy(key, s, (size_t)(ke - s));
            key[ke - s] = '\0';
            memcpy(value, vs, (size_t)(ve - vs));
            value[ve - vs] = '\0';
            rc = policy_apply_kv(p, key, value);
            if (rc < 0 && strcmp(key, "session_landlock_rule") != 0) {
                free(buf);
                return rc;
            }
        }
        free(buf);
    }
    if (p->uid_min < 1) p->uid_min = 1;
    if (p->uid_max < p->uid_min) p->uid_max = p->uid_min;
    if (p->gid_min < 1) p->gid_min = 1;
    if (p->gid_max < p->gid_min) p->gid_max = p->gid_min;
    p->umask &= 0777;
    p->home_mode &= 0777;
    p->session.cap_bounding &= A20_SESSION_ALL_CAPS;
    p->session.rlimit_mask &= A20_SESSION_RLIMIT_ALL;
    return 0;
}

void a20_auth_session_policy_compile(const a20_auth_policy_t *policy,
                                     const a20_account_t *acct,
                                     a20_session_policy_t *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));

    int root = acct && acct->uid == 0;
    if (root) {
        /* Root rescue/admin sessions keep the full bounding set and no
         * baseline limits; the user-facing policy keys target ordinary
         * accounts.  A separate root policy can be added when needed. */
        out->cap_bounding = A20_SESSION_ALL_CAPS;
        out->cap_bounding_set = 1;
        out->rlimit_mask = 0;
        return;
    }

    out->cap_bounding = 0;
    out->cap_bounding_set = 1;
    if (policy && policy->session.cap_bounding_set)
        out->cap_bounding = policy->session.cap_bounding &
                            A20_SESSION_ALL_CAPS;

    /* Ordinary sessions get a conservative baseline unless auth.conf
     * overrides the resource. */
    static const uint64_t defaults[A20_SESSION_RLIMIT_COUNT] = {
        1024,       /* NOFILE */
        256,        /* NPROC */
        1ULL << 30, /* AS: 1 GiB */
        0,          /* CORE: no dumps */
        8ULL << 20, /* STACK: 8 MiB */
    };
    uint32_t mask = policy ? policy->session.rlimit_mask : 0;
    for (int i = 0; i < A20_SESSION_RLIMIT_COUNT; i++) {
        uint32_t bit = A20_SESSION_RLIMIT_BIT(i);
        if (mask & bit) {
            out->rlimit_soft[i] = policy->session.rlimit_soft[i];
            out->rlimit_hard[i] = policy->session.rlimit_hard[i];
        } else {
            out->rlimit_soft[i] = defaults[i];
            out->rlimit_hard[i] = defaults[i];
            mask |= bit;
        }
    }
    out->rlimit_mask = mask;

    /* Landlock baseline: copy only well-formed rules whose access is inside
     * the handled mask.  A malformed rule is omitted (stricter, never wider). */
    if (policy) {
        out->landlock_handled =
            policy->session.landlock_handled & A20_SESSION_LL_ALL;
        for (uint32_t i = 0; i < policy->session.landlock_rule_count &&
                             out->landlock_rule_count <
                                 A20_SESSION_LANDLOCK_MAX_RULES;
             i++) {
            const a20_session_landlock_rule_t *src =
                &policy->session.landlock_rules[i];
            if (!src->access || src->path[0] != '/' ||
                (src->access & ~out->landlock_handled) != 0)
                continue;
            out->landlock_rules[out->landlock_rule_count++] = *src;
        }
        if (policy->session.mls_ceiling_set) {
            out->mls_ceiling = policy->session.mls_ceiling &
                               (A20_SESSION_MLS_LEVEL_MASK |
                                (A20_SESSION_MLS_CATEGORY_MASK << 8));
            out->mls_ceiling_set = 1;
        }
    }
    if (!out->mls_ceiling_set) {
        out->mls_ceiling = A20_SESSION_MLS_CEILING_DEFAULT;
        out->mls_ceiling_set = 1;
    }
}

/* ---- hashing --------------------------------------------------------- */

static int ct_streq(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    size_t n = la > lb ? la : lb;
    unsigned diff = (unsigned)(la ^ lb);
    for (size_t i = 0; i < n; i++) {
        unsigned ca = i < la ? (unsigned char)a[i] : 0;
        unsigned cb = i < lb ? (unsigned char)b[i] : 0;
        diff |= ca ^ cb;
    }
    return diff == 0;
}

int a20_auth_verify_hash(const char *password, const char *hash)
{
    if (!password || !hash || !hash[0])
        return A20_AUTH_E_DENIED;
    struct crypt_data data;
    memset(&data, 0, sizeof(data));
    char *got = crypt_r(password, hash, &data);
    int ok = got && got[0] && got[0] != '*' && ct_streq(got, hash);
    explicit_bzero(&data, sizeof(data));
    return ok ? A20_AUTH_OK : A20_AUTH_E_DENIED;
}

static int random_bytes(unsigned char *buf, size_t len)
{
    size_t done = 0;
    while (done < len) {
        ssize_t n = getrandom(buf + done, len - done, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        done += (size_t)n;
    }
    if (done == len)
        return 0;

    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    while (done < len) {
        ssize_t n = read(fd, buf + done, len - done);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            close(fd);
            return -1;
        }
        if (n == 0)
            break;
        done += (size_t)n;
    }
    close(fd);
    return done == len ? 0 : -1;
}

int a20_auth_make_hash(const char *password, unsigned rounds,
                       char *out, size_t cap)
{
    static const char alphabet[] =
        "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    if (!password || !out || !cap)
        return -EINVAL;
    if (rounds < 1000)
        rounds = 1000;
    if (rounds > 1000000)
        rounds = 1000000;

    unsigned char raw[16];
    if (random_bytes(raw, sizeof(raw)) < 0)
        return -EIO;
    char salt[17];
    for (size_t i = 0; i < 16; i++)
        salt[i] = alphabet[raw[i] & 0x3f];
    salt[16] = '\0';

    char setting[64];
    int sn = snprintf(setting, sizeof(setting), "$6$rounds=%u$%s$",
                      rounds, salt);
    if (sn < 0 || (size_t)sn >= sizeof(setting))
        return -EINVAL;

    struct crypt_data data;
    memset(&data, 0, sizeof(data));
    char *got = crypt_r(password, setting, &data);
    if (!got || strncmp(got, setting, (size_t)sn) != 0 || strlen(got) >= cap) {
        memset(&data, 0, sizeof(data));
        return -EINVAL;
    }
    strcpy(out, got);
    memset(&data, 0, sizeof(data));
    return 0;
}

static int quality_fail(char *why, size_t cap, const char *msg)
{
    copy_str(why, cap, msg);
    return A20_AUTH_E_DENIED;
}

int a20_auth_check_quality(const a20_auth_policy_t *policy,
                           const char *name, const char *password,
                           char *why, size_t why_cap)
{
    static const char *const common[] = {
        "password", "password1", "12345678", "123456789", "qwerty",
        "qwerty123", "letmein", "admin", "administrator", "root",
        "toor", "a20os", "a20", "changeme", "welcome", "iloveyou",
        "monkey", "dragon", "sunshine", "princess", "football",
    };
    if (!policy || !password)
        return quality_fail(why, why_cap, "invalid password");
    size_t n = strlen(password);
    if (n < policy->min_password_len)
        return quality_fail(why, why_cap, "password is too short");
    if (n > 128)
        return quality_fail(why, why_cap, "password is too long");
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)password[i];
        if (c < 0x20 || c == 0x7f)
            return quality_fail(why, why_cap,
                                "password contains a control character");
    }

    int lower = 0, upper = 0, digit = 0, other = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)password[i];
        if (c >= 'a' && c <= 'z') lower = 1;
        else if (c >= 'A' && c <= 'Z') upper = 1;
        else if (c >= '0' && c <= '9') digit = 1;
        else other = 1;
    }
    int classes = lower + upper + digit + other;
    if (n < 16 && classes < 3)
        return quality_fail(why, why_cap,
                            "password needs three character classes "
                            "or at least 16 characters");

    int all_same = 1;
    for (size_t i = 1; i < n; i++)
        if (password[i] != password[0])
            all_same = 0;
    if (all_same)
        return quality_fail(why, why_cap, "password is a single repeated character");

    char lower_pw[129], lower_name[A20_AUTH_NAME_LEN + 1];
    for (size_t i = 0; i <= n; i++) {
        char c = password[i];
        lower_pw[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    size_t nn = name ? strlen(name) : 0;
    if (nn > A20_AUTH_NAME_LEN)
        nn = A20_AUTH_NAME_LEN;
    for (size_t i = 0; i < nn; i++) {
        char c = name[i];
        lower_name[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    lower_name[nn] = '\0';
    if (nn >= 3 && strstr(lower_pw, lower_name))
        return quality_fail(why, why_cap, "password contains the account name");

    for (size_t i = 0; i < sizeof(common) / sizeof(common[0]); i++)
        if (strcmp(lower_pw, common[i]) == 0)
            return quality_fail(why, why_cap, "password is a common word");

    copy_str(why, why_cap, "");
    return A20_AUTH_OK;
}

/* ---- rate limiting --------------------------------------------------- */

static int state_dir(const char *root, char *out, size_t cap)
{
    if (path_join(root, A20_AUTH_STATE_DIR, out, cap) < 0)
        return -ENAMETOOLONG;
    if (mkdir(out, 0700) < 0 && errno != EEXIST)
        return -errno;
    struct stat st;
    if (lstat(out, &st) < 0)
        return -errno;
    if (!S_ISDIR(st.st_mode) ||
        (st.st_uid != 0 && !(root && root[0] && st.st_uid == geteuid())) ||
        (st.st_mode & 0077))
        return -EPERM;
    return 0;
}

static int lock_file(const char *dir, const char *filename)
{
    char lock_path[PATH_MAX];
    int n = snprintf(lock_path, sizeof(lock_path), "%s/%s", dir, filename);
    if (n < 0 || (size_t)n >= sizeof(lock_path))
        return -ENAMETOOLONG;
    int fd = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return -errno;
    while (flock(fd, LOCK_EX) < 0) {
        if (errno == EINTR)
            continue;
        int e = -errno;
        close(fd);
        return e;
    }
    return fd;
}

/* Keep database transactions separate from the per-attempt rate-state lock
 * so a daemon request can update its failure count inside a transaction. */
int a20_auth_db_lock(const char *root)
{
    char dir[PATH_MAX];
    int rc = state_dir(root, dir, sizeof(dir));
    return rc < 0 ? rc : lock_file(dir, "accounts.lock");
}

static int rate_lock(const char *root, const char *name, char *path, size_t cap)
{
    char dir[PATH_MAX];
    int rc = state_dir(root, dir, sizeof(dir));
    if (rc < 0)
        return rc;
    int n = snprintf(path, cap, "%s/%s.fail", dir, name);
    if (n < 0 || (size_t)n >= cap)
        return -ENAMETOOLONG;
    return lock_file(dir, ".lock");
}

struct rate_record {
    unsigned long long failures;
    unsigned long long last_failure;
    unsigned long long locked_until;
};

static int rate_read(const char *path, struct rate_record *r)
{
    memset(r, 0, sizeof(*r));
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return errno == ENOENT ? 0 : -errno;
    char buf[128];
    ssize_t n;
    do {
        n = read(fd, buf, sizeof(buf) - 1);
    } while (n < 0 && errno == EINTR);
    int err = errno;
    close(fd);
    if (n < 0)
        return -err;
    if (n == 0 || (size_t)n == sizeof(buf) - 1 || buf[n - 1] != '\n')
        return -EINVAL;
    buf[n] = '\0';
    unsigned long long f, l, u;
    char extra;
    if (sscanf(buf, "%llu %llu %llu %c", &f, &l, &u, &extra) != 3)
        return -EINVAL;
    r->failures = f;
    r->last_failure = l;
    r->locked_until = u;
    return 0;
}

static int rate_write(const char *path, const struct rate_record *r)
{
    char buf[128];
    int n = snprintf(buf, sizeof(buf), "%llu %llu %llu\n",
                     r->failures, r->last_failure, r->locked_until);
    if (n < 0 || (size_t)n >= sizeof(buf))
        return -EINVAL;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW,
                  0600);
    if (fd < 0)
        return -errno;
    ssize_t w = write(fd, buf, (size_t)n);
    int e = (w == n) ? 0 : -EIO;
    close(fd);
    return e;
}

int a20_auth_rate_limit(const char *root, const char *name,
                        const a20_auth_policy_t *policy, unsigned *retry_after)
{
    if (retry_after)
        *retry_after = 0;
    if (!policy || policy->max_failures == 0 || !a20_auth_valid_name(name))
        return A20_AUTH_OK;
    char path[PATH_MAX];
    int lock_fd = rate_lock(root, name, path, sizeof(path));
    if (lock_fd < 0)
        return A20_AUTH_E_ERROR;
    struct rate_record r;
    if (rate_read(path, &r) < 0) {
        close(lock_fd);
        return A20_AUTH_E_ERROR;
    }
    time_t now = time(NULL);
    if (r.locked_until > (unsigned long long)now) {
        if (retry_after)
            *retry_after = (unsigned)(r.locked_until - (unsigned long long)now);
        close(lock_fd);
        return A20_AUTH_E_LOCKED;
    }
    close(lock_fd);
    return A20_AUTH_OK;
}

int a20_auth_record_failure(const char *root, const char *name,
                            const a20_auth_policy_t *policy,
                            unsigned *locked_for)
{
    if (locked_for)
        *locked_for = 0;
    if (!policy || policy->max_failures == 0 || !a20_auth_valid_name(name))
        return A20_AUTH_OK;

    /* Locking root out of a console is a denial-of-service primitive.  Root
     * is still delayed by the caller; only non-root accounts are locked. */
    a20_account_t acct;
    if (a20_auth_lookup(root, name, &acct) == A20_AUTH_OK &&
        acct.uid == 0 && !policy->root_lockout) {
        return A20_AUTH_OK;
    }

    char path[PATH_MAX];
    int lock_fd = rate_lock(root, name, path, sizeof(path));
    if (lock_fd < 0)
        return A20_AUTH_E_ERROR;
    struct rate_record r;
    if (rate_read(path, &r) < 0) {
        close(lock_fd);
        return A20_AUTH_E_ERROR;
    }
    unsigned long long now = (unsigned long long)time(NULL);
    if (r.last_failure && now > r.last_failure + policy->failure_window_secs) {
        r.failures = 0;
        r.locked_until = 0;
    }
    r.failures++;
    r.last_failure = now;
    if (r.failures >= policy->max_failures) {
        unsigned shift = (unsigned)(r.failures / policy->max_failures - 1);
        if (shift > 5)
            shift = 5;
        unsigned long long lock = policy->lockout_secs;
        r.locked_until = now + lock * (1ULL << shift);
        if (locked_for)
            *locked_for = (unsigned)(lock * (1ULL << shift));
    }
    int rc = rate_write(path, &r);
    close(lock_fd);
    return rc == 0 ? A20_AUTH_OK : A20_AUTH_E_ERROR;
}

void a20_auth_record_success(const char *root, const char *name)
{
    if (!a20_auth_valid_name(name))
        return;
    char path[PATH_MAX];
    int lock_fd = rate_lock(root, name, path, sizeof(path));
    if (lock_fd >= 0) {
        (void)unlink(path);
        close(lock_fd);
    }
}

/* ---- verification ---------------------------------------------------- */

static void dummy_crypt(const char *password)
{
    struct crypt_data data;
    memset(&data, 0, sizeof(data));
    (void)crypt_r(password ? password : "", "$6$rounds=10000$aaaaaaaaaaaaaaaa", &data);
    memset(&data, 0, sizeof(data));
}

int a20_auth_account_status(const a20_account_t *acct)
{
    if (acct->locked)
        return A20_AUTH_E_LOCKED;
    time_t now = time(NULL);
    if (now < 0)
        return A20_AUTH_E_ERROR;
    long today = (long)(now / 86400);
    if (acct->expire_days >= 0 && today >= acct->expire_days)
        return A20_AUTH_E_EXPIRED;
    if (acct->last_change == 0)
        return A20_AUTH_E_NEED_CHANGE;
    if (acct->last_change > 0 && acct->max_days >= 0) {
        long age = today - acct->last_change;
        if (age > acct->max_days) {
            if (acct->inactive_days >= 0 && age - acct->max_days > acct->inactive_days)
                return A20_AUTH_E_EXPIRED;
            return A20_AUTH_E_NEED_CHANGE;
        }
    }
    return A20_AUTH_OK;
}

int a20_auth_check_password(const a20_account_t *acct, const char *password,
                            const a20_auth_policy_t *policy)
{
    if (!acct || acct->locked || !acct->hash[0]) {
        dummy_crypt(password);
        if (!acct)
            return A20_AUTH_E_NO_ACCOUNT;
        if (acct->locked)
            return A20_AUTH_E_LOCKED;
        if (!policy->allow_empty_password || !password || *password)
            return A20_AUTH_E_DENIED;
    } else if (a20_auth_verify_hash(password, acct->hash) != A20_AUTH_OK) {
        return A20_AUTH_E_DENIED;
    }
    return a20_auth_account_status(acct);
}

int a20_auth_verify_password(const char *root, const char *name,
                             const char *password, a20_account_t *out)
{
    a20_account_t acct;
    int rc = a20_auth_lookup(root, name, &acct);
    if (rc != A20_AUTH_OK) {
        dummy_crypt(password);
        return rc;
    }
    a20_auth_policy_t policy;
    if (a20_auth_policy_load(root, &policy) < 0)
        return A20_AUTH_E_ERROR;
    if (out)
        *out = acct;
    return a20_auth_check_password(&acct, password, &policy);
}

/* ---- session credentials --------------------------------------------- */

int a20_auth_drop_privileges(const char *root, const a20_account_t *acct,
                             char *err, size_t err_cap)
{
    if (!acct)
        return fail(err, err_cap, "no account");
    gid_t groups[A20_AUTH_MAX_GROUPS];
    int n = a20_auth_groups_for(root, acct, groups, A20_AUTH_MAX_GROUPS);
    if (n < 0)
        return fail(err, err_cap, "cannot read supplementary groups");
    gid_t gids[A20_AUTH_MAX_GROUPS];
    for (int i = 0; i < n; i++)
        gids[i] = groups[i];

    if (setgroups((size_t)n, gids) < 0)
        return fail(err, err_cap, "setgroups: %s", strerror(errno));
    if (setresgid(acct->gid, acct->gid, acct->gid) < 0)
        return fail(err, err_cap, "setresgid: %s", strerror(errno));
    if (setresuid(acct->uid, acct->uid, acct->uid) < 0)
        return fail(err, err_cap, "setresuid: %s", strerror(errno));

    if (getuid() != acct->uid || geteuid() != acct->uid ||
        getgid() != acct->gid || getegid() != acct->gid)
        return fail(err, err_cap, "credential drop did not take effect");
    return A20_AUTH_OK;
}

const char *a20_auth_strerror(int rc)
{
    switch (rc) {
    case A20_AUTH_OK: return "success";
    case A20_AUTH_E_DENIED: return "incorrect password";
    case A20_AUTH_E_LOCKED: return "account temporarily locked";
    case A20_AUTH_E_EXPIRED: return "account expired";
    case A20_AUTH_E_NEED_CHANGE: return "password change required";
    case A20_AUTH_E_NO_ACCOUNT: return "unknown account";
    case A20_AUTH_E_ERROR: return "account database error";
    default: return "unknown authentication error";
    }
}

/* ==================================================================== */
/* Admin database rewriting                                             */
/* ==================================================================== */

struct text_buf {
    char *p;
    size_t len;
    size_t cap;
};

static int tb_reserve(struct text_buf *b, size_t add)
{
    if (add > A20_AUTH_MAX_FILE || b->len > A20_AUTH_MAX_FILE - add)
        return -EFBIG;
    size_t need = b->len + add;
    if (need <= b->cap)
        return 0;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < need) {
        if (cap > A20_AUTH_MAX_FILE / 2) {
            cap = A20_AUTH_MAX_FILE;
            break;
        }
        cap *= 2;
    }
    char *np = realloc(b->p, cap);
    if (!np)
        return -ENOMEM;
    b->p = np;
    b->cap = cap;
    return 0;
}

static int tb_add(struct text_buf *b, const char *s, size_t n)
{
    int rc = tb_reserve(b, n);
    if (rc < 0)
        return rc;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    return 0;
}

static int tb_add_str(struct text_buf *b, const char *s)
{
    return tb_add(b, s, strlen(s));
}

static int write_atomic_path(const char *path, const char *data, size_t len,
                             mode_t mode, int force_owner, char *err,
                             size_t err_cap)
{
    struct stat st;
    int have = lstat(path, &st) == 0;

    /* The temporary is created in the target directory, so that directory is
     * part of the security boundary: a group/world-writable /etc would let a
     * local user swap the rename target between our check and commit. */
    char dir_check[PATH_MAX];
    copy_str(dir_check, sizeof(dir_check), path);
    char *slash_chk = strrchr(dir_check, '/');
    if (slash_chk) {
        *slash_chk = '\0';
        const char *d = dir_check[0] ? dir_check : "/";
        struct stat dst;
        if (lstat(d, &dst) < 0 || !S_ISDIR(dst.st_mode) ||
            (dst.st_uid != 0 && dst.st_uid != geteuid()) ||
            (dst.st_mode & 0022))
            return fail(err, err_cap, "unsafe directory for %s", path);
    }
    if (have && S_ISLNK(st.st_mode))
        return fail(err, err_cap, "refusing to rewrite a symbolic link: %s", path);

    char tmp[PATH_MAX];
    int n = snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path);
    if (n < 0 || (size_t)n >= sizeof(tmp))
        return fail(err, err_cap, "path too long: %s", path);
    int fd = mkstemp(tmp);
    if (fd < 0)
        return fail(err, err_cap, "mkstemp %s: %s", path, strerror(errno));
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    const char *stage = "fchmod";

    /* Database files have fixed modes; never inherit a permissive mode from
     * a bad checkout or a previous administrator. */
    mode_t final_mode = mode;
    if (force_owner) {
        stage = "fchown";
        if (fchown(fd, 0, 0) < 0)
            goto fail_close;
    }
    /* Otherwise the temporary is owned by the process that will rename it
     * into place.  An unprivileged account-database test or a root tool both
     * get the owner they already have; no chown(2) capability is needed. */
    (void)have;
    stage = "fchmod";
    if (fchmod(fd, final_mode) < 0)
        goto fail_close;

    stage = "write";
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            goto fail_close;
        }
        off += (size_t)w;
    }
    stage = "fsync";
    if (fsync(fd) < 0 && errno != EINVAL)
        goto fail_close;
    stage = "close";
    if (close(fd) < 0) {
        fd = -1;
        goto fail_unlink;
    }
    fd = -1;
    if (rename(tmp, path) < 0) {
        unlink(tmp);
        return fail(err, err_cap, "rename %s: %s", path, strerror(errno));
    }

    /* Persist the rename.  A missing directory fsync is not fatal on a
     * ramfs, but it is required for the ext4 world images. */
    char dir[PATH_MAX];
    copy_str(dir, sizeof(dir), path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        int dfd = open(dir[0] ? dir : "/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) {
            (void)fsync(dfd);
            close(dfd);
        }
    }
    return 0;

fail_close:
    {
        int saved = errno;
        close(fd);
        unlink(tmp);
        return fail(err, err_cap, "%s %s: %s", stage, path, strerror(saved));
    }
fail_unlink:
    unlink(tmp);
    return fail(err, err_cap, "close %s: %s", path, strerror(errno));
}

static int write_atomic_rel(const char *root, const char *rel,
                            const char *data, size_t len, mode_t mode,
                            int force_owner, char *err, size_t err_cap)
{
    char path[PATH_MAX];
    if (path_join(root, rel, path, sizeof(path)) < 0)
        return fail(err, err_cap, "path too long: %s", rel);
    return write_atomic_path(path, data, len, mode, force_owner, err, err_cap);
}

/*
 * Replace the line whose first colon field is `key`, delete it when
 * `replacement` is NULL, or append `replacement` when it was not present.
 * The file is rewritten through a same-directory temporary and rename, so a
 * crash leaves either the old or the new database.
 */
static int rewrite_db_line(const char *root, const char *rel, const char *key,
                           const char *replacement, int is_shadow,
                           mode_t default_mode, char *err, size_t err_cap)
{
    char *buf = NULL;
    size_t len = 0;
    int rc = read_db(root, rel, is_shadow, &buf, &len);
    if (rc == -ENOENT) {
        if (!replacement)
            return 0;
        buf = malloc(1);
        if (!buf)
            return fail(err, err_cap, "out of memory");
        buf[0] = '\0';
        len = 0;
    } else if (rc < 0) {
        return fail(err, err_cap, "cannot read %s: %s", rel, strerror(-rc));
    }

    struct text_buf out = {0};
    struct db_iter it;
    struct db_line line;
    iter_init(&it, buf, len);
    int replaced = 0;
    while (iter_next(&it, &line)) {
        struct field first;
        int match = split_fields(&line, &first, 1) >= 1 && field_is(&first, key);
        if (match) {
            replaced = 1;
            if (replacement) {
                if (tb_add_str(&out, replacement) < 0 ||
                    tb_add(&out, "\n", 1) < 0) {
                    free(out.p);
                    free(buf);
                    return fail(err, err_cap, "database too large");
                }
            }
            continue;
        }
        if (tb_add(&out, line.p, line.n) < 0 ||
            tb_add(&out, "\n", 1) < 0) {
            free(out.p);
            free(buf);
            return fail(err, err_cap, "database too large");
        }
    }
    free(buf);
    if (!replaced && replacement) {
        if (tb_add_str(&out, replacement) < 0 || tb_add(&out, "\n", 1) < 0) {
            free(out.p);
            return fail(err, err_cap, "database too large");
        }
    }
    mode_t mode = default_mode;
    if (!is_shadow) {
        /* /etc/passwd and /etc/group are readable by every account; keep
         * them that way even if a broken source tree checked them in 0664. */
        mode = default_mode;
    }
    rc = write_atomic_rel(root, rel, out.p ? out.p : "", out.len, mode,
                          is_shadow && geteuid() == 0, err, err_cap);
    free(out.p);
    return rc;
}

/* Turn the passwd password field into "x" so the hash is only in shadow. */
static int passwd_use_shadow(const char *root, const char *name,
                             char *err, size_t err_cap)
{
    char *buf = NULL;
    size_t len = 0;
    int rc = read_db(root, "/etc/passwd", 0, &buf, &len);
    if (rc < 0)
        return fail(err, err_cap, "cannot read /etc/passwd: %s", strerror(-rc));
    struct db_iter it;
    struct db_line line;
    iter_init(&it, buf, len);
    char newline[A20_AUTH_NAME_LEN + 64 + A20_AUTH_FIELD_LEN * 3];
    int changed = 0;
    while (iter_next(&it, &line)) {
        struct field f[8];
        if (split_fields(&line, f, 8) < 7 || !field_is(&f[0], name))
            continue;
        if (field_is(&f[1], "x")) {
            free(buf);
            return 0;
        }
        size_t prefix = (size_t)(f[1].p - line.p);
        size_t suffix_off = (size_t)(f[1].p - line.p) + f[1].n;
        if (prefix + 1 + (line.n - suffix_off) + 1 > sizeof(newline))
            break;
        memcpy(newline, line.p, prefix);
        newline[prefix] = 'x';
        memcpy(newline + prefix + 1, line.p + suffix_off, line.n - suffix_off);
        newline[prefix + 1 + (line.n - suffix_off)] = '\0';
        changed = 1;
        break;
    }
    free(buf);
    if (!changed)
        return fail(err, err_cap, "account disappeared from /etc/passwd");
    return rewrite_db_line(root, "/etc/passwd", name, newline, 0, PASSWD_MODE,
                           err, err_cap);
}

static int shadow_set(const char *root, const a20_account_t *acct,
                      const char *hash, long last_change,
                      char *err, size_t err_cap)
{
    if (!acct || !hash)
        return fail(err, err_cap, "invalid shadow update");
    if (strchr(hash, ':') || strchr(hash, '\n') || strlen(hash) >= A20_AUTH_HASH_LEN)
        return fail(err, err_cap, "invalid password hash");
    char line[A20_AUTH_NAME_LEN + A20_AUTH_HASH_LEN + 160];
    int n = snprintf(line, sizeof(line), "%s:%s:%ld:%ld:%ld:%ld:%ld:%ld:",
                     acct->name, hash,
                     last_change >= 0 ? last_change : 0,
                     acct->min_days >= 0 ? acct->min_days : 0,
                     acct->max_days,
                     acct->warn_days,
                     acct->inactive_days,
                     acct->expire_days);
    if (n < 0 || (size_t)n >= sizeof(line))
        return fail(err, err_cap, "shadow line too long");
    int rc = rewrite_db_line(root, "/etc/shadow", acct->name, line, 1,
                             SHADOW_MODE, err, err_cap);
    if (rc < 0)
        return rc;
    return passwd_use_shadow(root, acct->name, err, err_cap);
}

/* ---- password maintenance -------------------------------------------- */

int a20_auth_change_password(const char *root, const char *name,
                             const char *old_password, const char *new_password,
                             int privileged, char *err, size_t err_cap)
{
    a20_account_t acct;
    int rc = a20_auth_lookup(root, name, &acct);
    if (rc != A20_AUTH_OK) {
        copy_str(err, err_cap, a20_auth_strerror(rc));
        return rc;
    }
    a20_auth_policy_t policy;
    if (a20_auth_policy_load(root, &policy) < 0)
        return fail(err, err_cap, "cannot load authentication policy");
    time_t now = time(NULL);
    if (now < 0)
        return fail(err, err_cap, "cannot read system time");
    long today = (long)(now / 86400);
    if (!privileged) {
        int vr = a20_auth_check_password(&acct, old_password, &policy);
        if (vr != A20_AUTH_OK && vr != A20_AUTH_E_NEED_CHANGE) {
            copy_str(err, err_cap, a20_auth_strerror(vr));
            return vr;
        }
        if (vr == A20_AUTH_OK && acct.min_days > 0 && acct.last_change > 0 &&
            today - acct.last_change < acct.min_days)
            return fail(err, err_cap, "minimum password age has not elapsed");
    }
    char why[160];
    rc = a20_auth_check_quality(&policy, name, new_password, why, sizeof(why));
    if (rc != A20_AUTH_OK) {
        copy_str(err, err_cap, why);
        return rc;
    }
    char hash[A20_AUTH_HASH_LEN];
    if (a20_auth_make_hash(new_password, policy.hash_rounds, hash,
                           sizeof(hash)) < 0)
        return fail(err, err_cap, "cannot generate password hash");
    rc = shadow_set(root, &acct, hash, today, err, err_cap);
    if (rc == 0)
        a20_auth_record_success(root, name);
    return rc;
}

int a20_auth_lock(const char *root, const char *name, int locked,
                  char *err, size_t err_cap)
{
    a20_account_t acct;
    int rc = a20_auth_lookup(root, name, &acct);
    if (rc != A20_AUTH_OK) {
        copy_str(err, err_cap, a20_auth_strerror(rc));
        return rc;
    }
    if (!!acct.locked == !!locked)
        return A20_AUTH_OK;

    char hash[A20_AUTH_HASH_LEN];
    if (locked) {
        if (acct.hash[0] == '!') {
            copy_str(hash, sizeof(hash), acct.hash);
        } else {
            int n = snprintf(hash, sizeof(hash), "!%s", acct.hash);
            if (n < 0 || (size_t)n >= sizeof(hash))
                return fail(err, err_cap, "shadow hash too long");
        }
    } else {
        if (acct.hash[0] != '!')
            return fail(err, err_cap, "account is not locked with '!'");
        const char *p = acct.hash + 1;
        if (!*p || *p == '*')
            return fail(err, err_cap, "account has no usable password");
        copy_str(hash, sizeof(hash), p);
    }
    time_t now = time(NULL);
    long today = (long)(now / 86400);
    long last = acct.last_change >= 0 ? acct.last_change : today;
    return shadow_set(root, &acct, hash, last, err, err_cap);
}

/* ---- id allocation --------------------------------------------------- */

static int uid_in_use(const char *root, uid_t uid)
{
    char *buf = NULL;
    size_t len = 0;
    if (read_db(root, "/etc/passwd", 0, &buf, &len) < 0)
        return 0;
    struct db_iter it;
    struct db_line line;
    iter_init(&it, buf, len);
    int used = 0;
    while (iter_next(&it, &line)) {
        struct field f[4];
        if (split_fields(&line, f, 4) < 3)
            continue;
        uid_t u;
        if (field_to_uid(&f[2], &u) == 0 && u == uid) {
            used = 1;
            break;
        }
    }
    free(buf);
    return used;
}

static int gid_used_by_passwd(const char *root, gid_t gid)
{
    char *buf = NULL;
    size_t len = 0;
    if (read_db(root, "/etc/passwd", 0, &buf, &len) < 0)
        return 0;
    struct db_iter it;
    struct db_line line;
    iter_init(&it, buf, len);
    int used = 0;
    while (iter_next(&it, &line)) {
        struct field f[4];
        if (split_fields(&line, f, 4) < 4)
            continue;
        gid_t g;
        if (field_to_gid(&f[3], &g) == 0 && g == gid) {
            used = 1;
            break;
        }
    }
    free(buf);
    return used;
}

static int allocate_id(const char *root, unsigned min, unsigned max, int group,
                       unsigned *out)
{
    if (min > max)
        return -ENOSPC;
    for (unsigned id = min; id <= max; id++) {
        if (id == 65534)
            continue;
        int used = group ? a20_auth_gid_exists(root, (gid_t)id)
                         : uid_in_use(root, (uid_t)id);
        if (!used) {
            *out = id;
            return 0;
        }
        if (id == 0xFFFFFFFFu)
            break;
    }
    return -ENOSPC;
}

static int group_has_members(const char *root, const char *gname)
{
    char *buf = NULL;
    size_t len = 0;
    if (read_db(root, "/etc/group", 0, &buf, &len) < 0)
        return 0;
    struct db_iter it;
    struct db_line line;
    iter_init(&it, buf, len);
    int members = 0;
    while (iter_next(&it, &line)) {
        struct field f[4];
        if (split_fields(&line, f, 4) < 4 || !field_is(&f[0], gname))
            continue;
        members = f[3].n != 0;
        break;
    }
    free(buf);
    return members;
}

static int group_name_by_gid(const char *root, gid_t gid, char *out, size_t cap)
{
    char *buf = NULL;
    size_t len = 0;
    if (read_db(root, "/etc/group", 0, &buf, &len) < 0)
        return -ENOENT;
    struct db_iter it;
    struct db_line line;
    iter_init(&it, buf, len);
    int found = 0;
    while (iter_next(&it, &line)) {
        struct field f[4];
        if (split_fields(&line, f, 4) < 3)
            continue;
        gid_t g;
        if (field_to_gid(&f[2], &g) == 0 && g == gid) {
            if (copy_field(out, cap, &f[0]) < 0)
                break;
            found = 1;
            break;
        }
    }
    free(buf);
    return found ? 0 : -ENOENT;
}

/* ---- group member editing -------------------------------------------- */

static int split_csv(const char *csv, char names[][A20_AUTH_NAME_LEN + 1],
                     size_t max, size_t *count)
{
    size_t n = 0;
    if (!csv)
        csv = "";
    const char *p = csv;
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        while (len && (*p == ' ' || *p == '\t')) { p++; len--; }
        if (len) {
            if (n >= max)
                return -E2BIG;
            if (len > A20_AUTH_NAME_LEN)
                return -EINVAL;
            memcpy(names[n], p, len);
            names[n][len] = '\0';
            if (!a20_auth_valid_name(names[n]))
                return -EINVAL;
            n++;
        }
        if (!comma)
            break;
        p = comma + 1;
    }
    *count = n;
    return 0;
}

static int csv_contains(const char *csv, size_t csv_len, const char *name)
{
    size_t nlen = strlen(name);
    const char *p = csv;
    const char *end = csv + csv_len;
    while (p < end) {
        const char *comma = memchr(p, ',', (size_t)(end - p));
        const char *e = comma ? comma : end;
        if ((size_t)(e - p) == nlen && memcmp(p, name, nlen) == 0)
            return 1;
        if (!comma)
            break;
        p = comma + 1;
    }
    return 0;
}

static int csv_add(char *csv, size_t cap, const char *name)
{
    size_t len = strlen(csv);
    size_t nlen = strlen(name);
    if (csv_contains(csv, len, name))
        return 0;
    if (len + (len ? 1 : 0) + nlen + 1 > cap)
        return -E2BIG;
    if (len)
        csv[len++] = ',';
    memcpy(csv + len, name, nlen);
    csv[len + nlen] = '\0';
    return 0;
}

static int csv_remove(char *csv, const char *name)
{
    size_t nlen = strlen(name);
    char *p = csv;
    while (*p) {
        char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len == nlen && memcmp(p, name, nlen) == 0) {
            if (comma)
                memmove(p, comma + 1, strlen(comma + 1) + 1);
            else if (p == csv)
                csv[0] = '\0';
            else
                p[-1] = '\0';
            return 0;
        }
        if (!comma)
            break;
        p = comma + 1;
    }
    return 0;
}

/* Rewrite /etc/group so the user's supplementary membership exactly matches
 * the requested list, or (append) is a superset of it. */
static int group_membership_update(const char *root, const char *user,
                                   const char *const *wanted, size_t nwanted,
                                   int append, char *err, size_t err_cap)
{
    char *buf = NULL;
    size_t len = 0;
    int rc = read_db(root, "/etc/group", 0, &buf, &len);
    if (rc < 0)
        return fail(err, err_cap, "cannot read /etc/group: %s", strerror(-rc));

    struct text_buf out = {0};
    struct db_iter it;
    struct db_line line;
    iter_init(&it, buf, len);
    while (iter_next(&it, &line)) {
        struct field f[8];
        int nf = split_fields(&line, f, 8);
        if (nf < 3) {
            if (tb_add(&out, line.p, line.n) < 0 || tb_add(&out, "\n", 1) < 0)
                goto too_large;
            continue;
        }
        char gname[A20_AUTH_NAME_LEN + 1];
        if (copy_field(gname, sizeof(gname), &f[0]) < 0) {
            if (tb_add(&out, line.p, line.n) < 0 || tb_add(&out, "\n", 1) < 0)
                goto too_large;
            continue;
        }
        int want = 0;
        for (size_t i = 0; i < nwanted; i++)
            if (strcmp(wanted[i], gname) == 0)
                want = 1;
        char members[2048];
        members[0] = '\0';
        if (nf > 3) {
            if (f[3].n >= sizeof(members)) {
                free(out.p);
                free(buf);
                return fail(err, err_cap, "group %s member list too long", gname);
            }
            memcpy(members, f[3].p, f[3].n);
            members[f[3].n] = '\0';
        }
        int has = csv_contains(members, strlen(members), user);
        if (append && has)
            want = 1;
        if (want && !has) {
            if (csv_add(members, sizeof(members), user) < 0) {
                free(out.p);
                free(buf);
                return fail(err, err_cap, "group %s member list too long", gname);
            }
            has = 1;
        } else if (!want && has) {
            csv_remove(members, user);
            has = 0;
        }
        if (!has && !want) {
            /* Preserve the original line verbatim when nothing changed. */
            int unchanged = 1;
            if (nf > 3) {
                const char *mstart = f[3].p;
                size_t mlen = f[3].n;
                char orig[2048];
                if (mlen < sizeof(orig)) {
                    memcpy(orig, mstart, mlen);
                    orig[mlen] = '\0';
                    if (strcmp(orig, members) != 0)
                        unchanged = 0;
                } else {
                    unchanged = 0;
                }
            } else if (members[0]) {
                unchanged = 0;
            }
            if (unchanged) {
                if (tb_add(&out, line.p, line.n) < 0 ||
                    tb_add(&out, "\n", 1) < 0)
                    goto too_large;
                continue;
            }
        }
        /* Rebuild: first three fields, new members, then any extra fields
         * (the standard group file has exactly four, but keeping the tail is
         * harmless and avoids dropping an extension field). */
        for (int i = 0; i < 3; i++) {
            if (tb_add(&out, f[i].p, f[i].n) < 0 || tb_add(&out, ":", 1) < 0)
                goto too_large;
        }
        if (tb_add_str(&out, members) < 0)
            goto too_large;
        for (int i = 4; i < nf; i++) {
            if (tb_add(&out, ":", 1) < 0 || tb_add(&out, f[i].p, f[i].n) < 0)
                goto too_large;
        }
        if (tb_add(&out, "\n", 1) < 0)
            goto too_large;
    }
    free(buf);
    rc = write_atomic_rel(root, "/etc/group", out.p ? out.p : "", out.len,
                          GROUP_MODE, geteuid() == 0, err, err_cap);
    free(out.p);
    return rc;
too_large:
    free(out.p);
    free(buf);
    return fail(err, err_cap, "group database too large");
}

int a20_auth_usermod_groups(const char *root, const char *name,
                            const char *groups, int append,
                            char *err, size_t err_cap)
{
    a20_account_t acct;
    int rc = a20_auth_lookup(root, name, &acct);
    if (rc != A20_AUTH_OK) {
        copy_str(err, err_cap, a20_auth_strerror(rc));
        return rc;
    }
    char names[A20_AUTH_MAX_GROUPS][A20_AUTH_NAME_LEN + 1];
    size_t n = 0;
    rc = split_csv(groups, names, A20_AUTH_MAX_GROUPS, &n);
    if (rc < 0)
        return fail(err, err_cap, "invalid supplementary group list");
    for (size_t i = 0; i < n; i++) {
        gid_t g;
        if (a20_auth_group_gid(root, names[i], &g) != A20_AUTH_OK)
            return fail(err, err_cap, "unknown group: %s", names[i]);
    }
    const char *wanted[A20_AUTH_MAX_GROUPS];
    for (size_t i = 0; i < n; i++)
        wanted[i] = names[i];
    return group_membership_update(root, name, wanted, n, append, err, err_cap);
}

/* ---- home directory helpers ------------------------------------------ */

static int copy_tree(const char *src, const char *dst, uid_t uid, gid_t gid,
                     int depth, int do_chown)
{
    if (depth > 16)
        return -ELOOP;
    DIR *d = opendir(src);
    if (!d)
        return errno == ENOENT ? 0 : -errno;
    struct dirent *de;
    int rc = 0;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        char sp[PATH_MAX], dp[PATH_MAX];
        if (snprintf(sp, sizeof(sp), "%s/%s", src, de->d_name) >=
                (int)sizeof(sp) ||
            snprintf(dp, sizeof(dp), "%s/%s", dst, de->d_name) >=
                (int)sizeof(dp)) {
            rc = -ENAMETOOLONG;
            break;
        }
        struct stat st;
        if (lstat(sp, &st) < 0) {
            rc = -errno;
            break;
        }
        if (S_ISDIR(st.st_mode)) {
            mode_t mode = (mode_t)(st.st_mode & 0777) | 0700;
            if (mkdir(dp, mode) < 0 && errno != EEXIST) {
                rc = -errno;
                break;
            }
            if (do_chown && chown(dp, uid, gid) < 0) {
                rc = -errno;
                break;
            }
            rc = copy_tree(sp, dp, uid, gid, depth + 1, do_chown);
            if (rc < 0)
                break;
        } else if (S_ISREG(st.st_mode)) {
            int sfd = open(sp, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            if (sfd < 0) {
                rc = -errno;
                break;
            }
            int dfd = open(dp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
                                    O_CLOEXEC, 0600);
            if (dfd < 0) {
                close(sfd);
                rc = -errno;
                break;
            }
            char copybuf[4096];
            for (;;) {
                ssize_t r = read(sfd, copybuf, sizeof(copybuf));
                if (r < 0) {
                    if (errno == EINTR)
                        continue;
                    rc = -errno;
                    break;
                }
                if (r == 0)
                    break;
                size_t off = 0;
                while (off < (size_t)r) {
                    ssize_t w = write(dfd, copybuf + off, (size_t)r - off);
                    if (w < 0) {
                        if (errno == EINTR)
                            continue;
                        rc = -errno;
                        break;
                    }
                    off += (size_t)w;
                }
                if (rc < 0)
                    break;
            }
            if (rc == 0) {
                mode_t mode = (mode_t)(st.st_mode & 0777) & ~06000;
                if (fchmod(dfd, mode) < 0)
                    rc = -errno;
                if (do_chown && fchown(dfd, uid, gid) < 0)
                    rc = -errno;
            }
            close(sfd);
            close(dfd);
            if (rc < 0)
                break;
        } else if (S_ISLNK(st.st_mode)) {
            char target[PATH_MAX];
            ssize_t n = readlink(sp, target, sizeof(target) - 1);
            if (n < 0) {
                rc = -errno;
                break;
            }
            target[n] = '\0';
            if (symlink(target, dp) < 0 && errno != EEXIST) {
                rc = -errno;
                break;
            }
        }
    }
    closedir(d);
    return rc;
}

static int home_exists(const char *root, const char *home)
{
    char path[PATH_MAX];
    if (path_join(root, home, path, sizeof(path)) < 0)
        return 0;
    struct stat st;
    return lstat(path, &st) == 0;
}

static int create_home(const char *root, const a20_account_t *acct,
                       const a20_auth_policy_t *policy,
                       char *err, size_t err_cap)
{
    char home[PATH_MAX], skel[PATH_MAX];
    if (path_join(root, acct->home, home, sizeof(home)) < 0 ||
        path_join(root, "/etc/skel", skel, sizeof(skel)) < 0)
        return fail(err, err_cap, "home path too long");
    if (mkdir(home, policy->home_mode) < 0) {
        if (errno == EEXIST) {
            struct stat st;
            if (lstat(home, &st) < 0 || !S_ISDIR(st.st_mode))
                return fail(err, err_cap, "home exists and is not a directory");
        } else {
            return fail(err, err_cap, "mkdir %s: %s", acct->home, strerror(errno));
        }
    }
    int do_chown = !(root && root[0] && geteuid() != 0);
    if (chmod(home, policy->home_mode) < 0)
        return fail(err, err_cap, "chmod %s: %s", acct->home, strerror(errno));
    if (do_chown && chown(home, acct->uid, acct->gid) < 0)
        return fail(err, err_cap, "chown %s: %s", acct->home, strerror(errno));
    int rc = copy_tree(skel, home, acct->uid, acct->gid, 0, do_chown);
    if (rc < 0)
        return fail(err, err_cap, "copy /etc/skel: %s", strerror(-rc));
    return A20_AUTH_OK;
}

static int rm_tree_cb(const char *path, const struct stat *st, int type,
                      struct FTW *ftw)
{
    (void)st;
    (void)ftw;
    if (type == FTW_DNR || type == FTW_NS)
        return -1;
    if (type == FTW_DP || type == FTW_D)
        return rmdir(path) == 0 ? 0 : -1;
    return unlink(path) == 0 ? 0 : -1;
}

static int safe_remove_home(const char *root, const a20_account_t *acct,
                            char *err, size_t err_cap)
{
    if (strncmp(acct->home, "/home/", 6) != 0 || acct->home[6] == '\0')
        return fail(err, err_cap, "refusing to delete home outside /home");
    if (strstr(acct->home, "/../") ||
        (strlen(acct->home) >= 3 &&
         strcmp(acct->home + strlen(acct->home) - 3, "/..") == 0))
        return fail(err, err_cap, "refusing to delete a home containing '..'");
    char path[PATH_MAX];
    if (path_join(root, acct->home, path, sizeof(path)) < 0)
        return fail(err, err_cap, "home path too long");
    struct stat st;
    if (lstat(path, &st) < 0) {
        if (errno == ENOENT)
            return A20_AUTH_OK;
        return fail(err, err_cap, "stat %s: %s", acct->home, strerror(errno));
    }
    int test_root = root && root[0] && geteuid() != 0;
    if (!S_ISDIR(st.st_mode) ||
        (st.st_uid != acct->uid && !(test_root && st.st_uid == geteuid())))
        return fail(err, err_cap,
                    "refusing to delete a home not owned by the account");
    if (nftw(path, rm_tree_cb, 16, FTW_PHYS | FTW_DEPTH | FTW_MOUNT) < 0)
        return fail(err, err_cap, "delete %s: %s", acct->home, strerror(errno));
    return A20_AUTH_OK;
}

/* ---- account creation/deletion --------------------------------------- */

static int clean_field(const char *s)
{
    if (!s)
        return 0;
    for (; *s; s++)
        if (*s == ':' || *s == '\n' || *s == '\r')
            return 0;
    return 1;
}

int a20_auth_useradd(const char *root, const char *name,
                     const a20_useradd_opts_t *opts,
                     char *err, size_t err_cap)
{
    a20_useradd_opts_t defaults;
    if (!opts) {
        memset(&defaults, 0, sizeof(defaults));
        defaults.create_home = 1;
        defaults.shell = "/bin/sh";
        opts = &defaults;
    }
    if (!a20_auth_valid_name(name))
        return fail(err, err_cap, "invalid account name");

    a20_account_t existing;
    int lr = a20_auth_lookup(root, name, &existing);
    if (lr == A20_AUTH_OK)
        return fail(err, err_cap, "account already exists: %s", name);
    if (lr != A20_AUTH_E_NO_ACCOUNT) {
        copy_str(err, err_cap, a20_auth_strerror(lr));
        return lr;
    }

    a20_auth_policy_t policy;
    if (a20_auth_policy_load(root, &policy) < 0)
        return fail(err, err_cap, "cannot load authentication policy");

    const char *gecos = opts->gecos ? opts->gecos : name;
    const char *home = opts->home;
    char default_home[A20_AUTH_FIELD_LEN];
    if (!home) {
        int hn = snprintf(default_home, sizeof(default_home), "/home/%s", name);
        if (hn < 0 || (size_t)hn >= sizeof(default_home))
            return fail(err, err_cap, "home path too long");
        home = default_home;
    }
    const char *shell = opts->shell ? opts->shell : "/bin/sh";
    if (strlen(gecos) >= A20_AUTH_FIELD_LEN || strlen(home) >= A20_AUTH_FIELD_LEN ||
        strlen(shell) >= A20_AUTH_FIELD_LEN ||
        !clean_field(gecos) || !clean_field(home) || !clean_field(shell) ||
        home[0] != '/' || shell[0] != '/')
        return fail(err, err_cap, "invalid account field");

    uid_t uid;
    if (opts->have_uid) {
        if (opts->uid == 0 || opts->uid == 65534 ||
            (opts->system_account ? opts->uid >= policy.uid_min
                                  : (opts->uid < policy.uid_min ||
                                     opts->uid > policy.uid_max)))
            return fail(err, err_cap, "uid out of range for this account class");
        if (uid_in_use(root, opts->uid))
            return fail(err, err_cap, "uid %u is already in use", opts->uid);
        uid = opts->uid;
    } else {
        unsigned min = opts->system_account ? 100 : policy.uid_min;
        unsigned max = opts->system_account
                           ? (policy.uid_min > 100 ? policy.uid_min - 1 : 999)
                           : policy.uid_max;
        unsigned v;
        if (allocate_id(root, min, max, 0, &v) < 0)
            return fail(err, err_cap, "no free uid in range");
        uid = (uid_t)v;
    }

    gid_t gid;
    int new_group = 0;
    if (opts->have_gid) {
        if (!a20_auth_gid_exists(root, opts->gid))
            return fail(err, err_cap, "group id %u does not exist", opts->gid);
        gid = opts->gid;
    } else {
        gid_t existing_gid;
        if (a20_auth_group_gid(root, name, &existing_gid) == A20_AUTH_OK) {
            gid = existing_gid;
        } else {
            unsigned min = opts->system_account ? 100 : policy.gid_min;
            unsigned max = opts->system_account
                               ? (policy.gid_min > 100 ? policy.gid_min - 1 : 999)
                               : policy.gid_max;
            unsigned v;
            if (allocate_id(root, min, max, 1, &v) < 0)
                return fail(err, err_cap, "no free gid in range");
            gid = (gid_t)v;
            new_group = 1;
        }
    }

    char passwd_line[512], shadow_line[A20_AUTH_HASH_LEN + 160];
    char group_line[A20_AUTH_NAME_LEN + 64];
    int pn = snprintf(passwd_line, sizeof(passwd_line),
                      "%s:x:%u:%u:%s:%s:%s", name, (unsigned)uid,
                      (unsigned)gid, gecos, home, shell);
    time_t now = time(NULL);
    long today = (long)(now / 86400);
    int sn = snprintf(shadow_line, sizeof(shadow_line),
                      "%s:!:%ld:0:99999:7:::", name, today);
    int gn = snprintf(group_line, sizeof(group_line), "%s:x:%u:",
                      name, (unsigned)gid);
    if (pn < 0 || (size_t)pn >= sizeof(passwd_line) ||
        sn < 0 || (size_t)sn >= sizeof(shadow_line) ||
        gn < 0 || (size_t)gn >= sizeof(group_line))
        return fail(err, err_cap, "account entry too long");

    /* Validate every requested supplementary group before the first write. */
    char names[A20_AUTH_MAX_GROUPS][A20_AUTH_NAME_LEN + 1];
    size_t ngroups = 0;
    if (opts->groups && split_csv(opts->groups, names, A20_AUTH_MAX_GROUPS,
                                  &ngroups) < 0)
        return fail(err, err_cap, "invalid supplementary group list");
    for (size_t i = 0; i < ngroups; i++) {
        gid_t g;
        if (a20_auth_group_gid(root, names[i], &g) != A20_AUTH_OK)
            return fail(err, err_cap, "unknown group: %s", names[i]);
    }

    int group_added = 0, shadow_added = 0, home_created = 0;
    if (new_group) {
        int rc = rewrite_db_line(root, "/etc/group", name, group_line, 0,
                                 GROUP_MODE, err, err_cap);
        if (rc < 0)
            return rc;
        group_added = 1;
    }
    int rc = rewrite_db_line(root, "/etc/shadow", name, shadow_line, 1,
                             SHADOW_MODE, err, err_cap);
    if (rc < 0)
        goto rollback;
    shadow_added = 1;

    if (opts->create_home && !home_exists(root, home)) {
        a20_account_t acct;
        memset(&acct, 0, sizeof(acct));
        copy_str(acct.name, sizeof(acct.name), name);
        acct.uid = uid;
        acct.gid = gid;
        copy_str(acct.home, sizeof(acct.home), home);
        rc = create_home(root, &acct, &policy, err, err_cap);
        if (rc < 0)
            goto rollback;
        home_created = 1;
    }

    rc = rewrite_db_line(root, "/etc/passwd", name, passwd_line, 0,
                         PASSWD_MODE, err, err_cap);
    if (rc < 0)
        goto rollback;

    if (ngroups) {
        const char *wanted[A20_AUTH_MAX_GROUPS];
        for (size_t i = 0; i < ngroups; i++)
            wanted[i] = names[i];
        rc = group_membership_update(root, name, wanted, ngroups, 1,
                                     err, err_cap);
        if (rc < 0) {
            /* The account exists but its group list did not apply.  Keep the
             * account (deleting it here would surprise the caller more) and
             * report the failure; the admin can re-run -aG. */
            return rc;
        }
    }
    return A20_AUTH_OK;

rollback:
    if (home_created) {
        a20_account_t acct;
        memset(&acct, 0, sizeof(acct));
        copy_str(acct.home, sizeof(acct.home), home);
        acct.uid = uid;
        char dummy[1];
        (void)safe_remove_home(root, &acct, dummy, sizeof(dummy));
    }
    if (shadow_added) {
        char dummy[1];
        (void)rewrite_db_line(root, "/etc/shadow", name, NULL, 1,
                              SHADOW_MODE, dummy, sizeof(dummy));
    }
    if (group_added) {
        char dummy[1];
        (void)rewrite_db_line(root, "/etc/group", name, NULL, 0,
                              GROUP_MODE, dummy, sizeof(dummy));
    }
    return rc;
}

int a20_auth_userdel(const char *root, const char *name, int remove_home,
                     char *err, size_t err_cap)
{
    a20_account_t acct;
    int rc = a20_auth_lookup(root, name, &acct);
    if (rc != A20_AUTH_OK) {
        copy_str(err, err_cap, a20_auth_strerror(rc));
        return rc;
    }
    if (acct.uid == 0 || strcmp(name, "root") == 0)
        return fail(err, err_cap, "refusing to delete the root account");
    if (getuid() == acct.uid || geteuid() == acct.uid)
        return fail(err, err_cap, "refusing to delete the current account");

    if (remove_home) {
        rc = safe_remove_home(root, &acct, err, err_cap);
        if (rc < 0)
            return rc;
    }

    rc = rewrite_db_line(root, "/etc/passwd", name, NULL, 0, PASSWD_MODE,
                         err, err_cap);
    if (rc < 0)
        return rc;
    rc = rewrite_db_line(root, "/etc/shadow", name, NULL, 1, SHADOW_MODE,
                         err, err_cap);
    if (rc < 0)
        return rc;

    rc = group_membership_update(root, name, NULL, 0, 0, err, err_cap);
    if (rc < 0)
        return rc;

    /* Remove the user-private group only when no other account uses the gid
     * as its primary group and no explicit member remains. */
    char gname[A20_AUTH_NAME_LEN + 1];
    if (group_name_by_gid(root, acct.gid, gname, sizeof(gname)) == 0 &&
        strcmp(gname, name) == 0 && !gid_used_by_passwd(root, acct.gid) &&
        !group_has_members(root, gname))
        rc = rewrite_db_line(root, "/etc/group", gname, NULL, 0, GROUP_MODE,
                             err, err_cap);
    return rc;
}

int a20_auth_usermod_fields(const char *root, const char *name,
                            const char *new_shell, const char *new_home,
                            char *err, size_t err_cap)
{
    a20_account_t acct;
    int rc = a20_auth_lookup(root, name, &acct);
    if (rc != A20_AUTH_OK) {
        copy_str(err, err_cap, a20_auth_strerror(rc));
        return rc;
    }
    const char *shell = acct.shell;
    const char *home = acct.home;
    if (new_shell) {
        if (new_shell[0] != '/' || strlen(new_shell) >= sizeof(acct.shell) || !clean_field(new_shell))
            return fail(err, err_cap, "invalid shell path");
        shell = new_shell;
    }
    if (new_home) {
        if (new_home[0] != '/' || strlen(new_home) >= sizeof(acct.home) || !clean_field(new_home))
            return fail(err, err_cap, "invalid home path");
        home = new_home;
    }
    char line[512];
    int n = snprintf(line, sizeof(line), "%s:x:%u:%u:%s:%s:%s",
                     acct.name, (unsigned)acct.uid, (unsigned)acct.gid,
                     acct.gecos, home, shell);
    if (n < 0 || (size_t)n >= sizeof(line))
        return fail(err, err_cap, "passwd entry too long");
    return rewrite_db_line(root, "/etc/passwd", name, line, 0, PASSWD_MODE,
                           err, err_cap);
}

int a20_auth_groupadd(const char *root, const char *name, gid_t gid,
                      int have_gid, char *err, size_t err_cap)
{
    if (!a20_auth_valid_name(name))
        return fail(err, err_cap, "invalid group name");
    gid_t existing;
    if (a20_auth_group_gid(root, name, &existing) == A20_AUTH_OK)
        return fail(err, err_cap, "group already exists: %s", name);

    a20_auth_policy_t policy;
    if (a20_auth_policy_load(root, &policy) < 0)
        return fail(err, err_cap, "cannot load authentication policy");
    if (have_gid) {
        /* An administrator may create a low-numbered system group explicitly;
         * only the reserved 0 and overflow id are refused. */
        if (gid == 0 || gid == 65534)
            return fail(err, err_cap, "gid out of range");
        if (a20_auth_gid_exists(root, gid))
            return fail(err, err_cap, "gid %u is already in use", gid);
    } else {
        unsigned v;
        if (allocate_id(root, policy.gid_min, policy.gid_max, 1, &v) < 0)
            return fail(err, err_cap, "no free gid in range");
        gid = (gid_t)v;
    }
    char line[A20_AUTH_NAME_LEN + 64];
    int n = snprintf(line, sizeof(line), "%s:x:%u:", name, (unsigned)gid);
    if (n < 0 || (size_t)n >= sizeof(line))
        return fail(err, err_cap, "group entry too long");
    return rewrite_db_line(root, "/etc/group", name, line, 0, GROUP_MODE,
                           err, err_cap);
}
