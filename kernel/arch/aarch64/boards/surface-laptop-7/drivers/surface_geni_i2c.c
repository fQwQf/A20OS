/* Romulus13 QUP1 SE0 I2C. Register definitions and FIFO transfer sequence
 * follow Linux i2c-qcom-geni.c and qcom-geni-se.c. */
#include "core/arch.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/sync.h"
#include "core/timer.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "drivers/i2c/i2c.h"
#include "mm/slab.h"
#include "surface_clocks.h"

#ifdef CONFIG_SURFACE_GUI
#define SE_FORCE_DEFAULT 0x020
#define SE_OUTPUT_CTRL 0x024
#define SE_CGC_CTRL 0x028
#define SE_STATUS 0x040
#define SE_M_CLK 0x048
#define SE_IF_DISABLE 0x064
#define SE_FW_REVISION 0x068
#define SE_CLK_SELECT 0x07c
#define SE_BYTE_GRAN 0x254
#define SE_DMA_MODE 0x258
#define SE_TX_PACK0 0x260
#define SE_TX_PACK1 0x264
#define SE_I2C_TX_LEN 0x26c
#define SE_I2C_RX_LEN 0x270
#define SE_I2C_SCL 0x278
#define SE_RX_PACK0 0x284
#define SE_RX_PACK1 0x288
#define SE_M_CMD 0x600
#define SE_M_CMD_CTRL 0x604
#define SE_M_IRQ 0x610
#define SE_M_IRQ_ENABLE 0x614
#define SE_M_IRQ_CLEAR 0x618
#define SE_TX_FIFO 0x700
#define SE_RX_FIFO 0x780
#define SE_TX_STATUS 0x800
#define SE_RX_STATUS 0x804
#define SE_TX_WATERMARK 0x80c
#define SE_RX_WATERMARK 0x810
#define SE_RX_RFR 0x814
#define SE_GSI_ENABLE 0xe18
#define SE_IRQ_ENABLE 0xe1c
#define SE_TX_PARAM 0xe24
#define SE_RX_PARAM 0xe28
#define SE_DMA_STATUS 0xe40
#define SE_M_ACTIVE 1U
#define SE_I2C_PROTOCOL 3U
#define SE_M_DONE 1U
#define SE_M_IO_ERRORS (0x3eU | (1U << 9) | (1U << 10) | (3U << 12) | (3U << 24) | (3U << 28))
#define SE_M_NACK (1U << 10)
#define SE_I2C_WRITE (1U << 27)
#define SE_I2C_READ (2U << 27)
#define SE_I2C_STOP_STRETCH (1U << 2)

#define GCC_CLOCK_OFF (1U << 31)
#define GCC_QUP1_VOTES (7U << 20)
#define GCC_RCG 0x0c
#define GCC_RCG_UPDATE 1U
#define RCG_CFG_MASK ((1U << 20) | (3U << 12) | (7U << 8) | 31U)
#define TLMM_PIN_STRIDE 0x1000
#define TLMM_OUTPUT_ENABLE (1U << 9)
#define TLMM_OUTPUT_HIGH 2U
#define TLMM_I2C_PULLUP (1U << 13)
#define TLMM_PIN_CONFIG (TLMM_I2C_PULLUP | TLMM_OUTPUT_ENABLE | 0x1ffU)

struct geni_i2c {
    volatile uint8_t *se, *qup, *se_clock, *ahb_clock;
    struct surface_clock_client clocks;
    volatile uint8_t *pins, *reset, *attention;
    i2c_adapter_t adapter;
    mutex_t lock;
    unsigned tx_depth, rx_depth;
    bool registered, closing, engine_owned, configured;
    uint32_t rcg_saved;
    bool rcg_changed;
    uint32_t pins_saved[2], reset_saved[2], attention_saved;
};

static int wait_mask(volatile uint8_t *reg, uint32_t mask, uint32_t value,
                     unsigned milliseconds) {
    uint64_t deadline = timer_get_ticks() + MS_TO_TICKS(milliseconds);
    do {
        if ((readl(reg) & mask) == value)
            return 0;
        arch_cpu_relax();
    } while (timer_get_ticks() < deadline);
    return -ETIMEDOUT;
}

static int clock_update(volatile uint8_t *rcg) {
    writel(readl(rcg) | GCC_RCG_UPDATE, rcg);
    return wait_mask(rcg, GCC_RCG_UPDATE, 0, 5);
}

