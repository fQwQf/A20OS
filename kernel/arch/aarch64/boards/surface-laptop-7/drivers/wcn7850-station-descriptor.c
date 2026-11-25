/* OpenRC owns the station daemon lifecycle and its privileged devfs handle. */
#include "drivers/driver_descriptor.h"

A20_DRIVER_DESCRIPTOR(A20_DRIVER_PLACEMENT_USER_SERVICE, A20_DRIVER_TYPE_NET,
                       "wcn7850-station", A20_DRIVER_ABI, 0,
                       A20_DRIVER_FLAG_SUPERVISED, 1,
                       A20_DRIVER_MATCH(A20_DRIVER_BUS_PCI, 0x17cb, 0x1107));
