#ifndef A20_SURFACE_WCN_BOARD_H
#define A20_SURFACE_WCN_BOARD_H
#include "core/types.h"

/* Returned data borrows storage from the retained board-2.bin image. */
int surface_wcn_board_find(const void *image, size_t bytes, unsigned kind,
                            const char *name, const void **data, size_t *length);
#endif
