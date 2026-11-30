/* Pure revision-2 security.capability decoder; host-testable. */
#include "security/file_caps.h"

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int file_caps_parse(const void *value, size_t size, file_caps_t *out)
{
    if (!out)
        return -1;
    out->permitted = 0;
    out->inheritable = 0;
    out->effective = 0;
    out->valid = 0;
    if (!value || size != FILE_CAP_SIZE_REV2)
        return -1;

    const uint8_t *p = (const uint8_t *)value;
    uint32_t magic_etc = le32(p);
    if ((magic_etc & FILE_CAP_REVISION_MASK) != FILE_CAP_REVISION_2)
        return -1;
    uint32_t flags = magic_etc & ~FILE_CAP_REVISION_MASK;
    if (flags & ~FILE_CAP_FLAGS_EFFECTIVE)
        return -1;

    uint64_t permitted = (uint64_t)le32(p + 4) | ((uint64_t)le32(p + 12) << 32);
    uint64_t inheritable = (uint64_t)le32(p + 8) | ((uint64_t)le32(p + 16) << 32);
    if (((permitted | inheritable) & ~FILE_CAP_VALID_MASK) != 0)
        return -1;

    out->permitted = permitted;
    out->inheritable = inheritable;
    out->effective = (flags & FILE_CAP_FLAGS_EFFECTIVE) ? 1 : 0;
    /* An explicitly empty attribute is not a privileged file. */
    out->valid = (permitted | inheritable) ? 1 : 0;
    return 0;
}
