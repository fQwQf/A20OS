/*
 * Pure parser for /etc/a20/services.conf.
 *
 * Deliberately has no SDK, VFS or libc dependency so the host test can feed it
 * arbitrary bytes.  File access and the protected-ownership check live in
 * svcmgr_manifest.c.
 */
#include "svcmgr_manifest.h"

#define SEEN_PATH        (1u << 0)
#define SEEN_ARGS        (1u << 1)
#define SEEN_SLOT        (1u << 2)
#define SEEN_PING        (1u << 3)
#define SEEN_LINUX_ABI   (1u << 4)
#define SEEN_UID         (1u << 5)
#define SEEN_GID         (1u << 6)
#define SEEN_CAPS        (1u << 7)
#define SEEN_ALLOW_UID   (1u << 8)
#define SEEN_ALLOW_GID   (1u << 9)
#define SEEN_ALLOW_CAPS  (1u << 10)
#define SEEN_MAX_HANDLES (1u << 11)
#define SEEN_MAX_MEMORY  (1u << 12)
#define SEEN_MAX_NPROC   (1u << 13)
#define SEEN_MAX_VMO_PAGES (1u << 14)
#define SEEN_CPU_QUOTA   (1u << 15)
#define SEEN_CPU_PERIOD  (1u << 16)

#define LINE_MAX 256u
#define TOKEN_MAX 48u
#define GROUP_NAME_MAX 64u

static int span_eq(const char *s, uint32_t len, const char *lit)
{
    uint32_t i = 0;
    while (i < len && lit[i] && s[i] == lit[i])
        i++;
    return i == len && lit[i] == '\0';
}

static void err_set(char *err, uint32_t cap, uint32_t line, const char *msg)
{
    if (!err || cap < 2)
        return;

    uint32_t n = 0;
    static const char prefix[] = "line ";
    for (uint32_t i = 0; i < sizeof(prefix) - 1 && n + 1 < cap; i++)
        err[n++] = prefix[i];

    char digits[10];
    uint32_t nd = 0;
    if (!line)
        digits[nd++] = '0';
    while (line) {
        digits[nd++] = (char)('0' + line % 10);
        line /= 10;
    }
    while (nd && n + 1 < cap)
        err[n++] = digits[--nd];

    if (n + 1 < cap)
        err[n++] = ':';
    if (n + 1 < cap)
        err[n++] = ' ';

    for (uint32_t i = 0; msg[i] && n + 1 < cap; i++)
        err[n++] = msg[i];
    err[n] = '\0';
}

static void err_group(char *err, uint32_t cap, uint32_t line,
                      const char *name, uint32_t name_len)
{
    if (!err || cap < 2)
        return;
    char msg[GROUP_NAME_MAX + 32];
    uint32_t n = 0;
    static const char prefix[] = "unknown group '";
    for (uint32_t i = 0; i < sizeof(prefix) - 1 && n + 1 < sizeof(msg); i++)
        msg[n++] = prefix[i];
    for (uint32_t i = 0; i < name_len && n + 1 < sizeof(msg); i++)
        msg[n++] = name[i];
    if (n + 2 < sizeof(msg)) {
        msg[n++] = '\'';
    }
    msg[n] = '\0';
    err_set(err, cap, line, msg);
}

static const char *trim_left(const char *p, const char *end)
{
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r'))
        p++;
    return p;
}

static const char *trim_right(const char *p, const char *end)
{
    while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r'))
        end--;
    return end;
}

static int copy_span(char *dst, uint32_t cap, const char *src, uint32_t len)
{
    if (len + 1 > cap)
        return -1;
    for (uint32_t i = 0; i < len; i++)
        dst[i] = src[i];
    dst[len] = '\0';
    return 0;
}

static int all_digits(const char *s, uint32_t len)
{
    if (!len)
        return 0;
    for (uint32_t i = 0; i < len; i++)
        if (s[i] < '0' || s[i] > '9')
            return 0;
    return 1;
}

