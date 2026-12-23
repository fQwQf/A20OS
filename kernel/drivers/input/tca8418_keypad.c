/* SPDX-License-Identifier: Apache-2.0
 *
 * A20OS TI TCA8418RTWR I2C (0x34) 8x10 QWERTY 62-Key Thumb-Keyboard Matrix Driver.
 * Co-designed for Para Pocket (`ti,tca8418`): drains the 10-event hardware FIFO
 * (`REG_KEY_LCK_EC = 0x03`, `REG_KEY_EVENT_A = 0x04`) and emits Linux-compatible
 * `EV_KEY` + `EV_SYN` events into `input_mux`.
 */
#include "uapi/a20/para_pocket.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_class.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_register.h"
#include "drivers/core/workqueue.h"
#include "drivers/i2c/i2c.h"
#include "drivers/input/evdev.h"
#include "drivers/input/virtio_input.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/poll.h"
#include "core/string.h"
#include "core/timer.h"
#include "mm/slab.h"

#define TCA8418_REG_CFG         0x01U
#define TCA8418_REG_INT_STAT    0x02U
#define TCA8418_REG_KEY_LCK_EC  0x03U
#define TCA8418_REG_KEY_EVENT_A 0x04U
#define TCA8418_REG_KP_GPIO1    0x1DU

#define TCA8418_FIFO_CAP        16U
#define TCA8418_POLL_MS         15U

extern void input_mux_wake(void);

typedef struct tca8418_priv {
    device_t                *dev;
    int                      i2c_bus;
    struct driver_workqueue *wq;
    struct driver_work      *work;
    spinlock_t               lock;
    volatile int             closing;
    uint16_t                 keycode_ring[TCA8418_FIFO_CAP];
    uint8_t                  pressed_ring[TCA8418_FIFO_CAP];
    uint8_t                  head;
    uint8_t                  tail;
} tca8418_priv_t;

/* Compact row-major 8x10 thumb-deck scan code -> Linux KEY_* mapping */
static const uint16_t g_pocket_keymap[80] = {
    1,  2,  3,  4,  5,  6,  7,  8,  9,  10, /* ESC, 1..9 */
    11, 16, 17, 18, 19, 20, 21, 22, 23, 24, /* 0, Q..O */
    25, 30, 31, 32, 33, 34, 35, 36, 37, 38, /* P, A..L */
    28, 42, 44, 45, 46, 47, 48, 49, 50, 51, /* ENTER, LSHIFT, Z..COMMA */
    52, 53, 29, 56, 57, 100,103,105,106,108,/* DOT, SLASH, LCTRL, LALT, SPACE, RALT, UP, LEFT, RIGHT, DOWN */
    15, 14, 12, 13, 26, 27, 39, 40, 41, 43, /* TAB, BKSP, MINUS, EQUAL, [ ] ; ' ` \ */
    59, 60, 61, 62, 63, 64, 65, 66, 67, 68, /* F1..F10 */
    87, 88, 111,102,107,104,109,125,0,  0   /* F11, F12, DEL, HOME, END, PGUP, PGDN, META */
};

static void tca8418_poll_work(void *ctx)
{
    tca8418_priv_t *p = (tca8418_priv_t *)ctx;
    if (__atomic_load_n(&p->closing, __ATOMIC_ACQUIRE))
        return;

    uint8_t reg_ec = TCA8418_REG_KEY_LCK_EC, ec = 0;
    bool woke = false;
    if (i2c_write_read(p->i2c_bus, PARA_TCA8418_I2C_ADDR, &reg_ec, 1, &ec, 1) == 0) {
        uint8_t cnt = ec & 0x0FU;
        while (cnt-- > 0U) {
            uint8_t reg_ev = TCA8418_REG_KEY_EVENT_A, raw = 0;
            if (i2c_write_read(p->i2c_bus, PARA_TCA8418_I2C_ADDR, &reg_ev, 1, &raw, 1) < 0 || !raw)
                break;
            uint8_t code = (raw & 0x7FU) - 1U;
            uint8_t down = (raw & 0x80U) ? 1U : 0U;
            if (code < 80U && g_pocket_keymap[code] != 0U) {
                uint64_t flags = spin_lock_irqsave(&p->lock);
                uint8_t next = (uint8_t)((p->head + 1U) % TCA8418_FIFO_CAP);
                if (next != p->tail) {
                    p->keycode_ring[p->head] = g_pocket_keymap[code];
                    p->pressed_ring[p->head] = down;
                    p->head = next;
                    woke = true;
                }
                spin_unlock_irqrestore(&p->lock, flags);
            }
        }
        uint8_t clr[2] = { TCA8418_REG_INT_STAT, 0xFFU };
        (void)i2c_write_read(p->i2c_bus, PARA_TCA8418_I2C_ADDR, clr, 2, NULL, 0);
    }
    if (woke)
        input_mux_wake();

    (void)driver_work_schedule(p->work, timer_get_ticks() + MS_TO_TICKS(TCA8418_POLL_MS));
}

