/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef A20_WCN7850_TRANSPORT_H
#define A20_WCN7850_TRANSPORT_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "uapi/a20/wcn7850.h"
struct wcn_transport;
typedef void (*wcn_transport_event_fn)(void *,unsigned type,uint32_t identifier,const void *,size_t);
/* Events run on the receive thread. Queue station work there; synchronous
 * WMI commands must run on another thread so replies can keep arriving. */
int wcn_transport_open(struct wcn_transport **,wcn_transport_event_fn,void *,struct a20_wcn_info *);
/* Runs on the caller's thread; the independent event thread keeps receiving
 * command results and firmware events while the station holds its mutex. */
int wcn_transport_command(struct wcn_transport *,const void *,size_t);
/* Completes only after REO hardware confirms the queue update. */
int wcn_transport_reorder(struct wcn_transport *,const struct a20_wcn_reorder *);
/* TX identifiers are nonzero even numbers. Odd identifiers belong to WMI
 * submissions; completion and submission acknowledgements stay distinct. */
int wcn_transport_transmit(struct wcn_transport *,uint32_t identifier,const struct a20_wcn_tx *,size_t);
int wcn_transport_ethernet(struct wcn_transport *,const void *,size_t);
int wcn_transport_carrier(struct wcn_transport *,bool);
int wcn_transport_error(struct wcn_transport *);
/* First stop/join station command producers. Do not close from the event
 * callback, or race close with a command that still uses this object. */
void wcn_transport_close(struct wcn_transport *);
#endif
