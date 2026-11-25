#include "surface_workers.h"
/* Microsoft Romulus13 HID-over-SPI precision touchpad (045e:0c77). */
#include "core/errno.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/poll.h"
#include "core/string.h"
#include "core/timer.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_class.h"
#include "drivers/core/driver_register.h"
#include "drivers/core/workqueue.h"
#include "drivers/input/evdev.h"
#include "drivers/input/virtio_input.h"
#include "mm/slab.h"
#include "surface_heatmap.h"
#include "surface_qspi.h"

#ifdef CONFIG_SURFACE_TOUCHPAD
#define HID_SPI_INPUT_HEADER 0x1000U
#define HID_SPI_INPUT_BODY 0x1004U
#define HID_SPI_OUTPUT 0x2000U
#define HID_SPI_READ 0xebU
#define HID_SPI_WRITE 0xe2U
#define HID_SPI_DUMMY_CYCLES 8U
#define HID_SPI_DATA 1U
#define HID_SPI_RESET 3U
#define HID_SPI_GET_DEVICE 1U
#define HID_SPI_GET_REPORT 2U
#define HID_SPI_SET_FEATURE 3U
#define HID_SPI_GET_FEATURE 4U
#define HID_SPI_FEATURE_DATA 5U
#define HID_SPI_DEVICE_DESCRIPTOR 7U
#define HID_SPI_REPORT_DESCRIPTOR 8U
#define HID_SPI_FEATURE_ACK 9U
#define HID_SPI_CAPACITY 8192U
#define HID_SPI_TIMEOUT_MS 1000U
#define IPTS_MODE_REPORT 0x05U
#define IPTS_METADATA_REPORT 0x06U
#define PTP_REPORT 0x81U
#define PTP_CONTACTS SURFACE_HEATMAP_CONTACTS
#define PTP_STRIDE 9U
#define PTP_PAYLOAD (PTP_CONTACTS * PTP_STRIDE + 4U)
#define PTP_X_MAX 12000
#define PTP_Y_MAX 8000
#define PTP_PRESSURE_MAX 2000
#define PTP_POLL_MS 8U
#define PTP_QUEUE_SIZE 256U
#define ABS_MT_SLOT 0x2f
#define ABS_MT_POSITION_X 0x35
#define ABS_MT_POSITION_Y 0x36
#define ABS_MT_TRACKING_ID 0x39
#define BTN_LEFT 0x110

static const uint16_t tool_codes[] = {0x145, 0x14d, 0x14e, 0x14f, 0x148};

/* The HID Digitizer features used by Linux hid-multitouch's mt_set_modes(). */
static const struct {
    uint8_t id, value, width, count, usage[2];
} touchpad_features[] = {
    {0x86, 0, 1, 1, {0x60}},       /* Normal latency */
    {0x84, 3, 8, 1, {0x52}},       /* Precision touchpad mode */
    {0x85, 3, 1, 2, {0x57, 0x58}}, /* Enable contacts and buttons */
};

struct touch_contact {
    bool active;
    uint16_t id, x, y;
    int32_t tracking;
};

struct surface_touchpad {
    struct surface_qspi *bus;
    struct driver_workqueue *queue;
    struct driver_work *work;
    spinlock_t event_lock;
    struct touch_contact slots[PTP_CONTACTS];
    uint16_t tracking, version, max_fragment, descriptor_length;
    bool button, closing, ready, saw_frame;
    bool saw_heatmap, reported_bad_heatmap, has_metadata;
    uint32_t heatmap_reports;
    unsigned heatmap_id;
    struct surface_heatmap heatmap;
    unsigned head, tail;
    struct input_event events[PTP_QUEUE_SIZE];
    uint8_t packet[HID_SPI_CAPACITY];
    uint8_t fragment[HID_SPI_CAPACITY];
    size_t received, expected;
    uint64_t fragment_start, deadline;
    unsigned step, resets, feature;
};

struct spi_hid_report {
    unsigned type, id;
    const uint8_t *data;
    size_t size;
};

void input_mux_wake(void);

static uint16_t le16(const uint8_t *p)
{
    return p[0] | (uint16_t)p[1] << 8;
}

