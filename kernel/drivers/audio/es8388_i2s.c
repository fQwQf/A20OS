/* SPDX-License-Identifier: Apache-2.0
 *
 * A20OS Everest-semi ES8388 stereo I2C + I2S0 TDM audio driver (48 kHz S16_LE).
 *
 * Used by Para Book Lite (A14, RK3588 I2S0 + ES8388 @ I2C 0x11) and Para Book
 * (P15, CIX P1 CD8180 I2S0 + ES8388 @ I2C 0x11) for stereo 2W speakers, 3.5mm
 * combo headset, and ParaInstaller live 1 kHz hardware diagnostic tone output.
 */
#include "drivers/audio/audio_core.h"
#include "drivers/audio/es8388_i2s.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "drivers/i2c/i2c.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/poll.h"
#include "core/string.h"
#include "core/sync.h"
#include "core/timer.h"
#include "mm/slab.h"

/* Rockchip / DesignWare I2S-TDM FIFO register subset */
#define RK_I2S_TXCR         0x0000U
#define RK_I2S_RXCR         0x0004U
#define RK_I2S_CKR          0x0008U
#define RK_I2S_FIFOLR       0x000CU
#define RK_I2S_XFER         0x0018U
#define RK_I2S_CLR          0x001CU
#define RK_I2S_TXDR         0x0020U

/* ES8388 register map (ES8388 Datasheet Rev 5.0) */
#define ES8388_CONTROL1     0x00U
#define ES8388_CONTROL2     0x01U
#define ES8388_CHIPPOWER    0x02U
#define ES8388_ADCPOWER     0x03U
#define ES8388_DACPOWER     0x04U
#define ES8388_MASTERMODE   0x08U
#define ES8388_DACCONTROL1  0x17U
#define ES8388_DACCONTROL2  0x18U
#define ES8388_DACCONTROL3  0x19U
#define ES8388_DACCONTROL4  0x1AU
#define ES8388_DACCONTROL5  0x1BU
#define ES8388_DACCONTROL16 0x26U
#define ES8388_DACCONTROL17 0x27U
#define ES8388_DACCONTROL20 0x2AU
#define ES8388_DACCONTROL21 0x2BU
#define ES8388_DACCONTROL24 0x2EU
#define ES8388_DACCONTROL25 0x2FU
#define ES8388_DACCONTROL26 0x30U
#define ES8388_DACCONTROL27 0x31U

typedef struct es8388_audio_priv {
    device_t         *dev;
    volatile uint8_t *i2s_mmio;
    int               i2c_bus;
    uint16_t          i2c_addr;
    int               codec_live;
    volatile int      closing;
    mutex_t           lock;
    a20_audio_format_t fmt;
} es8388_audio_priv_t;

static int es8388_reg_write(es8388_audio_priv_t *p, uint8_t reg, uint8_t val)
{
    if (p->i2c_bus < 0)
        return -ENODEV;
    uint8_t pair[2] = { reg, val };
    return i2c_write(p->i2c_bus, p->i2c_addr, pair, 2);
}

static int es8388_codec_bringup(es8388_audio_priv_t *p)
{
    static const uint8_t init_seq[][2] = {
        { ES8388_CHIPPOWER,    0xF3U }, /* reset state Machines */
        { ES8388_CONTROL1,     0x06U }, /* VMID 500k, SameFs */
        { ES8388_CONTROL2,     0x50U }, /* analog reference power up */
        { ES8388_MASTERMODE,   0x00U }, /* I2S slave, MCLK from SoC */
        { ES8388_DACPOWER,     0xC0U }, /* keep LOUT/ROUT muted during init */
        { ES8388_DACCONTROL3,  0x04U }, /* soft ramp + digital mute */
        { ES8388_DACCONTROL1,  0x18U }, /* 16-bit standard I2S */
        { ES8388_DACCONTROL2,  0x02U }, /* single speed, MCLK/LRCK = 256 */
        { ES8388_DACCONTROL16, 0x00U }, /* LIN2/RIN2 mixer route */
        { ES8388_DACCONTROL17, 0x90U }, /* LD2LO enable */
        { ES8388_DACCONTROL20, 0x90U }, /* RD2RO enable */
        { ES8388_DACCONTROL21, 0x80U }, /* shared ADC/DAC LRCK */
        { ES8388_DACCONTROL4,  0x00U }, /* 0 dB digital attenuation L */
        { ES8388_DACCONTROL5,  0x00U }, /* 0 dB digital attenuation R */
        { ES8388_DACCONTROL24, 0x1EU }, /* LOUT1 +1.5 dB */
        { ES8388_DACCONTROL25, 0x1EU }, /* ROUT1 +1.5 dB */
        { ES8388_DACCONTROL26, 0x1EU }, /* LOUT2 +1.5 dB */
        { ES8388_DACCONTROL27, 0x1EU }, /* ROUT2 +1.5 dB */
        { ES8388_ADCPOWER,     0x09U }, /* mic bias + PGA standby ready */
        { ES8388_CHIPPOWER,    0x00U }, /* normal operation */
        { ES8388_DACPOWER,     0x3CU }, /* enable LOUT1/ROUT1 + LOUT2/ROUT2 */
        { ES8388_DACCONTROL3,  0x00U }, /* unmute with soft ramp */
    };
    for (size_t i = 0; i < sizeof(init_seq) / sizeof(init_seq[0]); i++) {
        int r = es8388_reg_write(p, init_seq[i][0], init_seq[i][1]);
        if (r < 0)
            return r;
    }
    return 0;
}

