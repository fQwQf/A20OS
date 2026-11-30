/*
 * VFS-backed loader for the service manifest.
 *
 * The policy itself lives in /etc/a20/services.conf, owned by root and not
 * writable by group or other.  This file intentionally contains no service
 * definitions: a missing or malformed manifest is a startup failure, never a
 * silent fallback to compiled-in identities.
 */
#include "liba20rt/a20_sdk.h"
#include "liba20rt/a20_arch.h"
#include "svcmgr_manifest.h"

#define MANIFEST_TEXT_MAX 8192u
#define GROUP_TEXT_MAX   16384u

#define MODE_TYPE_MASK 0170000u
#define MODE_REGULAR   0100000u

static char g_manifest_text[MANIFEST_TEXT_MAX];
static char g_group_text[GROUP_TEXT_MAX];

static void loader_err(char *err, uint32_t cap, const char *msg,
                       const char *detail)
{
    if (!err || cap < 2)
        return;
    uint32_t n = 0;
    for (uint32_t i = 0; msg[i] && n + 1 < cap; i++)
        err[n++] = msg[i];
    if (detail) {
        if (n + 1 < cap)
            err[n++] = ' ';
        for (uint32_t i = 0; detail[i] && n + 1 < cap; i++)
            err[n++] = detail[i];
    }
    err[n] = '\0';
}

static int read_protected_file(const char *path, char *buf, uint32_t cap,
                               uint32_t *out_len, char *err, uint32_t err_cap)
{
    if (out_len)
        *out_len = 0;

    a20_path_open_args_t oa;
    a20_memset(&oa, 0, sizeof(oa));
    oa.size = sizeof(oa);
    oa.version = 1;
    oa.dir = A20_HANDLE_NULL;
    oa.path = (uint64_t)(uintptr_t)path;
    oa.path_len = (uint32_t)a20_strlen(path);
    oa.rights = A20_RIGHT_READ | A20_RIGHT_STAT;
    oa.flags = A20_PATH_OPEN_RDONLY;
    oa.out_handle = A20_HANDLE_NULL;
    a20_status_t st = a20_path_open(&oa);
    if (a20_status_is_err(st)) {
        loader_err(err, err_cap, "cannot open", path);
        return -1;
    }

    a20_stat_t info;
    a20_memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    info.version = 1;
    st = a20_hdl_stat(oa.out_handle, &info);
    if (a20_status_is_err(st)) {
        a20_hdl_close(oa.out_handle);
        loader_err(err, err_cap, "cannot stat", path);
        return -1;
    }
    if ((info.mode & MODE_TYPE_MASK) != MODE_REGULAR ||
        info.uid != 0 || (info.mode & 0022u) != 0) {
        a20_hdl_close(oa.out_handle);
        loader_err(err, err_cap,
                   "must be a root-owned regular file without group/other write:",
                   path);
        return -1;
    }
    if (info.size_bytes >= cap) {
        a20_hdl_close(oa.out_handle);
        loader_err(err, err_cap, "file is too large:", path);
        return -1;
    }

    uint32_t len = 0;
    while (len + 1 < cap) {
        uint64_t got = 0;
        st = a20_hdl_read_buf(oa.out_handle, buf + len, cap - 1 - len, &got);
        if (a20_status_is_err(st)) {
            a20_hdl_close(oa.out_handle);
            loader_err(err, err_cap, "read failed:", path);
            return -1;
        }
        if (!got)
            break;
        len += (uint32_t)got;
    }
    a20_hdl_close(oa.out_handle);
    buf[len] = '\0';
    if (out_len)
        *out_len = len;
    return 0;
}

struct group_ctx {
    int attempted;
    int loaded;
    const char *text;
    uint32_t len;
};

static void group_diagnostic(char *err, uint32_t cap, uint32_t bytes)
{
    if (!err || cap < 2)
        return;
    static const char prefix[] = "group-name lookup failed (group bytes=";
    uint32_t n = 0;
    for (uint32_t i = 0; i < sizeof(prefix) - 1 && n + 1 < cap; i++)
        err[n++] = prefix[i];
    char digits[10];
    uint32_t nd = 0;
    if (!bytes)
        digits[nd++] = '0';
    while (bytes) {
        digits[nd++] = (char)('0' + bytes % 10);
        bytes /= 10;
    }
    while (nd && n + 1 < cap)
        err[n++] = digits[--nd];
    if (n + 1 < cap)
        err[n++] = ')';
    err[n] = '\0';
}

static int load_group_file(struct group_ctx *ctx)
{
    if (ctx->attempted)
        return ctx->loaded ? 0 : -1;
    ctx->attempted = 1;
    uint32_t len = 0;
    char err[96];
    if (read_protected_file("/etc/group", g_group_text, sizeof(g_group_text),
                            &len, err, sizeof(err)))
        return -1;
    ctx->text = g_group_text;
    ctx->len = len;
    ctx->loaded = 1;
    return 0;
}

static int group_lookup(void *opaque, const char *name, uint32_t *out_gid)
{
    struct group_ctx *ctx = (struct group_ctx *)opaque;
    if (load_group_file(ctx))
        return -1;
    return svcmgr_group_text_lookup(ctx->text, ctx->len, name, out_gid);
}

int svcmgr_manifest_load(svcmgr_manifest_entry_t *entries, uint32_t capacity,
                         uint32_t ufsd_blk, uint32_t *out_count,
                         char *err, uint32_t err_cap)
{
    if (!entries || !out_count || !capacity) {
        loader_err(err, err_cap, "missing loader argument", (const char *)0);
        return -1;
    }
    *out_count = 0;

    uint32_t len = 0;
    if (read_protected_file(A20_SVCMGR_MANIFEST_PATH, g_manifest_text,
                            sizeof(g_manifest_text), &len, err, err_cap))
        return -1;

    struct group_ctx groups;
    a20_memset(&groups, 0, sizeof(groups));
    uint32_t count = 0;
    if (svcmgr_manifest_parse(g_manifest_text, len, A20_NATIVE_TAG,
                              group_lookup, &groups, ufsd_blk, entries,
                              capacity, &count, err, err_cap)) {
        if (groups.attempted && !groups.loaded)
            loader_err(err, err_cap,
                       "cannot read /etc/group for group-name resolution",
                       (const char *)0);
        else if (groups.attempted)
            group_diagnostic(err, err_cap, groups.len);
        return -1;
    }
    *out_count = count;
    return 0;
}
