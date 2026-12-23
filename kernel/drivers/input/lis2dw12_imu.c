/* SPDX-License-Identifier: Apache-2.0
 *
 * A20OS STMicroelectronics LIS2DW12TR I2C (0x19) Ultra-Low-Power 3-Axis Accelerometer.
 * Co-designed for Para Pocket (`st,lis2dw12`): samples X/Y/Z gravity vector (`0x28..0x2D`)
 * at 50 Hz low-power mode to drive 180-deg automatic display rotation when magnetically
 * mounted inverted onto a server rack door (`Para_Pocket_Rack_Magnet_Cups_4x`).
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

#ifndef ABS_Z
#define ABS_Z                   0x02U
#endif

#define LIS2DW12_REG_WHO_AM_I   0x0FU
#define LIS2DW12_WHO_AM_I_VAL   0x44U
#define LIS2DW12_REG_CTRL1      0x20U
#define LIS2DW12_REG_OUT_X_L    0x28U
#define LIS2DW12_POLL_MS        100U

extern void input_mux_wake(void);

typedef struct lis2dw12_priv {
    device_t                *dev;
    int                      i2c_bus;
    struct driver_workqueue *wq;
    struct driver_work      *work;
    spinlock_t               lock;
    volatile int             closing;
    int16_t                  ax_mg;
    int16_t                  ay_mg;
    int16_t                  az_mg;
    bool                     inverted_180;
    bool                     orient_event_pending;
} lis2dw12_priv_t;

static void lis2dw12_poll_work(void *ctx)
{
    lis2dw12_priv_t *p = (lis2dw12_priv_t *)ctx;
    if (__atomic_load_n(&p->closing, __ATOMIC_ACQUIRE))
        return;

    uint8_t reg = LIS2DW12_REG_OUT_X_L;
    uint8_t raw[6] = { 0 };
    if (i2c_write_read(p->i2c_bus, PARA_LIS2DW12_I2C_ADDR, &reg, 1, raw, 6) == 0) {
        int16_t x = (int16_t)((uint16_t)raw[0] | ((uint16_t)raw[1] << 8)) >> 4;
        int16_t y = (int16_t)((uint16_t)raw[2] | ((uint16_t)raw[3] << 8)) >> 4;
        int16_t z = (int16_t)((uint16_t)raw[4] | ((uint16_t)raw[5] << 8)) >> 4;
        bool inv = (y < -450); /* Inverted rack-mount orientation hysteresis */

        uint64_t flags = spin_lock_irqsave(&p->lock);
        p->ax_mg = x;
        p->ay_mg = y;
        p->az_mg = z;
        if (inv != p->inverted_180) {
            p->inverted_180 = inv;
            p->orient_event_pending = true;
            spin_unlock_irqrestore(&p->lock, flags);
            input_mux_wake();
        } else {
            spin_unlock_irqrestore(&p->lock, flags);
        }
    }

    (void)driver_work_schedule(p->work, timer_get_ticks() + MS_TO_TICKS(LIS2DW12_POLL_MS));
}

static int lis2dw12_read(device_t *dev, void *buf, size_t count)
{
    lis2dw12_priv_t *p = dev ? (lis2dw12_priv_t *)dev->drv_priv : NULL;
    if (!p || count < 2U * sizeof(struct input_event))
        return 0;

    struct input_event *ev = (struct input_event *)buf;
    uint64_t flags = spin_lock_irqsave(&p->lock);
    if (!p->orient_event_pending) {
        spin_unlock_irqrestore(&p->lock, flags);
        return 0;
    }
    int val = p->inverted_180 ? 1 : 0;
    p->orient_event_pending = false;
    spin_unlock_irqrestore(&p->lock, flags);

    ev[0] = (struct input_event){ .type = EV_ABS, .code = ABS_Y, .value = val };
    ev[1] = (struct input_event){ .type = EV_SYN, .code = SYN_REPORT, .value = 0 };
    return (int)(2U * sizeof(*ev));
}

static int lis2dw12_poll(device_t *dev, short events)
{
    lis2dw12_priv_t *p = dev ? (lis2dw12_priv_t *)dev->drv_priv : NULL;
    if (!p)
        return 0;
    uint64_t flags = spin_lock_irqsave(&p->lock);
    short rdy = p->orient_event_pending ? POLLIN : 0;
    spin_unlock_irqrestore(&p->lock, flags);
    return events & rdy;
}

