/* Romulus13 IPTS report framing and contact extraction. Protocol layouts
 * follow linux-surface/iptsd. This driver only consumes touchpad reports. */
#include "core/errno.h"
#include "core/string.h"
#include "surface_heatmap.h"

#ifdef CONFIG_SURFACE_TOUCHPAD
#define IPTS_FRAME_HEADER 7U
#define IPTS_HEATMAP_HEADER 9U
#define IPTS_REPORT_HEADER 4U
#define IPTS_SENSOR_MAX_DEPTH 4U
#define IPTS_ACTIVATION 40U
#define IPTS_DEACTIVATION 36U

static uint32_t le32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool valid_size(unsigned rows, unsigned cols)
{
    return rows >= 2 && cols >= 2 && rows * cols <= SURFACE_HEATMAP_CELLS;
}

int surface_heatmap_metadata(struct surface_heatmap *map, const uint8_t *data, size_t length)
{
    if (length < IPTS_FRAME_HEADER + 105U || data[5] != 2 ||
        le32(data) < IPTS_FRAME_HEADER + 105U || le32(data) > length)
        return -EIO;
    data += IPTS_FRAME_HEADER;
    unsigned rows = le32(data), cols = le32(data + 4);
    if (rows > 255U || cols > 255U || !valid_size(rows, cols))
        return -EIO;
    map->format = (struct surface_heatmap_format){rows, cols, 0, 255};
    /* IEEE 754 signs of xx and yy in the device's transform. */
    map->invert_x = (data[20] & 0x80U) != 0;
    map->invert_y = (data[36] & 0x80U) != 0;
    return 0;
}

struct ipts_frame {
    struct surface_heatmap_format dimensions, sample_format;
    const uint8_t *pixels;
    bool has_button, button;
};

static int sample_pixels(struct ipts_frame *frame, const uint8_t *data, size_t length)
{
    const struct surface_heatmap_format *format = &frame->dimensions;
    if (!format->rows)
        return 0; /* Wait for metadata or a dimensions record. */
    if ((unsigned)format->rows * format->cols > length)
        return -EIO;
    frame->pixels = data;
    frame->sample_format = *format;
    return 0;
}

static int parse_reports(struct ipts_frame *frame, const uint8_t *data, size_t length)
{
    while (length) {
        if (length < IPTS_REPORT_HEADER)
            return -EIO;
        unsigned type = data[0], size = data[2] | (unsigned)data[3] << 8;
        data += IPTS_REPORT_HEADER;
        length -= IPTS_REPORT_HEADER;
        if (size > length)
            return -EIO;
        switch (type) {
        case 0x03: /* The new dimensions apply to subsequent data records. */
            if (size < 8 || !valid_size(data[0], data[1]) ||
                (data[7] && data[7] <= data[6]) || data[6] == 255)
                return -EIO;
            frame->dimensions = (struct surface_heatmap_format){
                data[0], data[1], data[6], data[7] ? data[7] : 255,
            };
            break;
        case 0x25:
            if (sample_pixels(frame, data, size))
                return -EIO;
            break;
        case 0x90:
            if (!size || size % 16U)
                return -EIO;
            frame->has_button = true;
            frame->button = data[size - 2U] != 0;
            break;
        case 0x94: /* Haptic button bit documented by Alex Lentz in IPTSD (388cdf8). */
            if (size < 3)
                return -EIO;
            frame->has_button = true;
            frame->button = (data[2] & 2U) != 0;
            break;
        }
        data += size;
        length -= size;
    }
    return 0;
}

static int parse_frames(struct ipts_frame *frame, const uint8_t *data, size_t length,
                        unsigned depth)
{
    if (depth > IPTS_SENSOR_MAX_DEPTH)
        return -EIO;
    while (length) {
        if (length < IPTS_FRAME_HEADER)
            return -EIO;
        size_t size = le32(data);
        if (size < IPTS_FRAME_HEADER || size > length)
            return -EIO;
        const uint8_t *body = data + IPTS_FRAME_HEADER;
        size_t bytes = size - IPTS_FRAME_HEADER;
        int rc = 0;
        switch (data[5]) {
        case 0x00:
            rc = parse_frames(frame, body, bytes, depth + 1);
            break;
        case 0x01:
            if (bytes < IPTS_HEATMAP_HEADER || le32(body + 5) > bytes - IPTS_HEATMAP_HEADER)
                return -EIO;
            rc = sample_pixels(frame, body + IPTS_HEATMAP_HEADER, le32(body + 5));
            break;
        case 0xff:
            rc = parse_reports(frame, body, bytes);
            break;
        }
        if (rc)
            return rc;
        if (!depth)
            break; /* HID reports can pad the outer frame to the descriptor's size. */
        data += size;
        length -= size;
    }
    return 0;
}

