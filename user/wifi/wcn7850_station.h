/* SPDX-License-Identifier: GPL-2.0 */
#ifndef A20_WCN7850_STATION_H
#define A20_WCN7850_STATION_H
#include "wcn7850_protocol.h"
#include "wcn7850_transport.h"
struct wcn_network {
    uint8_t bssid[6],ssid[32],ssid_length,security;
    uint16_t frequency;
    int signal;
};
struct wcn_station_status {
    unsigned state,authorized,frequency,tx,rx;
    int error;
};
#define WCN_STATION_IDLE 0U
#define WCN_STATION_CONNECTED 4U
/* Construct before publishing the event callback, then call up. Changed is
 * a notification only: it can run while the station's mutex is held. */
int wcn_station_construct(struct wcn_transport *,const struct a20_wcn_info *,const struct wcn_channel *,size_t,
                            void (*changed)(void *),void *);
int wcn_station_up(void);
void wcn_station_event(unsigned,uint32_t,const void *,size_t);
int wcn_station_scan(const uint8_t *ssid,size_t);
int wcn_station_scanning(void); /* 1 running, 0 complete, negative errno */
/* Waits for matching scan completion; failure requires station recovery. */
int wcn_station_cancel_scan(void);
int wcn_station_error(void); /* Fatal adapter error, excludes authentication failures. */
unsigned wcn_station_networks(struct wcn_network *,unsigned);
int wcn_station_join(const uint8_t *,size_t,const uint8_t *,size_t);
void wcn_station_leave(void);
void wcn_station_status(struct wcn_station_status *);
void wcn_station_down(void);
/* Stop the transport event thread after down, before destroy. */
void wcn_station_destroy(void);
#endif
