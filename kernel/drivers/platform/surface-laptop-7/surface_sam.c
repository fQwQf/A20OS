#include "surface_workers.h"
/* Romulus13 keyboard over Surface Serial Hub on Qualcomm GENI UART2.
 * Register layout: Linux qcom_geni_serial.c, qcom-geni-se.c and gcc-x1e80100.c.
 * Wire protocol: Linux driver-api/surface_aggregator/ssh.rst and surface_hid.c.
 */
#include "core/arch.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/timer.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_class.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "mm/slab.h"
#include "drivers/input/surface-aggregator/keyboard.h"
#include "drivers/char/geni-uart.h"
#include "surface_clocks.h"

#define GCC_QUP_SE2_POSTDIV 0x10
#define GCC_QUP_SE2_RCG 0x14
#define GCC_CLK_OFF (1U << 31)
#define GCC_PLL_LOCK (1U << 31)
#define GCC_RCG_UPDATE 1U
#define GCC_QUP_CLOCKS ((1U << 6) | (1U << 7) | (1U << 12))
#define TLMM_PIN_STRIDE 0x1000

struct surface_sam {
    struct geni_uart uart;
    struct sam_keyboard keyboard;
    volatile uint8_t *pins;
    volatile uint8_t *se_clock, *ahb_clock;
    struct surface_clock_client clocks;
    uint32_t pin_saved[4], clock_saved[4];
    unsigned pins_changed, clock_changed;
    unsigned clock_level;
};

static int wait_reg(volatile uint8_t *base, unsigned reg, uint32_t mask,
                    uint32_t expected, unsigned milliseconds) {
    const uint64_t deadline = timer_get_ticks() + MS_TO_TICKS(milliseconds);
    do {
        if ((readl_relaxed(base + reg) & mask) == expected)
            return 0;
        arch_cpu_relax();
    } while (timer_get_ticks() < deadline);
    return -ETIMEDOUT;
}

static int pll_ready(struct surface_sam *sam) {
    uint64_t deadline = timer_get_ticks() + MS_TO_TICKS(4);
    for (unsigned spins = 0; spins < 10000; spins++) {
        uint32_t status;
        int rc = surface_clock_read(&sam->clocks, SURFACE_CLOCK_PLL, &status);
        if (rc || (status & GCC_PLL_LOCK)) return rc;
        if (timer_get_ticks() >= deadline) break;
        arch_cpu_relax();
    }
    return -ETIMEDOUT;
}

static int clock_apply(struct surface_sam *sam) {
    volatile uint8_t *rcg = sam->se_clock + GCC_QUP_SE2_RCG;
    writel(readl(rcg) | GCC_RCG_UPDATE, rcg);
    return wait_reg(rcg, 0, GCC_RCG_UPDATE, 0, 4);
}

static int clock_select_dfs(struct surface_sam *sam) {
    volatile uint8_t *rcg = sam->se_clock + GCC_QUP_SE2_RCG;
    for (unsigned level = 0; level < 8; level++) {
        uint32_t cfg = readl(rcg + 0x1c + level * 4);
        unsigned source = (cfg >> 8) & 7U;
        /* This port only owns the fixed GPLL0 parent rates. */
        if (source != 1 && source != 6)
            continue;
        uint32_t hid = cfg & 31U;
        uint32_t m = 1, n = 1;
        if ((cfg >> 12) & 3U) {
            m = readl(rcg + 0x5c + level * 4) & 0xffffU;
            n = (~readl(rcg + 0x9c + level * 4) & 0xffffU) + m;
        }
        uint64_t parent = source == 6 ? 300000000ULL : 600000000ULL;
        if (m && parent * 2U * m == 64000000ULL * (hid ? hid + 1 : 2) * n) {
            sam->clock_level = level;
            return 0;
        }
    }
    return -EOPNOTSUPP;
}

static int clock_set_64mhz(struct surface_sam *sam) {
    /* The x1e80100 QUP0 SE2 64-MHz entry is GPLL0-even (300 MHz),
     * prediv 1 and M/N = 16/75. Keep the fixed PLL configuration. */
    if (readl(sam->se_clock + GCC_QUP_SE2_POSTDIV) & 15U)
        return -EOPNOTSUPP;
    int rc = surface_clock_vote(&sam->clocks, 0x30, 1, true);
    if (!rc) rc = pll_ready(sam);
    if (rc)
        return rc;
    volatile uint8_t *rcg = sam->se_clock + GCC_QUP_SE2_RCG;
    if (readl(rcg + 0x14) & 1U)
        return clock_select_dfs(sam);
    for (unsigned i = 0; i < 4; i++)
        sam->clock_saved[i] = readl(rcg + 4 + i * 4);
    sam->clock_changed = 1;
    writel((sam->clock_saved[1] & ~0xffffU) | 16U, rcg + 0x08);
    writel((sam->clock_saved[2] & ~0xffffU) | ((~(75U - 16U)) & 0xffffU),
           rcg + 0x0c);
    writel((sam->clock_saved[3] & ~0xffffU) | ((~75U) & 0xffffU), rcg + 0x10);
    const uint32_t mask = (1U << 20) | (3U << 12) | (7U << 8) | 31U;
    writel((sam->clock_saved[0] & ~mask) | (2U << 12) | (6U << 8) | 1U,
           rcg + 0x04);
    return clock_apply(sam);
}

