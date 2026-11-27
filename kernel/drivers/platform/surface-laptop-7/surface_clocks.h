/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_SURFACE_CLOCKS_H
#define A20_SURFACE_CLOCKS_H
#include "drivers/core/protocol.h"
#include "drivers/bus/platform_bus.h"
#define SURFACE_CLOCK_PLL 0x100U
#define SURFACE_CLOCK_REGISTERS 6U
struct surface_clock_client {
    driver_endpoint_t *endpoint;
    uint32_t votes[SURFACE_CLOCK_REGISTERS];
};
extern platform_device_t surface_clocks;
/* Task-context operations. A client is not copyable after get(); callers
 * serialize operations on the same client. Different clients may run in
 * parallel. get() adds a provider dependency. A failed put()
 * retains the endpoint and votes so the consumer's stop action can retry. */
int surface_clock_get(struct device *consumer, struct surface_clock_client *);
int surface_clock_read(struct surface_clock_client *, unsigned offset, uint32_t *);
int surface_clock_vote(struct surface_clock_client *, unsigned offset, uint32_t mask, bool enable);
int surface_clock_clear(struct surface_clock_client *);
int surface_clock_put(struct surface_clock_client *);
#endif
