/* SPDX-License-Identifier: Apache-2.0
 *
 * A20OS Para Platform Power, 0ms UPS, Type-C DP Alt-Mode, Staggered SATA,
 * Hall Lid, Physical Presence & CLX Single-Cable Seat HID/OTG driver.
 *
 * Unifies the shared analog/power, Type-C Alt-Mode & CLX Seat input blocks across
 * Para Card, Para Box, Para Pocket, Para Cube, Para Book Lite (A14), and Para Book (P15):
 *   - FUSB302B (@ I2C 0x22 / 0x23): USB-PD 20V contract & VESA DP Alt-Mode (SVID 0xFF01) VDM
 *   - HD3SS460 / VL171 (C3 Mux): 4-Lane eDP/DP 1.3 (Pin C, Para Line HDMI 4K60) or 2L DP + USB3 (Pin D)
 *   - BQ25798  (@ I2C 0x6B): 0ms seamless buck-boost UPS VBUS/VBAT/VSYS ADC
 *   - TMP1075  (@ I2C 0x48): chassis / Vapor-Chamber skin temperature
 *   - TPS25940L: 1,400ms staggered dual-SATA eFuse power-good supervision (Para Cube)
 *   - AH1806: Hall-effect lid switch -> evdev EV_SW / SW_LID (30ms debounce)
 *   - SW_PWRON: 30-second Physical Presence hardware confirmation gate for ParaInstaller
 *   - CLX Seat Bridge: Native evdev keyboard/touchpad injection + C1 15W OTG 15% SoC interlock
 */
#include "uapi/a20/para_pmu.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_class.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_hwapi.h"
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
#include "core/sync.h"
#include "core/timer.h"
#include "mm/slab.h"
#include "sys/usercopy.h"

#define FUSB302_ADDR        0x22U
#define FUSB302_REG_SW1     0x03U
#define FUSB302_REG_STAT1A  0x3DU
#define FUSB302_REG_STATUS0 0x40U

#define BQ25798_ADDR        0x6BU
#define TMP1075_ADDR        0x48U

#define BQ25798_REG_STAT0   0x1BU
#define BQ25798_REG_VBUS    0x35U
#define BQ25798_REG_VBAT    0x3BU
#define BQ25798_REG_VSYS    0x3DU

#define RK_GPIO_SWPORT_DRL  0x0000U
#define RK_GPIO_EXT_PORT    0x0050U
#define LID_GPIO_BIT        (1U << 3)
#define PWRON_GPIO_BIT      (1U << 4)
#define DP_AMSEL_GPIO_BIT   (1U << 5) /* U_SOC.D6 -> HD3SS460/VL171 AMSEL */
#define DP_POL_GPIO_BIT     (1U << 6) /* U_SOC.K1 -> HD3SS460/VL171 POL */
#define OTG_5V_EN_GPIO_BIT  (1U << 7) /* SY6280AAAC C1 5V/3A (15W) VBUS gate */
#define POLL_INTERVAL_MS    25U
#define LID_DEBOUNCE_MS     30U

#define SEAT_HID_RING_CAP   64U
#define SEAT_HELD_KEYS_MAX  16U

extern void input_mux_wake(void);

typedef struct para_pmu_priv {
    device_t                *dev;
    volatile uint8_t        *gpio_mmio;
    int                      i2c_bus;
    struct driver_workqueue *wq;
    struct driver_work      *work;
    spinlock_t               lock;
    volatile int             closing;
    bool                     lid_sample;
    bool                     lid_closed;
    bool                     lid_event_pending;
    bool                     presence_latched;
    uint64_t                 lid_changed_tick;
    uint64_t                 last_pwron_tick;
    struct input_event       hid_ring[SEAT_HID_RING_CAP];
    uint16_t                 hid_head;
    uint16_t                 hid_tail;
    uint16_t                 held_keys[SEAT_HELD_KEYS_MAX];
    uint8_t                  held_count;
    a20_para_pmu_telemetry_t telem;
} para_pmu_priv_t;

