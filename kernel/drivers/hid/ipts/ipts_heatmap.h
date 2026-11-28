#ifndef A20_IPTS_HEATMAP_H
#define A20_IPTS_HEATMAP_H

#include "core/types.h"

#define IPTS_HEATMAP_CONTACTS 5U
#define IPTS_HEATMAP_CELLS 8192U
#define IPTS_HEATMAP_COORD_MAX 65535U

struct ipts_heatmap_format {
    uint8_t rows, cols, min, max;
};

struct ipts_heatmap_point {
    uint16_t x, y;
    uint8_t pressure;
};

struct ipts_heatmap {
    struct ipts_heatmap_format format;
    bool invert_x, invert_y, button;
    uint16_t pending[IPTS_HEATMAP_CELLS];
    uint8_t visited[IPTS_HEATMAP_CELLS / 8U];
};

struct ipts_heatmap_sample {
    struct ipts_heatmap_point points[IPTS_HEATMAP_CONTACTS];
    unsigned count;
    bool has_contacts, has_button, button;
};

int ipts_heatmap_metadata(struct ipts_heatmap *map, const uint8_t *data, size_t length);
int ipts_heatmap_decode(struct ipts_heatmap *map, const uint8_t *data, size_t length,
                           struct ipts_heatmap_sample *sample);

#endif