static int parse_u32_span(const char *s, uint32_t len, uint32_t *out)
{
    if (!all_digits(s, len))
        return -1;
    uint32_t value = 0;
    for (uint32_t i = 0; i < len; i++) {
        uint32_t digit = (uint32_t)(s[i] - '0');
        if (value > (0xFFFFFFFFu - digit) / 10)
            return -1;
        value = value * 10 + digit;
    }
    *out = value;
    return 0;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int parse_hex_span(const char *s, uint32_t len, uint64_t *out)
{
    if (len < 3 || s[0] != '0' || (s[1] != 'x' && s[1] != 'X'))
        return -1;
    uint64_t value = 0;
    for (uint32_t i = 2; i < len; i++) {
        int digit = hex_digit(s[i]);
        if (digit < 0)
            return -1;
        if (value > (UINT64_MAX - (uint64_t)digit) / 16)
            return -1;
        value = value * 16 + (uint64_t)digit;
    }
    *out = value;
    return 0;
}

/*
 * Expand the two supported manifest variables.  Unknown %TOKEN% forms are
 * rejected instead of copied literally so a typo cannot silently produce an
 * unintended image path.
 */
static int expand_value(const char *src, uint32_t len, char *dst, uint32_t cap,
                        const char *arch_tag, uint32_t ufsd_blk,
                        char *bad, uint32_t bad_cap)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < len;) {
        if (src[i] != '%') {
            if (n + 1 >= cap)
                return -1;
            dst[n++] = src[i++];
            continue;
        }
        uint32_t close = i + 1;
        while (close < len && src[close] != '%')
            close++;
        if (close >= len)
            return -1;
        const char *token = src + i + 1;
        uint32_t token_len = close - i - 1;

        const char *value = (const char *)0;
        char decimal[12];
        if (span_eq(token, token_len, "ARCH")) {
            value = arch_tag ? arch_tag : "";
        } else if (span_eq(token, token_len, "A20_UFSD_BLK")) {
            uint32_t v = ufsd_blk;
            uint32_t nd = 0;
            char rev[10];
            if (!v)
                rev[nd++] = '0';
            while (v) {
                rev[nd++] = (char)('0' + v % 10);
                v /= 10;
            }
            for (uint32_t k = 0; k < nd; k++)
                decimal[k] = rev[nd - 1 - k];
            decimal[nd] = '\0';
            value = decimal;
        } else {
            if (bad && bad_cap > 1) {
                uint32_t m = 0;
                for (; m < token_len && m + 1 < bad_cap; m++)
                    bad[m] = token[m];
                bad[m] = '\0';
            }
            return -1;
        }

        for (uint32_t k = 0; value[k]; k++) {
            if (n + 1 >= cap)
                return -1;
            dst[n++] = value[k];
        }
        i = close + 1;
    }
    dst[n] = '\0';
    return 0;
}

