/* Exercise Linux KMS scanout and evdev in the early graphical RAMFS. */
#include <errno.h>
#include <stdbool.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/mman.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "core/input.h"
#include "fbcon_font.h"
#include "uapi/a20/drm_kms.h"

enum {
    KEY_ESC = 1, KEY_Q = 16, KEY_R = 19, KEY_T = 20, KEY_ENTER = 28, KEY_D = 32, KEY_SPACE = 57,
    KEY_UP = 103, KEY_LEFT = 105, KEY_RIGHT = 106, KEY_DOWN = 108,
    BTN_TOOL_FINGER = 0x145, BTN_TOOL_QUINTTAP = 0x148,
    BTN_TOOL_DOUBLETAP = 0x14d, BTN_TOOL_QUADTAP = 0x14f,
    INPUT_LIMIT = 32, DISK_LIMIT = 32,
    USB_LOG_LINES = 12, USB_LOG_WIDTH = 160,
};

enum diagnostics_page {DIAGNOSTICS_NONE, DIAGNOSTICS_USB, DIAGNOSTICS_TOUCHPAD};

struct input_event {
    long sec, usec;
    uint16_t type, code;
    int32_t value;
};

struct input_source {
    struct input_absinfo x, y;
    int pad_x, pad_y, last_x, last_y;
    bool lid, touchpad, touching, anchored;
};

struct hardware_status {
    bool enabled, rescan, rtc;
    enum diagnostics_page details;
    int disk, lid;
    unsigned lid_changes;
    time_t now;
    unsigned usb_log_count;
    char usb_log[USB_LOG_LINES][USB_LOG_WIDTH];
};

struct screen {
    int fd;
    uint32_t connector;
    struct drm_mode_crtc crtc;
    struct drm_mode_create_dumb buffer;
    struct drm_mode_fb_cmd fb;
    uint8_t *pixels;
    int x, y;
    unsigned theme;
    struct hardware_status hw;
};

static volatile sig_atomic_t exiting;

static void end_test(int signal)
{
    (void)signal;
    exiting = 1;
}

static void rect(struct screen *s, int x, int y, int w, int h, uint32_t color)
{
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (x + w > (int)s->buffer.width)
        w = s->buffer.width - x;
    if (y + h > (int)s->buffer.height)
        h = s->buffer.height - y;
    for (int row = 0; row < h; row++) {
        uint32_t *pixels = (void *)(s->pixels + (size_t)(y + row) * s->buffer.pitch);
        for (int col = 0; col < w; col++)
            pixels[x + col] = color;
    }
}

static void label(struct screen *s, int x, int y, int scale, const char *text)
{
    for (; *text; text++, x += 8 * scale) {
        unsigned char glyph = (unsigned char)*text;
        if (glyph >= sizeof(fbcon_font8x8) / sizeof(fbcon_font8x8[0]))
            glyph = '?';
        for (int row = 0; row < 8; row++)
            for (int col = 0; col < 8; col++)
                if (fbcon_font8x8[glyph][row] & (1U << col))
                    rect(s, x + col * scale, y + row * scale, scale, scale, 0xf8fafc);
    }
}

static void draw_hardware(struct screen *s, int scale, int top)
{
    const struct hardware_status *hw = &s->hw;
    char line[64];
    if (hw->disk >= 0)
        snprintf(line, sizeof(line), "USB-A: disk%d sector read OK", hw->disk);
    else
        snprintf(line, sizeof(line), "USB-A: no readable storage (R to retry)");
    label(s, 12 * scale, top, scale, line);

    if (hw->lid < 0)
        snprintf(line, sizeof(line), "Lid: switch unavailable");
    else
        snprintf(line, sizeof(line), "Lid: %s (%u changes)",
                 hw->lid ? "closed" : "open", hw->lid_changes);
    label(s, 12 * scale, top + 12 * scale, scale, line);

    struct tm utc;
    char date[24] = "time unavailable";
    if (gmtime_r(&hw->now, &utc))
        strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &utc);
    snprintf(line, sizeof(line), "UTC: %s", date);
    label(s, 12 * scale, top + 24 * scale, scale, line);
    label(s, 12 * scale, top + 36 * scale, scale,
          hw->rtc ? "Hardware RTC adopted" : "Hardware RTC unconfirmed");
}

