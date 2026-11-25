/* OpenRC supervises the station process after the distro root is mounted. */
#include "drivers/driver_descriptor.h"

A20_DRIVER_DESCRIPTOR(A20_DRIVER_PLACEMENT_USER_SERVICE, A20_DRIVER_TYPE_NET,
    "rtw89-station", A20_DRIVER_ABI, 0, A20_DRIVER_FLAG_SUPERVISED, 2,
    A20_DRIVER_MATCH(A20_DRIVER_BUS_PCI, 0x10ec, 0xb852),
    A20_DRIVER_MATCH(A20_DRIVER_BUS_PCI, 0x10ec, 0xb85b));
