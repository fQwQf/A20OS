/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/errno.h"
#include "core/fdt_view.h"
#include "core/kexec_backend.h"
#include "firmware/devicetree.h"

int fw_dt_framebuffer_resource(const fw_node_t *node, size_t index,
                               fw_resource_t *out)
{
    (void)node;
    (void)index;
    (void)out;
    return -ENOENT;
}

static void be32_put(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static size_t append_str_block(uint8_t *str, size_t *len, const char *s)
{
    size_t off = *len;
    size_t n = strlen(s) + 1U;
    memcpy(str + off, s, n);
    *len += n;
    return off;
}

static void emit_u32(uint8_t *st, size_t *pos, uint32_t v)
{
    be32_put(st + *pos, v);
    *pos += 4;
}

static void emit_str(uint8_t *st, size_t *pos, const char *s)
{
    size_t n = strlen(s) + 1U;
    size_t padded = (n + 3U) & ~(size_t)3U;
    memset(st + *pos, 0, padded);
    memcpy(st + *pos, s, n);
    *pos += padded;
}

static void emit_begin(uint8_t *st, size_t *pos, const char *name)
{
    emit_u32(st, pos, FDT_NODE_BEGIN);
    emit_str(st, pos, name);
}

static void emit_end(uint8_t *st, size_t *pos)
{
    emit_u32(st, pos, FDT_NODE_END);
}

static void emit_prop(uint8_t *st, size_t *pos, uint32_t nameoff,
                      const void *data, size_t len)
{
    emit_u32(st, pos, FDT_PROPERTY);
    emit_u32(st, pos, (uint32_t)len);
    emit_u32(st, pos, nameoff);
    size_t padded = (len + 3U) & ~(size_t)3U;
    memset(st + *pos, 0, padded);
    if (len)
        memcpy(st + *pos, data, len);
    *pos += padded;
}

static size_t finalize_fdt(uint8_t *dst, const uint8_t *st, size_t st_len,
                           const uint8_t *strings, size_t strings_len)
{
    size_t rsv_off = 40;
    size_t rsv_len = 16; /* one empty reserve entry */
    memset(dst + rsv_off, 0, rsv_len);
    size_t st_off = rsv_off + rsv_len;
    memcpy(dst + st_off, st, st_len);
    size_t str_off = st_off + st_len;
    memcpy(dst + str_off, strings, strings_len);
    size_t total = str_off + strings_len;

    be32_put(dst + 0, 0xd00dfeedU);
    be32_put(dst + 4, (uint32_t)total);
    be32_put(dst + 8, (uint32_t)st_off);
    be32_put(dst + 12, (uint32_t)str_off);
    be32_put(dst + 16, (uint32_t)rsv_off);
    be32_put(dst + 20, 17U);
    be32_put(dst + 24, 16U);
    be32_put(dst + 28, 3U); /* boot_cpuid_phys = 3 */
    be32_put(dst + 32, (uint32_t)strings_len);
    be32_put(dst + 36, (uint32_t)st_len);
    return total;
}

static void check_bootargs_and_cpuid(const uint8_t *blob, size_t sz,
                                     const char *expected)
{
    fw_dt_t tree;
    char out[256];
    assert(fw_dt_init(&tree, blob, sz) == 0);
    assert(fdt_u32(blob + 28) == 3U);
    assert(fw_dt_bootargs(&tree, out, sizeof(out)) == 0);
    assert(strcmp(out, expected) == 0);
}

static void check_chosen_sibling(const uint8_t *blob, size_t sz,
                                 const char *prop, const char *expected)
{
    fw_dt_t tree;
    fw_node_t root, chosen;
    assert(fw_dt_init(&tree, blob, sz) == 0);
    assert(fw_dt_root(&tree, &root) == 0);
    assert(fw_dt_find_path(&root, "/chosen", &chosen) == 0);
    fw_property_t p;
    assert(chosen.ops->property(&chosen, prop, &p) == 0);
    assert(p.size == strlen(expected) + 1U);
    assert(strcmp((const char *)p.data, expected) == 0);
}

static void test_replace_existing_longer(void)
{
    uint8_t st[512], strings[256], src[1024], dst[1024];
    size_t spos = 0, str_len = 0;
    uint32_t off_bootargs = (uint32_t)append_str_block(strings, &str_len, "bootargs");
    uint32_t off_stdout = (uint32_t)append_str_block(strings, &str_len, "stdout-path");

    emit_begin(st, &spos, "");
    emit_begin(st, &spos, "chosen");
    emit_prop(st, &spos, off_bootargs, "a=1", 4);
    emit_prop(st, &spos, off_stdout, "/pl011", 7);
    emit_begin(st, &spos, "framebuffer@0");
    emit_end(st, &spos);
    emit_end(st, &spos);
    emit_end(st, &spos);
    emit_u32(st, &spos, 9U);

    size_t src_sz = finalize_fdt(src, st, spos, strings, str_len);
    size_t dst_sz = 0;
    const char *long_cmd = "a20.console=vport0 a20.kexec_test=cross_arch_aligned_ok";
    assert(kexec_fdt_patch_bootargs(src, src_sz, long_cmd,
                                    dst, sizeof(dst), &dst_sz) == 0);
    check_bootargs_and_cpuid(dst, dst_sz, long_cmd);
    check_chosen_sibling(dst, dst_sz, "stdout-path", "/pl011");

    /* Existing /chosen child node must still be reachable. */
    fw_dt_t tree;
    fw_node_t root, child;
    assert(fw_dt_init(&tree, dst, dst_sz) == 0);
    assert(fw_dt_root(&tree, &root) == 0);
    assert(fw_dt_find_path(&root, "/chosen/framebuffer@0", &child) == 0);
}

static void test_insert_into_chosen_before_subnode(void)
{
    uint8_t st[512], strings[256], src[1024], dst[1024];
    size_t spos = 0, str_len = 0;
    uint32_t off_stdout = (uint32_t)append_str_block(strings, &str_len, "stdout-path");

    emit_begin(st, &spos, "");
    emit_begin(st, &spos, "chosen");
    emit_prop(st, &spos, off_stdout, "/uart", 6);
    emit_begin(st, &spos, "sub");
    emit_end(st, &spos);
    emit_end(st, &spos);
    emit_end(st, &spos);
    emit_u32(st, &spos, 9U);

    size_t src_sz = finalize_fdt(src, st, spos, strings, str_len);
    size_t dst_sz = 0;
    assert(kexec_fdt_patch_bootargs(src, src_sz, "a20.inserted=1",
                                    dst, sizeof(dst), &dst_sz) == 0);
    check_bootargs_and_cpuid(dst, dst_sz, "a20.inserted=1");
    check_chosen_sibling(dst, dst_sz, "stdout-path", "/uart");
}

static void test_synthesize_chosen(void)
{
    uint8_t st[512], strings[256], src[1024], dst[1024];
    size_t spos = 0, str_len = 0;
    uint32_t off_model = (uint32_t)append_str_block(strings, &str_len, "model");

    emit_begin(st, &spos, "");
    emit_prop(st, &spos, off_model, "virt", 5);
    emit_begin(st, &spos, "memory@40000000");
    emit_end(st, &spos);
    emit_end(st, &spos);
    emit_u32(st, &spos, 9U);

    size_t src_sz = finalize_fdt(src, st, spos, strings, str_len);
    size_t dst_sz = 0;
    assert(kexec_fdt_patch_bootargs(src, src_sz, "a20.synth=yes",
                                    dst, sizeof(dst), &dst_sz) == 0);
    check_bootargs_and_cpuid(dst, dst_sz, "a20.synth=yes");

    /* Small destination buffer must fail cleanly with -ENOSPC. */
    assert(kexec_fdt_patch_bootargs(src, src_sz, "a20.synth=yes",
                                    dst, src_sz, &dst_sz) == -ENOSPC);

    /* Bad magic and truncated input must fail cleanly with -EINVAL. */
    src[0] = 0;
    assert(kexec_fdt_patch_bootargs(src, src_sz, "a20.synth=yes",
                                    dst, sizeof(dst), &dst_sz) == -EINVAL);
}

int main(void)
{
    test_replace_existing_longer();
    test_insert_into_chosen_before_subnode();
    test_synthesize_chosen();
    puts("kexec_fdt_test: PASS");
    return 0;
}
