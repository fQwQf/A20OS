/* Host tests for the revision-2 security.capability decoder. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "security/file_caps.h"

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void build(uint8_t out[FILE_CAP_SIZE_REV2], uint32_t revision_flags,
                  uint32_t perm_lo, uint32_t perm_hi,
                  uint32_t inh_lo, uint32_t inh_hi)
{
    put_le32(out, revision_flags);
    put_le32(out + 4, perm_lo);
    put_le32(out + 8, inh_lo);
    put_le32(out + 12, perm_hi);
    put_le32(out + 16, inh_hi);
}

int main(void)
{
    file_caps_t caps;
    uint8_t value[FILE_CAP_SIZE_REV2];

    /* Revision 2, effective flag: low and high words combine. */
    build(value, FILE_CAP_REVISION_2 | FILE_CAP_FLAGS_EFFECTIVE,
          1u << 13, 1u << (38 - 32), 1u << 10, 0);
    assert(file_caps_parse(value, sizeof(value), &caps) == 0);
    assert(caps.valid == 1);
    assert(caps.effective == 1);
    assert(caps.permitted == ((1ULL << 13) | (1ULL << 38)));
    assert(caps.inheritable == (1ULL << 10));

    /* Without the effective flag the masks still apply but pE stays empty. */
    build(value, FILE_CAP_REVISION_2, 1u << 13, 0, 0, 0);
    assert(file_caps_parse(value, sizeof(value), &caps) == 0);
    assert(caps.valid == 1);
    assert(caps.effective == 0);
    assert(caps.permitted == (1ULL << 13));

    /* An explicitly empty attribute is not a privileged file. */
    build(value, FILE_CAP_REVISION_2, 0, 0, 0, 0);
    assert(file_caps_parse(value, sizeof(value), &caps) == 0);
    assert(caps.valid == 0);
    assert(caps.permitted == 0);

    /* Unsupported revision, wrong length, unknown flag, high capability bit. */
    build(value, 0x01000000u, 1, 0, 0, 0);
    assert(file_caps_parse(value, sizeof(value), &caps) != 0);
    assert(caps.valid == 0);
    assert(file_caps_parse(value, sizeof(value) - 1, &caps) != 0);
    build(value, FILE_CAP_REVISION_2 | 0x00000002u, 1, 0, 0, 0);
    assert(file_caps_parse(value, sizeof(value), &caps) != 0);
    assert(caps.valid == 0);
    build(value, FILE_CAP_REVISION_2 | FILE_CAP_FLAGS_EFFECTIVE,
          0, 1u << 9 /* bit 41 */, 0, 0);
    assert(file_caps_parse(value, sizeof(value), &caps) != 0);
    assert(caps.valid == 0);

    printf("FILE_CAPS_HOST: PASS\n");
    return 0;
}