static int select_xo(struct geni_i2c *bus) {
    volatile uint8_t *rcg = bus->se_clock + GCC_RCG;
    if (readl(rcg + 0x14) & 1U) {
        for (unsigned level = 0; level < 8; level++) {
            uint32_t cfg = readl(rcg + 0x1c + level * 4);
            if ((cfg & RCG_CFG_MASK) <= 1) {
                writel(level, bus->se + SE_CLK_SELECT);
                return 0;
            }
        }
        return -EOPNOTSUPP;
    }
    bus->rcg_saved = readl(rcg + 4);
    bus->rcg_changed = true;
    writel((bus->rcg_saved & ~RCG_CFG_MASK) | 1U, rcg + 4);
    int rc = clock_update(rcg);
    if (!rc)
        writel(0, bus->se + SE_CLK_SELECT);
    return rc;
}

static int stop_master(struct geni_i2c *bus) {
    if (readl(bus->se + SE_STATUS) & SE_M_ACTIVE)
        writel(2, bus->se + SE_M_CMD_CTRL);
    int rc = wait_mask(bus->se + SE_STATUS, SE_M_ACTIVE, 0, 10);
    if (rc)
        return rc;
    return wait_mask(bus->se + SE_DMA_STATUS, 3, 0, 10);
}

static int setup(struct geni_i2c *bus) {
    int voted = surface_clock_vote(&bus->clocks, 8, GCC_QUP1_VOTES, true);
    if (voted) return voted;
    if (wait_mask(bus->ahb_clock, GCC_CLOCK_OFF, 0, 5) ||
        wait_mask(bus->ahb_clock + 4, GCC_CLOCK_OFF, 0, 5) ||
        wait_mask(bus->se_clock, GCC_CLOCK_OFF, 0, 5))
        return -ETIMEDOUT;

    volatile uint8_t *se = bus->se;
    uint32_t revision = readl(se + SE_FW_REVISION);
    uint32_t version = readl(bus->qup + 4);
    unsigned width = version >> 28 > 3 ||
                     (version >> 28 == 3 && ((version >> 16) & 0xfffU) >= 10)
                         ? 0xffU : 0x3fU;
    bus->tx_depth = (readl(se + SE_TX_PARAM) >> 16) & width;
    bus->rx_depth = (readl(se + SE_RX_PARAM) >> 16) & width;
    if (((revision >> 8) & 0xffU) != SE_I2C_PROTOCOL ||
        (readl(se + SE_IF_DISABLE) & 1U) || bus->tx_depth < 2 || bus->rx_depth < 2) {
        kwarn("[SURFACE-I2C] QUP %#x firmware %#x, FIFO TX=%u RX=%u unavailable\n",
              version, revision, bus->tx_depth, bus->rx_depth);
        return -EOPNOTSUPP;
    }
    bus->engine_owned = true;
    int rc = stop_master(bus);
    if (rc)
        return rc;
    rc = select_xo(bus);
    if (rc)
        return rc;

    /* Poll the FIFO in CPU mode. The I2C program handles address, ACK and
     * repeated START. Pack four 8-bit, MSB-first wire bytes per word. */
    writel(0, se + SE_GSI_ENABLE);
    writel(0, se + SE_IRQ_ENABLE);
    writel(SE_M_DONE | SE_M_IO_ERRORS, se + SE_M_IRQ_ENABLE);
    writel(0xffffffffU, se + SE_M_IRQ_CLEAR);
    writel(readl(se + SE_DMA_MODE) & ~1U, se + SE_DMA_MODE);
    writel(readl(se + SE_CGC_CTRL) | 0x7fU, se + SE_CGC_CTRL);
    writel(0x7f, se + SE_OUTPUT_CTRL);
    writel(1, se + SE_FORCE_DEFAULT);
    const uint32_t pack0 = (7U << 5) | 30U | (((15U << 5) | 30U) << 10);
    const uint32_t pack1 = (23U << 5) | 30U | (((31U << 5) | 31U) << 10);
    writel(pack0, se + SE_TX_PACK0);
    writel(pack1, se + SE_TX_PACK1);
    writel(pack0, se + SE_RX_PACK0);
    writel(pack1, se + SE_RX_PACK1);
    writel(0, se + SE_BYTE_GRAN);
    writel(0, se + SE_TX_WATERMARK);
    writel(1, se + SE_RX_WATERMARK);
    writel(bus->rx_depth - 1, se + SE_RX_RFR);
    /* 19.2 MHz XO: 400 kHz timing counters from geni_i2c_clk_map_19p2mhz. */
    writel((2U << 4) | 1U, se + SE_M_CLK);
    writel((5U << 20) | (11U << 10) | 22U, se + SE_I2C_SCL);

    for (unsigned i = 0; i < 2; i++) {
        volatile uint8_t *pin = bus->pins + i * TLMM_PIN_STRIDE;
        bus->pins_saved[i] = readl(pin);
        writel((bus->pins_saved[i] & ~TLMM_PIN_CONFIG) | TLMM_I2C_PULLUP |
               (1U << 2) | 3U, pin);
    }
    bus->attention_saved = readl(bus->attention);
    writel((bus->attention_saved & ~TLMM_PIN_CONFIG) | 3U, bus->attention);
    bus->reset_saved[0] = readl(bus->reset);
    bus->reset_saved[1] = readl(bus->reset + 4);
    writel(bus->reset_saved[1] & ~TLMM_OUTPUT_HIGH, bus->reset + 4);
    writel((bus->reset_saved[0] & ~TLMM_PIN_CONFIG) | TLMM_OUTPUT_ENABLE, bus->reset);
    mdelay(10);
    writel(bus->reset_saved[1] | TLMM_OUTPUT_HIGH, bus->reset + 4);
    mdelay(60);
    bus->configured = true;
    return 0;
}