static void draw_diagnostics(struct screen *s, int scale)
{
    bool touchpad = s->hw.details == DIAGNOSTICS_TOUCHPAD;
    label(s, 12 * scale, 12 * scale, scale,
          touchpad ? "Surface touchpad diagnostics" : "Surface USB-A diagnostics");
    label(s, 12 * scale, 26 * scale, scale,
          touchpad ? "T: back  |  D: USB details  |  Esc: shell"
                   : "D: back  |  R: retry read  |  T: touchpad details  |  Esc: shell");
    if (!s->hw.usb_log_count) {
        label(s, 12 * scale, 44 * scale, scale, "No driver messages retained");
        return;
    }
    int row = 44 * scale;
    int columns = ((int)s->buffer.width - 24 * scale) / (8 * scale);
    if (columns <= 0)
        return;
    for (unsigned i = 0; i < s->hw.usb_log_count; i++) {
        const char *message = s->hw.usb_log[i];
        size_t remaining = strlen(message);
        while (remaining && row + 8 * scale <= (int)s->buffer.height) {
            char line[USB_LOG_WIDTH];
            size_t length = remaining < (size_t)columns ? remaining : (size_t)columns;
            memcpy(line, message, length);
            line[length] = '\0';
            label(s, 12 * scale, row, scale, line);
            row += 12 * scale;
            message += length;
            remaining -= length;
        }
    }
}

static void draw(struct screen *s)
{
    static const uint32_t colors[] = {0xe15151, 0x39af70, 0x5798ed};
    int width = s->buffer.width, height = s->buffer.height;
    int scale = width >= 1500 ? 4 : width >= 800 ? 2 : 1;
    rect(s, 0, 0, width, height, 0x121b28);
    if (s->hw.details) {
        draw_diagnostics(s, scale);
        return;
    }
    label(s, 12 * scale, 12 * scale, scale,
          s->hw.enabled ? "A20OS Surface hardware test" : "A20OS graphics test");
    label(s, 12 * scale, 26 * scale, scale, "Touch, slide on pad or use arrows");
    label(s, 12 * scale, 37 * scale, scale,
          s->hw.enabled ? "D: USB  |  T: touchpad  |  R: retry USB  |  Esc: shell"
                        : "Enter to change colors  |  Esc to exit");
    for (unsigned i = 0; i < 3; i++) {
        int left = i * width / 3;
        int right = (i + 1) * width / 3;
        rect(s, left, height / 3, right - left, height / 3, colors[(i + s->theme) % 3]);
    }
    if (s->hw.enabled)
        draw_hardware(s, scale, height * 2 / 3 + 12 * scale);
    rect(s, s->x - 9 * scale, s->y - scale, 19 * scale, 3 * scale, 0x0b111b);
    rect(s, s->x - scale, s->y - 9 * scale, 3 * scale, 19 * scale, 0x0b111b);
    rect(s, s->x - 8 * scale, s->y, 17 * scale, scale, 0xffffff);
    rect(s, s->x, s->y - 8 * scale, scale, 17 * scale, 0xffffff);
}