static int read_report(struct surface_touchpad *pad, struct spi_hid_report *report)
{
    uint8_t header[4];
    int rc = surface_qspi_transfer(pad->bus, true, HID_SPI_READ, HID_SPI_INPUT_HEADER,
                                    HID_SPI_DUMMY_CYCLES, header, sizeof(header));
    if (rc)
        goto invalid;
    unsigned size = (le16(header + 1) & 0x3fffU) * 4U;
    bool last = (header[2] & 0x40) != 0;
    uint64_t now = timer_get_ticks();
    if ((header[0] & 15U) != 3 || header[3] != 0x5a || size < 4 ||
        size > sizeof(pad->packet) || (pad->max_fragment && size > pad->max_fragment) ||
        (pad->received && now - pad->fragment_start >= MS_TO_TICKS(HID_SPI_TIMEOUT_MS))) {
        rc = -EIO;
        goto invalid;
    }
    rc = surface_qspi_transfer(pad->bus, true, HID_SPI_READ, HID_SPI_INPUT_BODY,
                               HID_SPI_DUMMY_CYCLES, pad->packet, size);
    if (rc)
        goto invalid;

    const uint8_t *body = pad->packet;
    if (pad->received || !last) {
        if (!pad->received) {
            pad->expected = (le16(body + 1) + 7U) & ~3U;
            pad->fragment_start = now;
            if (body[0] != HID_SPI_DATA || pad->expected > sizeof(pad->fragment)) {
                rc = -EIO;
                goto invalid;
            }
        }
        size_t total = pad->received + size;
        if ((last && total != pad->expected) || (!last && total >= pad->expected)) {
            rc = -EIO;
            goto invalid;
        }
        memcpy(pad->fragment + pad->received, body, size);
        pad->received = total;
        if (!last)
            return 0;
        body = pad->fragment;
        size = total;
        pad->received = 0;
    }
    unsigned content = le16(body + 1);
    if (content > size - 4U)
        return -EIO;
    *report = (struct spi_hid_report){body[0], body[3], body + 4, content};
    return 1;
invalid:
    pad->received = 0;
    return rc;
}

static int request_descriptor(struct surface_touchpad *pad, uint8_t type)
{
    uint8_t body[4] = {type, 0, 0, 0};
    return surface_qspi_transfer(pad->bus, false, HID_SPI_WRITE, HID_SPI_OUTPUT,
                                 0, body, sizeof(body));
}

static int set_feature(struct surface_touchpad *pad)
{
    uint8_t body[8] = {HID_SPI_SET_FEATURE, 1, 0, IPTS_MODE_REPORT, 1, 0, 0, 0};
    if (pad->feature < ARRAY_SIZE(touchpad_features)) {
        body[3] = touchpad_features[pad->feature].id;
        body[4] = touchpad_features[pad->feature].value;
    }
    return surface_qspi_transfer(pad->bus, false, HID_SPI_WRITE, HID_SPI_OUTPUT,
                                 0, body, sizeof(body));
}

/* Check the report's wire layout before using board-specific offsets. The
 * other applications in this composite descriptor have their own report IDs. */