static int transfer_segment(struct geni_i2c *bus, i2c_msg_t *msg, bool restart) {
    volatile uint8_t *se = bus->se;
    bool rx = msg->flags == I2C_M_READ;
    unsigned done = 0;
    uint32_t command = (rx ? SE_I2C_READ : SE_I2C_WRITE) | (msg->addr << 9);
    if (restart)
        command |= SE_I2C_STOP_STRETCH;
    writel(0xffffffffU, se + SE_M_IRQ_CLEAR);
    writel(msg->len, se + (rx ? SE_I2C_RX_LEN : SE_I2C_TX_LEN));
    writel(command, se + SE_M_CMD);
    uint64_t deadline = timer_get_ticks() + MS_TO_TICKS(150);
    do {
        uint32_t status = readl(se + SE_M_IRQ);
        if (status & SE_M_IO_ERRORS)
            return status & SE_M_NACK ? -ENXIO : -EIO;
        if (rx) {
            unsigned available = readl(se + SE_RX_STATUS) & 0x1ffffffU;
            if (available > bus->rx_depth)
                return -EIO;
            while (available--) {
                uint32_t word = readl(se + SE_RX_FIFO);
                for (unsigned byte = 0; byte < 4 && done < msg->len; byte++) {
                    msg->buf[done++] = word & 0xffU;
                    word >>= 8;
                }
            }
        } else if (done < msg->len) {
            unsigned fill = readl(se + SE_TX_STATUS) & 0xfffffffU;
            if (fill > bus->tx_depth)
                return -EIO;
            for (; fill < bus->tx_depth && done < msg->len; fill++) {
                uint32_t word = 0;
                for (unsigned byte = 0; byte < 4 && done < msg->len; byte++)
                    word |= (uint32_t)msg->buf[done++] << (byte * 8);
                writel(word, se + SE_TX_FIFO);
            }
        }
        if (status & SE_M_DONE)
            return done == msg->len ? 0 : -EIO;
        arch_cpu_relax();
    } while (timer_get_ticks() < deadline);
    return -ETIMEDOUT;
}

