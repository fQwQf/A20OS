#ifndef A20_WCN7850_BOARD_H
#define A20_WCN7850_BOARD_H
#include "core/types.h"

/* Returned data borrows storage from the retained board-2.bin image. */
int wcn7850_board_find(const void *image, size_t bytes, unsigned kind,
                            const char *name, const void **data, size_t *length);
#endif
