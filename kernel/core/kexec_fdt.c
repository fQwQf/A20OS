#include "core/errno.h"
#include "core/fdt_view.h"
#include "core/string.h"

#define FDT_MAGIC 0xd00dfeedU
#define FDT_TOKEN_END 9U

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t pos;
} fdt_writer_t;

static void fdt_put_u32(void *dst, uint32_t v)
{
    uint8_t *p = dst;
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static int fdt_write_u32(fdt_writer_t *w, uint32_t v)
{
    if (w->pos + 4 > w->cap)
        return -ENOSPC;
    fdt_put_u32(w->buf + w->pos, v);
    w->pos += 4;
    return 0;
}

static int fdt_write_padded(fdt_writer_t *w, const void *src, size_t len)
{
    size_t padded = (len + 3U) & ~(size_t)3U;
    if (padded < len || padded > w->cap - w->pos)
        return -ENOSPC;
    if (len)
        memcpy(w->buf + w->pos, src, len);
    if (padded > len)
        memset(w->buf + w->pos + len, 0, padded - len);
    w->pos += padded;
    return 0;
}

static int fdt_emit_prop(fdt_writer_t *w, uint32_t nameoff, const void *data,
                         size_t len)
{
    int rc = fdt_write_u32(w, FDT_PROPERTY);
    if (rc < 0)
        return rc;
    rc = fdt_write_u32(w, (uint32_t)len);
    if (rc < 0)
        return rc;
    rc = fdt_write_u32(w, nameoff);
    if (rc < 0)
        return rc;
    return fdt_write_padded(w, data, len);
}

static int fdt_emit_begin(fdt_writer_t *w, const char *name)
{
    int rc = fdt_write_u32(w, FDT_NODE_BEGIN);
    if (rc < 0)
        return rc;
    return fdt_write_padded(w, name, strlen(name) + 1U);
}

static int fdt_find_string_off(const uint8_t *strings, size_t strings_size,
                               const char *needle, uint32_t *out_off)
{
    size_t nlen = strlen(needle) + 1U;
    size_t off = 0;
    while (off < strings_size) {
        size_t left = strings_size - off;
        size_t len = 0;
        while (len < left && strings[off + len] != '\0')
            len++;
        if (len == left)
            break;
        if (len + 1U == nlen && memcmp(strings + off, needle, nlen) == 0) {
            *out_off = (uint32_t)off;
            return 1;
        }
        off += len + 1U;
    }
    return 0;
}

int kexec_fdt_patch_bootargs(const void *src, size_t src_avail,
                             const char *cmdline, void *dst, size_t dst_cap,
                             size_t *out_size)
{
    if (!src || !cmdline || !dst || dst == src || dst_cap < 40U)
        return -EINVAL;

    fdt_view_t v;
    if (fdt_view_open(&v, src, src_avail) < 0)
        return -EINVAL;

    size_t rsv_off = 40U;
    if (v.reserve_size > dst_cap - rsv_off)
        return -ENOSPC;
    uint8_t *out = dst;
    memcpy(out + rsv_off, v.reserves, v.reserve_size);

    uint32_t bootargs_off = 0;
    int append_bootargs_str =
        !fdt_find_string_off(v.strings, v.strings_size, "bootargs", &bootargs_off);
    if (append_bootargs_str) {
        if (v.strings_size > UINT32_MAX - sizeof("bootargs"))
            return -EOVERFLOW;
        bootargs_off = (uint32_t)v.strings_size;
    }

    size_t cmd_len = strlen(cmdline) + 1U;
    size_t st_off = rsv_off + v.reserve_size;
    fdt_writer_t w = {.buf = out + st_off, .cap = dst_cap - st_off, .pos = 0};

    fdt_cursor_t cur;
    fdt_event_t ev;
    fdt_cursor_init(&cur, &v);

    int in_chosen = 0;
    int saw_chosen = 0;
    int wrote_bootargs = 0;
    int rc;

    while ((rc = fdt_cursor_next(&cur, &ev)) > 0) {
        if (ev.type == FDT_NODE_BEGIN) {
            /* Emit bootargs before any subnode inside /chosen so properties
             * always precede child nodes per Devicetree v17 rules. */
            if (in_chosen && ev.depth == 2 && !wrote_bootargs) {
                rc = fdt_emit_prop(&w, bootargs_off, cmdline, cmd_len);
                if (rc < 0)
                    return rc;
                wrote_bootargs = 1;
            }
            if (ev.depth == 1 && !saw_chosen && strcmp(ev.name, "chosen") == 0)
                in_chosen = 1;
            rc = fdt_emit_begin(&w, ev.name);
            if (rc < 0)
                return rc;
        } else if (ev.type == FDT_PROPERTY) {
            uint32_t nameoff = (uint32_t)((const uint8_t *)ev.name - v.strings);
            if (in_chosen && ev.depth == 1 &&
                strcmp(ev.name, "bootargs") == 0) {
                if (!wrote_bootargs) {
                    rc = fdt_emit_prop(&w, nameoff, cmdline, cmd_len);
                    if (rc < 0)
                        return rc;
                    wrote_bootargs = 1;
                }
            } else {
                rc = fdt_emit_prop(&w, nameoff, ev.data, ev.size);
                if (rc < 0)
                    return rc;
            }
        } else if (ev.type == FDT_NODE_END) {
            if (in_chosen && ev.depth == 1) {
                if (!wrote_bootargs) {
                    rc = fdt_emit_prop(&w, bootargs_off, cmdline, cmd_len);
                    if (rc < 0)
                        return rc;
                    wrote_bootargs = 1;
                }
                in_chosen = 0;
                saw_chosen = 1;
            } else if (ev.depth == 0 && !saw_chosen) {
                rc = fdt_emit_begin(&w, "chosen");
                if (rc < 0)
                    return rc;
                rc = fdt_emit_prop(&w, bootargs_off, cmdline, cmd_len);
                if (rc < 0)
                    return rc;
                rc = fdt_write_u32(&w, FDT_NODE_END);
                if (rc < 0)
                    return rc;
                saw_chosen = 1;
                wrote_bootargs = 1;
            }
            rc = fdt_write_u32(&w, FDT_NODE_END);
            if (rc < 0)
                return rc;
        }
    }
    if (rc < 0)
        return -EINVAL;

    rc = fdt_write_u32(&w, FDT_TOKEN_END);
    if (rc < 0)
        return rc;

    size_t st_size = w.pos;
    size_t str_off = st_off + st_size;
    size_t extra_str = append_bootargs_str ? sizeof("bootargs") : 0U;
    size_t str_size = v.strings_size + extra_str;
    if (str_off > dst_cap || str_size > dst_cap - str_off)
        return -ENOSPC;

    if (v.strings_size)
        memcpy(out + str_off, v.strings, v.strings_size);
    if (append_bootargs_str)
        memcpy(out + str_off + v.strings_size, "bootargs", sizeof("bootargs"));

    size_t total = str_off + str_size;
    size_t aligned = (total + 7U) & ~(size_t)7U;
    if (aligned >= total && aligned <= dst_cap) {
        if (aligned > total)
            memset(out + total, 0, aligned - total);
        total = aligned;
    }

    fdt_put_u32(out + 0, FDT_MAGIC);
    fdt_put_u32(out + 4, (uint32_t)total);
    fdt_put_u32(out + 8, (uint32_t)st_off);
    fdt_put_u32(out + 12, (uint32_t)str_off);
    fdt_put_u32(out + 16, (uint32_t)rsv_off);
    fdt_put_u32(out + 20, 17U);
    fdt_put_u32(out + 24, 16U);
    fdt_put_u32(out + 28, fdt_u32(v.blob + 28));
    fdt_put_u32(out + 32, (uint32_t)str_size);
    fdt_put_u32(out + 36, (uint32_t)st_size);

    if (out_size)
        *out_size = total;
    return 0;
}
