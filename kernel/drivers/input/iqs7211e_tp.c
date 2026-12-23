/* SPDX-License-Identifier: Apache-2.0
 *
 * A20OS Azoteq IQS7211E I2C (0x56) Right-Thumb Optical/Capacitive Trackpad Driver.
 * Co-designed for Para Pocket (`azoteq,iqs7211e`): reads gesture & 16-bit X/Y finger
 * coordinates (`0x0E..0x13`) and publishes relative pointer (`REL_X`, `REL_Y`) and
 * tap/button (`BTN_LEFT`, `BTN_RIGHT`) events to `input_mux`.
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

#ifndef BTN_LEFT
#define BTN_LEFT                0x110U
#endif
#ifndef BTN_RIGHT
#define BTN_RIGHT               0x111U
#endif

#define IQS7211_REG_GESTURES    0x0EU
#define IQS7211_POLL_MS         12U

extern void input_mux_wake(void);

typedef struct iqs7211_priv {
    device_t                *dev;
    int                      i2c_bus;
    struct driver_workqueue *wq;
    struct driver_work      *work;
    spinlock_t               lock;
    volatile int             closing;
    bool                     tracking_active;
    uint16_t                 prev_x;
    uint16_t                 prev_y;
    int16_t                  acc_dx;
    int16_t                  acc_dy;
    uint8_t                  tap_btn_pending;
} iqs7211_priv_t;

static void iqs7211_poll_work(void *ctx)
{
    iqs7211_priv_t *p = (iqs7211_priv_t *)ctx;
    if (__atomic_load_n(&p->closing, __ATOMIC_ACQUIRE))
        return;

    uint8_t reg = IQS7211_REG_GESTURES;
    uint8_t pkt[6] = { 0 };
    if (i2c_write_read(p->i2c_bus, PARA_IQS7211_I2C_ADDR, &reg, 1, pkt, 6) == 0) {
        uint8_t gest = pkt[0];
        uint8_t fingers = pkt[1] & 0x03U;
        uint16_t x = (uint16_t)pkt[2] | ((uint16_t)pkt[3] << 8);
        uint16_t y = (uint16_t)pkt[4] | ((uint16_t)pkt[5] << 8);

        bool woke = false;
        uint64_t flags = spin_lock_irqsave(&p->lock);
        if (gest & 0x01U) {
            p->tap_btn_pending = 1U;
            woke = true;
        }
        if (fingers >= 1U && x != 0xFFFFU && y != 0xFFFFU) {
            if (p->tracking_active) {
                p->acc_dx = (int16_t)(p->acc_dx + (int16_t)((int32_t)x - (int32_t)p->prev_x));
                p->acc_dy = (int16_t)(p->acc_dy + (int16_t)((int32_t)y - (int32_t)p->prev_y));
                if (p->acc_dx != 0 || p->acc_dy != 0)
                    woke = true;
            }
            p->prev_x = x;
            p->prev_y = y;
            p->tracking_active = true;
        } else {
            p->tracking_active = false;
        }
        spin_unlock_irqrestore(&p->lock, flags);
        if (woke)
            input_mux_wake();
    }

    (void)driver_work_schedule(p->work, timer_get_ticks() + MS_TO_TICKS(IQS7211_POLL_MS));
}

static int iqs7211_read(device_t *dev, void *buf, size_t count)
{
    iqs7211_priv_t *p = dev ? (iqs7211_priv_t *)dev->drv_priv : NULL;
    if (!p || count < 4U * sizeof(struct input_event))
        return 0;

    struct input_event *ev = (struct input_event *)buf;
    uint64_t flags = spin_lock_irqsave(&p->lock);
    int16_t dx = p->acc_dx;
    int16_t dy = p->acc_dy;
    uint8_t tap = p->tap_btn_pending;
    p->acc_dx = 0;
    p->acc_dy = 0;
    p->tap_btn_pending = 0U;
    spin_unlock_irqrestore(&p->lock, flags);

    size_t n = 0;
    if (dx != 0)
        ev[n++] = (struct input_event){ .type = EV_REL, .code = REL_X, .value = dx };
    if (dy != 0)
        ev[n++] = (struct input_event){ .type = EV_REL, .code = REL_Y, .value = dy };
    if (tap)
        ev[n++] = (struct input_event){ .type = EV_KEY, .code = BTN_LEFT, .value = 1 };
    if (n > 0)
        ev[n++] = (struct input_event){ .type = EV_SYN, .code = SYN_REPORT, .value = 0 };
    return (int)(n * sizeof(*ev));
}

static int iqs7211_poll(device_t *dev, short events)
{
    iqs7211_priv_t *p = dev ? (iqs7211_priv_t *)dev->drv_priv : NULL;
    if (!p)
        return 0;
    uint64_t flags = spin_lock_irqsave(&p->lock);
    short rdy = (p->acc_dx != 0 || p->acc_dy != 0 || p->tap_btn_pending) ? POLLIN : 0;
    spin_unlock_irqrestore(&p->lock, flags);
    return events & rdy;
}

static int iqs7211_ioctl(device_t *dev, unsigned long req, void *arg)
{
    (void)dev;
    if (req == INPUT_IOCTL_GET_INFO && arg) {
        struct input_device_info *info = (struct input_device_info *)arg;
        memset(info, 0, sizeof(*info));
        strncpy(info->name, "Para Pocket IQS7211E Thumb Trackpad", sizeof(info->name) - 1);
        info->id.bustype = 0x18; /* BUS_I2C */
        input_info_bit(info, EV_SYN, SYN_REPORT);
        input_info_bit(info, EV_REL, REL_X);
        input_info_bit(info, EV_REL, REL_Y);
        input_info_bit(info, EV_KEY, BTN_LEFT);
        input_info_bit(info, EV_KEY, BTN_RIGHT);
        return 0;
    }
    return -ENOTTY;
}

