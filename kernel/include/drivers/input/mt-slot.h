/* Publish one evdev type-B multitouch slot. Tracking ID -1 means inactive. */
#pragma once
#include "core/input.h"
#include "core/types.h"

#define ABS_MT_SLOT        0x2fU
#define ABS_MT_POSITION_X  0x35U
#define ABS_MT_POSITION_Y  0x36U
#define ABS_MT_TRACKING_ID 0x39U

typedef void (*input_mt_emit_fn)(void *, uint16_t, uint16_t, int32_t);
static inline void input_mt_emit_slot(input_mt_emit_fn emit, void *context, unsigned slot,
                                      int old_id, int id, int x, int y, bool resync)
{
    if (id < 0 && old_id < 0 && !resync)
        return;
    emit(context, EV_ABS, ABS_MT_SLOT, slot);
    if (!resync && old_id >= 0 && id >= 0 && old_id != id)
        emit(context, EV_ABS, ABS_MT_TRACKING_ID, -1);
    if (resync || old_id != id)
        emit(context, EV_ABS, ABS_MT_TRACKING_ID, id);
    if (id >= 0) {
        emit(context, EV_ABS, ABS_MT_POSITION_X, x);
        emit(context, EV_ABS, ABS_MT_POSITION_Y, y);
    }
}
