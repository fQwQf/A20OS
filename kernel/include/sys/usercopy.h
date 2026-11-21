#ifndef _SYS_USERCOPY_H
#define _SYS_USERCOPY_H

#include "core/types.h"
#include "core/errno.h"

struct task_t;

/*
 * User pointer boundary helpers.
 *
 * Syscall ABI code must copy user memory through these functions before
 * handing data to core kernel subsystems. Internal fs/mm/proc/net code should
 * operate on kernel-owned buffers or already-validated scalar values.
 */
long copy_from_user(void *dst, const void *src, size_t n);
/* Check address arithmetic only. The pages need not exist or be accessible. */
bool user_buffer_range_ok(const void *buffer, size_t count);
/* Non-tearing acquire snapshot for one aligned futex-sized word. */
int user_read_u32_atomic(const uint32_t *src, uint32_t *out);
long copy_to_user(void *dst, const void *src, size_t n);
/*
 * Transfer to resident writable user memory without faulting. The writer
 * receives consecutive destination spans and the offset of the first span.
 * It must not sleep and must return the number of bytes written (at most
 * their combined length). A short result stops the copy. A missing page or shared-file
 * destination may require a fallback. `denied` reports a protection error
 * even when a prefix was transferred before the denied page.
 */
typedef struct usercopy_span {
    void *alias;
    size_t length;
} usercopy_span_t;

typedef size_t (*usercopy_writer_t)(void *ctx, const usercopy_span_t *spans,
                                     size_t nr_spans, size_t offset);
long copy_to_user_resident(void *dst, size_t count, usercopy_writer_t write,
                            void *ctx, bool *denied);
/* Copy fields in two record arrays, leaving every other user byte intact. */
int copy_to_user_fields(void *dst, size_t dst_stride, const void *src,
                        size_t src_stride, size_t width, size_t count);
int  user_prepare_write(struct task_t *t, uint64_t va);
long user_strncpy(char *dst, const char *src, size_t max);
long user_strnlen(const char *src, size_t max);

/*
 * Copy a user path and reject a kernel buffer that filled up without a NUL:
 * user_strncpy() silently truncates at max-1, so callers must check before
 * operating on a wrong path.  Returns 0 on success, -EFAULT on a bad user
 * pointer, or -ENAMETOOLONG when the source has no terminator within max-1.
 */
static inline long user_path_strncpy(char *dst, const char *src, size_t max)
{
    long r = user_strncpy(dst, src, max);
    if (r < 0)
        return r;
    if (r >= (long)(max - 1) && dst[max - 2] != '\0')
        return -ENAMETOOLONG;
    return 0;
}

#endif /* _SYS_USERCOPY_H */
