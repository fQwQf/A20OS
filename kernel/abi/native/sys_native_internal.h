/*
 * A20OS Native ABI — shared internal declarations for the split syscall files.
 */
#ifndef _ABI_NATIVE_SYS_NATIVE_INTERNAL_H
#define _ABI_NATIVE_SYS_NATIVE_INTERNAL_H

#include "ipc/handle_table.h"
#include "abi/native/syscall_entry.h"

#ifndef A20_ARG
#define A20_ARG(n) (args->arg[(n)])
#endif

int64_t a20_native_vfs_result(int r);
int64_t a20_copy_at_fdcwd(uint64_t upath, uint32_t len, char *out);
int copy_path_from_user(char *dst, const char *uptr, uint32_t len);
void resolve_path(const char *in, char *out);
int64_t sys_a20_path_open(const a20_syscall_args_t *args);

#endif /* _ABI_NATIVE_SYS_NATIVE_INTERNAL_H */
