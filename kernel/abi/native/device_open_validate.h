/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _ABI_NATIVE_DEVICE_OPEN_VALIDATE_H
#define _ABI_NATIVE_DEVICE_OPEN_VALIDATE_H

#include "abi/native/types.h"

/* Shared by the native syscall and the host-side ABI test.  Keep this
 * independent of task/handle state so it can reject malformed arguments
 * before any capability or process lookup. */
static inline int a20_device_open_args_valid(const a20_device_open_args_t *args)
{
    if (!args || args->size != sizeof(*args) || args->version != 1 ||
        !args->rights || (args->rights & ~A20_DEVICE_RIGHT_ALL))
        return 0;
    if (args->bus == A20_DEVICE_BUS_PCI)
        return args->segment <= 0xffffU && args->vendor <= 0xffffU &&
               args->device <= 0xffffU;
    if (args->bus == A20_DEVICE_BUS_MMIO)
        return args->segment == 0;
    return 0;
}

#endif /* _ABI_NATIVE_DEVICE_OPEN_VALIDATE_H */