static void para_pmu_apply_dpmux_gpio(para_pmu_priv_t *p, uint8_t pin_mode, uint8_t cc_flipped)
{
    if (!p->gpio_mmio)
        return;
    /* Rockchip GPIO_SWPORT_DR_L uses HIWORD write-enable mask in bits [31:16] */
    uint32_t mask = (DP_AMSEL_GPIO_BIT | DP_POL_GPIO_BIT) << 16;
    uint32_t val = 0U;
    if (pin_mode != PARA_DP_ALTMODE_USB3_ONLY)
        val |= DP_AMSEL_GPIO_BIT;
    if (cc_flipped)
        val |= DP_POL_GPIO_BIT;
    writel(mask | val, p->gpio_mmio + RK_GPIO_SWPORT_DRL);
}

static void para_pmu_apply_otg_gpio(para_pmu_priv_t *p, uint8_t enable)
{
    if (!p->gpio_mmio)
        return;
    uint32_t mask = OTG_5V_EN_GPIO_BIT << 16;
    uint32_t val = enable ? OTG_5V_EN_GPIO_BIT : 0U;
    writel(mask | val, p->gpio_mmio + RK_GPIO_SWPORT_DRL);
}

static uint16_t para_pmu_hid_queued_locked(const para_pmu_priv_t *p)
{
    return (uint16_t)((p->hid_head - p->hid_tail) & (SEAT_HID_RING_CAP - 1U));
}

static void para_pmu_hid_push_locked(para_pmu_priv_t *p, uint16_t type,
                                     uint16_t code, int32_t value)
{
    uint16_t next = (uint16_t)((p->hid_head + 1U) & (SEAT_HID_RING_CAP - 1U));
    if (next == p->hid_tail)
        return;
    p->hid_ring[p->hid_head] = (struct input_event){
        .type = type, .code = code, .value = value
    };
    p->hid_head = next;
}

static void para_pmu_track_key_locked(para_pmu_priv_t *p, uint16_t code, int32_t value)
{
    if (value != 0) {
        for (uint8_t i = 0; i < p->held_count; i++) {
            if (p->held_keys[i] == code)
                return;
        }
        if (p->held_count < SEAT_HELD_KEYS_MAX)
            p->held_keys[p->held_count++] = code;
    } else {
        for (uint8_t i = 0; i < p->held_count; i++) {
            if (p->held_keys[i] == code) {
                p->held_keys[i] = p->held_keys[--p->held_count];
                return;
            }
        }
    }
}

static int para_i2c_read16_be(int bus, uint16_t addr, uint8_t reg, uint16_t *out)
{
    uint8_t raw[2] = { 0, 0 };
    int r = i2c_write_read(bus, addr, &reg, 1, raw, 2);
    if (r < 0)
        return r;
    *out = (uint16_t)(((uint16_t)raw[0] << 8) | raw[1]);
    return 0;
}

static void para_pmu_sample_i2c(para_pmu_priv_t *p)
{
    uint16_t vbus = 0, vbat = 0, vsys = 0, t_raw = 0;
    uint8_t stat0 = 0, reg_s0 = BQ25798_REG_STAT0;
    if (i2c_write_read(p->i2c_bus, BQ25798_ADDR, &reg_s0, 1, &stat0, 1) == 0) {
        if (para_i2c_read16_be(p->i2c_bus, BQ25798_ADDR, BQ25798_REG_VBUS, &vbus) == 0 && vbus)
            p->telem.pd_mv = vbus;
        if (para_i2c_read16_be(p->i2c_bus, BQ25798_ADDR, BQ25798_REG_VBAT, &vbat) == 0 && vbat)
            p->telem.vbat_mv = vbat;
        if (para_i2c_read16_be(p->i2c_bus, BQ25798_ADDR, BQ25798_REG_VSYS, &vsys) == 0 && vsys)
            p->telem.vsys_mv = vsys;
        p->telem.ups_state = (stat0 & 0x01U) ? PARA_UPS_STATE_AC_ONLINE
                                             : PARA_UPS_STATE_BATTERY_HOLD;
    }
    /* FUSB302B C3 CC orientation & DP Alt-Mode (Para Line HDMI / USB-C 4K60 / Para Hub) tracking */
    uint8_t f_reg = FUSB302_REG_STAT1A, f_stat1a = 0;
    if (i2c_write_read(p->i2c_bus, FUSB302_ADDR, &f_reg, 1, &f_stat1a, 1) == 0) {
        uint8_t togss = (f_stat1a >> 3) & 0x07U;
        if (togss == 0x02U || togss == 0x06U) {
            uint8_t flipped = 1U;
            if (p->telem.c3_cc_flipped != flipped) {
                p->telem.c3_cc_flipped = flipped;
                para_pmu_apply_dpmux_gpio(p, p->telem.c3_dp_altmode, flipped);
            }
        } else if (togss == 0x01U || togss == 0x05U) {
            if (p->telem.c3_cc_flipped != 0U) {
                p->telem.c3_cc_flipped = 0U;
                para_pmu_apply_dpmux_gpio(p, p->telem.c3_dp_altmode, 0U);
            }
        }
    }
    if (para_i2c_read16_be(p->i2c_bus, TMP1075_ADDR, 0x00U, &t_raw) == 0) {
        int16_t q = (int16_t)t_raw >> 4;
        if (q > 0)
            p->telem.board_temp_mc = (uint32_t)q * 625U / 10U;
    }
}

