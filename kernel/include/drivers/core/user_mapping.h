#ifndef A20_DRIVER_USER_MAPPING_H
#define A20_DRIVER_USER_MAPPING_H

#include "core/types.h"

int64_t drv_map_user_pages(uint64_t physical, size_t length, int device);

#endif
