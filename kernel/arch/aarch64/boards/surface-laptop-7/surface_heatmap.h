#ifndef A20_SURFACE_HEATMAP_H
#define A20_SURFACE_HEATMAP_H

#include "core/types.h"

#define SURFACE_HEATMAP_CONTACTS 5U
#define SURFACE_HEATMAP_CELLS 8192U
#define SURFACE_HEATMAP_COORD_MAX 65535U

struct surface_heatmap_format {
    uint8_t rows, cols, min, max;
};

struct surface_heatmap_point {
    uint16_t x, y;
    uint8_t pressure;
};

struct surface_heatmap {
    struct surface_heatmap_format format;
    bool invert_x, invert_y, button;
    uint16_t pending[SURFACE_HEATMAP_CELLS];
    uint8_t visited[SURFACE_HEATMAP_CELLS / 8U];
};

struct surface_heatmap_sample {
    struct surface_heatmap_point points[SURFACE_HEATMAP_CONTACTS];
    unsigned count;
    bool has_contacts, has_button, button;
};

int surface_heatmap_metadata(struct surface_heatmap *map, const uint8_t *data, size_t length);
int surface_heatmap_decode(struct surface_heatmap *map, const uint8_t *data, size_t length,
                           struct surface_heatmap_sample *sample);

#endif
