/* SPDX-License-Identifier: Apache-2.0 */
#include "wcn7850_runtime.h"
#include "wcn7850_bus.h"
#include "wcn7850_mhi.h"
#include "core/klog.h"
#include "core/errno.h"
#include "core/timer.h"
#include "drivers/firmware/firmware.h"

static int prepare_qmi_images(struct wcn7850_runtime *state)
{
    struct wcn7850_qmi *qmi = &state->qrtr.qmi;
    if (qmi->m3_iova)
        return 0;
    qmi->board_image = driver_firmware_data(state->board_image);
    qmi->board_bytes = driver_firmware_size(state->board_image);
    size_t bytes = driver_firmware_size(state->m3_image);
    uint32_t address;
    int rc = wcn7850_dma_alloc(wcn7850_bus_dma(state->port), state->dev, bytes, &address);
    if (!rc)
        rc = wcn7850_dma_write(wcn7850_bus_dma(state->port), address,
                                    driver_firmware_data(state->m3_image), bytes);
    if (!rc) {
        qmi->m3_iova = address;
        qmi->m3_bytes = bytes;
    }
    return rc;
}

static int wifi_service_event(void *context, unsigned service, const void *packet, size_t length)
{
    struct wcn7850_runtime *state = context;
    if (service == WCN7850_HTC_WMI) {
        int rc = wcn7850_wmi_receive(&state->wmi, packet, length);
        const uint8_t *p = packet;
        if (rc && rc != -EAGAIN && length >= 4)
            klog_event(KLOG_WARN, "SURFACE-WCN", "WMI RX event=0x%x bytes=%u rc=%d\n",
                       p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16, (unsigned)length, rc);
        if (!rc && length >= 4 && p[0] == 6 && p[1] == 0x70 && !p[2])
            rc = wcn7850_tx_management_event(&state->tx, packet, length);
        if (!rc)
            wcn7850_service_wmi(packet, length);
        return rc;
    }
    if (service != WCN7850_HTC_HTT)
        return -EPROTO;
    int rc = wcn7850_htt_receive(&state->htt, packet, length);
    if (rc)
        klog_event(KLOG_WARN, "SURFACE-WCN",
                   "HTT RX rejected type=%d bytes=%u version_sent=%u version_ready=%u rc=%d\n",
                   length ? (int)*(const uint8_t *)packet : -1, (unsigned)length,
                   state->htt.version_sent, state->htt.version_ready, rc);
    return rc;
}

int wcn7850_runtime_start(struct wcn7850_runtime *state, void *arena, const char **stage)
{
    *stage = "MHI IPCR channels";
    state->qrtr.bar = wcn7850_bus_bar(state->port);
    state->qrtr.arena = arena;
    int rc = wcn7850_mhi_ipcr_start(state->qrtr.bar, arena);
    if (!rc) {
        *stage = "QRTR HELLO";
        rc = wcn7850_qrtr_hello(&state->qrtr);
        if (!rc)
            rc = wcn7850_qrtr_flush(&state->qrtr);
    }
    if (!rc)
        state->service_deadline = timer_get_ticks() + MS_TO_TICKS(90000);
    return rc;
}

