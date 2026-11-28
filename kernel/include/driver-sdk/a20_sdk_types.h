#ifndef _A20_SDK_TYPES_H
#define _A20_SDK_TYPES_H

#ifndef _TYPES_H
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

#if !defined(__STDC_VERSION__) || __STDC_VERSION__ < 202000L
typedef _Bool bool;
#define true  1
#define false 0
#endif

#ifndef NULL
#define NULL ((void *)0)
#endif

#ifndef SIZE_MAX
#define SIZE_MAX ((size_t)-1)
#endif

#endif /* !_TYPES_H */

#define A20_SDK_STATIC_ASSERT(cond, tag) \
    extern char a20_sdk_static_assert_##tag[(cond) ? 1 : -1]

#endif /* _A20_SDK_TYPES_H */
