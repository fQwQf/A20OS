/* Microsoft Surface Aggregator serial protocol and 045e:006c HID keyboard. */
#include "keyboard.h"
#include "drivers/core/driver_core.h"
#include "core/arch.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/poll.h"
#include "core/timer.h"
#include "core/timekeeping.h"
#include "drivers/input/hid_keyboard.h"
#include "drivers/input/virtio_input.h"

void input_mux_wake(void);

static void ev_push(struct sam_keyboard *sam, unsigned type, unsigned code,
                    int value) {
    unsigned next = (sam->head + 1) % SAM_EVENTS;
    if (next == sam->tail)
        sam->tail = (sam->tail + 1) % SAM_EVENTS;
    sam->events[sam->head] = (struct input_event){
        .type = type, .code = code, .value = value,
    };
    sam->head = next;
}

struct sam_key_events {
    struct sam_keyboard *sam;
    uint8_t pressed[SAM_KEY_COUNT];
    unsigned count;
};

static void sam_key_change(void *context, uint8_t usage, uint16_t code, bool down)
{
    struct sam_key_events *events = context;
    ev_push(events->sam, EV_KEY, code, down);
    if (usage && down)
        events->pressed[events->count++] = usage;
}

static void keyboard_report(struct sam_keyboard *sam, const uint8_t *report,
                            size_t len) {
    if (!sam->ready || len != SAM_KEYBOARD_REPORT_SIZE ||
        report[0] != SAM_KEYBOARD_REPORT_ID)
        return;
    const uint8_t *keys = report + 2;
    const uint8_t *previous = sam->previous + 2;
    for (unsigned i = 0; i < SAM_KEY_COUNT; i++)
        if (keys[i] && keys[i] <= 3) /* HID rollover reports retain old state. */
            return;
    if (!memcmp(sam->previous + 1, report + 1, len - 1))
        return;
    struct hid_key_report now = {.modifiers = report[1], .keys = keys, .key_count = SAM_KEY_COUNT};
    struct hid_key_report old = {.modifiers = sam->previous[1], .keys = previous, .key_count = SAM_KEY_COUNT};
    struct sam_key_events events = {.sam = sam};
    uint64_t flags = spin_lock_irqsave(&sam->events_lock);
    hid_key_changes(&old, &now, sam_key_change, &events);
    ev_push(sam, EV_SYN, SYN_REPORT, 0);
    memcpy(sam->previous, report, len);
    spin_unlock_irqrestore(&sam->events_lock, flags);
    input_mux_wake();
    for (unsigned i = 0; i < events.count; i++)
        hid_keyboard_console_key(events.pressed[i], report[1]);
    if (events.count && !sam->reported_key) {
        sam->reported_key = 1;
        klog_event(KLOG_INFO, "SURFACE-SAM", "first keyboard input delivered\n");
    }
}

static int handle_frame(struct sam_keyboard *sam, const uint8_t *frame) {
    uint8_t type = frame[2], seq = frame[5];
    size_t length = sam_le16(frame + 3);
    if (type == SAM_FRAME_NAK)
        return -EIO;
    if (type != SAM_FRAME_SEQ && type != SAM_FRAME_UNSEQ)
        return 0;
    if (type == SAM_FRAME_SEQ) {
        uint8_t ack[SAM_FRAME_OVERHEAD];
        size_t bytes = sam_make_frame(ack, SAM_FRAME_ACK, seq, NULL, 0);
        int rc = sam->send(sam->transport, ack, bytes);
        if (rc)
            return rc;
        if (memchr(sam->last_seq, seq, sam->seq_count))
            return 0;
        sam->last_seq[sam->seq_next] = seq;
        sam->seq_next = (sam->seq_next + 1) % ARRAY_SIZE(sam->last_seq);
        if (sam->seq_count < ARRAY_SIZE(sam->last_seq))
            sam->seq_count++;
    }
    const uint8_t *payload = frame + SAM_HEADER_SIZE;
    if (length < SAM_COMMAND_SIZE || payload[0] != SAM_COMMAND ||
        payload[2] != 0 || payload[3] != SAM_TARGET)
        return 0;
    size_t len = length - SAM_COMMAND_SIZE;
    const uint8_t *data = payload + SAM_COMMAND_SIZE;
    uint16_t request = sam_le16(payload + 5);
    if (payload[1] == SAM_HID && request == SAM_HID &&
        payload[4] == SAM_HID_INSTANCE && !payload[7]) {
        keyboard_report(sam, data, len);
    } else if (request == sam->reply_request && payload[1] == sam->reply_category &&
               payload[7] == sam->reply_command && payload[4] == sam->reply_instance) {
        memcpy(sam->response, data, len);
        sam->response_len = len;
        sam->received = 1;
    }
    return 0;
}

