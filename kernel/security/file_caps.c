/* security.capability read path: the xattr is policy input, never grant-on-parse. */
#include "fs/xattr.h"
#include "proc/proc.h"
#include "security/file_caps.h"

_Static_assert(FILE_CAP_VALID_MASK == CAP_BOUNDING_VALID,
               "file capability mask drifted from the Native capability space");

int file_caps_read(struct vnode *vn, file_caps_t *out)
{
    if (!out)
        return -EINVAL;
    out->permitted = 0;
    out->inheritable = 0;
    out->effective = 0;
    out->valid = 0;
    if (!vn)
        return 0;

    uint8_t value[64];
    int64_t n = xattr_get_vnode(vn, FILE_CAP_XATTR_NAME, value, sizeof(value));
    if (n <= 0)
        return 0; /* ENODATA, an unsupported backend, or an oversized value */

    /* Unsupported revisions, malformed lengths and bits outside the Native
     * capability space all decode to valid == 0.  Ignoring the attribute can
     * only withhold privilege, never add it. */
    (void)file_caps_parse(value, (size_t)n, out);
    return 0;
}