static bool touchpad_descriptor(struct surface_touchpad *pad, const uint8_t *desc, size_t length)
{
    struct {
        unsigned page, width, count, id, maximum;
    } globals = {0}, saved[8];
    unsigned depth = 0, stack = 0, pad_depth = 0, bit = 0;
    unsigned usages[8], usage_count = 0;
    static const struct {
        unsigned offset, page, width, count, usage[3], maximum;
    } fields[] = {
        {0,  0x0d, 1,  3, {0x47, 0x42, 0x32}, 1},
        {8,  0x0d, 16, 1, {0x51}, 65535},
        {24, 0x01, 16, 1, {0x30}, PTP_X_MAX},
        {40, 0x01, 16, 1, {0x31}, PTP_Y_MAX},
        {56, 0x0d, 16, 1, {0x30}, PTP_PRESSURE_MAX},
        {360, 0x0d, 16, 1, {0x56}, 65535},
        {376, 0x0d, 8,  1, {0x54}, 127},
        {384, 0x09, 1,  3, {1, 2, 3}, 1},
    };
    unsigned matched = 0, feature_bits[ARRAY_SIZE(touchpad_features)] = {0}, features = 0;
    uint32_t scan_time = 0, gesture_data = 0;
    bool ipts_mode = false, metadata = false;
    for (size_t i = 0; i < length;) {
        unsigned prefix = desc[i++];
        if (prefix == 0xfe) {
            if (length - i < 2 || desc[i] > length - i - 2)
                return false;
            i += 2 + desc[i];
            continue;
        }
        unsigned n = prefix & 3U;
        n = n == 3 ? 4 : n;
        if (n > length - i)
            return false;
        unsigned val = 0;
        for (unsigned j = 0; j < n; j++)
            val |= (unsigned)desc[i++] << (j * 8);
        unsigned tag = prefix >> 4;
        switch ((prefix >> 2) & 3U) {
        case 1:
            switch (tag) {
            case 0: globals.page = val; break;
            case 2: globals.maximum = val; break;
            case 7: globals.width = val; break;
            case 8: globals.id = val; break;
            case 9: globals.count = val; break;
            case 10:
                if (stack == ARRAY_SIZE(saved))
                    return false;
                saved[stack++] = globals;
                break;
            case 11:
                if (!stack)
                    return false;
                globals = saved[--stack];
                break;
            }
            break;
        case 2:
            if (!tag && usage_count < ARRAY_SIZE(usages))
                usages[usage_count++] = (n == 4 ? val : globals.page << 16 | val);
            break;
        case 0:
            if (tag == 10) {
                depth++;
                if (val == 1 && usage_count && usages[0] == 0x0d0005)
                    pad_depth = depth;
            } else if (tag == 12) {
                if (!depth)
                    return false;
                if (pad_depth == depth)
                    pad_depth = 0;
                depth--;
            } else if (tag == 8 && globals.id == PTP_REPORT) {
                if (!pad_depth || !globals.width || globals.width > 32 ||
                    globals.count > (PTP_PAYLOAD * 8U - bit) / globals.width)
                    return false;
                if (!(val & 1U)) {
                    unsigned index = matched < PTP_CONTACTS * 5U ?
                                     matched % 5U : matched - PTP_CONTACTS * 5U + 5U;
                    if (index >= ARRAY_SIZE(fields))
                        return false;
                    const typeof(*fields) *field = &fields[index];
                    unsigned offset = field->offset;
                    if (index < 5)
                        offset += (matched / 5U) * PTP_STRIDE * 8U;
                    if (val != 2 || bit != offset || globals.width != field->width ||
                        globals.count != field->count || usage_count != field->count ||
                        globals.maximum != field->maximum)
                        return false;
                    for (unsigned j = 0; j < usage_count; j++)
                        if (usages[j] != (field->page << 16 | field->usage[j]))
                            return false;
                    matched++;
                }
                bit += globals.width * globals.count;
            } else if (tag == 8 && globals.id && globals.id < 32U && usage_count == 1) {
                if (!(val & 1U) && usages[0] == 0x0d0056U && globals.width == 16 && globals.count == 1)
                    scan_time |= 1U << globals.id;
                if (usages[0] == 0x0d0061U && globals.width == 8 && globals.count >= 7)
                    gesture_data |= 1U << globals.id;
            } else if (tag == 11) {
                if (val == 2 && usage_count == 1 && globals.width == 8) {
                    if (globals.id == IPTS_MODE_REPORT && usages[0] == 0xff0000c8U && globals.count == 1)
                        ipts_mode = true;
                    if (globals.id == IPTS_METADATA_REPORT && usages[0] == 0x0d0063U && globals.count == 119)
                        metadata = true;
                }
                for (unsigned k = 0; k < ARRAY_SIZE(touchpad_features); k++) {
                    const typeof(*touchpad_features) *feature = &touchpad_features[k];
                    if (globals.id != feature->id)
                        continue;
                    if (!globals.width || globals.width > 8 ||
                        globals.count > (8U - feature_bits[k]) / globals.width)
                        return false;
                    if (!(val & 1U)) {
                        if (feature_bits[k] || val != 2 || globals.width != feature->width ||
                            globals.count != feature->count || usage_count != feature->count)
                            return false;
                        for (unsigned j = 0; j < usage_count; j++)
                            if (usages[j] != (0x0d0000U | feature->usage[j]))
                                return false;
                        features |= 1U << k;
                    }
                    feature_bits[k] += globals.width * globals.count;
                }
            }
            usage_count = 0;
            break;
        }
    }
    for (unsigned k = 0; k < ARRAY_SIZE(feature_bits); k++)
        if (feature_bits[k] != 8)
            return false;
    pad->heatmap_reports = ipts_mode ? scan_time & gesture_data : 0;
    pad->has_metadata = pad->heatmap_reports && metadata;
    return !depth && !stack && bit == PTP_PAYLOAD * 8U &&
           features == (1U << ARRAY_SIZE(touchpad_features)) - 1U &&
           matched == PTP_CONTACTS * 5U + 3U;
}