static const struct {
    const char *name;
    uint8_t bit;
} g_cap_names[] = {
    {"CAP_CHOWN", 0},
    {"CAP_DAC_OVERRIDE", 1},
    {"CAP_DAC_READ_SEARCH", 2},
    {"CAP_FOWNER", 3},
    {"CAP_FSETID", 4},
    {"CAP_KILL", 5},
    {"CAP_SETGID", 6},
    {"CAP_SETUID", 7},
    {"CAP_SETPCAP", 8},
    {"CAP_LINUX_IMMUTABLE", 9},
    {"CAP_NET_BIND_SERVICE", 10},
    {"CAP_NET_BROADCAST", 11},
    {"CAP_NET_ADMIN", 12},
    {"CAP_NET_RAW", 13},
    {"CAP_IPC_LOCK", 14},
    {"CAP_IPC_OWNER", 15},
    {"CAP_SYS_MODULE", 16},
    {"CAP_SYS_RAWIO", 17},
    {"CAP_SYS_CHROOT", 18},
    {"CAP_SYS_PTRACE", 19},
    {"CAP_SYS_PACCT", 20},
    {"CAP_SYS_ADMIN", 21},
    {"CAP_SYS_BOOT", 22},
    {"CAP_SYS_NICE", 23},
    {"CAP_SYS_RESOURCE", 24},
    {"CAP_SYS_TIME", 25},
    {"CAP_SYS_TTY_CONFIG", 26},
    {"CAP_MKNOD", 27},
    {"CAP_LEASE", 28},
    {"CAP_AUDIT_WRITE", 29},
    {"CAP_AUDIT_CONTROL", 30},
    {"CAP_SETFCAP", 31},
    {"CAP_MAC_OVERRIDE", 32},
    {"CAP_MAC_ADMIN", 33},
    {"CAP_SYSLOG", 34},
    {"CAP_WAKE_ALARM", 35},
    {"CAP_BLOCK_SUSPEND", 36},
    {"CAP_AUDIT_READ", 37},
    {"CAP_PERFMON", 38},
    {"CAP_BPF", 39},
    {"CAP_CHECKPOINT_RESTORE", 40},
};

static int parse_cap_mask(const char *s, uint32_t len, uint64_t *out)
{
    uint64_t mask = 0;
    uint32_t i = 0;
    while (i < len) {
        while (i < len && (s[i] == ' ' || s[i] == '\t' || s[i] == ','))
            i++;
        if (i >= len)
            break;
        uint32_t start = i;
        while (i < len && s[i] != ' ' && s[i] != '\t' && s[i] != ',')
            i++;
        uint32_t token_len = i - start;
        if (token_len >= TOKEN_MAX)
            return -1;
        const char *token = s + start;

        if (span_eq(token, token_len, "none"))
            continue;
        if (token_len > 2 && (token[0] == '0') &&
            (token[1] == 'x' || token[1] == 'X')) {
            uint64_t value = 0;
            if (parse_hex_span(token, token_len, &value))
                return -1;
            if (value & ~SVCMGR_MANIFEST_CAP_VALID)
                return -1;
            mask |= value;
            continue;
        }
        if (all_digits(token, token_len)) {
            uint32_t value = 0;
            if (parse_u32_span(token, token_len, &value))
                return -1;
            if ((uint64_t)value & ~SVCMGR_MANIFEST_CAP_VALID)
                return -1;
            mask |= value;
            continue;
        }

        int found = 0;
        for (uint32_t c = 0; c < sizeof(g_cap_names) / sizeof(g_cap_names[0]); c++) {
            if (span_eq(token, token_len, g_cap_names[c].name)) {
                mask |= 1ULL << g_cap_names[c].bit;
                found = 1;
                break;
            }
        }
        if (!found)
            return -1;
    }
    *out = mask;
    return 0;
}

static int parse_bool_span(const char *s, uint32_t len, uint8_t *out)
{
    if (span_eq(s, len, "1") || span_eq(s, len, "true") ||
        span_eq(s, len, "yes")) {
        *out = 1;
        return 0;
    }
    if (span_eq(s, len, "0") || span_eq(s, len, "false") ||
        span_eq(s, len, "no")) {
        *out = 0;
        return 0;
    }
    return -1;
}

static int parse_ping_span(const char *s, uint32_t len, uint8_t *out)
{
    if (span_eq(s, len, "echo")) {
        *out = SVCMGR_MANIFEST_PING_ECHO;
        return 0;
    }
    if (span_eq(s, len, "time")) {
        *out = SVCMGR_MANIFEST_PING_TIME;
        return 0;
    }
    if (span_eq(s, len, "none")) {
        *out = SVCMGR_MANIFEST_PING_NONE;
        return 0;
    }
    return -1;
}

static int parse_slot_span(const char *s, uint32_t len, uint32_t *out)
{
    if (span_eq(s, len, "service")) {
        *out = SVCMGR_MANIFEST_SLOT_SERVICE;
        return 0;
    }
    if (span_eq(s, len, "rtcd")) {
        *out = SVCMGR_MANIFEST_SLOT_RTCD;
        return 0;
    }
    return parse_u32_span(s, len, out);
}

