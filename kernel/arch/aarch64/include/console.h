#ifndef _ARCH_AARCH64_CONSOLE_H
#define _ARCH_AARCH64_CONSOLE_H

#include "core/types.h"
#include "platform.h"

#if __has_include("board_console.h")
#include "board_console.h"
#else
#include "pl011.h"
#endif

#endif /* _ARCH_AARCH64_CONSOLE_H */