static void emit(struct surface_touchpad *pad, uint16_t type, uint16_t code, int32_t value)
{
    pad->events[pad->head] = (struct input_event){.type = type, .code = code, .value = value};
    pad->head = (pad->head + 1U) % PTP_QUEUE_SIZE;
}

static void publish_contacts(struct surface_touchpad *pad, struct touch_contact *contacts,
                             unsigned count, bool button)
{
    struct touch_contact next[PTP_CONTACTS] = {0};
    for (unsigned i = 0; i < count; i++)
        for (unsigned j = 0; j < PTP_CONTACTS; j++)
            if (pad->slots[j].active && contacts[i].id == pad->slots[j].id) {
                contacts[i].tracking = pad->slots[j].tracking;
                next[j] = contacts[i];
                break;
            }
    for (unsigned i = 0; i < count; i++) {
        if (contacts[i].tracking)
            continue;
        for (unsigned j = 0; j < PTP_CONTACTS; j++) {
            if (next[j].active)
                continue;
            /* Always reserve zero so it can denote an unassigned contact. */
            pad->tracking = pad->tracking % 65535U + 1U;
            next[j] = contacts[i];
            next[j].tracking = pad->tracking;
            break;
        }
    }

    uint64_t flags = spin_lock_irqsave(&pad->event_lock);
    unsigned free = (pad->tail + PTP_QUEUE_SIZE - pad->head - 1U) % PTP_QUEUE_SIZE;
    bool resync = free < PTP_CONTACTS * 5U + ARRAY_SIZE(tool_codes) + 6U;
    if (resync) {
        pad->head = pad->tail = 0;
        emit(pad, EV_SYN, SYN_DROPPED, 0);
    }
    unsigned previous_count = 0;
    for (unsigned i = 0; i < PTP_CONTACTS; i++)
        previous_count += pad->slots[i].active;
    if (resync || (count == 0) != (previous_count == 0))
        emit(pad, EV_KEY, BTN_TOUCH, count != 0);
    for (unsigned i = 0; i < ARRAY_SIZE(tool_codes); i++)
        if (resync || (count != previous_count && (count == i + 1 || previous_count == i + 1)))
            emit(pad, EV_KEY, tool_codes[i], count == i + 1);
    if (resync || button != pad->button)
        emit(pad, EV_KEY, BTN_LEFT, button);
    const struct touch_contact *primary = NULL;
    for (unsigned i = 0; i < PTP_CONTACTS; i++) {
        const struct touch_contact *c = &next[i], *old = &pad->slots[i];
        if (!resync && !old->active && !c->active)
            continue;
        emit(pad, EV_ABS, ABS_MT_SLOT, i);
        if (old->active && c->active && old->tracking != c->tracking && !resync)
            emit(pad, EV_ABS, ABS_MT_TRACKING_ID, -1);
        if (resync || old->active != c->active || c->tracking != old->tracking)
            emit(pad, EV_ABS, ABS_MT_TRACKING_ID, c->active ? c->tracking : -1);
        if (c->active) {
            emit(pad, EV_ABS, ABS_MT_POSITION_X, c->x);
            emit(pad, EV_ABS, ABS_MT_POSITION_Y, c->y);
            if (!primary || (uint16_t)(pad->tracking - c->tracking) >
                            (uint16_t)(pad->tracking - primary->tracking))
                primary = c;
        }
    }
    if (primary) {
        emit(pad, EV_ABS, ABS_X, primary->x);
        emit(pad, EV_ABS, ABS_Y, primary->y);
    }
    emit(pad, EV_SYN, SYN_REPORT, 0);
    memcpy(pad->slots, next, sizeof(next));
    pad->button = button;
    spin_unlock_irqrestore(&pad->event_lock, flags);
    input_mux_wake();
}