static int parse_gid_span(const char *s, uint32_t len,
                          svcmgr_group_lookup_fn lookup, void *ctx,
                          uint32_t *out)
{
    if (all_digits(s, len)) {
        uint32_t value = 0;
        if (parse_u32_span(s, len, &value))
            return -1;
        if (value == SVCMGR_MANIFEST_ANY_GID)
            return -1;
        *out = value;
        return 0;
    }
    if (!lookup || !len || len >= GROUP_NAME_MAX)
        return -1;
    char name[GROUP_NAME_MAX];
    if (copy_span(name, sizeof(name), s, len))
        return -1;
    return lookup(ctx, name, out) == 0 ? 0 : -1;
}

static int finalize_entry(const svcmgr_manifest_entry_t *cur, uint32_t seen,
                          uint32_t line, char *err, uint32_t err_cap)
{
    if (!(seen & SEEN_PATH)) {
        err_set(err, err_cap, line, "service has no path");
        return -1;
    }
    if (!(seen & SEEN_PING)) {
        err_set(err, err_cap, line, "service has no ping policy");
        return -1;
    }
    if (!(seen & SEEN_UID) || !(seen & SEEN_GID) || !(seen & SEEN_CAPS)) {
        err_set(err, err_cap, line,
                "service must state uid, gid and caps explicitly");
        return -1;
    }
    if (!(seen & SEEN_ALLOW_UID) || !(seen & SEEN_ALLOW_GID)) {
        err_set(err, err_cap, line,
                "service must state allow_uid and allow_gid explicitly");
        return -1;
    }
    if (cur->path[0] != '/') {
        err_set(err, err_cap, line, "path must be absolute");
        return -1;
    }
    if (cur->linux_abi) {
        if (cur->ping_kind != SVCMGR_MANIFEST_PING_NONE) {
            err_set(err, err_cap, line,
                    "Linux-ABI services cannot use a Native health channel");
            return -1;
        }
        /* spawn_linux inherits the supervisor's credentials.  Refuse a
         * manifest that claims a principal the implementation cannot apply. */
        if (cur->uid != 0 || cur->gid != 0 || cur->caps != 0) {
            err_set(err, err_cap, line,
                    "Linux-ABI services must inherit uid 0/gid 0 with no caps");
            return -1;
        }
    } else {
        if (!(seen & SEEN_SLOT)) {
            err_set(err, err_cap, line,
                    "Native service has no endpoint_slot");
            return -1;
        }
        if (!cur->endpoint_slot) {
            err_set(err, err_cap, line, "endpoint_slot must not be zero");
            return -1;
        }
    }
    if (cur->linux_abi && cur->max_handles) {
        err_set(err, err_cap, line,
                "Linux-ABI services cannot use a Native handle quota");
        return -1;
    }
    if (cur->linux_abi && cur->max_memory_mb) {
        err_set(err, err_cap, line,
                "Linux-ABI services cannot use a Native memory quota");
        return -1;
    }
    if (cur->linux_abi && cur->max_nproc) {
        err_set(err, err_cap, line,
                "Linux-ABI services cannot use a Native process quota");
        return -1;
    }
    if (cur->linux_abi && cur->max_vmo_pages) {
        err_set(err, err_cap, line,
                "Linux-ABI services cannot use a Native VMO page quota");
        return -1;
    }
    if (cur->linux_abi && (cur->cpu_quota_us || cur->cpu_period_us)) {
        err_set(err, err_cap, line,
                "Linux-ABI services cannot use a Native CPU bandwidth quota");
        return -1;
    }
    if (cur->cpu_period_us && !cur->cpu_quota_us) {
        err_set(err, err_cap, line,
                "cpu_period_us requires cpu_quota_us");
        return -1;
    }
    if (cur->caps & ~SVCMGR_MANIFEST_CAP_VALID) {
        err_set(err, err_cap, line, "caps exceed the Native capability space");
        return -1;
    }
    if (cur->allowed_caps & ~SVCMGR_MANIFEST_CAP_VALID) {
        err_set(err, err_cap, line,
                "allow_caps exceed the Native capability space");
        return -1;
    }
    return 0;
}

