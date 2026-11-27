/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_WCN7850_SERVICE_H
#define A20_WCN7850_SERVICE_H
#include "drivers/core/driver_class.h"
struct wcn7850_wmi;
struct wcn7850_htt;
struct wcn7850_tx;
struct wcn7850_rx_info;
struct wcn7850_htt_peer;
struct wcn7850_reo;
extern const net_dev_ops_t wcn7850_net_ops;
/* Optional station address supplied by platform firmware, with its log source. */
struct wcn7850_station_mac { const uint8_t *bytes; const char *source; };
int wcn7850_service_bind(struct device *, struct wcn7850_wmi *, struct wcn7850_htt *, struct wcn7850_tx *, struct wcn7850_reo *, struct wcn7850_station_mac platform_mac);
void wcn7850_service_unbind(struct device *);
bool wcn7850_service_needs_restart(struct device *);
/* Only after endpoint DMA has stopped and the old owner has closed. */
void wcn7850_service_discard_owner(void);
int wcn7850_service_new_generation(void);
/* One command: 1 consumed, 0 idle/backpressured, negative transport error. */
int wcn7850_service_poll(void);
void wcn7850_service_wmi(const void *, size_t);
void wcn7850_service_rx(void *, const void *, size_t, const struct wcn7850_rx_info *);
void wcn7850_service_tx(void *, uint32_t identifier, bool acked);
void wcn7850_service_peer(const struct wcn7850_htt_peer *);
extern const struct driver_devfs_file_ops wcn7850_file_ops;

#endif
