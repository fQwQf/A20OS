#pragma once
#include "drivers/core/driver_class.h"
#include "drivers/core/workqueue.h"
#include "drivers/input/evdev.h"
#include "drivers/input/virtio_input.h"
#include "core/lock.h"
#include "ssh.h"

#define SAM_TARGET 1U
#define SAM_REGISTRY 0x21U
#define SAM_HID 0x15U
#define SAM_HID_INSTANCE 1U
#define SAM_HID_DESC 0x04U
#define SAM_EVENT_ENABLE 1U
#define SAM_EVENT_DISABLE 2U
#define SAM_KEYBOARD_REPORT_ID 1U
#define SAM_KEYBOARD_REPORT_SIZE 12U
#define SAM_KEY_COUNT 10U
#define SAM_EVENTS 128U

struct sam_keyboard {
    void *transport;
    int (*send)(void *, const uint8_t *, size_t);
    int (*drain)(void *);
    unsigned subscribed, ready, closing, reported_key;
    uint8_t seq;
    uint16_t request;
    uint8_t last_seq[8];
    unsigned seq_count, seq_next;
    uint8_t stream[SAM_MAX_FRAME];
    size_t have;
    uint8_t response[SAM_MAX_PAYLOAD - SAM_COMMAND_SIZE];
    size_t response_len;
    uint8_t reply_category, reply_command, reply_instance;
    uint16_t reply_request;
    int received;
    uint8_t previous[SAM_KEYBOARD_REPORT_SIZE];
    spinlock_t events_lock;
    struct input_event events[SAM_EVENTS];
    unsigned head, tail;
    struct driver_workqueue *queue;
    struct driver_work *work;
};
int sam_keyboard_receive(void *context, const uint8_t *data, unsigned count, bool overrun);
int sam_keyboard_start(struct sam_keyboard *);
int sam_keyboard_stop(struct sam_keyboard *);
void sam_keyboard_release(struct sam_keyboard *);
extern const input_dev_ops_t sam_keyboard_ops;
