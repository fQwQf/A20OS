#ifndef A20_SURFACE_WCN_MHI_H
#define A20_SURFACE_WCN_MHI_H

#include "core/types.h"

#define SURFACE_WCN_MHI_MMIO_BYTES (64U << 10)
#define SURFACE_WCN_MHI_FW_MAX (7U << 20)

/* Single workqueue owner serializes poll, transmit and teardown. Received
 * payloads are borrowed until the callback returns. A negative callback
 * result leaves the receive descriptor owned by the host for retry. */
typedef int (*surface_wcn_mhi_receive_t)(void *context, const void *packet, size_t length);
int surface_wcn_mhi_ipcr_start(volatile uint8_t *bar, void *arena);
int surface_wcn_mhi_poll(volatile uint8_t *bar, void *arena,
                         surface_wcn_mhi_receive_t receive, void *context);
int surface_wcn_mhi_send(volatile uint8_t *bar, void *arena, const void *packet, size_t length);

int surface_wcn_mhi_boot(volatile uint8_t *bar, void *arena, uint32_t arena_dma,
                         const void *image, size_t length, const bool *closing,
                         bool *dma_published);
int surface_wcn_mhi_reset(volatile uint8_t *bar);
int surface_wcn_mhi_reset_for_boot(volatile uint8_t *bar);

#endif