static int lis2dw12_ioctl(device_t *dev, unsigned long req, void *arg)
{
    (void)dev;
    if (req == INPUT_IOCTL_GET_INFO && arg) {
        struct input_device_info *info = (struct input_device_info *)arg;
        memset(info, 0, sizeof(*info));
        strncpy(info->name, "Para Pocket LIS2DW12 3-Axis Rack IMU", sizeof(info->name) - 1);
        info->id.bustype = 0x18;
        input_info_bit(info, EV_SYN, SYN_REPORT);
        input_info_bit(info, EV_ABS, ABS_X);
        input_info_bit(info, EV_ABS, ABS_Y);
        input_info_bit(info, EV_ABS, ABS_Z);
        return 0;
    }
    return -ENOTTY;
}

static const input_dev_ops_t lis2dw12_input_ops = {
    .read  = lis2dw12_read,
    .ioctl = lis2dw12_ioctl,
    .poll  = lis2dw12_poll,
};

static int lis2dw12_stop_exec(void *ctx)
{
    lis2dw12_priv_t *p = (lis2dw12_priv_t *)ctx;
    if (!p)
        return 0;
    __atomic_store_n(&p->closing, 1, __ATOMIC_RELEASE);
    return p->wq ? driver_workqueue_destroy(&p->wq, timer_get_ticks() + MS_TO_TICKS(1000)) : 0;
}

static void lis2dw12_release_exec(void *ctx)
{
    lis2dw12_priv_t *p = (lis2dw12_priv_t *)ctx;
    if (!p)
        return;
    if (p->work)
        driver_work_put(p->work);
    kfree(p);
}

static int lis2dw12_probe(device_t *dev)
{
    int ret = device_probe_use_remove(dev);
    if (ret)
        return ret;

    lis2dw12_priv_t *p = kcalloc(1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    spin_init(&p->lock);
    p->dev = dev;
    p->i2c_bus = 0;

    ret = device_add_execution_action(dev, lis2dw12_stop_exec, lis2dw12_release_exec, p);
    if (ret) {
        kfree(p);
        return ret;
    }
    dev->drv_priv = p;

    /* 50 Hz Low-Power Mode 1 (ODR = 0x4, MODE = 0x0, LP_MODE = 0x0 -> CTRL1 = 0x40) */
    uint8_t ctrl1[2] = { LIS2DW12_REG_CTRL1, 0x40U };
    (void)i2c_write_read(p->i2c_bus, PARA_LIS2DW12_I2C_ADDR, ctrl1, 2, NULL, 0);

    p->wq = driver_workqueue_create();
    if (!p->wq)
        return -ENOMEM;
    p->work = driver_work_create(p->wq, lis2dw12_poll_work, p);
    if (!p->work)
        return -ENOMEM;
    ret = driver_work_schedule(p->work, 0);
    if (ret < 0)
        return ret;

    klog_event(KLOG_INFO, "LIS2DW12", "3-axis rack-mount auto-orientation IMU active @ I2C 0x19\n");
    return 0;
}

static int lis2dw12_remove(device_t *dev)
{
    if (dev)
        dev->drv_priv = NULL;
    return 0;
}

static const device_id_t lis2dw12_ids[] = {
    { PARA_LIS2DW12_PLATFORM_VENDOR, PARA_LIS2DW12_PLATFORM_DEVICE, VENDOR_ANY, DEVICE_ANY, 0 },
    { 0 }
};

static const firmware_device_id_t lis2dw12_fw_ids[] = {
    { .id = "st,lis2dw12" },
    { 0 }
};

static driver_t lis2dw12_driver = {
    .name         = "lis2dw12-imu",
    .bus          = &platform_bus,
    .id_table     = lis2dw12_ids,
    .firmware_ids = lis2dw12_fw_ids,
    .irq_optional = 1,
    .probe        = lis2dw12_probe,
    .remove       = lis2dw12_remove,
    .class_ops    = &lis2dw12_input_ops,
    .class_type   = DEV_CLASS_INPUT,
};

DRIVER_REGISTER(lis2dw12_driver);
