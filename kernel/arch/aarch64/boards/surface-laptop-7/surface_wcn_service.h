/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_SURFACE_WCN_SERVICE_H
#define A20_SURFACE_WCN_SERVICE_H
#include "drivers/core/driver_class.h"
struct surface_wcn_wmi;
struct surface_wcn_htt;
struct surface_wcn_tx;
struct surface_wcn_rx_info;
struct surface_wcn_htt_peer;
struct surface_wcn_reo;
extern const net_dev_ops_t surface_wcn_net_ops;
int surface_wcn_service_bind(struct device *, struct surface_wcn_wmi *, struct surface_wcn_htt *, struct surface_wcn_tx *, struct surface_wcn_reo *);
void surface_wcn_service_unbind(struct device *);
bool surface_wcn_service_needs_restart(struct device *);
/* Only after endpoint DMA has stopped and the old owner has closed. */
void surface_wcn_service_discard_owner(void);
int surface_wcn_service_new_generation(void);
/* One command: 1 consumed, 0 idle/backpressured, negative transport error. */
int surface_wcn_service_poll(void);
void surface_wcn_service_wmi(const void *, size_t);
void surface_wcn_service_rx(void *, const void *, size_t, const struct surface_wcn_rx_info *);
void surface_wcn_service_tx(void *, uint32_t identifier, bool acked);
void surface_wcn_service_peer(const struct surface_wcn_htt_peer *);
extern const struct driver_devfs_file_ops surface_wcn_file_ops;

#endif