static void es8388_i2s_push_frame(es8388_audio_priv_t *p, int16_t left, int16_t right)
{
    if (!p->i2s_mmio)
        return;
    for (unsigned spin = 0; spin < 2000U; spin++) {
        uint32_t lvl = readl(p->i2s_mmio + RK_I2S_FIFOLR) & 0x3FU;
        if (lvl < 28U)
            break;
        udelay(2);
    }
    writel((uint32_t)(uint16_t)left, p->i2s_mmio + RK_I2S_TXDR);
    writel((uint32_t)(uint16_t)right, p->i2s_mmio + RK_I2S_TXDR);
}

static int es8388_write(device_t *dev, const void *buf, size_t count)
{
    es8388_audio_priv_t *p = dev ? (es8388_audio_priv_t *)dev->drv_priv : NULL;
    if (!p || __atomic_load_n(&p->closing, __ATOMIC_ACQUIRE))
        return -ENODEV;
    if (!buf || count < 4U)
        return 0;

    mutex_lock(&p->lock);
    const int16_t *samples = (const int16_t *)buf;
    size_t frames = count / 4U;
    for (size_t i = 0; i < frames; i++) {
        if (__atomic_load_n(&p->closing, __ATOMIC_ACQUIRE))
            break;
        es8388_i2s_push_frame(p, samples[2U * i], samples[2U * i + 1U]);
    }
    mutex_unlock(&p->lock);
    return (int)(frames * 4U);
}

static int es8388_tone(device_t *dev, const a20_audio_tone_t *tone)
{
    es8388_audio_priv_t *p = dev ? (es8388_audio_priv_t *)dev->drv_priv : NULL;
    if (!p || !tone || __atomic_load_n(&p->closing, __ATOMIC_ACQUIRE))
        return -ENODEV;
    uint32_t freq = tone->frequency_hz ? tone->frequency_hz : 1000U;
    uint32_t ms = tone->duration_ms > 2000U ? 2000U : tone->duration_ms;
    uint32_t total_frames = (48000U * ms) / 1000U;
    uint32_t half_period = 48000U / (2U * freq);
    if (!half_period)
        half_period = 1U;

    mutex_lock(&p->lock);
    for (uint32_t f = 0; f < total_frames; f++) {
        int16_t amp = ((f / half_period) & 1U) ? 6000 : -6000;
        es8388_i2s_push_frame(p, amp, amp);
    }
    mutex_unlock(&p->lock);
    return 0;
}

static int es8388_set_format(device_t *dev, const a20_audio_format_t *fmt)
{
    es8388_audio_priv_t *p = dev ? (es8388_audio_priv_t *)dev->drv_priv : NULL;
    if (!p || !fmt)
        return -EINVAL;
    if (fmt->rate != 48000U || fmt->channels != 2U ||
        fmt->format != A20_AUDIO_FORMAT_S16_LE)
        return -EINVAL;
    return 0;
}

static int es8388_stop_stream(device_t *dev)
{
    (void)dev;
    return 0;
}

static int es8388_drain(device_t *dev)
{
    (void)dev;
    return 0;
}

static int es8388_poll(device_t *dev, short events)
{
    (void)dev;
    return events & POLLOUT;
}

static const audio_dev_ops_t es8388_audio_ops;

static int es8388_ioctl(device_t *dev, unsigned long req, void *arg)
{
    return audio_device_ioctl(dev, &es8388_audio_ops, req, arg);
}