static int parse_line(const char *line, uint32_t len, uint32_t lineno,
                      svcmgr_manifest_entry_t *cur, uint32_t *seen,
                      int *in_section, uint32_t *count,
                      svcmgr_manifest_entry_t *entries, uint32_t capacity,
                      const char *arch_tag,
                      svcmgr_group_lookup_fn lookup, void *group_ctx,
                      uint32_t ufsd_blk, char *err, uint32_t err_cap)
{
    const char *start = line;
    const char *end = line + len;
    start = trim_left(start, end);
    end = trim_right(start, end);

    if (start >= end)
        return 0;

    if (*start == '[') {
        if (end[-1] != ']') {
            err_set(err, err_cap, lineno, "unterminated section header");
            return -1;
        }
        const char *body = start + 1;
        const char *body_end = end - 1;
        body = trim_left(body, body_end);
        body_end = trim_right(body, body_end);
        static const char prefix[] = "service";
        if ((uint32_t)(body_end - body) <= sizeof(prefix) - 1 ||
            !span_eq(body, sizeof(prefix) - 1, prefix) ||
            (body[sizeof(prefix) - 1] != ' ' &&
             body[sizeof(prefix) - 1] != '\t')) {
            err_set(err, err_cap, lineno,
                    "section must be [service NAME]");
            return -1;
        }
        body = trim_left(body + sizeof(prefix) - 1, body_end);
        if (body >= body_end || (uint32_t)(body_end - body) >=
                                    SVCMGR_MANIFEST_NAME_MAX) {
            err_set(err, err_cap, lineno, "service name is missing or too long");
            return -1;
        }
        for (uint32_t i = 0; i < *count; i++) {
            uint32_t n = 0;
            while (n < (uint32_t)(body_end - body) &&
                   entries[i].name[n] && entries[i].name[n] == body[n])
                n++;
            if (n == (uint32_t)(body_end - body) && !entries[i].name[n]) {
                err_set(err, err_cap, lineno, "duplicate service name");
                return -1;
            }
        }
        if (*count >= capacity) {
            err_set(err, err_cap, lineno, "too many services");
            return -1;
        }

        for (uint32_t i = 0; i < sizeof(*entries); i++)
            ((uint8_t *)entries)[*count * sizeof(*entries) + i] = 0;
        svcmgr_manifest_entry_t *next = &entries[*count];
        if (copy_span(next->name, sizeof(next->name), body,
                      (uint32_t)(body_end - body)))
            return -1;
        *cur = *next;
        *seen = 0;
        *in_section = 1;
        return 0;
    }

    if (!*in_section) {
        err_set(err, err_cap, lineno, "key/value outside a service section");
        return -1;
    }

    const char *eq = start;
    while (eq < end && *eq != '=')
        eq++;
    if (eq >= end) {
        err_set(err, err_cap, lineno, "expected key = value");
        return -1;
    }
    const char *key = start;
    const char *key_end = trim_right(key, eq);
    while (key < key_end && (*key == ' ' || *key == '\t'))
        key++;
    const char *value = trim_left(eq + 1, end);
    const char *value_end = trim_right(value, end);
    if (key >= key_end) {
        err_set(err, err_cap, lineno, "empty key");
        return -1;
    }
    uint32_t key_len = (uint32_t)(key_end - key);
    uint32_t value_len = (uint32_t)(value_end - value);

    char bad_token[TOKEN_MAX];
    bad_token[0] = '\0';

#define KEY_IS(lit) span_eq(key, key_len, lit)
#define REJECT_DUP(flag)                                                     \
    do {                                                                     \
        if (*seen & (flag)) {                                                \
            err_set(err, err_cap, lineno, "duplicate key");                  \
            return -1;                                                       \
        }                                                                    \
        *seen |= (flag);                                                     \
    } while (0)

    if (KEY_IS("path")) {
        REJECT_DUP(SEEN_PATH);
        if (!value_len ||
            expand_value(value, value_len, cur->path, sizeof(cur->path),
                         arch_tag, ufsd_blk, bad_token,
                         sizeof(bad_token))) {
            err_set(err, err_cap, lineno,
                    bad_token[0] ? "unknown expansion token" : "invalid path");
            return -1;
        }
    } else if (KEY_IS("args")) {
        REJECT_DUP(SEEN_ARGS);
        if (expand_value(value, value_len, cur->args, sizeof(cur->args),
                         arch_tag, ufsd_blk, bad_token,
                         sizeof(bad_token))) {
            err_set(err, err_cap, lineno,
                    bad_token[0] ? "unknown expansion token" : "args too long");
            return -1;
        }
    } else if (KEY_IS("endpoint_slot")) {
        REJECT_DUP(SEEN_SLOT);
        if (parse_slot_span(value, value_len, &cur->endpoint_slot)) {
            err_set(err, err_cap, lineno, "invalid endpoint_slot");
            return -1;
        }
    } else if (KEY_IS("ping")) {
        REJECT_DUP(SEEN_PING);
        if (parse_ping_span(value, value_len, &cur->ping_kind)) {
            err_set(err, err_cap, lineno, "ping must be echo, time or none");
            return -1;
        }
    } else if (KEY_IS("linux_abi")) {
        REJECT_DUP(SEEN_LINUX_ABI);
        if (parse_bool_span(value, value_len, &cur->linux_abi)) {
            err_set(err, err_cap, lineno, "linux_abi must be 0 or 1");
            return -1;
        }
    } else if (KEY_IS("uid")) {
        REJECT_DUP(SEEN_UID);
        if (parse_u32_span(value, value_len, &cur->uid) ||
            cur->uid == SVCMGR_MANIFEST_ANY_UID) {
            err_set(err, err_cap, lineno, "invalid uid");
            return -1;
        }
    } else if (KEY_IS("gid")) {
        REJECT_DUP(SEEN_GID);
        if (parse_gid_span(value, value_len, lookup, group_ctx, &cur->gid)) {
            if (all_digits(value, value_len))
                err_set(err, err_cap, lineno, "invalid gid");
            else
                err_group(err, err_cap, lineno, value, value_len);
            return -1;
        }
    } else if (KEY_IS("caps")) {
        REJECT_DUP(SEEN_CAPS);
        if (parse_cap_mask(value, value_len, &cur->caps)) {
            err_set(err, err_cap, lineno, "invalid capability list");
            return -1;
        }
    } else if (KEY_IS("allow_uid")) {
        REJECT_DUP(SEEN_ALLOW_UID);
        if (span_eq(value, value_len, "any")) {
            cur->allowed_uid = SVCMGR_MANIFEST_ANY_UID;
        } else if (parse_u32_span(value, value_len, &cur->allowed_uid) ||
                   cur->allowed_uid == SVCMGR_MANIFEST_ANY_UID) {
            err_set(err, err_cap, lineno, "allow_uid must be any or a uid");
            return -1;
        }
    } else if (KEY_IS("allow_gid")) {
        REJECT_DUP(SEEN_ALLOW_GID);
        if (span_eq(value, value_len, "any")) {
            cur->allowed_gid = SVCMGR_MANIFEST_ANY_GID;
        } else if (parse_gid_span(value, value_len, lookup, group_ctx,
                                  &cur->allowed_gid)) {
            if (all_digits(value, value_len))
                err_set(err, err_cap, lineno, "invalid allow_gid");
            else
                err_group(err, err_cap, lineno, value, value_len);
            return -1;
        }
    } else if (KEY_IS("allow_caps")) {
        REJECT_DUP(SEEN_ALLOW_CAPS);
        if (parse_cap_mask(value, value_len, &cur->allowed_caps)) {
            err_set(err, err_cap, lineno, "invalid allow_caps list");
            return -1;
        }
    } else if (KEY_IS("max_handles")) {
        REJECT_DUP(SEEN_MAX_HANDLES);
        if (parse_u32_span(value, value_len, &cur->max_handles) ||
            !cur->max_handles ||
            cur->max_handles > SVCMGR_MANIFEST_HANDLES_MAX) {
            err_set(err, err_cap, lineno, "invalid max_handles");
            return -1;
        }
    } else if (KEY_IS("max_memory_mb")) {
        REJECT_DUP(SEEN_MAX_MEMORY);
        if (parse_u32_span(value, value_len, &cur->max_memory_mb) ||
            !cur->max_memory_mb ||
            cur->max_memory_mb > SVCMGR_MANIFEST_MEMORY_MAX_MB) {
            err_set(err, err_cap, lineno, "invalid max_memory_mb");
            return -1;
        }
    } else if (KEY_IS("max_nproc")) {
        REJECT_DUP(SEEN_MAX_NPROC);
        if (parse_u32_span(value, value_len, &cur->max_nproc) ||
            !cur->max_nproc ||
            cur->max_nproc > SVCMGR_MANIFEST_NPROC_MAX) {
            err_set(err, err_cap, lineno, "invalid max_nproc");
            return -1;
        }
    } else if (KEY_IS("max_vmo_pages")) {
        REJECT_DUP(SEEN_MAX_VMO_PAGES);
        if (parse_u32_span(value, value_len, &cur->max_vmo_pages) ||
            !cur->max_vmo_pages ||
            cur->max_vmo_pages > SVCMGR_MANIFEST_VMO_PAGES_MAX) {
            err_set(err, err_cap, lineno, "invalid max_vmo_pages");
            return -1;
        }
    } else if (KEY_IS("cpu_quota_us")) {
        REJECT_DUP(SEEN_CPU_QUOTA);
        if (parse_u32_span(value, value_len, &cur->cpu_quota_us) ||
            !cur->cpu_quota_us ||
            cur->cpu_quota_us > SVCMGR_MANIFEST_CPU_QUOTA_US_MAX) {
            err_set(err, err_cap, lineno, "invalid cpu_quota_us");
            return -1;
        }
    } else if (KEY_IS("cpu_period_us")) {
        REJECT_DUP(SEEN_CPU_PERIOD);
        if (parse_u32_span(value, value_len, &cur->cpu_period_us) ||
            cur->cpu_period_us < SVCMGR_MANIFEST_CPU_PERIOD_US_MIN ||
            cur->cpu_period_us > SVCMGR_MANIFEST_CPU_PERIOD_US_MAX) {
            err_set(err, err_cap, lineno, "invalid cpu_period_us");
            return -1;
        }
    } else {
        err_set(err, err_cap, lineno, "unknown key");
        return -1;
    }

#undef KEY_IS
#undef REJECT_DUP
    return 0;
}