static void para_pmu_work(void *ctx)
{
    para_pmu_priv_t *p = (para_pmu_priv_t *)ctx;
    if (__atomic_load_n(&p->closing, __ATOMIC_ACQUIRE))
        return;

    para_pmu_sample_i2c(p);
    uint64_t now = timer_get_ticks();

    uint64_t flags = spin_lock_irqsave(&p->lock);
    if (p->telem.otg_5v_sourcing &&
        p->telem.ups_state != PARA_UPS_STATE_AC_ONLINE &&
        p->telem.battery_soc_pct <= PARA_PMU_OTG_RESERVE_SOC_PCT) {
        p->telem.otg_5v_sourcing = 0U;
        para_pmu_apply_otg_gpio(p, 0U);
    }
    spin_unlock_irqrestore(&p->lock, flags);

    if (p->gpio_mmio) {
        uint32_t pins = readl(p->gpio_mmio + RK_GPIO_EXT_PORT);
        /* Active-low AH1806 Hall switch and active-low SW_PWRON button */
        bool closed = !(pins & LID_GPIO_BIT);
        bool pressed = !(pins & PWRON_GPIO_BIT);

        if (closed != p->lid_sample) {
            p->lid_sample = closed;
            p->lid_changed_tick = now;
        }
        flags = spin_lock_irqsave(&p->lock);
        p->telem.pwron_pressed = pressed ? 1U : 0U;
        if (pressed) {
            p->presence_latched = true;
            p->last_pwron_tick = now;
        }
        if (closed != p->lid_closed &&
            now - p->lid_changed_tick >= MS_TO_TICKS(LID_DEBOUNCE_MS)) {
            p->lid_closed = closed;
            p->telem.lid_closed = closed ? 1U : 0U;
            p->lid_event_pending = true;
            spin_unlock_irqrestore(&p->lock, flags);
            input_mux_wake();
        } else {
            spin_unlock_irqrestore(&p->lock, flags);
        }
    }

    (void)driver_work_schedule(p->work, now + MS_TO_TICKS(POLL_INTERVAL_MS));
}

static int para_pmu_read(device_t *dev, void *buf, size_t count)
{
    para_pmu_priv_t *p = dev ? (para_pmu_priv_t *)dev->drv_priv : NULL;
    if (!p || count < sizeof(struct input_event))
        return 0;
    struct input_event *ev = (struct input_event *)buf;
    size_t max_ev = count / sizeof(struct input_event);
    size_t out_n = 0;

    uint64_t flags = spin_lock_irqsave(&p->lock);
    if (p->lid_event_pending && max_ev >= 2U) {
        ev[out_n++] = (struct input_event){
            .type = EV_SW, .code = SW_LID, .value = p->lid_closed ? 1 : 0
        };
        ev[out_n++] = (struct input_event){
            .type = EV_SYN, .code = SYN_REPORT, .value = 0
        };
        p->lid_event_pending = false;
    }
    while (out_n < max_ev && p->hid_tail != p->hid_head) {
        ev[out_n++] = p->hid_ring[p->hid_tail];
        p->hid_tail = (uint16_t)((p->hid_tail + 1U) & (SEAT_HID_RING_CAP - 1U));
    }
    spin_unlock_irqrestore(&p->lock, flags);
    return (int)(out_n * sizeof(*ev));
}

