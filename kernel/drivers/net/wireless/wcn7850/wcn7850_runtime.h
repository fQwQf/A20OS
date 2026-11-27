/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "wcn7850_qrtr.h"
#include "wcn7850_ce.h"
#include "wcn7850_htc.h"
#include "wcn7850_wmi.h"
#include "wcn7850_cc.h"
#include "wcn7850_dp.h"
#include "wcn7850_htt.h"
#include "wcn7850_rx.h"
#include "wcn7850_tx.h"
#include "wcn7850_service.h"
#include "wcn7850_reo.h"

struct wcn7850_runtime {
    struct device *dev;
    struct wcn7850_bus *port;
    struct driver_firmware *board_image, *m3_image;
    uint16_t subvendor, subdevice;
    struct wcn7850_station_mac platform_mac;
    unsigned recovery_attempts;
    uint64_t service_deadline;
    struct wcn7850_qrtr qrtr;
    struct wcn7850_ce ce;
    struct wcn7850_htc htc;
    struct wcn7850_wmi wmi;
    struct wcn7850_cc cc;
    struct wcn7850_dp dp;
    struct wcn7850_htt htt;
    struct wcn7850_rx rx;
    struct wcn7850_tx tx;
    struct wcn7850_reo reo;
};

int wcn7850_runtime_start(struct wcn7850_runtime *, void *arena, const char **stage);
int wcn7850_runtime_poll(struct wcn7850_runtime *, const char **stage);