static int pointer_frame(struct surface_touchpad *pad, const uint8_t *data, size_t length)
{
    if (length != PTP_PAYLOAD || data[PTP_PAYLOAD - 2U] > PTP_CONTACTS)
        return -EIO;
    struct touch_contact contacts[PTP_CONTACTS];
    unsigned count = 0;
    for (unsigned i = 0; i < data[PTP_PAYLOAD - 2U]; i++) {
        const uint8_t *p = data + i * PTP_STRIDE;
        /* Confidence and tip switch. Unconfident contacts represent palms. */
        if ((p[0] & 3U) != 3U)
            continue;
        struct touch_contact c = {.active = true, .id = le16(p + 1),
                                  .x = le16(p + 3), .y = le16(p + 5)};
        if (c.x > PTP_X_MAX || c.y > PTP_Y_MAX || le16(p + 7) > PTP_PRESSURE_MAX)
            return -EIO;
        for (unsigned j = 0; j < count; j++)
            if (contacts[j].id == c.id)
                return -EIO;
        contacts[count++] = c;
    }
    publish_contacts(pad, contacts, count, (data[PTP_PAYLOAD - 1U] & 1U) != 0);
    return 0;
}

static uint16_t new_heatmap_id(struct surface_touchpad *pad)
{
    for (;;) {
        pad->heatmap_id = pad->heatmap_id % 65535U + 1U;
        unsigned i = 0;
        while (i < PTP_CONTACTS && (!pad->slots[i].active || pad->slots[i].id != pad->heatmap_id))
            i++;
        if (i == PTP_CONTACTS)
            return pad->heatmap_id;
    }
}

static void heatmap_contacts(struct surface_touchpad *pad, const struct surface_heatmap_sample *sample)
{
    struct touch_contact contacts[PTP_CONTACTS] = {0};
    for (unsigned i = 0; i < sample->count; i++) {
        const struct surface_heatmap_point *point = &sample->points[i];
        contacts[i].active = true;
        contacts[i].x = (unsigned)point->x * PTP_X_MAX / SURFACE_HEATMAP_COORD_MAX;
        contacts[i].y = (unsigned)point->y * PTP_Y_MAX / SURFACE_HEATMAP_COORD_MAX;
    }

    unsigned used = 0;
    for (;;) {
        unsigned point = sample->count, slot = PTP_CONTACTS;
        unsigned best = 2200U * 2200U;
        for (unsigned i = 0; i < sample->count; i++) {
            if (contacts[i].id)
                continue;
            for (unsigned j = 0; j < PTP_CONTACTS; j++) {
                if ((used & (1U << j)) || !pad->slots[j].active)
                    continue;
                int dx = (int)contacts[i].x - pad->slots[j].x;
                int dy = ((int)contacts[i].y - pad->slots[j].y) * PTP_X_MAX / PTP_Y_MAX;
                unsigned distance = dx * dx + dy * dy;
                if (distance < best) {
                    best = distance;
                    point = i;
                    slot = j;
                }
            }
        }
        if (point == sample->count)
            break;
        contacts[point].id = pad->slots[slot].id;
        used |= 1U << slot;
    }
    for (unsigned i = 0; i < sample->count; i++)
        if (!contacts[i].id)
            contacts[i].id = new_heatmap_id(pad);
    publish_contacts(pad, contacts, sample->count, sample->button);
}

static void heatmap_report(struct surface_touchpad *pad, const struct spi_hid_report *r)
{
    struct surface_heatmap_sample sample;
    if (surface_heatmap_decode(&pad->heatmap, r->data, r->size, &sample)) {
        if (!pad->reported_bad_heatmap) {
            pad->reported_bad_heatmap = true;
            kwarn("[SURFACE-TOUCHPAD] invalid IPTS report 0x%x (%lu bytes)\n",
                  r->id, (unsigned long)r->size);
        }
        return;
    }
    if (sample.has_contacts) {
        if (!pad->saw_heatmap) {
            pad->saw_heatmap = true;
            publish_contacts(pad, NULL, 0, pad->button);
            kinfo("[SURFACE-TOUCHPAD] first IPTS heatmap, report 0x%x\n", r->id);
        }
        heatmap_contacts(pad, &sample);
    } else if (sample.has_button && sample.button != pad->button) {
        struct touch_contact active[PTP_CONTACTS];
        unsigned count = 0;
        for (unsigned i = 0; i < PTP_CONTACTS; i++)
            if (pad->slots[i].active)
                active[count++] = pad->slots[i];
        publish_contacts(pad, active, count, sample.button);
    }
}