static const input_dev_ops_t iqs7211_input_ops = {
    .read  = iqs7211_read,
    .ioctl = iqs7211_ioctl,
    .poll  = iqs7211_poll,
};

static int iqs7211_stop_exec(void *ctx)
{
    iqs7211_priv_t *p = (iqs7211_priv_t *)ctx;
    if (!p)
        return 0;
    __atomic_store_n(&p->closing, 1, __ATOMIC_RELEASE);
    return p->wq ? driver_workqueue_destroy(&p->wq, timer_get_ticks() + MS_TO_TICKS(1000)) : 0;
}

static void iqs7211_release_exec(void *ctx)
{
    iqs7211_priv_t *p = (iqs7211_priv_t *)ctx;
    if (!p)
        return;
    if (p->work)
        driver_work_put(p->work);
    kfree(p);
}

static int iqs7211_probe(device_t *dev)
{
    int ret = device_probe_use_remove(dev);
    if (ret)
        return ret;

    iqs7211_priv_t *p = kcalloc(1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    spin_init(&p->lock);
    p->dev = dev;
    p->i2c_bus = 0;

    ret = device_add_execution_action(dev, iqs7211_stop_exec, iqs7211_release_exec, p);
    if (ret) {
        kfree(p);
        return ret;
    }
    dev->drv_priv = p;

    p->wq = driver_workqueue_create();
    if (!p->wq)
        return -ENOMEM;
    p->work = driver_work_create(p->wq, iqs7211_poll_work, p);
    if (!p->work)
        return -ENOMEM;
    ret = driver_work_schedule(p->work, 0);
    if (ret < 0)
        return ret;

    klog_event(KLOG_INFO, "IQS7211E", "16x16mm thumb optical/capacitive trackpad active @ I2C 0x56\n");
    return 0;
}

static int iqs7211_remove(device_t *dev)
{
    if (dev)
        dev->drv_priv = NULL;
    return 0;
}

static const device_id_t iqs7211_ids[] = {
    { PARA_IQS7211_PLATFORM_VENDOR, PARA_IQS7211_PLATFORM_DEVICE, VENDOR_ANY, DEVICE_ANY, 0 },
    { 0 }
};

static const firmware_device_id_t iqs7211_fw_ids[] = {
    { .id = "azoteq,iqs7211e" },
    { 0 }
};

static driver_t iqs7211_driver = {
    .name         = "iqs7211e-tp",
    .bus          = &platform_bus,
    .id_table     = iqs7211_ids,
    .firmware_ids = iqs7211_fw_ids,
    .irq_optional = 1,
    .probe        = iqs7211_probe,
    .remove       = iqs7211_remove,
    .class_ops    = &iqs7211_input_ops,
    .class_type   = DEV_CLASS_INPUT,
};

DRIVER_REGISTER(iqs7211_driver);
