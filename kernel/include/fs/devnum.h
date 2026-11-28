/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_FS_DEVNUM_H
#define A20_FS_DEVNUM_H

#include "core/types.h"

/* Linux new_encode_dev layout. The low byte remains the minor for legacy
 * device numbers, and bits 20..31 contain the rest of the minor. */
#define DEVNUM_MAX_MAJOR 0xfffU
#define DEVNUM_MAX_MINOR 0xfffffU

static inline uint32_t devnum_make(unsigned major, unsigned minor)
{
    return (major << 8) | (minor & 0xffU) | ((minor & ~0xffU) << 12);
}

static inline unsigned devnum_major(uint64_t number)
{
    return (unsigned)((number >> 8) & DEVNUM_MAX_MAJOR);
}

static inline unsigned devnum_minor(uint64_t number)
{
    return (unsigned)((number & 0xffU) | ((number >> 12) & 0xfff00U));
}

/* Parse a full decimal major:minor dirent without aliasing invalid numbers. */
static inline bool devnum_parse(const char *name, uint32_t *number)
{
    unsigned fields[2] = {0};
    const unsigned limits[] = {DEVNUM_MAX_MAJOR, DEVNUM_MAX_MINOR};
    for (unsigned i = 0; i < 2; i++) {
        if (*name < '0' || *name > '9')
            return false;
        do {
            unsigned digit = (unsigned)(*name++ - '0');
            if (fields[i] > (limits[i] - digit) / 10U)
                return false;
            fields[i] = fields[i] * 10U + digit;
        } while (*name >= '0' && *name <= '9');
        if (*name != (i == 0 ? ':' : '\0'))
            return false;
        name++;
    }
    *number = devnum_make(fields[0], fields[1]);
    return true;
}

#endif