enum touchpad_step {
    STARTUP_RESET, POWER_DELAY, RESET_ASSERTED, WAIT_RESET, WAIT_DEVICE, WAIT_DESCRIPTOR,
    WAIT_METADATA, WAIT_FEATURE, RUNNING,
};

static int start_features(struct surface_touchpad *pad)
{
    pad->step = WAIT_FEATURE;
    pad->feature = 0;
    pad->deadline = timer_get_ticks() + MS_TO_TICKS(HID_SPI_TIMEOUT_MS);
    return set_feature(pad);
}

static void clear_input(struct surface_touchpad *pad)
{
    if (pad->ready)
        publish_contacts(pad, NULL, 0, false);
    pad->ready = pad->saw_heatmap = pad->saw_frame = pad->reported_bad_heatmap = false;
    pad->heatmap.format = (struct surface_heatmap_format){0};
    pad->heatmap.invert_x = pad->heatmap.invert_y = pad->heatmap.button = false;
}

static int handle_report(struct surface_touchpad *pad, const struct spi_hid_report *r)
{
    int rc;
    if (r->type == HID_SPI_RESET) {
        clear_input(pad);
        pad->max_fragment = 0;
        rc = request_descriptor(pad, HID_SPI_GET_DEVICE);
        pad->step = WAIT_DEVICE;
    } else if (pad->step == WAIT_DEVICE && r->type == HID_SPI_DEVICE_DESCRIPTOR && !r->id) {
        if (r->size != 24 || le16(r->data) != 24 || le16(r->data + 2) != 0x0300 ||
            le16(r->data + 12) != 0x045e || le16(r->data + 14) != 0x0c77)
            return -ENODEV;
        pad->max_fragment = le16(r->data + 10);
        pad->descriptor_length = le16(r->data + 4);
        __atomic_store_n(&pad->version, le16(r->data + 16), __ATOMIC_RELAXED);
        if (!pad->descriptor_length || pad->descriptor_length > 4096 ||
            (pad->max_fragment && pad->max_fragment < 4))
            return -EIO;
        rc = request_descriptor(pad, HID_SPI_GET_REPORT);
        pad->step = WAIT_DESCRIPTOR;
    } else if (pad->step == WAIT_DESCRIPTOR && r->type == HID_SPI_REPORT_DESCRIPTOR && !r->id) {
        if (r->size != pad->descriptor_length || !touchpad_descriptor(pad, r->data, r->size))
            return -EOPNOTSUPP;
        if (!pad->has_metadata)
            return start_features(pad);
        uint8_t body[4] = {HID_SPI_GET_FEATURE, 0, 0, IPTS_METADATA_REPORT};
        pad->step = WAIT_METADATA;
        rc = surface_qspi_transfer(pad->bus, false, HID_SPI_WRITE, HID_SPI_OUTPUT,
                                   0, body, sizeof(body));
    } else if (pad->step == WAIT_METADATA && r->type == HID_SPI_FEATURE_DATA &&
               r->id == IPTS_METADATA_REPORT) {
        if (surface_heatmap_metadata(&pad->heatmap, r->data, r->size))
            kwarn("[SURFACE-TOUCHPAD] IPTS metadata invalid, waiting for heatmap dimensions\n");
        return start_features(pad);
    } else if (pad->step == WAIT_FEATURE && r->type == HID_SPI_FEATURE_ACK) {
        if (++pad->feature == ARRAY_SIZE(touchpad_features) + (pad->heatmap_reports != 0)) {
            pad->step = RUNNING;
            pad->ready = true;
            pad->resets = 0;
            kinfo("[SURFACE-TOUCHPAD] 045e:0c77 ready, %u contacts (%s)\n", PTP_CONTACTS,
                  pad->heatmap_reports ? "IPTS heatmap" : "HID contacts");
            return 0;
        }
        rc = set_feature(pad);
    } else if (pad->ready && r->type == HID_SPI_DATA && r->id < 32U &&
               (pad->heatmap_reports & (1U << r->id))) {
        heatmap_report(pad, r);
        return 0;
    } else if (pad->ready && !pad->saw_heatmap && r->type == HID_SPI_DATA && r->id == PTP_REPORT) {
        rc = pointer_frame(pad, r->data, r->size);
        if (!rc && !pad->saw_frame) {
            pad->saw_frame = true;
            kinfo("[SURFACE-TOUCHPAD] first precision touchpad report\n");
        }
        return rc;
    } else {
        return 0;
    }
    pad->deadline = timer_get_ticks() + MS_TO_TICKS(HID_SPI_TIMEOUT_MS);
    return rc;
}

