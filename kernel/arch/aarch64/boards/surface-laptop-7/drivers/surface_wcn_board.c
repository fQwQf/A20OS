/* SPDX-License-Identifier: Apache-2.0 */
#include "core/errno.h"
#include "core/string.h"
#include "surface_wcn_board.h"

#ifdef CONFIG_SURFACE_DRIVERS
static uint32_t board_word(const uint8_t *p)
{
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int next_ie(const uint8_t **cursor, size_t *remaining,
                    unsigned *id, const uint8_t **data, size_t *length)
{
    if (*remaining < 8)
        return -EPROTO;
    const uint8_t *p = *cursor;
    *id = board_word(p);
    *length = board_word(p + 4);
    size_t available = *remaining - 8;
    if (*length > available || (*length + 3U) < *length)
        return -EPROTO;
    size_t padded = (*length + 3U) & ~(size_t)3;
    if (padded > available)
        return -EPROTO;
    *data = p + 8;
    *cursor = p + 8 + padded;
    *remaining = available - padded;
    return 0;
}

int surface_wcn_board_find(const void *image, size_t bytes, unsigned kind,
                            const char *name, const void **data, size_t *length)
{
    if (!data || !length)
        return -EINVAL;
    *data = NULL;
    *length = 0;
    static const char magic[] = "QCA-ATH12K-BOARD";
    const size_t header = (sizeof(magic) + 3U) & ~(size_t)3;
    if (!image || !name || kind > 1)
        return -EINVAL;
    if (bytes < header || memcmp(image, magic, sizeof(magic)))
        return -EPROTO;
    const uint8_t *p = (const uint8_t *)image + header;
    size_t left = bytes - header, name_bytes = strlen(name);
    const void *found = NULL;
    size_t found_length = 0;
    while (left) {
        unsigned id;
        const uint8_t *entry;
        size_t entry_bytes;
        int rc = next_ie(&p, &left, &id, &entry, &entry_bytes);
        if (rc)
            return rc;
        if (id != kind)
            continue;
        bool matching = false;
        while (entry_bytes) {
            unsigned field;
            const uint8_t *value;
            size_t value_bytes;
            rc = next_ie(&entry, &entry_bytes, &field, &value, &value_bytes);
            if (rc)
                return rc;
            if (field == 0)
                matching |= value_bytes == name_bytes && !memcmp(value, name, name_bytes);
            else if (field == 1 && matching) {
                if (!value_bytes || found)
                    return -EPROTO;
                found = value;
                found_length = value_bytes;
                matching = false;
            }
        }
    }
    if (!found)
        return -ENOENT;
    *data = found;
    *length = found_length;
    return 0;
}
#endif