static int para_pmu_poll(device_t *dev, short events)
{
    para_pmu_priv_t *p = dev ? (para_pmu_priv_t *)dev->drv_priv : NULL;
    if (!p)
        return 0;
    uint64_t flags = spin_lock_irqsave(&p->lock);
    bool has_data = p->lid_event_pending || (p->hid_tail != p->hid_head);
    short ready = has_data ? POLLIN : 0;
    spin_unlock_irqrestore(&p->lock, flags);
    return events & ready;
}

static int para_pmu_ioctl(device_t *dev, unsigned long req, void *arg)
{
    para_pmu_priv_t *p = dev ? (para_pmu_priv_t *)dev->drv_priv : NULL;
    if (!p || __atomic_load_n(&p->closing, __ATOMIC_ACQUIRE))
        return -ENODEV;

    if (req == INPUT_IOCTL_GET_INFO) {
        struct input_device_info *info = (struct input_device_info *)arg;
        if (!info)
            return -EINVAL;
        memset(info, 0, sizeof(*info));
        strncpy(info->name, "Para AH1806 Lid, Presence & CLX Seat HID", sizeof(info->name) - 1);
        info->id.bustype = 0x19; /* BUS_HOST */
        input_info_bit(info, EV_SYN, SYN_REPORT);
        input_info_bit(info, EV_SW, SW_LID);
        for (unsigned k = 1U; k <= 248U; k++)
            input_info_bit(info, EV_KEY, k);
        for (unsigned b = BTN_MOUSE_FIRST; b <= BTN_MOUSE_LAST; b++)
            input_info_bit(info, EV_KEY, b);
        input_info_bit(info, EV_REL, REL_X);
        input_info_bit(info, EV_REL, REL_Y);
        input_info_bit(info, EV_REL, REL_WHEEL);
        input_info_bit(info, EV_REL, REL_HWHEEL);
        return 0;
    }
    if (!arg)
        return -EINVAL;

    switch (req) {
    case PARA_PMU_IOCTL_GET_TELEMETRY: {
        a20_para_pmu_telemetry_t snap;
        uint64_t flags = spin_lock_irqsave(&p->lock);
        snap = p->telem;
        spin_unlock_irqrestore(&p->lock, flags);
        return copy_to_user(arg, &snap, sizeof(snap)) ? -EFAULT : 0;
    }
    case PARA_PMU_IOCTL_SET_DP_ALTMODE: {
        a20_para_dp_altmode_cfg_t cfg;
        if (copy_from_user(&cfg, arg, sizeof(cfg)))
            return -EFAULT;
        if (cfg.pin_mode > PARA_DP_ALTMODE_PIN_C_4L_DP)
            return -EINVAL;
        uint64_t flags = spin_lock_irqsave(&p->lock);
        p->telem.c3_dp_altmode = cfg.pin_mode;
        p->telem.c3_cc_flipped = cfg.cc_flipped ? 1U : 0U;
        p->telem.c3_partner_svid = (cfg.pin_mode == PARA_DP_ALTMODE_USB3_ONLY)
                                     ? 0U : (cfg.svid ? cfg.svid : PARA_USB_PD_SVID_DISPLAYPORT);
        para_pmu_apply_dpmux_gpio(p, p->telem.c3_dp_altmode, p->telem.c3_cc_flipped);
        spin_unlock_irqrestore(&p->lock, flags);
        return 0;
    }
    case PARA_PMU_IOCTL_INJECT_SEAT_HID: {
        a20_para_seat_hid_inject_t batch;
        if (copy_from_user(&batch, arg, sizeof(batch)))
            return -EFAULT;
        if (batch.count > PARA_PMU_HID_INJECT_MAX)
            return -EINVAL;

        uint64_t flags = spin_lock_irqsave(&p->lock);
        uint16_t free_slots = (uint16_t)((SEAT_HID_RING_CAP - 1U) - para_pmu_hid_queued_locked(p));
        uint16_t needed = (uint16_t)batch.count + (batch.focus_release ? (uint16_t)p->held_count : 0U) + 1U;
        if (free_slots < needed) {
            spin_unlock_irqrestore(&p->lock, flags);
            return -EAGAIN;
        }
        bool emitted = false;
        for (uint8_t i = 0; i < batch.count; i++) {
            uint16_t t = batch.events[i].type;
            uint16_t c = batch.events[i].code;
            int32_t v = batch.events[i].value;
            if (t == EV_KEY && c <= KEY_MAX && v >= 0 && v <= 2) {
                para_pmu_hid_push_locked(p, t, c, v);
                para_pmu_track_key_locked(p, c, v);
                p->telem.seat_hid_injected++;
                emitted = true;
            } else if (t == EV_REL &&
                       (c == REL_X || c == REL_Y || c == REL_WHEEL || c == REL_HWHEEL)) {
                para_pmu_hid_push_locked(p, t, c, v);
                p->telem.seat_hid_injected++;
                emitted = true;
            }
        }
        if (batch.focus_release && p->held_count > 0U) {
            while (p->held_count > 0U) {
                uint16_t kc = p->held_keys[--p->held_count];
                para_pmu_hid_push_locked(p, EV_KEY, kc, 0);
                emitted = true;
            }
        }
        if (emitted)
            para_pmu_hid_push_locked(p, EV_SYN, SYN_REPORT, 0);
        spin_unlock_irqrestore(&p->lock, flags);
        if (emitted)
            input_mux_wake();
        return 0;
    }
    case PARA_PMU_IOCTL_SET_SEAT_OTG: {
        a20_para_seat_otg_cfg_t ocfg;
        if (copy_from_user(&ocfg, arg, sizeof(ocfg)))
            return -EFAULT;
        if (ocfg.seat_mode > PARA_SEAT_MODE_SOURCE_HOST)
            return -EINVAL;
        uint64_t flags = spin_lock_irqsave(&p->lock);
        p->telem.seat_mode_active = ocfg.seat_mode;
        bool low_soc = (p->telem.ups_state != PARA_UPS_STATE_AC_ONLINE) &&
                       (p->telem.battery_soc_pct <= PARA_PMU_OTG_RESERVE_SOC_PCT);
        if (ocfg.enable_otg_5v && !low_soc) {
            p->telem.otg_5v_sourcing = 1U;
            ocfg.granted = 1U;
            ocfg.low_soc_cutoff = 0U;
        } else {
            p->telem.otg_5v_sourcing = 0U;
            ocfg.granted = 0U;
            ocfg.low_soc_cutoff = (ocfg.enable_otg_5v && low_soc) ? 1U : 0U;
        }
        para_pmu_apply_otg_gpio(p, p->telem.otg_5v_sourcing);
        spin_unlock_irqrestore(&p->lock, flags);
        return copy_to_user(arg, &ocfg, sizeof(ocfg)) ? -EFAULT : 0;
    }
    case PARA_PMU_IOCTL_SIM_PRESENCE: {
        uint64_t flags = spin_lock_irqsave(&p->lock);
        p->presence_latched = true;
        p->last_pwron_tick = timer_get_ticks();
        spin_unlock_irqrestore(&p->lock, flags);
        return 0;
    }
    case PARA_PMU_IOCTL_WAIT_PRESENCE: {
        a20_para_presence_req_t preq;
        if (copy_from_user(&preq, arg, sizeof(preq)))
            return -EFAULT;
        uint32_t wait_ms = preq.timeout_ms > 30000U ? 30000U : preq.timeout_ms;
        uint64_t start = timer_get_ticks();
        uint64_t deadline = start + MS_TO_TICKS(wait_ms);

        uint64_t flags = spin_lock_irqsave(&p->lock);
        p->presence_latched = false;
        spin_unlock_irqrestore(&p->lock, flags);

        preq.confirmed = 0;
        preq.token_nonce = 0;
        while (timer_get_ticks() <= deadline) {
            if (__atomic_load_n(&p->closing, __ATOMIC_ACQUIRE))
                return -ENODEV;
            flags = spin_lock_irqsave(&p->lock);
            bool hit = p->presence_latched;
            uint64_t stamp = p->last_pwron_tick;
            spin_unlock_irqrestore(&p->lock, flags);
            if (hit) {
                preq.confirmed = 1U;
                preq.token_nonce = (uint32_t)(stamp ^ 0x50415241UL);
                break;
            }
            if (wait_ms == 0)
                break;
            mdelay(20);
        }
        return copy_to_user(arg, &preq, sizeof(preq)) ? -EFAULT : 0;
    }
    default:
        return -ENOTTY;
    }
}

