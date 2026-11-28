#ifndef A20_HID_KEYBOARD_H
#define A20_HID_KEYBOARD_H

#include "core/defs.h"
#include "core/types.h"
#include "drivers/input/evdev.h"
#include "drivers/char/fbcon.h"
#include "drivers/char/uart.h"

static const uint16_t hid_keyboard_modifiers[8] = {
    29, 42, 56, 125, 97, 54, 100, 126,
};

static const uint16_t hid_usage_to_linux[0x74] = {
    [0x04] = 30, [0x05] = 48, [0x06] = 46, [0x07] = 32,
    [0x08] = 18, [0x09] = 33, [0x0a] = 34, [0x0b] = 35,
    [0x0c] = 23, [0x0d] = 36, [0x0e] = 37, [0x0f] = 38,
    [0x10] = 50, [0x11] = 49, [0x12] = 24, [0x13] = 25,
    [0x14] = 16, [0x15] = 19, [0x16] = 31, [0x17] = 20,
    [0x18] = 22, [0x19] = 47, [0x1a] = 17, [0x1b] = 45,
    [0x1c] = 21, [0x1d] = 44,
    [0x1e] = 2, [0x1f] = 3, [0x20] = 4, [0x21] = 5,
    [0x22] = 6, [0x23] = 7, [0x24] = 8, [0x25] = 9,
    [0x26] = 10, [0x27] = 11,
    [0x28] = 28, [0x29] = 1, [0x2a] = 14, [0x2b] = 15,
    [0x2c] = 57, [0x2d] = 12, [0x2e] = 13, [0x2f] = 26,
    [0x30] = 27, [0x31] = 43, [0x32] = 43, [0x33] = 39,
    [0x34] = 40, [0x35] = 41, [0x36] = 51, [0x37] = 52,
    [0x38] = 53, [0x39] = 58,
    [0x3a] = 59, [0x3b] = 60, [0x3c] = 61, [0x3d] = 62,
    [0x3e] = 63, [0x3f] = 64, [0x40] = 65, [0x41] = 66,
    [0x42] = 67, [0x43] = 68, [0x44] = 87, [0x45] = 88,
    [0x46] = 99, [0x47] = 70, [0x48] = 119, [0x49] = 110,
    [0x4a] = 102, [0x4b] = 104, [0x4c] = 111, [0x4d] = 107,
    [0x4e] = 109, [0x4f] = 106, [0x50] = 105, [0x51] = 108,
    [0x52] = 103, [0x53] = 69, [0x54] = 98, [0x55] = 55,
    [0x56] = 74, [0x57] = 78, [0x58] = 96, [0x59] = 79,
    [0x5a] = 80, [0x5b] = 81, [0x5c] = 75, [0x5d] = 76,
    [0x5e] = 77, [0x5f] = 71, [0x60] = 72, [0x61] = 73,
    [0x62] = 82, [0x63] = 83, [0x65] = 127,
};

/* Some HID devices report usages in an array, others in a bitmap or both. */
struct hid_key_report {
    uint8_t modifiers;
    const uint8_t *keys, *bitmap;
    size_t key_count, bitmap_bytes;
};

static inline bool hid_key_down(const struct hid_key_report *report, unsigned usage)
{
    if (usage / 8 < report->bitmap_bytes && (report->bitmap[usage / 8] & (1U << (usage % 8))))
        return true;
    for (size_t i = 0; i < report->key_count; i++)
        if (report->keys[i] == usage)
            return true;
    return false;
}

/* usage is zero for modifier changes, which have a separate Linux keycode. */
typedef void (*hid_key_change_fn)(void *, uint8_t usage, uint16_t code, bool down);
static inline bool hid_key_changes(const struct hid_key_report *old, const struct hid_key_report *now,
                                   hid_key_change_fn emit, void *context)
{
    unsigned modifiers = now->modifiers ^ old->modifiers;
    for (unsigned bit = 0; bit < 8; bit++)
        if (modifiers & (1U << bit))
            emit(context, 0, hid_keyboard_modifiers[bit], !!(now->modifiers & (1U << bit)));
    bool changed = modifiers != 0;
    for (unsigned usage = 4; usage < ARRAY_SIZE(hid_usage_to_linux); usage++) {
        if (!hid_usage_to_linux[usage])
            continue;
        bool down = hid_key_down(now, usage);
        if (down != hid_key_down(old, usage)) {
            emit(context, usage, hid_usage_to_linux[usage], down);
            changed = true;
        }
    }
    return changed;
}

static inline void hid_keyboard_set_capabilities(struct input_device_info *info)
{
    for (unsigned i = 0; i < ARRAY_SIZE(hid_usage_to_linux); i++)
        if (hid_usage_to_linux[i])
            input_info_bit(info, EV_KEY, hid_usage_to_linux[i]);
    for (unsigned i = 0; i < ARRAY_SIZE(hid_keyboard_modifiers); i++)
        input_info_bit(info, EV_KEY, hid_keyboard_modifiers[i]);
}

static inline char hid_usage_ascii(uint8_t usage, int shift) {
    if (usage >= 0x04 && usage <= 0x1d)
        return (char)((shift ? 'A' : 'a') + (usage - 0x04));
    switch (usage) {
    case 0x1e: return shift ? '!' : '1';
    case 0x1f: return shift ? '@' : '2';
    case 0x20: return shift ? '#' : '3';
    case 0x21: return shift ? '$' : '4';
    case 0x22: return shift ? '%' : '5';
    case 0x23: return shift ? '^' : '6';
    case 0x24: return shift ? '&' : '7';
    case 0x25: return shift ? '*' : '8';
    case 0x26: return shift ? '(' : '9';
    case 0x27: return shift ? ')' : '0';
    case 0x28: return '\n';
    case 0x29: return 0x1b;
    case 0x2a: return 0x7f;
    case 0x2b: return '\t';
    case 0x2c: return ' ';
    case 0x2d: return shift ? '_' : '-';
    case 0x2e: return shift ? '+' : '=';
    case 0x2f: return shift ? '{' : '[';
    case 0x30: return shift ? '}' : ']';
    case 0x31: return shift ? '|' : '\\';
    case 0x32: return shift ? '~' : '#';
    case 0x33: return shift ? ':' : ';';
    case 0x34: return shift ? '"' : '\'';
    case 0x35: return shift ? '~' : '`';
    case 0x36: return shift ? '<' : ',';
    case 0x37: return shift ? '>' : '.';
    case 0x38: return shift ? '?' : '/';
    default: return 0;
    }
}

static inline int hid_keyboard_console_key(uint8_t usage, uint8_t mods) {
    if (!fbcon_active())
        return 0;
    int shift = (mods & ((1U << 1) | (1U << 5))) != 0;
    int ctrl = (mods & ((1U << 0) | (1U << 4))) != 0;
    char c = hid_usage_ascii(usage, shift);
    if (!c)
        return 0;
    if (ctrl) {
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 1);
        else if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 1);
        else if (c == '[')
            c = 0x1b;
        else if (c == '\\')
            c = 0x1c;
        else if (c == ']')
            c = 0x1d;
        else if (c == '^')
            c = 0x1e;
        else if (c == '_')
            c = 0x1f;
    }
    uart_receive_char(c);
    return 1;
}

#endif