int sam_keyboard_receive(void *context, const uint8_t *data, unsigned count, bool overrun)
{
    struct sam_keyboard *sam = context;
    if (overrun)
        sam->have = 0;
    int result = 0;
    for (unsigned i = 0; i < count; i++) {
        sam->stream[sam->have++] = data[i];
        int frame;
        while ((frame = sam_frame_size(sam->stream, sam->have)) != 0) {
            if (frame > 0) {
                int rc = handle_frame(sam, sam->stream);
                if (rc)
                    result = rc;
            } else {
                frame = 1;
            }
            sam->have -= frame;
            memmove(sam->stream, sam->stream + frame, sam->have);
        }
    }
    return result;
}

static int sam_exchange(struct sam_keyboard *sam, uint8_t category, uint8_t command,
                        const uint8_t *data, size_t len) {
    uint8_t instance = category == SAM_HID ? SAM_HID_INSTANCE : 0;
    uint8_t payload[SAM_COMMAND_SIZE + 10] = {
        SAM_COMMAND, category, SAM_TARGET, 0, instance, 0, 0, command,
    };
    uint8_t frame[sizeof(payload) + SAM_FRAME_OVERHEAD];
    if (len > 10)
        return -EINVAL;
    if (++sam->request < 39)
        sam->request = 39;
    sam_put16(payload + 5, sam->request);
    if (len)
        memcpy(payload + SAM_COMMAND_SIZE, data, len);
    size_t bytes = sam_make_frame(frame, SAM_FRAME_SEQ, sam->seq++, payload,
                                  SAM_COMMAND_SIZE + len);
    sam->reply_category = category;
    sam->reply_command = command;
    sam->reply_instance = instance;
    sam->reply_request = sam->request;
    sam->received = 0;
    int rc = -ETIMEDOUT;
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        rc = sam->send(sam->transport, frame, bytes);
        if (rc)
            break;
        const uint64_t deadline = timer_get_ticks() + MS_TO_TICKS(110);
        do {
            rc = sam->drain(sam->transport);
            if (rc || sam->received)
                break;
            arch_cpu_relax();
        } while (timer_get_ticks() < deadline);
        if (sam->received || (rc && rc != -EIO))
            break;
        rc = -ETIMEDOUT;
    }
    sam->reply_request = 0;
    return sam->received && !rc ? 0 : rc ? rc : -ETIMEDOUT;
}

static int sam_subscribe(struct sam_keyboard *sam, uint8_t command) {
    static const uint8_t data[] = {SAM_HID, 0, SAM_HID, 0, SAM_HID_INSTANCE};
    int rc = sam_exchange(sam, SAM_REGISTRY, command, data, sizeof(data));
    if (rc)
        return rc;
    return sam->response_len == 1 && !sam->response[0] ? 0 : -EIO;
}

static int sam_check_keyboard(struct sam_keyboard *sam) {
    /* Match the first keyboard input collection of 045e:006c as observed
     * on Romulus13: report ID 1, 8 modifiers and ten usage bytes. */
    static const uint8_t prefix[] = {
        0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01,
        0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08,
        0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x81, 0x02,
        0x75, 0x08, 0x95, 0x0a, 0x19, 0x00, 0x29, 0x91,
        0x26, 0xff, 0x00, 0x81, 0x00,
    };
    const uint8_t request[] = {1, 0, 0, 0, 0, 0x76, 0, 0, 0, 0};
    int rc = sam_exchange(sam, SAM_HID, SAM_HID_DESC, request, sizeof(request));
    if (rc)
        return rc;
    if (sam->response_len < sizeof(request) + sizeof(prefix) ||
        sam->response[0] != 1 || sam_le16(sam->response + 1) ||
        sam_le16(sam->response + 3) ||
        memcmp(sam->response + sizeof(request), prefix, sizeof(prefix)))
        return -EPROTONOSUPPORT;
    return 0;
}