int wcn7850_runtime_poll(struct wcn7850_runtime *state, const char **stage)
{
    int rc;
    if (state->service_deadline && timer_get_ticks() >= state->service_deadline) {
        if (!state->qrtr.wlfw_port)
            *stage = "QRTR WLFW discovery";
        else if (!state->qrtr.qmi.mode_accepted)
            *stage = "QMI firmware startup";
        else if (!state->wmi.ready)
            *stage = "HTC/WMI ready";
        else
            *stage = "HTT data path ready";
        return -ETIMEDOUT;
    }
    *stage = "MSI acknowledgement";
    rc = wcn7850_bus_poll_msi(state->port);
    if (!rc) {
        *stage = "MHI IPCR poll";
        rc = wcn7850_mhi_poll(state->qrtr.bar, state->qrtr.arena,
                                   wcn7850_qrtr_receive, &state->qrtr);
        if (rc == -EAGAIN)
            rc = 0;
    }
    if (!rc)
        rc = wcn7850_qrtr_flush(&state->qrtr);
    if (!rc && state->qrtr.qmi.registered) {
        *stage = "QMI firmware files";
        rc = prepare_qmi_images(state);
    }
    if (!rc && state->qrtr.qmi.memory_requested && !state->qrtr.qmi.memory_allocated) {
        *stage = "QMI DMA memory";
        rc = wcn7850_qmi_allocate_memory(&state->qrtr.qmi, wcn7850_bus_dma(state->port), state->dev);
    }
    if (!rc && state->qrtr.qmi.target_ready) {
        *stage = "QMI board selection";
        rc = wcn7850_qmi_select_board(&state->qrtr.qmi, state->subvendor, state->subdevice);
    }
    if (!rc && state->qrtr.qmi.m3_accepted && state->qrtr.qmi.firmware_ready) {
        *stage = "CE DMA preparation";
        rc = wcn7850_ce_prepare(&state->ce, state->port, state->dev, &state->qrtr.qmi);
        if (!rc) {
            *stage = "DP DMA preparation";
            rc = wcn7850_dp_prepare(&state->dp, state->port, state->dev, &state->qrtr.qmi);
        }
    }
    if (!rc) {
        uint64_t ticks = timer_get_ticks();
        uint64_t ms = (ticks / TICKS_PER_SEC) * 1000 +
                      (ticks % TICKS_PER_SEC) * 1000 / TICKS_PER_SEC;
        *stage = "QMI handshake";
        rc = wcn7850_qmi_step(&state->qrtr.qmi, &state->qrtr, ms);
        if (!rc && state->qrtr.qmi.mode_accepted) {
            *stage = "CE queue startup";
            rc = wcn7850_ce_start(&state->ce);
            if (!rc) {
                *stage = "DP cookie table preparation";
                rc = wcn7850_cc_prepare(&state->cc, state->port, state->dev, &state->qrtr.qmi);
            }
            if (!rc) {
                *stage = "DP queue startup";
                rc = wcn7850_dp_start(&state->dp);
            }
            if (!rc) {
                state->htc.ce = &state->ce;
                state->htc.receive = wifi_service_event;
                state->htc.context = state;
                state->wmi.htc = &state->htc;
                state->htt.htc = &state->htc;
                state->htt.dp = &state->dp;
                *stage = "CE receive";
                rc = wcn7850_ce_poll(&state->ce, wcn7850_htc_receive, &state->htc);
            }
            if (!rc) {
                *stage = "HTC services";
                rc = wcn7850_htc_step(&state->htc, ms);
            }
            if (!rc) {
                if (wcn7850_wmi_capabilities_ready(&state->wmi)) {
                    *stage = "DP cookie conversion";
                    rc = wcn7850_cc_enable(&state->cc);
                    if (!rc)
                        state->wmi.data_path_prepared = state->dp.started && state->cc.enabled;
                }
            }
            if (!rc) {
                *stage = "WMI initialization";
                rc = wcn7850_wmi_step(&state->wmi, ms);
            }
            if (!rc && state->wmi.ready) {
                state->rx.deliver = wcn7850_service_rx;
                state->tx.complete = wcn7850_service_tx;
                *stage = "RX buffer preparation";
                rc = wcn7850_rx_prepare(&state->rx, &state->dp, &state->cc, state->dev);
                if (!rc) {
                    *stage = "RX queues";
                    rc = wcn7850_rx_poll(&state->rx);
                }
                if (!rc) {
                    *stage = "HTT data path";
                    unsigned checkpoint = 1 + state->htt.rings_sent + state->htt.filters_sent;
                    if (!state->htt.version_ready || state->htt.configured ||
                        (state->rx.refill_primed && wcn7850_wmi_checkpoint(&state->wmi, checkpoint, ms)))
                        rc = wcn7850_htt_step(&state->htt, &state->wmi, ms);
                }
                if (!rc && state->htt.configured) {
                    *stage = "TX buffer preparation";
                    rc = wcn7850_tx_prepare(&state->tx, &state->dp, &state->cc, &state->htc, state->dev);
                    if (!rc) {
                        *stage = "TX completions";
                        rc = wcn7850_tx_poll(&state->tx);
                    }
                    if (!rc) {
                        *stage = "Station transport";
                        rc = wcn7850_service_bind(state->dev, &state->wmi, &state->htt, &state->tx, &state->reo, state->platform_mac);
                        if (!rc) {
                            if (state->service_deadline)
                                klog_event(KLOG_INFO, "SURFACE-WCN",
                                           "station transport bound after HTT configuration\n");
                            state->recovery_attempts = 0;
                            state->service_deadline = 0;
                        }
                    }
                    if (!rc)
                        state->reo.ready = wcn7850_service_peer;
                    if (!rc) {
                        *stage = "Peer RX queues";
                        rc = wcn7850_reo_step(&state->reo, &state->htt, &state->dp, ms);
                    }
                    if (!rc) {
                        *stage = "Station commands";
                        for (unsigned budget = 0; budget < 16; budget++) {
                            int consumed = wcn7850_service_poll();
                            if (consumed < 0) {rc = consumed; break;}
                            if (!consumed) break;
                        }
                    }
                }
            }
        }
    }
    return rc;
}