static int geni_transfer(i2c_adapter_t *adapter, i2c_msg_t *msgs, int count) {
    struct geni_i2c *bus = adapter->priv;
    if (!msgs || count < 1 || count > 2)
        return -EINVAL;
    for (int i = 0; i < count; i++)
        if (msgs[i].addr > 0x7fU || msgs[i].flags > I2C_M_READ ||
            !msgs[i].len || msgs[i].len > 4096 || !msgs[i].buf)
            return -EINVAL;

    mutex_lock(&bus->lock);
    int rc = bus->closing ? -ESHUTDOWN : 0;
    for (int i = 0; i < count && !rc; i++)
        rc = transfer_segment(bus, &msgs[i], i + 1 < count);
    if (rc && !bus->closing) {
        int stop = stop_master(bus);
        if (stop) {
            bus->closing = true;
            kwarn("[SURFACE-I2C] master abort failed (%d)\n", stop);
        } else {
            /* Discard any partial input before another transaction. */
            unsigned words = readl(bus->se + SE_RX_STATUS) & 0x1ffffffU;
            for (unsigned i = 0; i < words && i < bus->rx_depth; i++)
                (void)readl(bus->se + SE_RX_FIFO);
            writel(0xffffffffU, bus->se + SE_M_IRQ_CLEAR);
        }
    }
    mutex_unlock(&bus->lock);
    return rc;
}

static int geni_stop(void *context) {
    struct geni_i2c *bus = context;
    if (bus->registered) {
        int rc = i2c_adapter_remove(&bus->adapter);
        if (rc)
            return rc;
        bus->registered = false;
    }
    bus->closing = true;
    if (bus->engine_owned) {
        int rc = stop_master(bus);
        if (rc)
            return rc;
        bus->engine_owned = false;
    }
    if (bus->configured) {
        writel(0, bus->se + SE_M_CLK);
        writel(bus->reset_saved[1], bus->reset + 4);
        writel(bus->reset_saved[0], bus->reset);
        writel(bus->attention_saved, bus->attention);
        for (unsigned i = 0; i < 2; i++)
            writel(bus->pins_saved[i], bus->pins + i * TLMM_PIN_STRIDE);
        bus->configured = false;
    }
    if (bus->rcg_changed) {
        volatile uint8_t *rcg = bus->se_clock + GCC_RCG;
        writel(bus->rcg_saved, rcg + 4);
        int rc = clock_update(rcg);
        if (rc)
            return rc;
        bus->rcg_changed = false;
    }
    return surface_clock_put(&bus->clocks);
}

static void geni_release(void *context) {
    kfree(context);
}

static int geni_probe(device_t *dev) {
    int rc = device_probe_use_remove(dev);
    if (rc)
        return rc;
    struct geni_i2c *bus = kcalloc(1, sizeof(*bus));
    if (!bus)
        return -ENOMEM;
    rc = device_add_execution_action(dev, geni_stop, geni_release, bus);
    if (rc) {
        kfree(bus);
        return rc;
    }
    dev->drv_priv = bus;
    mutex_init(&bus->lock);
    rc = surface_clock_get(dev, &bus->clocks);
    if (rc) return rc;
    bus->se = device_map_mmio(dev, 0);
    bus->qup = device_map_mmio(dev, 1);
    bus->se_clock = device_map_mmio(dev, 2);
    bus->ahb_clock = device_map_mmio(dev, 3);
    bus->pins = device_map_mmio(dev, 4);
    bus->reset = device_map_mmio(dev, 5);
    bus->attention = device_map_mmio(dev, 6);
    if (!bus->se || !bus->qup || !bus->se_clock || !bus->ahb_clock ||
        !bus->pins || !bus->reset || !bus->attention)
        return -ENXIO;
    rc = setup(bus);
    if (rc) {
        kwarn("[SURFACE-I2C] QUP1 SE0 setup failed (%d)\n", rc);
        return rc;
    }
    int nr = i2c_adapter_alloc_nr();
    if (nr < 0)
        return nr;
    bus->adapter = (i2c_adapter_t){
        .name = "Surface GENI I2C", .nr = nr, .transfer = geni_transfer, .priv = bus,
    };
    rc = i2c_adapter_add_for_device(dev, &bus->adapter);
    if (rc)
        return rc;
    bus->registered = true;
    kinfo("[SURFACE-I2C] QUP1 SE0 ready, 400 kHz FIFO\n");
    return 0;
}

static int geni_remove(device_t *dev) {
    dev->drv_priv = NULL;
    return 0;
}

static const firmware_device_id_t geni_ids[] = {
    {.id = "a20,romulus13-geni-i2c"}, {0},
};

static const driver_t geni_driver = {
    .name = "surface-geni-i2c",
    .bus = &platform_bus,
    .firmware_ids = geni_ids,
    .probe = geni_probe,
    .remove = geni_remove,
};
DRIVER_REGISTER(geni_driver);
#endif