static void sam_seed_wallclock(struct sam_keyboard *sam)
{
    if (timekeeping_wallclock_from_hw())
        return;
    /* SAM category 1, instance 0, command 0x10 returns LE Unix seconds. */
    int rc = sam_exchange(sam, 1, 0x10, NULL, 0);
    if (!rc && sam->response_len == 4) {
        uint32_t seconds = sam_le16(sam->response) |
                           (uint32_t)sam_le16(sam->response + 2) << 16;
        if (seconds >= 946684800U) {
            timekeeping_wallclock_set_hw(seconds);
            return;
        }
    }
    klog_event(KLOG_WARN, "SURFACE-SAM", "RTC unavailable or uninitialized\n");
}

static void sam_poll(void *context) {
    struct sam_keyboard *sam = context;
    if (__atomic_load_n(&sam->closing, __ATOMIC_ACQUIRE))
        return;
    (void)sam->drain(sam->transport);
    (void)driver_work_schedule(sam->work, timer_get_ticks() + MS_TO_TICKS(5));
}

int sam_keyboard_stop(struct sam_keyboard *sam)
{
    __atomic_store_n(&sam->closing, 1, __ATOMIC_RELEASE);
    if (sam->queue) {
        int rc = driver_workqueue_destroy(&sam->queue,
                                         timer_get_ticks() + MS_TO_TICKS(1000));
        if (rc)
            return rc;
    }
    sam->ready = 0;
    if (sam->subscribed) {
        int rc = sam_subscribe(sam, SAM_EVENT_DISABLE);
        if (rc)
            return rc;
        sam->subscribed = 0;
    }
    return 0;
}

void sam_keyboard_release(struct sam_keyboard *sam)
{
    if (sam->work)
        driver_work_put(sam->work);
}

int sam_keyboard_start(struct sam_keyboard *sam)
{
    spin_init(&sam->events_lock);
    sam->seq = (uint8_t)timer_get_ticks();
    sam->request = 0x200;
    /* The EC can queue input while the display is marked off. */
    int rc = sam_exchange(sam, 1, 0x16, NULL, 0);
    if (rc)
        klog_event(KLOG_WARN, "SURFACE-SAM", "display-on handshake failed (%d)\n", rc);
    sam_seed_wallclock(sam);
    rc = sam_check_keyboard(sam);
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-SAM", "keyboard descriptor request failed (%d)\n", rc);
        return rc;
    }
    rc = sam_subscribe(sam, SAM_EVENT_ENABLE);
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-SAM", "keyboard subscription failed (%d)\n", rc);
        return rc;
    }
    sam->subscribed = 1;
    sam->queue = driver_workqueue_create();
    if (!sam->queue)
        return -ENOMEM;
    sam->work = driver_work_create(sam->queue, sam_poll, sam);
    if (!sam->work)
        return -ENOMEM;
    sam->ready = 1;
    rc = driver_work_schedule(sam->work, 0);
    if (rc < 0)
        return rc;
    return 0;
}

static int sam_read(struct device *dev, void *buf, size_t count) {
    struct sam_keyboard *sam = dev->drv_priv;
    struct input_event *events = buf;
    size_t written = 0;
    uint64_t flags = spin_lock_irqsave(&sam->events_lock);
    while (sam->head != sam->tail && count - written >= sizeof(*events)) {
        *events++ = sam->events[sam->tail];
        sam->tail = (sam->tail + 1) % SAM_EVENTS;
        written += sizeof(*events);
    }
    spin_unlock_irqrestore(&sam->events_lock, flags);
    return written;
}

static int sam_ioctl(struct device *dev, unsigned long req, void *buf) {
    (void)dev;
    if (req != INPUT_IOCTL_GET_INFO)
        return -ENOTTY;
    struct input_device_info *info = buf;
    memset(info, 0, sizeof(*info));
    strncpy(info->name, "Surface SAM keyboard", sizeof(info->name) - 1);
    info->id = (struct input_id){.bustype = 0x19, .vendor = 0x045e, .product = 0x006c};
    input_info_bit(info, EV_SYN, SYN_REPORT);
    hid_keyboard_set_capabilities(info);
    return 0;
}

static int sam_input_poll(struct device *dev, short events) {
    struct sam_keyboard *sam = dev->drv_priv;
    uint64_t flags = spin_lock_irqsave(&sam->events_lock);
    int ready = sam->head != sam->tail;
    spin_unlock_irqrestore(&sam->events_lock, flags);
    return ready ? events & POLLIN : 0;
}

const input_dev_ops_t sam_keyboard_ops = {
    .read = sam_read,
    .ioctl = sam_ioctl,
    .poll = sam_input_poll,
};