static void touchpad_work(void *context)
{
    struct surface_touchpad *pad = context;
    if (__atomic_load_n(&pad->closing, __ATOMIC_ACQUIRE))
        return;
    uint64_t now = timer_get_ticks();
    int rc = 0;
    if (pad->step == STARTUP_RESET) {
        if (now >= pad->deadline) {
            surface_qspi_power_on(pad->bus);
            pad->step = POWER_DELAY;
            /* Regulator startup, followed by the device's power-on delay. */
            pad->deadline = now + MS_TO_TICKS(1100);
        }
        goto schedule;
    }
    if (pad->step == POWER_DELAY || pad->step == RESET_ASSERTED) {
        if (now < pad->deadline)
            goto schedule;
        surface_qspi_reset(pad->bus, false);
        pad->step = WAIT_RESET;
        pad->deadline = now + MS_TO_TICKS(HID_SPI_TIMEOUT_MS);
    }
    for (unsigned i = 0; i < 8 && surface_qspi_attention(pad->bus); i++) {
        struct spi_hid_report report = {0};
        rc = read_report(pad, &report);
        if (rc > 0)
            rc = handle_report(pad, &report);
        if (rc < 0)
            break;
    }
    if (rc >= 0 && pad->step != RUNNING && timer_get_ticks() >= pad->deadline) {
        if (pad->step == WAIT_METADATA) {
            kwarn("[SURFACE-TOUCHPAD] IPTS metadata timed out, waiting for heatmap dimensions\n");
            rc = start_features(pad);
        } else {
            rc = -ETIMEDOUT;
        }
    }
    if (rc < 0) {
        kwarn("[SURFACE-TOUCHPAD] state %u failed (%d)\n", pad->step, rc);
        clear_input(pad);
        if (rc == -ENODEV || rc == -EOPNOTSUPP || pad->resets++ == 2)
            return;
        pad->received = pad->expected = pad->max_fragment = 0;
        surface_qspi_reset(pad->bus, true);
        pad->step = RESET_ASSERTED;
        pad->deadline = timer_get_ticks() + MS_TO_TICKS(300);
    }
schedule:
    now = timer_get_ticks();
    (void)driver_work_schedule(pad->work,
        pad->step <= RESET_ASSERTED ? pad->deadline : now + MS_TO_TICKS(PTP_POLL_MS));
}

static int touchpad_stop(void *context)
{
    struct surface_touchpad *pad = context;
    __atomic_store_n(&pad->closing, true, __ATOMIC_RELEASE);
    return pad->queue ? driver_workqueue_destroy(&pad->queue,
                          timer_get_ticks() + MS_TO_TICKS(3500)) : 0;
}

static void touchpad_release(void *context)
{
    struct surface_touchpad *pad = context;
    if (pad->work)
        driver_work_put(pad->work);
    kfree(pad);
}

static int touchpad_remove(device_t *dev)
{
    struct surface_touchpad *pad = dev->drv_priv;
    if (!pad)
        return 0;
    int rc = surface_qspi_close(&pad->bus);
    if (!rc)
        dev->drv_priv = NULL;
    return rc;
}

static int touchpad_probe(device_t *dev)
{
    if (!surface_workers_ready())
        return -EPROBE_DEFER;
    int rc = device_probe_use_remove(dev);
    if (rc)
        return rc;
    struct surface_touchpad *pad = kcalloc(1, sizeof(*pad));
    if (!pad)
        return -ENOMEM;
    spin_init(&pad->event_lock);
    rc = device_add_execution_action(dev, touchpad_stop, touchpad_release, pad);
    if (rc) {
        kfree(pad);
        return rc;
    }
    dev->drv_priv = pad;
    rc = surface_qspi_open(dev, &pad->bus);
    if (rc)
        return rc;
    pad->queue = driver_workqueue_create();
    if (!pad->queue)
        return -ENOMEM;
    pad->work = driver_work_create(pad->queue, touchpad_work, pad);
    if (!pad->work)
        return -ENOMEM;
    /* Keep reset asserted before applying power, as in spi_hid_dev_init(). */
    pad->deadline = timer_get_ticks() + MS_TO_TICKS(300);
    rc = driver_work_schedule(pad->work, pad->deadline);
    return rc < 0 ? rc : 0;
}

