#ifndef A20_SURFACE_SSH_H
#define A20_SURFACE_SSH_H

#include "core/string.h"
#include "core/types.h"

#define SAM_FRAME_SEQ 0x80
#define SAM_FRAME_UNSEQ 0x00
#define SAM_FRAME_ACK 0x40
#define SAM_FRAME_NAK 0x04
#define SAM_COMMAND 0x80
#define SAM_HEADER_SIZE 8
#define SAM_COMMAND_SIZE 8
#define SAM_FRAME_OVERHEAD 10
/* HID descriptor replies on this endpoint are at most 128 bytes plus
 * the eight byte command header. Leave space for future reports. */
#define SAM_MAX_PAYLOAD 192
#define SAM_MAX_FRAME (SAM_MAX_PAYLOAD + SAM_FRAME_OVERHEAD)

static inline uint16_t sam_le16(const uint8_t *p) {
    return p[0] | ((uint16_t)p[1] << 8);
}

static inline void sam_put16(uint8_t *p, uint16_t value) {
    p[0] = value;
    p[1] = value >> 8;
}

static inline uint16_t sam_crc(const uint8_t *data, size_t len) {
    uint16_t crc = 0xffff;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (unsigned bit = 0; bit < 8; bit++)
            crc = (crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0);
    }
    return crc;
}

static inline size_t sam_make_frame(uint8_t *out, uint8_t type, uint8_t seq,
                                    const uint8_t *payload, size_t len) {
    out[0] = 0xaa;
    out[1] = 0x55;
    out[2] = type;
    sam_put16(out + 3, len);
    out[5] = seq;
    sam_put16(out + 6, sam_crc(out + 2, 4));
    if (len)
        memcpy(out + SAM_HEADER_SIZE, payload, len);
    sam_put16(out + SAM_HEADER_SIZE + len, sam_crc(payload, len));
    return len + SAM_FRAME_OVERHEAD;
}

/* A valid prefix returns its frame length. An incomplete prefix is 0.
 * A bad sync, header or checksum consumes one byte and tries again. */
static inline int sam_frame_size(const uint8_t *frame, size_t have) {
    if (!have)
        return 0;
    if (frame[0] != 0xaa)
        return -1;
    if (have < 2)
        return 0;
    if (frame[1] != 0x55)
        return -1;
    if (have < SAM_HEADER_SIZE)
        return 0;
    size_t len = sam_le16(frame + 3);
    if (len > SAM_MAX_PAYLOAD || sam_le16(frame + 6) != sam_crc(frame + 2, 4))
        return -1;
    if (have < len + SAM_FRAME_OVERHEAD)
        return 0;
    if (sam_le16(frame + SAM_HEADER_SIZE + len) !=
        sam_crc(frame + SAM_HEADER_SIZE, len))
        return -1;
    return (int)(len + SAM_FRAME_OVERHEAD);
}

#endif