static int geni_setup(struct surface_sam *sam) {
    int voted = surface_clock_vote(&sam->clocks, 0x20, GCC_QUP_CLOCKS, true);
    if (voted) return voted;
    if (wait_reg(sam->ahb_clock, 0, GCC_CLK_OFF, 0, 5) ||
        wait_reg(sam->ahb_clock, 4, GCC_CLK_OFF, 0, 5) ||
        wait_reg(sam->se_clock, 0, GCC_CLK_OFF, 0, 5))
        return -ETIMEDOUT;

    int rc = geni_uart_claim(&sam->uart);
    if (rc)
        return rc;
    rc = clock_set_64mhz(sam);
    if (rc)
        return rc;

    for (unsigned i = 0; i < 4; i++) {
        volatile uint8_t *pin = sam->pins + i * TLMM_PIN_STRIDE;
        sam->pin_saved[i] = readl(pin);
        /* GPIO8..11, ALT1 QUP0 SE2, no pull, 2 mA. */
        writel((sam->pin_saved[i] & ~0x1ffU) | (1U << 2), pin);
        sam->pins_changed++;
    }

    return geni_uart_start(&sam->uart, sam->clock_level);
}

static int drain_keyboard(void *context)
{
    struct surface_sam *sam = context;
    return geni_uart_drain(&sam->uart, sam_keyboard_receive, &sam->keyboard);
}

static int send_keyboard(void *context, const uint8_t *data, size_t len)
{
    struct surface_sam *sam = context;
    return geni_uart_send(&sam->uart, data, len);
}

static int surface_stop(void *context) {
    struct surface_sam *sam = context;
    int status = sam_keyboard_stop(&sam->keyboard);
    if (status)
        return status;
    status = geni_uart_stop(&sam->uart);
    if (status)
        return status;
    while (sam->pins_changed) {
        unsigned index = --sam->pins_changed;
        writel(sam->pin_saved[index], sam->pins + index * TLMM_PIN_STRIDE);
    }
    if (sam->clock_changed) {
        volatile uint8_t *rcg = sam->se_clock + GCC_QUP_SE2_RCG;
        for (unsigned i = 0; i < 4; i++)
            writel(sam->clock_saved[i], rcg + 4 + i * 4);
        int rc = clock_apply(sam);
        if (rc)
            return rc;
        sam->clock_changed = 0;
    }
    return surface_clock_put(&sam->clocks);
}

static void surface_release(void *context) {
    struct surface_sam *sam = context;
    sam_keyboard_release(&sam->keyboard);
    kfree(sam);
}

static int surface_probe(device_t *dev) {
    if (!surface_workers_ready())
        return -EPROBE_DEFER;
    int rc = device_probe_use_remove(dev);
    if (rc)
        return rc;
    struct surface_sam *sam = kcalloc(1, sizeof(*sam));
    if (!sam)
        return -ENOMEM;
    sam->keyboard.transport = sam;
    sam->keyboard.send = send_keyboard;
    sam->keyboard.drain = drain_keyboard;
    sam->uart.se = device_map_mmio(dev, 0);
    sam->uart.qup = device_map_mmio(dev, 1);
    sam->pins = device_map_mmio(dev, 2);
    sam->se_clock = device_map_mmio(dev, 3);
    sam->ahb_clock = device_map_mmio(dev, 4);
    if (!sam->uart.se || !sam->uart.qup || !sam->pins || !sam->se_clock ||
        !sam->ahb_clock) {
        kfree(sam);
        return -ENXIO;
    }
    rc = device_add_execution_action(dev, surface_stop, surface_release, sam);
    if (rc) {
        kfree(sam);
        return rc;
    }
    dev->drv_priv = &sam->keyboard;
    rc = surface_clock_get(dev, &sam->clocks);
    if (rc) return rc;

    rc = geni_setup(sam);
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-SAM", "GENI UART setup failed (%d)\n", rc);
        return rc;
    }
    rc = sam_keyboard_start(&sam->keyboard);
    if (!rc)
        klog_event(KLOG_INFO, "SURFACE-SAM", "keyboard ready, GENI UART2 at 4000000 baud\n");
    return rc;
}

static int surface_remove(device_t *dev) {
    dev->drv_priv = NULL;
    return 0;
}

static const firmware_device_id_t surface_ids[] = {
    {.id = "qcom,geni-uart"},
    {.id = "a20,romulus13-geni-sam"},
    {0},
};

static driver_t surface_sam_driver = {
    .name = "surface-sam-keyboard",
    .bus = &platform_bus,
    .firmware_ids = surface_ids,
    .probe = surface_probe,
    .remove = surface_remove,
    .class_type = DEV_CLASS_INPUT,
    .class_ops = &sam_keyboard_ops,
};
DRIVER_REGISTER(surface_sam_driver);