static int touchpad_read(device_t *dev, void *buffer, size_t count)
{
    struct surface_touchpad *pad = dev->drv_priv;
    struct input_event *out = buffer;
    unsigned n = 0;
    uint64_t flags = spin_lock_irqsave(&pad->event_lock);
    while (pad->head != pad->tail && n < count / sizeof(*out)) {
        out[n++] = pad->events[pad->tail];
        pad->tail = (pad->tail + 1U) % PTP_QUEUE_SIZE;
    }
    spin_unlock_irqrestore(&pad->event_lock, flags);
    return n * sizeof(*out);
}

static int touchpad_poll(device_t *dev, short events)
{
    struct surface_touchpad *pad = dev->drv_priv;
    uint64_t flags = spin_lock_irqsave(&pad->event_lock);
    short ready = pad->head != pad->tail ? POLLIN : 0;
    spin_unlock_irqrestore(&pad->event_lock, flags);
    return events & ready;
}

static int touchpad_ioctl(device_t *dev, unsigned long request, void *buffer)
{
    if (request != INPUT_IOCTL_GET_INFO || !buffer)
        return -ENOTTY;
    struct surface_touchpad *pad = dev->drv_priv;
    struct input_device_info *info = buffer;
    memset(info, 0, sizeof(*info));
    strncpy(info->name, "Microsoft Surface Precision Touchpad", sizeof(info->name) - 1);
    info->id = (struct input_id){.bustype = 0x1c, .vendor = 0x045e, .product = 0x0c77,
                                .version = __atomic_load_n(&pad->version, __ATOMIC_RELAXED)};
    info->properties[0] = (1U << 0) | (1U << 2); /* INPUT_PROP_POINTER | BUTTONPAD */
    input_info_bit(info, EV_SYN, SYN_REPORT);
    input_info_bit(info, EV_KEY, BTN_LEFT);
    input_info_bit(info, EV_KEY, BTN_TOUCH);
    for (unsigned i = 0; i < ARRAY_SIZE(tool_codes); i++)
        input_info_bit(info, EV_KEY, tool_codes[i]);
    /* As in IPTSD's virtual touchpad, publish contacts without pressure axes.
     * Heatmap contrast is not force and triggers libinput's palm threshold. */
    const unsigned axes[] = {ABS_X, ABS_Y, ABS_MT_SLOT, ABS_MT_TRACKING_ID,
                             ABS_MT_POSITION_X, ABS_MT_POSITION_Y};
    for (unsigned i = 0; i < ARRAY_SIZE(axes); i++)
        input_info_bit(info, EV_ABS, axes[i]);
    info->abs[ABS_X] = (struct input_absinfo){.maximum = PTP_X_MAX, .resolution = 100};
    info->abs[ABS_Y] = (struct input_absinfo){.maximum = PTP_Y_MAX, .resolution = 100};
    info->abs[ABS_MT_POSITION_X] = info->abs[ABS_X];
    info->abs[ABS_MT_POSITION_Y] = info->abs[ABS_Y];
    info->abs[ABS_MT_SLOT].maximum = PTP_CONTACTS - 1;
    info->abs[ABS_MT_TRACKING_ID] = (struct input_absinfo){.value = -1, .maximum = 65535};
    return 0;
}

static const input_dev_ops_t touchpad_ops = {
    .read = touchpad_read, .poll = touchpad_poll, .ioctl = touchpad_ioctl,
};
static const firmware_device_id_t touchpad_ids[] = {
    {.id = "a20,romulus13-touchpad"}, {0},
};
static driver_t touchpad_driver = {
    .name = "surface-touchpad", .bus = &platform_bus, .firmware_ids = touchpad_ids,
    .probe = touchpad_probe, .remove = touchpad_remove,
    .class_type = DEV_CLASS_INPUT, .class_ops = &touchpad_ops,
};
DRIVER_REGISTER(touchpad_driver);
#endif
