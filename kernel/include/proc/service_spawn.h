/*
 * A20OS kernel — native hardware-service process creation.
 *
 * The driver manager decides *which* package to run; process/image/handle
 * mechanics belong to proc and IPC.  Keeping that split here prevents the
 * driver store scanner from including task_t, the handle table and the ELF
 * loader internals.
 */
#ifndef _PROC_SERVICE_SPAWN_H
#define _PROC_SERVICE_SPAWN_H

#include "core/types.h"

struct device;

/* Spawn a native-ABI user-space service from @path.  Returns its pid or a
 * negative errno.  Only available in native-ABI configurations. */
int proc_spawn_native_service(const char *path);

/* Spawn a hardware service and install a capability for @device into its
 * StartInfo and handle table.  @cap_rights uses A20_DEVICE_CAP_* bits. */
int proc_spawn_native_service_with_device(const char *path,
                                          struct device *device,
                                          uint32_t cap_rights);

#endif /* _PROC_SERVICE_SPAWN_H */