static int es8388_close(device_t *dev)
{
    return audio_device_close(dev, &es8388_audio_ops);
}

static const audio_dev_ops_t es8388_audio_ops = {
    .caps = {
        .version  = 1U,
        .flags    = A20_AUDIO_CAP_PCM | A20_AUDIO_CAP_TONE,
        .min_rate = 48000U,
        .max_rate = 48000U,
    },
    .pcm_format = {
        .rate     = 48000U,
        .channels = 2U,
        .format   = A20_AUDIO_FORMAT_S16_LE,
    },
    .write      = es8388_write,
    .set_format = es8388_set_format,
    .tone       = es8388_tone,
    .stop       = es8388_stop_stream,
    .drain      = es8388_drain,
    .poll       = es8388_poll,
    .ioctl      = es8388_ioctl,
    .close      = es8388_close,
};

static int es8388_stop_exec(void *ctx)
{
    es8388_audio_priv_t *p = (es8388_audio_priv_t *)ctx;
    if (!p)
        return 0;
    __atomic_store_n(&p->closing, 1, __ATOMIC_RELEASE);
    mutex_lock(&p->lock);
    if (p->codec_live)
        (void)es8388_reg_write(p, ES8388_DACCONTROL3, 0x04U);
    if (p->i2s_mmio)
        writel(0, p->i2s_mmio + RK_I2S_XFER);
    mutex_unlock(&p->lock);
    return 0;
}

static void es8388_release_exec(void *ctx)
{
    kfree(ctx);
}

static int es8388_probe(device_t *dev)
{
    resource_t *res = device_get_resource(dev, RES_MMIO, 0);
    if (!res)
        return -ENODEV;
    int ret = device_probe_use_remove(dev);
    if (ret)
        return ret;

    void *mmio = NULL;
    ret = device_map_resource_exclusive(dev, res, &mmio);
    if (ret)
        return ret;

    es8388_audio_priv_t *p = kcalloc(1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    mutex_init(&p->lock);
    p->dev = dev;
    p->i2s_mmio = (volatile uint8_t *)mmio;
    p->i2c_bus = 0;
    p->i2c_addr = ES8388_I2C_DEFAULT_ADDR;
    const es8388_platform_data_t *pd = (const es8388_platform_data_t *)dev->plat_data;
    if (pd) {
        p->i2c_bus = pd->i2c_bus;
        if (pd->i2c_addr)
            p->i2c_addr = pd->i2c_addr;
    }

    ret = device_add_execution_action(dev, es8388_stop_exec, es8388_release_exec, p);
    if (ret) {
        kfree(p);
        return ret;
    }
    dev->drv_priv = p;

    /* Enable 16-bit stereo I2S TX path on retained MCLK/BCLK */
    writel(0, p->i2s_mmio + RK_I2S_XFER);
    writel(1U, p->i2s_mmio + RK_I2S_CLR);
    writel(15U, p->i2s_mmio + RK_I2S_TXCR); /* 16-bit VDW */
    writel(1U, p->i2s_mmio + RK_I2S_XFER);

    if (es8388_codec_bringup(p) == 0)
        p->codec_live = 1;

    klog_event(KLOG_INFO, "ES8388-I2S",
               "Para stereo codec @ i2c%d:0x%02x i2s=0x%llx codec_ack=%d\n",
               p->i2c_bus, p->i2c_addr, (unsigned long long)res->start, p->codec_live);
    return 0;
}

static int es8388_remove(device_t *dev)
{
    if (dev)
        dev->drv_priv = NULL;
    return 0;
}

static const device_id_t es8388_ids[] = {
    { ES8388_PLATFORM_VENDOR, ES8388_PLATFORM_DEVICE, VENDOR_ANY, DEVICE_ANY, 0 },
    { 0 }
};

static const firmware_device_id_t es8388_fw_ids[] = {
    { .id = "everest,es8388" },
    { .id = "para,es8388-i2s" },
    { 0 }
};

static driver_t es8388_driver = {
    .name         = "es8388-codec",
    .bus          = &platform_bus,
    .id_table     = es8388_ids,
    .firmware_ids = es8388_fw_ids,
    .irq_optional = 1,
    .probe        = es8388_probe,
    .remove       = es8388_remove,
    .class_ops    = &es8388_audio_ops,
    .class_type   = DEV_CLASS_AUDIO,
};

DRIVER_REGISTER(es8388_driver);
