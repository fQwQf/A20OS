/* HID-over-SPI input framing. One reader per device. */
#pragma once
#include "core/types.h"
#define HID_SPI_INPUT_HEADER 0x1000U
#define HID_SPI_INPUT_BODY 0x1004U
#define HID_SPI_OUTPUT 0x2000U
#define HID_SPI_READ 0xebU
#define HID_SPI_WRITE 0xe2U
#define HID_SPI_DUMMY_CYCLES 8U
#define HID_SPI_DATA 1U
#define HID_SPI_RESET 3U
#define HID_SPI_GET_DEVICE 1U
#define HID_SPI_GET_REPORT 2U
#define HID_SPI_SET_FEATURE 3U
#define HID_SPI_GET_FEATURE 4U
#define HID_SPI_FEATURE_DATA 5U
#define HID_SPI_DEVICE_DESCRIPTOR 7U
#define HID_SPI_REPORT_DESCRIPTOR 8U
#define HID_SPI_FEATURE_ACK 9U
#define HID_SPI_CAPACITY 8192U
#define HID_SPI_TIMEOUT_MS 1000U

struct hid_spi_io {
    void *context;
    int (*transfer)(void *, bool, uint8_t, uint32_t, unsigned, void *, size_t);
};
struct hid_spi_reader {
    struct hid_spi_io io;
    uint8_t packet[HID_SPI_CAPACITY], fragment[HID_SPI_CAPACITY];
    size_t received, expected;
    uint16_t max_fragment;
    uint64_t fragment_start;
};
struct spi_hid_report {
    unsigned type, id;
    const uint8_t *data;
    size_t size;
};

int hid_spi_read_report(struct hid_spi_reader *, struct spi_hid_report *);
int hid_spi_output(struct hid_spi_io *, void *data, size_t bytes);