static const char *screen_start(struct screen *s)
{
    s->fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (s->fd < 0)
        return "open /dev/dri/card0";
    struct drm_mode_card_res res = {0};
    if (ioctl(s->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0)
        return "enumerate DRM resources";
    if (res.count_crtcs != 1 || res.count_connectors != 1) {
        errno = ENODEV;
        return "find single DRM output";
    }
    res.crtc_id_ptr = (uintptr_t)&s->crtc.crtc_id;
    res.connector_id_ptr = (uintptr_t)&s->connector;
    res.count_encoders = res.count_fbs = 0;
    if (ioctl(s->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0)
        return "read DRM output";
    struct drm_mode_get_connector conn = {
        .modes_ptr = (uintptr_t)&s->crtc.mode, .count_modes = 1,
        .connector_id = s->connector,
    };
    if (ioctl(s->fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0)
        return "read DRM mode";
    if (conn.connection != 1 || !s->crtc.mode.hdisplay || !s->crtc.mode.vdisplay) {
        errno = ENODEV;
        return "find connected DRM output";
    }
    s->buffer = (struct drm_mode_create_dumb){
        .width = s->crtc.mode.hdisplay, .height = s->crtc.mode.vdisplay, .bpp = 32,
    };
    if (ioctl(s->fd, DRM_IOCTL_MODE_CREATE_DUMB, &s->buffer) < 0)
        return "allocate DRM buffer";
    struct drm_mode_map_dumb map = {.handle = s->buffer.handle};
    if (ioctl(s->fd, DRM_IOCTL_MODE_MAP_DUMB, &map) < 0)
        return "get DRM buffer offset";
    s->pixels = mmap(NULL, s->buffer.size, PROT_READ | PROT_WRITE,
                     MAP_SHARED, s->fd, map.offset);
    if (s->pixels == MAP_FAILED) {
        s->pixels = NULL;
        return "map DRM buffer";
    }
    s->fb = (struct drm_mode_fb_cmd){
        .width = s->buffer.width, .height = s->buffer.height, .pitch = s->buffer.pitch,
        .depth = 24, .bpp = 32, .handle = s->buffer.handle,
    };
    if (ioctl(s->fd, DRM_IOCTL_MODE_ADDFB, &s->fb) < 0)
        return "register DRM framebuffer";
    s->crtc.fb_id = s->fb.fb_id;
    s->crtc.mode_valid = 1;
    s->crtc.count_connectors = 1;
    s->crtc.set_connectors_ptr = (uintptr_t)&s->connector;
    s->x = s->buffer.width / 2;
    s->y = s->buffer.height / 2;
    draw(s);
    return ioctl(s->fd, DRM_IOCTL_MODE_SETCRTC, &s->crtc) < 0 ? "present first frame" : NULL;
}

static int bound(int64_t value, int limit)
{
    return value < 0 ? 0 : value >= limit ? limit - 1 : value;
}

static int position(const struct input_absinfo *axis, int value, int limit)
{
    return bound(((int64_t)value - axis->minimum) * (limit - 1) /
                 ((int64_t)axis->maximum - axis->minimum), limit);
}

static void snapshot_hardware_log(struct hardware_status *hw)
{
    enum { READ_ALL = 3, SIZE_BUFFER = 10 };
    int capacity = klogctl(SIZE_BUFFER, NULL, 0);
    if (capacity <= 0 || capacity > 4 * 1024 * 1024)
        return;
    char *log = malloc((size_t)capacity + 1);
    if (!log)
        return;
    int length = klogctl(READ_ALL, log, capacity);
    if (length >= 0 && length <= capacity) {
        log[length] = '\0';
        hw->rtc |= strstr(log, "[TIME] wallclock: hardware RTC adopted,") != NULL;
        hw->usb_log_count = 0;
        for (char *line = log, *next; line; line = next) {
            next = strchr(line, '\n');
            if (next)
                *next++ = '\0';
            bool matches = hw->details == DIAGNOSTICS_TOUCHPAD
                ? strstr(line, "[SURFACE-QSPI]") || strstr(line, "[SURFACE-TOUCHPAD]")
                : strstr(line, "[SURFACE-USB]") || strstr(line, "[XHCI]") ||
                    strstr(line, "[USB]") || strstr(line, "[USB-STORAGE]");
            if (!matches)
                continue;
            if (hw->usb_log_count == USB_LOG_LINES) {
                memmove(hw->usb_log, hw->usb_log + 1,
                        (USB_LOG_LINES - 1) * sizeof(hw->usb_log[0]));
                hw->usb_log_count--;
            }
            snprintf(hw->usb_log[hw->usb_log_count++], USB_LOG_WIDTH, "%s", line);
        }
    }
    free(log);
}

/* USB-A is the storage path exposed by this Surface test profile. Read a
 * sector without altering the media, including when it is the boot stick. */
static int readable_disk(void)
{
    char path[32];
    uint8_t sector[512];
    for (int i = 0; i < DISK_LIMIT; i++) {
        snprintf(path, sizeof(path), "/dev/disk%d", i);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        ssize_t size = read(fd, sector, sizeof(sector));
        close(fd);
        if (size == sizeof(sector))
            return i;
    }
    return -1;
}

static void update_lid(struct hardware_status *hw, int value)
{
    if (hw->lid >= 0 && hw->lid != value)
        hw->lid_changes++;
    hw->lid = value;
}

static void snapshot_lid(struct hardware_status *hw, int fd)
{
    uint8_t switches = 0;
    if (ioctl(fd, A20_IOR('E', EVIOCGSW_NR, sizeof(switches)), &switches) > 0)
        update_lid(hw, (switches >> SW_LID) & 1);
}

static void touchpad_input(struct screen *s, struct input_source *source, int type,
                           int code, int value, int fd)
{
    if (type == EV_KEY && code == BTN_TOUCH) {
        source->touching = value != 0;
        if (!source->touching)
            source->anchored = false;
    }
    if (type == EV_ABS && code == ABS_X)
        source->pad_x = value;
    if (type == EV_ABS && code == ABS_Y)
        source->pad_y = value;
    if (type == EV_KEY && (code == BTN_TOOL_FINGER || code == BTN_TOOL_QUINTTAP ||
        (code >= BTN_TOOL_DOUBLETAP && code <= BTN_TOOL_QUADTAP)))
        source->anchored = false;
    if (type == EV_SYN && code == SYN_DROPPED) {
        uint8_t keys[(KEY_MAX + 8U) / 8U] = {0};
        (void)ioctl(fd, A20_IOR('E', EVIOCGKEY_NR, sizeof(keys)), keys);
        source->touching = (keys[BTN_TOUCH / 8U] & (1U << (BTN_TOUCH % 8U))) != 0;
        source->anchored = false;
    }
    if (type != EV_SYN || code != SYN_REPORT || !source->touching)
        return;
    if (source->anchored) {
        int dx = position(&source->x, source->pad_x, s->buffer.width) -
                 position(&source->x, source->last_x, s->buffer.width);
        int dy = position(&source->y, source->pad_y, s->buffer.height) -
                 position(&source->y, source->last_y, s->buffer.height);
        s->x = bound((int64_t)s->x + dx, s->buffer.width);
        s->y = bound((int64_t)s->y + dy, s->buffer.height);
    }
    source->last_x = source->pad_x;
    source->last_y = source->pad_y;
    source->anchored = true;
}

static void input(struct screen *s, struct input_source *source, int fd)
{
    struct input_event ev[32];
    ssize_t size = read(fd, ev, sizeof(ev));
    for (unsigned i = 0; size > 0 && i < (size_t)size / sizeof(ev[0]); i++) {
        int code = ev[i].code, value = ev[i].value;
        if (source->lid && ev[i].type == EV_SW && code == SW_LID)
            update_lid(&s->hw, value != 0);
        if (source->lid && ev[i].type == EV_SYN && code == SYN_DROPPED)
            snapshot_lid(&s->hw, fd);
        if (source->touchpad) {
            touchpad_input(s, source, ev[i].type, code, value, fd);
        } else if (ev[i].type == EV_ABS) {
            if (code == ABS_X && source->x.maximum > source->x.minimum)
                s->x = position(&source->x, value, s->buffer.width);
            if (code == ABS_Y && source->y.maximum > source->y.minimum)
                s->y = position(&source->y, value, s->buffer.height);
        }
        if (ev[i].type == EV_REL && code == REL_X)
            s->x = bound((int64_t)s->x + value, s->buffer.width);
        if (ev[i].type == EV_REL && code == REL_Y)
            s->y = bound((int64_t)s->y + value, s->buffer.height);
        if (ev[i].type == EV_KEY && value) {
            switch (code) {
            case KEY_ESC: case KEY_Q: exiting = 1; break;
            case KEY_D:
                if (s->hw.enabled && value == 1)
                    s->hw.details = s->hw.details == DIAGNOSTICS_USB
                        ? DIAGNOSTICS_NONE : DIAGNOSTICS_USB;
                break;
            case KEY_T:
                if (s->hw.enabled && value == 1)
                    s->hw.details = s->hw.details == DIAGNOSTICS_TOUCHPAD
                        ? DIAGNOSTICS_NONE : DIAGNOSTICS_TOUCHPAD;
                break;
            case KEY_R:
                if (s->hw.enabled && value == 1)
                    s->hw.rescan = true;
                break;
            case KEY_UP: s->y -= 24; break;
            case KEY_DOWN: s->y += 24; break;
            case KEY_LEFT: s->x -= 24; break;
            case KEY_RIGHT: s->x += 24; break;
            case KEY_ENTER: case KEY_SPACE: case BTN_MOUSE_FIRST:
                if (value == 1)
                    s->theme = (s->theme + 1) % 3;
                break;
            }
        }
    }
}

static int run(struct screen *s)
{
    struct pollfd fds[INPUT_LIMIT];
    struct input_source sources[INPUT_LIMIT] = {0};
    unsigned count = 0;
    for (int i = 0; i < INPUT_LIMIT; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        (void)ioctl(fd, A20_IOR('E', 0x40 + ABS_X, sizeof(sources[count].x)), &sources[count].x);
        (void)ioctl(fd, A20_IOR('E', 0x40 + ABS_Y, sizeof(sources[count].y)), &sources[count].y);
        uint8_t properties = 0;
        (void)ioctl(fd, A20_IOR('E', EVIOCGPROP_NR, sizeof(properties)), &properties);
        sources[count].touchpad = (properties & 5U) == 5U && /* POINTER | BUTTONPAD */
            sources[count].x.maximum > sources[count].x.minimum &&
            sources[count].y.maximum > sources[count].y.minimum;
        if (s->hw.enabled) {
            uint8_t bits = 0;
            (void)ioctl(fd, A20_IOR('E', EVIOCGBIT_NR_BASE + EV_SW, sizeof(bits)), &bits);
            sources[count].lid = (bits & (1U << SW_LID)) != 0;
            if (sources[count].lid)
                snapshot_lid(&s->hw, fd);
        }
        fds[count++] = (struct pollfd){.fd = fd, .events = POLLIN};
    }
    if (!count) {
        errno = ENODEV;
        return -1;
    }

    struct drm_mode_crtc_page_flip flip = {.crtc_id = s->crtc.crtc_id, .fb_id = s->fb.fb_id};
    int result = 0;
    bool redraw = s->hw.enabled;
    while (!exiting) {
        if (poll(fds, count, 200) < 0) {
            if (errno == EINTR)
                continue;
            result = -1;
            break;
        }
        int x = s->x, y = s->y;
        unsigned theme = s->theme;
        unsigned lid_changes = s->hw.lid_changes;
        int lid = s->hw.lid;
        enum diagnostics_page details = s->hw.details;
        for (unsigned i = 0; i < count; i++)
            if (fds[i].revents & POLLIN)
                input(s, &sources[i], fds[i].fd);
        s->x = bound(s->x, s->buffer.width);
        s->y = bound(s->y, s->buffer.height);
        if (s->hw.enabled && !exiting) {
            time_t now = time(NULL);
            redraw |= now != s->hw.now || lid != s->hw.lid || lid_changes != s->hw.lid_changes;
            s->hw.now = now;
            if (details != s->hw.details) {
                if (s->hw.details)
                    snapshot_hardware_log(&s->hw);
                redraw = true;
            }
            if (s->hw.rescan) {
                s->hw.disk = readable_disk();
                if (s->hw.details)
                    snapshot_hardware_log(&s->hw);
                s->hw.rescan = false;
                redraw = true;
            }
        }
        if (!exiting && (redraw || x != s->x || y != s->y || theme != s->theme)) {
            draw(s);
            redraw = false;
            if (ioctl(s->fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip) < 0) {
                result = -1;
                break;
            }
        }
    }
    int saved_error = errno;
    for (unsigned i = 0; i < count; i++)
        close(fds[i].fd);
    errno = saved_error;
    return result;
}

int main(int argc, char **argv)
{
    bool hardware_test = argc == 2 && strcmp(argv[1], "--drivers") == 0;
    struct screen s = {
        .fd = -1,
        .hw = {.enabled = hardware_test, .rescan = hardware_test, .disk = -1, .lid = -1},
    };
    if (hardware_test) {
        s.hw.now = time(NULL);
        snapshot_hardware_log(&s.hw);
    }
    signal(SIGINT, end_test);
    signal(SIGTERM, end_test);
    struct termios tty;
    int have_tty = tcgetattr(STDIN_FILENO, &tty) == 0;
    if (have_tty) {
        struct termios silent = tty;
        silent.c_lflag &= ~ECHO;
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &silent);
    }
    const char *error = screen_start(&s);
    if (!error && run(&s) < 0)
        error = "poll input or present frame";
    if (error)
        perror(error);
    if (s.fb.fb_id) {
        struct drm_mode_crtc reset = {.crtc_id = s.crtc.crtc_id};
        (void)ioctl(s.fd, DRM_IOCTL_MODE_SETCRTC, &reset);
        (void)ioctl(s.fd, DRM_IOCTL_MODE_RMFB, &s.fb.fb_id);
    }
    if (s.pixels)
        munmap(s.pixels, s.buffer.size);
    if (s.buffer.handle) {
        struct drm_mode_destroy_dumb destroy = {.handle = s.buffer.handle};
        (void)ioctl(s.fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
    }
    if (s.fd >= 0)
        close(s.fd);
    if (have_tty)
        (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &tty);
    if (!error)
        puts("GUI test closed");
    return error != NULL;
}
