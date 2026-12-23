/* SPDX-License-Identifier: Apache-2.0
 *
 * A20OS Native ABI CLX Seat & Compute Fusion bindings ("para.seat.*").
 *
 * Wraps the four Para Seat services over A20OS Native CLX channels
 * (syscalls 0x0520..0x0526):
 *   - "para.seat.ctrl"    : Reliable CALL/CALL_REPLY session, 15W OTG & clipboard
 *   - "para.seat.display" : A20_CLUSTER_EXPORT_ONEWAY lossless RGB 4:4:4 dirty tiles
 *   - "para.seat.hid"     : Batched evdev keyboard/touchpad/scroll + focus_release
 *   - "para.seat.work"    : A20_CLUSTER_EXPORT_WORK (CW/1) compute slice offload
 */
#ifndef _A20_PARA_SEAT_NATIVE_H
#define _A20_PARA_SEAT_NATIVE_H

#include "a20_cluster.h"
#include "a20_channel.h"
#include "../../kernel/include/uapi/a20/para_seat.h"

typedef struct a20_para_seat_exports {
    a20_handle_t ctrl_server;
    a20_handle_t display_server;
    a20_handle_t hid_server;
    a20_handle_t work_server;
    uint32_t     ctrl_slot;
    uint32_t     display_slot;
    uint32_t     hid_slot;
    uint32_t     work_slot;
} a20_para_seat_exports_t;

static inline a20_status_t
a20_para_seat_export_all(a20_para_seat_exports_t *out, int enable_cw1_work)
{
    if (!out)
        return -A20_ERR_INVALID_ARGUMENT;

    a20_handle_t cli = A20_HANDLE_NULL;
    a20_status_t r;

    out->ctrl_server = A20_HANDLE_NULL;
    out->display_server = A20_HANDLE_NULL;
    out->hid_server = A20_HANDLE_NULL;
    out->work_server = A20_HANDLE_NULL;

    r = a20_channel_create(0, &out->ctrl_server, &cli);
    if (!a20_status_is_ok(r))
        return r;
    r = a20_cluster_export(cli, PARA_SEAT_SVC_CTRL, 0U, &out->ctrl_slot);
    a20_hdl_close(cli);
    if (!a20_status_is_ok(r))
        return r;

    r = a20_channel_create(0, &out->display_server, &cli);
    if (!a20_status_is_ok(r))
        return r;
    r = a20_cluster_export(cli, PARA_SEAT_SVC_DISPLAY,
                           A20_CLUSTER_EXPORT_ONEWAY, &out->display_slot);
    a20_hdl_close(cli);
    if (!a20_status_is_ok(r))
        return r;

    r = a20_channel_create(0, &out->hid_server, &cli);
    if (!a20_status_is_ok(r))
        return r;
    r = a20_cluster_export(cli, PARA_SEAT_SVC_HID, 0U, &out->hid_slot);
    a20_hdl_close(cli);
    if (!a20_status_is_ok(r))
        return r;

    if (enable_cw1_work) {
        r = a20_channel_create(0, &out->work_server, &cli);
        if (!a20_status_is_ok(r))
            return r;
        r = a20_cluster_export(cli, PARA_SEAT_SVC_WORK,
                               A20_CLUSTER_EXPORT_WORK, &out->work_slot);
        a20_hdl_close(cli);
        if (!a20_status_is_ok(r))
            return r;
    } else {
        out->work_slot = 0U;
    }
    return A20_OK;
}

static inline a20_status_t
a20_para_seat_connect_display(const a20_node_id_t *sink_node,
                              uint32_t display_slot,
                              uint64_t expected_epoch,
                              a20_handle_t *out_ep)
{
    if (expected_epoch != 0ULL)
        return a20_cluster_connect_bound(sink_node, display_slot,
                                         expected_epoch, out_ep);
    return a20_cluster_connect(sink_node, display_slot, PARA_SEAT_SVC_DISPLAY,
                               A20_CONNECT_RELIABLE, 1000U, out_ep);
}

#endif /* _A20_PARA_SEAT_NATIVE_H */