int svcmgr_group_text_lookup(const char *text, uint32_t text_len,
                             const char *name, uint32_t *out_gid)
{
    if (!text || !name || !out_gid)
        return -1;
    uint32_t name_len = 0;
    while (name[name_len])
        name_len++;

    uint32_t pos = 0;
    while (pos < text_len) {
        uint32_t start = pos;
        while (pos < text_len && text[pos] != '\n')
            pos++;
        uint32_t end = pos;
        if (pos < text_len)
            pos++;
        if (start == end || text[start] == '#')
            continue;

        /* name:password:gid:members — the gid is the third field. */
        uint32_t field = start;
        while (field < end && text[field] != ':')
            field++;
        if (field == end || field - start != name_len)
            continue;
        uint32_t i = 0;
        while (i < name_len && text[start + i] == name[i])
            i++;
        if (i != name_len)
            continue;

        uint32_t passwd_end = field + 1;
        while (passwd_end < end && text[passwd_end] != ':')
            passwd_end++;
        if (passwd_end == end)
            continue;
        uint32_t gid_start = passwd_end + 1;
        uint32_t gid_end = gid_start;
        while (gid_end < end && text[gid_end] != ':')
            gid_end++;
        if (gid_start == gid_end)
            continue;

        uint32_t gid = 0;
        int digits = 0;
        for (uint32_t k = gid_start; k < gid_end; k++) {
            if (text[k] < '0' || text[k] > '9')
                return -1;
            if (gid > (0xFFFFFFFFu - (uint32_t)(text[k] - '0')) / 10)
                return -1;
            gid = gid * 10 + (uint32_t)(text[k] - '0');
            digits = 1;
        }
        if (!digits || gid == SVCMGR_MANIFEST_ANY_GID)
            return -1;
        *out_gid = gid;
        return 0;
    }
    return -1;
}