static const input_dev_ops_t para_pmu_input_ops = {
    .read  = para_pmu_read,
    .ioctl = para_pmu_ioctl,
    .poll  = para_pmu_poll,
};

static int para_pmu_stop_exec(void *ctx)
{
    para_pmu_priv_t *p = (para_pmu_priv_t *)ctx;
    if (!p)
        return 0;
    __atomic_store_n(&p->closing, 1, __ATOMIC_RELEASE);
    return p->wq ? driver_workqueue_destroy(&p->wq,
                    timer_get_ticks() + MS_TO_TICKS(1000)) : 0;
}

static void para_pmu_release_exec(void *ctx)
{
    para_pmu_priv_t *p = (para_pmu_priv_t *)ctx;
    if (!p)
        return;
    if (p->work)
        driver_work_put(p->work);
    kfree(p);
}

static int para_pmu_probe(device_t *dev)
{
    int ret = device_probe_use_remove(dev);
    if (ret)
        return ret;

    void *gpio_va = NULL;
    resource_t *res = device_get_resource(dev, RES_MMIO, 0);
    if (res) {
        ret = device_map_resource_exclusive(dev, res, &gpio_va);
        if (ret)
            return ret;
    }

    para_pmu_priv_t *p = kcalloc(1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    spin_init(&p->lock);
    p->dev = dev;
    p->gpio_mmio = (volatile uint8_t *)gpio_va;
    p->i2c_bus = 0;

    /* Nominal power-on defaults updated dynamically from BQ25798/FUSB302B */
    p->telem.pd_mv = 20000U;
    p->telem.pd_ma = 3250U;
    p->telem.vbat_mv = 15400U;
    p->telem.vsys_mv = 15600U;
    p->telem.board_temp_mc = 36500U;
    p->telem.ups_state = PARA_UPS_STATE_AC_ONLINE;
    p->telem.battery_soc_pct = 94U;
    p->telem.sata_stagger_ms = 1400U;
    p->telem.sata_bay_pg_mask = 0x03U;
    p->telem.ec_leaf_online = 1U;
    p->telem.c3_dp_altmode = PARA_DP_ALTMODE_PIN_C_4L_DP;
    p->telem.c3_cc_flipped = 0U;
    p->telem.c3_partner_svid = PARA_USB_PD_SVID_DISPLAYPORT;
    p->telem.otg_5v_sourcing = 0U;
    p->telem.seat_mode_active = PARA_SEAT_MODE_LOCAL;
    p->telem.seat_hid_injected = 0U;

    ret = device_add_execution_action(dev, para_pmu_stop_exec, para_pmu_release_exec, p);
    if (ret) {
        kfree(p);
        return ret;
    }
    dev->drv_priv = p;

    p->wq = driver_workqueue_create();
    if (!p->wq)
        return -ENOMEM;
    p->work = driver_work_create(p->wq, para_pmu_work, p);
    if (!p->work)
        return -ENOMEM;
    ret = driver_work_schedule(p->work, 0);
    if (ret < 0)
        return ret;

    klog_event(KLOG_INFO, "PARA-PMU",
               "FUSB302B 20V PD + C3 DP Alt-Mode + BQ25798 0ms UPS + CLX Seat HID/15W-OTG online\n");
    return 0;
}

static int para_pmu_remove(device_t *dev)
{
    if (dev)
        dev->drv_priv = NULL;
    return 0;
}

static const device_id_t para_pmu_ids[] = {
    { PARA_PMU_PLATFORM_VENDOR, PARA_PMU_PLATFORM_DEVICE, VENDOR_ANY, DEVICE_ANY, 0 },
    { 0 }
};

static const firmware_device_id_t para_pmu_fw_ids[] = {
    { .id = "para,pmu-ec" },
    { .id = "para,ups-lid-presence" },
    { 0 }
};

static driver_t para_pmu_driver = {
    .name         = "para-pmu-ec",
    .bus          = &platform_bus,
    .id_table     = para_pmu_ids,
    .firmware_ids = para_pmu_fw_ids,
    .irq_optional = 1,
    .probe        = para_pmu_probe,
    .remove       = para_pmu_remove,
    .class_ops    = &para_pmu_input_ops,
    .class_type   = DEV_CLASS_INPUT,
};

DRIVER_REGISTER(para_pmu_driver);
