/*
 * Minimal file-capability policy.
 *
 * A20OS deliberately implements only the read side of the Linux
 * `security.capability` xattr: revision 2, the 64-bit permitted/inheritable
 * masks, and the "effective" flag.  There is no setcap path in the kernel and
 * no revision 3 rootid model.  Malformed or unsupported values grant nothing.
 */
#ifndef _SECURITY_FILE_CAPS_H
#define _SECURITY_FILE_CAPS_H

#include "core/types.h"

#define FILE_CAP_XATTR_NAME "security.capability"

#define FILE_CAP_REVISION_MASK   0xFF000000u
#define FILE_CAP_REVISION_2      0x02000000u
#define FILE_CAP_FLAGS_EFFECTIVE 0x000001u
#define FILE_CAP_SIZE_REV2       20u

/* Native capability space: CAP_CHOWN(0) .. CAP_CHECKPOINT_RESTORE(40). */
#define FILE_CAP_VALID_MASK ((1ULL << 41) - 1)

typedef struct file_caps {
    uint64_t permitted;
    uint64_t inheritable;
    uint8_t  effective;
    uint8_t  valid;
    uint8_t  _pad[6];
} file_caps_t;

struct vnode;

/*
 * Decode one revision-2 xattr value.  Returns 0 and fills @out->valid when the
 * value is supported, non-zero for a malformed/unsupported value.
 */
int file_caps_parse(const void *value, size_t size, file_caps_t *out);

/*
 * Read and decode @vn's security.capability xattr.  Missing, unsupported or
 * malformed attributes leave @out with valid == 0; this read can never grant
 * a capability.  Returns 0.
 */
int file_caps_read(struct vnode *vn, file_caps_t *out);

#endif /* _SECURITY_FILE_CAPS_H */
