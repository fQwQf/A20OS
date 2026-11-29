#ifndef _TYPES_H
#define _TYPES_H

typedef __UINT8_TYPE__     uint8_t;
typedef __UINT16_TYPE__    uint16_t;
typedef __UINT32_TYPE__    uint32_t;
typedef __UINT64_TYPE__    uint64_t;
typedef __INT8_TYPE__      int8_t;
typedef __INT16_TYPE__     int16_t;
typedef __INT32_TYPE__     int32_t;
typedef __INT64_TYPE__     int64_t;
typedef __SIZE_TYPE__      size_t;
typedef __PTRDIFF_TYPE__   ssize_t;
typedef __UINTPTR_TYPE__   uintptr_t;
typedef __INTPTR_TYPE__    intptr_t;

/* Standard integer limit and constant macros.  The kernel does not include
 * the hosted <stdint.h> (the typedefs above come from compiler builtins), but
 * shared driver and allocator code uses the portable spellings.  Guard each
 * so an architecture header that does include <stdint.h> keeps its version. */
#ifndef UINT8_MAX
#define UINT8_MAX   __UINT8_MAX__
#define UINT16_MAX  __UINT16_MAX__
#define UINT32_MAX  __UINT32_MAX__
#define UINT64_MAX  __UINT64_MAX__
#define INT8_MAX    __INT8_MAX__
#define INT16_MAX   __INT16_MAX__
#define INT32_MAX   __INT32_MAX__
#define INT64_MAX   __INT64_MAX__
#endif
#ifndef UINT64_C
#define UINT8_C(c)  c
#define UINT16_C(c) c
#define UINT32_C(c) c##U
#define UINT64_C(c) c##ULL
#define INT64_C(c)  c##LL
#endif

#if defined(CONFIG_32BIT)
typedef uint32_t           reg_t;
typedef uint32_t           pte_t;
typedef uint32_t           paddr_t;
typedef uint32_t           vaddr_t;
#elif defined(CONFIG_64BIT)
typedef uint64_t           reg_t;
typedef uint64_t           pte_t;
typedef uint64_t           paddr_t;
typedef uint64_t           vaddr_t;
#else
typedef __UINTPTR_TYPE__   reg_t;
typedef __UINTPTR_TYPE__   pte_t;
typedef __UINTPTR_TYPE__   paddr_t;
typedef __UINTPTR_TYPE__   vaddr_t;
#endif

typedef pte_t pt_root_t;

/* C23 (including the compiler's C2x mode) provides these as keywords. */
#if !defined(__STDC_VERSION__) || __STDC_VERSION__ < 202000L
typedef _Bool bool;
#define true  1
#define false 0
#endif
#ifndef NULL
#define NULL  ((void *)0)
#endif

#ifndef SIZE_MAX
#define SIZE_MAX ((size_t)-1)
#endif

/* Compile-time assertion.  The kernel is built as -std=gnu99, so C11
 * _Static_assert is not available; declaring an extern array whose size is
 * negative when the condition is false makes the compiler reject the build
 * instead.  `extern` rather than a bare typedef on purpose: a file-scope
 * typedef would be unused-but-legal, while a negative bound is always an
 * error, and `extern` keeps the check from being warned about when it passes.
 */
#define STATIC_ASSERT(cond, tag) \
    extern char static_assert_##tag[(cond) ? 1 : -1]

/* Process states */
typedef enum {
    PROC_UNUSED = 0,
    PROC_READY,
    PROC_RUNNING,
    PROC_BLOCKED,
    PROC_STOPPED,
    PROC_ZOMBIE
} proc_state_t;

#endif /* _TYPES_H */