int svcmgr_manifest_parse(const char *text, uint32_t text_len,
                          const char *arch_tag,
                          svcmgr_group_lookup_fn group_lookup,
                          void *group_ctx, uint32_t ufsd_blk,
                          svcmgr_manifest_entry_t *entries,
                          uint32_t capacity, uint32_t *out_count,
                          char *err, uint32_t err_cap)
{
    if (!text || !entries || !out_count || !capacity) {
        err_set(err, err_cap, 0, "missing parser argument");
        return -1;
    }
    if (err && err_cap)
        err[0] = '\0';
    *out_count = 0;

    svcmgr_manifest_entry_t cur;
    for (uint32_t i = 0; i < sizeof(cur); i++)
        ((uint8_t *)&cur)[i] = 0;
    uint32_t seen = 0;
    int in_section = 0;
    uint32_t section_line = 0;
    uint32_t count = 0;
    uint32_t lineno = 1;
    uint32_t pos = 0;

    while (pos <= text_len) {
        uint32_t line_start = pos;
        while (pos < text_len && text[pos] != '\n')
            pos++;
        uint32_t line_end = pos;
        if (pos < text_len)
            pos++;

        uint32_t len = line_end - line_start;
        /* Strip comments; the manifest grammar has no quoted '#'. */
        for (uint32_t i = 0; i < len; i++) {
            if (text[line_start + i] == '#') {
                len = i;
                break;
            }
        }
        if (len >= LINE_MAX) {
            err_set(err, err_cap, lineno, "line too long");
            return -1;
        }
        char line[LINE_MAX];
        for (uint32_t i = 0; i < len; i++)
            line[i] = text[line_start + i];
        line[len] = '\0';

        const char *trimmed = line;
        const char *trimmed_end = line + len;
        trimmed = trim_left(trimmed, trimmed_end);
        trimmed_end = trim_right(trimmed, trimmed_end);

        if (trimmed < trimmed_end && *trimmed == '[' && in_section) {
            if (finalize_entry(&cur, seen, section_line, err, err_cap))
                return -1;
            if (count < capacity)
                entries[count] = cur;
            count++;
            in_section = 0;
        }

        if (trimmed < trimmed_end && *trimmed == '[')
            section_line = lineno;

        if (parse_line(line, len, lineno, &cur, &seen, &in_section, &count,
                       entries, capacity, arch_tag, group_lookup, group_ctx,
                       ufsd_blk, err, err_cap))
            return -1;

        if (pos > text_len)
            break;
        if (line_end == text_len)
            break;
        lineno++;
    }

    if (in_section) {
        if (finalize_entry(&cur, seen, section_line, err, err_cap))
            return -1;
        if (count < capacity)
            entries[count] = cur;
        count++;
    }
    if (count > capacity) {
        err_set(err, err_cap, 0, "too many services");
        return -1;
    }
    *out_count = count;
    return 0;
}
