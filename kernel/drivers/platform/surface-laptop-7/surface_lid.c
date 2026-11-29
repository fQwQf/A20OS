#include "surface_workers.h"
/* Romulus13 active-low hall switch on TLMM GPIO2. */
#include "core/errno.h"
#include "core/lock.h"
#include "core/poll.h"
#include "core/string.h"
#include "core/timer.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_class.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "drivers/core/workqueue.h"
#include "drivers/gpio.h"
#include "drivers/input/evdev.h"
#include "drivers/input/virtio_input.h"
#include "drivers/pinctrl.h"
#include "mm/slab.h"
#include "surface_pinctrl.h"

#define TLMM_GPIO_MODE_MASK 0x23fU /* mux, bias and output enable */
#define LID_PIN 2U
#define LID_POLL_MS 15
#define LID_DEBOUNCE_MS 30

struct surface_lid {
    struct pinctrl *pinctrl;
    struct gpio_desc *gpio;
    struct driver_workqueue *queue;
    struct driver_work *work;
    spinlock_t event_lock;
    uint32_t saved_ctl;
    uint64_t changed_at;
    bool configured, closing, sample, closed, pending;
};

void input_mux_wake(void);

static void lid_work(void *context)
{
    struct surface_lid *lid = context;
    if (__atomic_load_n(&lid->closing, __ATOMIC_ACQUIRE))
        return;
    int level = 0;
    if (gpio_get_value(lid->gpio, &level) < 0)
        level = 0;
    bool closed = !level;
    uint64_t now = timer_get_ticks();
    if (closed != lid->sample) {
        lid->sample = closed;
        lid->changed_at = now;
    }
    if (closed != lid->closed && now - lid->changed_at >= MS_TO_TICKS(LID_DEBOUNCE_MS)) {
        uint64_t flags = spin_lock_irqsave(&lid->event_lock);
        lid->closed = closed;
        lid->pending = true;
        spin_unlock_irqrestore(&lid->event_lock, flags);
        input_mux_wake();
    }
    (void)driver_work_schedule(lid->work, now + MS_TO_TICKS(LID_POLL_MS));
}

static int lid_stop(void *context)
{
    struct surface_lid *lid = context;
    __atomic_store_n(&lid->closing, true, __ATOMIC_RELEASE);
    return lid->queue ? driver_workqueue_destroy(&lid->queue,
                            timer_get_ticks() + MS_TO_TICKS(1000)) : 0;
}

static void lid_release(void *context)
{
    struct surface_lid *lid = context;
    if (lid->work)
        driver_work_put(lid->work);
    if (lid->gpio)
        (void)gpio_put(lid->gpio);
    if (lid->pinctrl)
        (void)pinctrl_put(lid->pinctrl);
    kfree(lid);
}

static int lid_remove(device_t *dev)
{
    struct surface_lid *lid = dev->drv_priv;
    if (lid && lid->configured)
        (void)pinctrl_pin_write(lid->pinctrl, LID_PIN, lid->saved_ctl);
    dev->drv_priv = NULL;
    return 0;
}

static int lid_probe(device_t *dev)
{
    if (!surface_workers_ready())
        return -EPROBE_DEFER;
    int ret = device_probe_use_remove(dev);
    if (ret)
        return ret;
    struct pinctrl *pinctrl;
    ret = pinctrl_get(dev, SURFACE_PINCTRL_PROVIDER, &pinctrl);
    if (ret)
        return ret;
    struct gpio_desc *gpio;
    ret = gpio_get(dev, SURFACE_GPIO_PROVIDER, LID_PIN, &gpio);
    if (ret) {
        (void)pinctrl_put(pinctrl);
        return ret;
    }
    uint32_t config;
    ret = pinctrl_pin_read(pinctrl, LID_PIN, &config);
    if (ret || config == 0xffffffffU) {
        (void)gpio_put(gpio);
        (void)pinctrl_put(pinctrl);
        return ret ? ret : -ENODEV;
    }
    int level;
    ret = gpio_get_value(gpio, &level);
    if (ret) {
        (void)gpio_put(gpio);
        (void)pinctrl_put(pinctrl);
        return ret;
    }
    struct surface_lid *lid = kcalloc(1, sizeof(*lid));
    if (!lid) {
        (void)gpio_put(gpio);
        (void)pinctrl_put(pinctrl);
        return -ENOMEM;
    }
    spin_init(&lid->event_lock);
    lid->pinctrl = pinctrl;
    lid->gpio = gpio;
    lid->saved_ctl = config;
    ret = device_add_execution_action(dev, lid_stop, lid_release, lid);
    if (ret) {
        kfree(lid);
        (void)gpio_put(gpio);
        (void)pinctrl_put(pinctrl);
        return ret;
    }
    dev->drv_priv = lid;
    ret = pinctrl_pin_update(pinctrl, LID_PIN, TLMM_GPIO_MODE_MASK, 0);
    if (ret)
        return ret;
    lid->configured = true;
    lid->closed = lid->sample = !level;
    lid->pending = true; /* Initial state is available to an evdev open. */
    lid->queue = driver_workqueue_create();
    if (!lid->queue)
        return -ENOMEM;
    lid->work = driver_work_create(lid->queue, lid_work, lid);
    if (!lid->work)
        return -ENOMEM;
    ret = driver_work_schedule(lid->work, 0);
    return ret < 0 ? ret : 0;
}

static int lid_read(device_t *dev, void *buffer, size_t count)
{
    struct surface_lid *lid = dev->drv_priv;
    struct input_event *event = buffer;
    if (count < 2 * sizeof(*event))
        return 0;
    uint64_t flags = spin_lock_irqsave(&lid->event_lock);
    bool pending = lid->pending;
    if (pending) {
        event[0] = (struct input_event){.type = EV_SW, .code = SW_LID, .value = lid->closed};
        event[1] = (struct input_event){.type = EV_SYN, .code = SYN_REPORT};
        lid->pending = false;
    }
    spin_unlock_irqrestore(&lid->event_lock, flags);
    return pending ? 2 * sizeof(*event) : 0;
}

static int lid_ioctl(device_t *dev, unsigned long req, void *buffer)
{
    (void)dev;
    if (req != INPUT_IOCTL_GET_INFO)
        return -ENOTTY;
    struct input_device_info *info = buffer;
    memset(info, 0, sizeof(*info));
    strncpy(info->name, "Surface lid switch", sizeof(info->name) - 1);
    info->id.bustype = 0x19; /* BUS_HOST */
    input_info_bit(info, EV_SYN, SYN_REPORT);
    input_info_bit(info, EV_SW, SW_LID);
    return 0;
}

static int lid_poll(device_t *dev, short events)
{
    struct surface_lid *lid = dev->drv_priv;
    uint64_t flags = spin_lock_irqsave(&lid->event_lock);
    short ready = lid->pending ? POLLIN : 0;
    spin_unlock_irqrestore(&lid->event_lock, flags);
    return events & ready;
}

static const input_dev_ops_t lid_ops = {
    .read = lid_read,
    .ioctl = lid_ioctl,
    .poll = lid_poll,
};
static const firmware_device_id_t lid_ids[] = {
    {.id = "gpio-keys"},
    {.id = "a20,romulus13-lid"},
    {0},
};
static driver_t lid_driver = {
    .name = "surface-lid",
    .bus = &platform_bus,
    .firmware_ids = lid_ids,
    .probe = lid_probe,
    .remove = lid_remove,
    .class_type = DEV_CLASS_INPUT,
    .class_ops = &lid_ops,
};
DRIVER_REGISTER(lid_driver);
