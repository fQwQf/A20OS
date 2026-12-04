/* Qualcomm GENI I2C FIFO master. The binding supplies the 19.2 MHz XO. */
#include "geni-i2c.h"
#include "core/errno.h"
#include "core/arch.h"
#include "core/klog.h"
#include "core/timer.h"
#include "drivers/core/driver_hwapi.h"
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

static int stop_master(struct geni_i2c *bus) {
    if (readl(bus->se + SE_STATUS) & SE_M_ACTIVE)
        writel(2, bus->se + SE_M_CMD_CTRL);
    int rc = wait_mask(bus->se + SE_STATUS, SE_M_ACTIVE, 0, 10);
    if (rc)
        return rc;
    return wait_mask(bus->se + SE_DMA_STATUS, 3, 0, 10);
}

int geni_i2c_claim(struct geni_i2c *bus)
{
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
        klog_event(KLOG_WARN, "SURFACE-I2C", "QUP %#x firmware %#x, FIFO TX=%u RX=%u unavailable\n",
                   version, revision, bus->tx_depth, bus->rx_depth);
        return -EOPNOTSUPP;
    }
    bus->engine_owned = true;
    return stop_master(bus);
}

void geni_i2c_select_clock(struct geni_i2c *bus, unsigned level)
{
    writel(level, bus->se + SE_CLK_SELECT);
}

void geni_i2c_start_400khz(struct geni_i2c *bus)
{
    volatile uint8_t *se = bus->se;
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
}

void geni_i2c_clock_off(struct geni_i2c *bus)
{
    writel(0, bus->se + SE_M_CLK);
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
            klog_event(KLOG_WARN, "SURFACE-I2C", "master abort failed (%d)\n", stop);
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

int geni_i2c_stop(struct geni_i2c *bus)
{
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
    return 0;
}

int geni_i2c_register(struct geni_i2c *bus, struct device *dev, const char *name)
{
    int nr = i2c_adapter_alloc_nr();
    if (nr < 0)
        return nr;
    mutex_init(&bus->lock);
    bus->adapter = (i2c_adapter_t){
        .name = name, .nr = nr, .transfer = geni_transfer, .priv = bus,
    };
    int rc = i2c_adapter_add_for_device(dev, &bus->adapter);
    if (rc)
        return rc;
    bus->registered = true;
    return 0;
}
