#include "hid-spi.h"
#include "core/errno.h"
#include "core/string.h"
#include "core/timer.h"

static uint16_t le16(const uint8_t *p)
{
    return p[0] | (uint16_t)p[1] << 8;
}

int hid_spi_read_report(struct hid_spi_reader *reader, struct spi_hid_report *report)
{
    uint8_t header[4];
    int rc = reader->io.transfer(reader->io.context, true, HID_SPI_READ, HID_SPI_INPUT_HEADER,
                                 HID_SPI_DUMMY_CYCLES, header, sizeof(header));
    if (rc)
        goto invalid;
    unsigned size = (le16(header + 1) & 0x3fffU) * 4U;
    bool last = (header[2] & 0x40) != 0;
    uint64_t now = timer_get_ticks();
    if ((header[0] & 15U) != 3 || header[3] != 0x5a || size < 4 ||
        size > sizeof(reader->packet) || (reader->max_fragment && size > reader->max_fragment) ||
        (reader->received && now - reader->fragment_start >= MS_TO_TICKS(HID_SPI_TIMEOUT_MS))) {
        rc = -EIO;
        goto invalid;
    }
    rc = reader->io.transfer(reader->io.context, true, HID_SPI_READ, HID_SPI_INPUT_BODY,
                             HID_SPI_DUMMY_CYCLES, reader->packet, size);
    if (rc)
        goto invalid;

    const uint8_t *body = reader->packet;
    if (reader->received || !last) {
        if (!reader->received) {
            reader->expected = (le16(body + 1) + 7U) & ~3U;
            reader->fragment_start = now;
            if (body[0] != HID_SPI_DATA || reader->expected > sizeof(reader->fragment)) {
                rc = -EIO;
                goto invalid;
            }
        }
        size_t total = reader->received + size;
        if ((last && total != reader->expected) || (!last && total >= reader->expected)) {
            rc = -EIO;
            goto invalid;
        }
        memcpy(reader->fragment + reader->received, body, size);
        reader->received = total;
        if (!last)
            return 0;
        body = reader->fragment;
        size = total;
        reader->received = 0;
    }
    unsigned content = le16(body + 1);
    if (content > size - 4U)
        return -EIO;
    *report = (struct spi_hid_report){body[0], body[3], body + 4, content};
    return 1;
invalid:
    reader->received = 0;
    return rc;
}

int hid_spi_output(struct hid_spi_io *io, void *data, size_t bytes)
{
    return io->transfer(io->context, false, HID_SPI_WRITE, HID_SPI_OUTPUT, 0, data, bytes);
}