static unsigned neutral_value(const uint8_t *pixels, unsigned cells)
{
    uint16_t counts[256] = {0};
    for (unsigned i = 0; i < cells; i++)
        counts[pixels[i]]++;
    unsigned neutral = 0;
    for (unsigned i = 1; i < 256; i++)
        if (counts[i] >= counts[neutral])
            neutral = i;
    return neutral;
}

static void enqueue(struct surface_heatmap *map, const uint8_t *pixels, unsigned index,
                    unsigned cutoff, unsigned *tail)
{
    unsigned mask = 1U << (index % 8U);
    if ((map->visited[index / 8U] & mask) || pixels[index] >= cutoff)
        return;
    map->visited[index / 8U] |= mask;
    map->pending[(*tail)++] = index;
}

static void add_point(struct surface_heatmap_sample *sample, struct surface_heatmap_point point)
{
    unsigned slot = sample->count;
    if (slot == SURFACE_HEATMAP_CONTACTS) {
        if (point.pressure <= sample->points[slot - 1U].pressure)
            return;
        slot--;
    } else {
        sample->count++;
    }
    while (slot && point.pressure > sample->points[slot - 1U].pressure) {
        sample->points[slot] = sample->points[slot - 1U];
        slot--;
    }
    sample->points[slot] = point;
}

static void report_points(struct surface_heatmap *map, const struct ipts_frame *frame,
                          struct surface_heatmap_sample *sample)
{
    const struct surface_heatmap_format *format = &frame->sample_format;
    const uint8_t *pixels = frame->pixels;
    unsigned rows = format->rows, cols = format->cols;
    unsigned cells = rows * cols, range = format->max - format->min;
    unsigned neutral = neutral_value(pixels, cells);
    unsigned activation = (range * IPTS_ACTIVATION + 254U) / 255U;
    unsigned deactivation = (range * IPTS_DEACTIVATION + 254U) / 255U;
    sample->has_contacts = true;
    if (neutral <= activation)
        return;
    memset(map->visited, 0, (cells + 7U) / 8U);

    for (unsigned start = 0; start < cells; start++) {
        if (pixels[start] >= neutral - activation)
            continue;
        unsigned tail = 0;
        enqueue(map, pixels, start, neutral - deactivation, &tail);
        unsigned sx = 0, sy = 0, weight = 0, peak = 0;
        for (unsigned head = 0; head < tail; head++) {
            unsigned index = map->pending[head], x = index % cols, y = index / cols;
            unsigned value = neutral - pixels[index];
            sx += x * value;
            sy += y * value;
            weight += value;
            if (value > peak)
                peak = value;
            if (x)
                enqueue(map, pixels, index - 1U, neutral - deactivation, &tail);
            if (x + 1U < cols)
                enqueue(map, pixels, index + 1U, neutral - deactivation, &tail);
            if (y)
                enqueue(map, pixels, index - cols, neutral - deactivation, &tail);
            if (y + 1U < rows)
                enqueue(map, pixels, index + cols, neutral - deactivation, &tail);
        }
        if (tail < 2)
            continue;
        unsigned x = (uint64_t)sx * SURFACE_HEATMAP_COORD_MAX / (weight * (cols - 1U));
        unsigned y = (uint64_t)sy * SURFACE_HEATMAP_COORD_MAX / (weight * (rows - 1U));
        unsigned pressure = peak * 255U / range;
        add_point(sample, (struct surface_heatmap_point){
            .x = map->invert_x ? SURFACE_HEATMAP_COORD_MAX - x : x,
            .y = map->invert_y ? SURFACE_HEATMAP_COORD_MAX - y : y,
            .pressure = pressure > 255 ? 255 : pressure,
        });
    }
}

int surface_heatmap_decode(struct surface_heatmap *map, const uint8_t *data, size_t length,
                           struct surface_heatmap_sample *sample)
{
    *sample = (struct surface_heatmap_sample){0};
    if (length < 2U + IPTS_FRAME_HEADER)
        return -EIO;
    /* SPI-HID carries the report ID separately. Skip its 16-bit scan time. */
    struct ipts_frame frame = {.dimensions = map->format};
    int rc = parse_frames(&frame, data + 2, length - 2, 0);
    if (rc)
        return rc;
    map->format = frame.dimensions;
    if (frame.has_button)
        map->button = frame.button;
    sample->button = map->button;
    sample->has_button = frame.has_button;
    if (frame.pixels)
        report_points(map, &frame, sample);
    return 0;
}
#endif
