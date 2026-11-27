#ifndef A20_SURFACE_QSPI_H
#define A20_SURFACE_QSPI_H

#include "drivers/core/driver_core.h"

enum surface_qspi_resource {
    SURFACE_QSPI_SE,
    SURFACE_QSPI_QUP,
    SURFACE_QSPI_GPI,
    SURFACE_QSPI_SE_CLOCK,
    SURFACE_QSPI_AHB_CLOCK,
    SURFACE_QSPI_GPIO_65,
    SURFACE_QSPI_GPIO_76,
    SURFACE_QSPI_GPIO_ATTN,
    SURFACE_QSPI_GPIO_RESET,
};

struct surface_qspi;
int surface_qspi_open(device_t *dev, struct surface_qspi **out);
int surface_qspi_close(struct surface_qspi **bus);
bool surface_qspi_attention(const struct surface_qspi *bus);
void surface_qspi_power_on(struct surface_qspi *bus);
void surface_qspi_reset(struct surface_qspi *bus, bool asserted);
int surface_qspi_transfer(struct surface_qspi *bus, bool read, uint8_t opcode,
                          uint32_t address, unsigned dummy, void *data, size_t size);

#endif