static int tca8418_read(device_t *dev, void *buf, size_t count)
{
    tca8418_priv_t *p = dev ? (tca8418_priv_t *)dev->drv_priv : NULL;
    if (!p || count < 2U * sizeof(struct input_event))
        return 0;
    struct input_event *ev = (struct input_event *)buf;
    uint64_t flags = spin_lock_irqsave(&p->lock);
    if (p->head == p->tail) {
        spin_unlock_irqrestore(&p->lock, flags);
        return 0;
    }
    uint16_t kc = p->keycode_ring[p->tail];
    uint8_t down = p->pressed_ring[p->tail];
    p->tail = (uint8_t)((p->tail + 1U) % TCA8418_FIFO_CAP);
    spin_unlock_irqrestore(&p->lock, flags);

    ev[0] = (struct input_event){ .type = EV_KEY, .code = kc, .value = down };
    ev[1] = (struct input_event){ .type = EV_SYN, .code = SYN_REPORT, .value = 0 };
    return (int)(2U * sizeof(*ev));
}

static int tca8418_poll(device_t *dev, short events)
{
    tca8418_priv_t *p = dev ? (tca8418_priv_t *)dev->drv_priv : NULL;
    if (!p)
        return 0;
    uint64_t flags = spin_lock_irqsave(&p->lock);
    short rdy = (p->head != p->tail) ? POLLIN : 0;
    spin_unlock_irqrestore(&p->lock, flags);
    return events & rdy;
}

static int tca8418_ioctl(device_t *dev, unsigned long req, void *arg)
{
    (void)dev;
    if (req == INPUT_IOCTL_GET_INFO && arg) {
        struct input_device_info *info = (struct input_device_info *)arg;
        memset(info, 0, sizeof(*info));
        strncpy(info->name, "Para Pocket TCA8418 62-Key Thumb Deck", sizeof(info->name) - 1);
        info->id.bustype = 0x18; /* BUS_I2C */
        input_info_bit(info, EV_SYN, SYN_REPORT);
        for (unsigned i = 0; i < 80U; i++) {
            if (g_pocket_keymap[i])
                input_info_bit(info, EV_KEY, g_pocket_keymap[i]);
        }
        return 0;
    }
    return -ENOTTY;
}

static const input_dev_ops_t tca8418_input_ops = {
    .read  = tca8418_read,
    .ioctl = tca8418_ioctl,
    .poll  = tca8418_poll,
};

static int tca8418_stop_exec(void *ctx)
{
    tca8418_priv_t *p = (tca8418_priv_t *)ctx;
    if (!p)
        return 0;
    __atomic_store_n(&p->closing, 1, __ATOMIC_RELEASE);
    return p->wq ? driver_workqueue_destroy(&p->wq, timer_get_ticks() + MS_TO_TICKS(1000)) : 0;
}

static void tca8418_release_exec(void *ctx)
{
    tca8418_priv_t *p = (tca8418_priv_t *)ctx;
    if (!p)
        return;
    if (p->work)
        driver_work_put(p->work);
    kfree(p);
}

static int tca8418_probe(device_t *dev)
{
    int ret = device_probe_use_remove(dev);
    if (ret)
        return ret;

    tca8418_priv_t *p = kcalloc(1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    spin_init(&p->lock);
    p->dev = dev;
    p->i2c_bus = 0;

    ret = device_add_execution_action(dev, tca8418_stop_exec, tca8418_release_exec, p);
    if (ret) {
        kfree(p);
        return ret;
    }
    dev->drv_priv = p;

    /* Program 8 rows x 10 cols keypad scan enable & KE_IEN interrupt flag */
    uint8_t kp_en[4] = { TCA8418_REG_KP_GPIO1, 0xFFU, 0xFFU, 0x03U };
    uint8_t cfg[2]   = { TCA8418_REG_CFG, 0x01U };
    (void)i2c_write_read(p->i2c_bus, PARA_TCA8418_I2C_ADDR, kp_en, 4, NULL, 0);
    (void)i2c_write_read(p->i2c_bus, PARA_TCA8418_I2C_ADDR, cfg, 2, NULL, 0);

    p->wq = driver_workqueue_create();
    if (!p->wq)
        return -ENOMEM;
    p->work = driver_work_create(p->wq, tca8418_poll_work, p);
    if (!p->work)
        return -ENOMEM;
    ret = driver_work_schedule(p->work, 0);
    if (ret < 0)
        return ret;

    klog_event(KLOG_INFO, "TCA8418", "62-key 8x10 backlit QWERTY thumb deck active @ I2C 0x34\n");
    return 0;
}

static int tca8418_remove(device_t *dev)
{
    if (dev)
        dev->drv_priv = NULL;
    return 0;
}

static const device_id_t tca8418_ids[] = {
    { PARA_TCA8418_PLATFORM_VENDOR, PARA_TCA8418_PLATFORM_DEVICE, VENDOR_ANY, DEVICE_ANY, 0 },
    { 0 }
};

static const firmware_device_id_t tca8418_fw_ids[] = {
    { .id = "ti,tca8418" },
    { 0 }
};

static driver_t tca8418_driver = {
    .name         = "tca8418-keypad",
    .bus          = &platform_bus,
    .id_table     = tca8418_ids,
    .firmware_ids = tca8418_fw_ids,
    .irq_optional = 1,
    .probe        = tca8418_probe,
    .remove       = tca8418_remove,
    .class_ops    = &tca8418_input_ops,
    .class_type   = DEV_CLASS_INPUT,
};

DRIVER_REGISTER(tca8418_driver);
