/*
 * Test-only audio card with two independent PCM devices.
 *
 * It exists to gate the ALSA multi-PCM model: devfs must expose
 * /dev/snd/pcmC0D0p|c and /dev/snd/pcmC0D1p|c from the card's
 * DRIVER_PROTOCOL_AUDIO_PCM descriptor set, not from a hardcoded D0.
 *
 * Built only when AUDIO_PCM_TEST=1; it is not part of the normal driver
 * package set.
 */
#include "drvmod/drvmod.h"
#include "core/bootargs.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"
#include "drivers/audio/audio_core.h"
#include "drivers/audio/backend.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/protocol.h"

A20_DRIVER_DESCRIPTOR(A20_DRIVER_PLACEMENT_KERNEL_MODULE,
                      A20_DRIVER_TYPE_AUDIO, "audio-pcm-test",
                      A20_DRIVER_ABI, 0, 0, 0);

static const a20_audio_caps_t test_caps = {
    .version = 1,
    .flags = A20_AUDIO_CAP_PCM,
    .min_rate = 8000,
    .max_rate = 48000,
};

static const a20_audio_format_t test_format = {
    .rate = 48000,
    .channels = 2,
    .format = A20_AUDIO_FORMAT_S16_LE,
};

static int test_pcm_open(device_t *dev, int playback)
{
    (void)dev;
    (void)playback;
    return 0;
}

static int test_pcm_close(device_t *dev)
{
    (void)dev;
    return 0;
}

static int test_pcm_set_format(device_t *dev, const a20_audio_format_t *format)
{
    (void)dev;
    return format && format->format == A20_AUDIO_FORMAT_S16_LE ? 0 : -EINVAL;
}

static int test_pcm_write(device_t *dev, const void *buf, size_t count)
{
    (void)dev;
    (void)buf;
    return count > 0x7fffffffU ? -EINVAL : (int)count;
}

static int test_pcm_read(device_t *dev, void *buf, size_t count)
{
    (void)dev;
    (void)buf;
    (void)count;
    return 0;
}

static int test_pcm_stop(device_t *dev)
{
    (void)dev;
    return 0;
}

static int test_pcm_drain(device_t *dev)
{
    (void)dev;
    return 0;
}

static int test_pcm_poll(device_t *dev, short events)
{
    (void)dev;
    (void)events;
    return 0;
}

static int test_pcm_ioctl(device_t *dev, unsigned long req, void *arg)
{
    (void)dev;
    (void)req;
    (void)arg;
    return -EOPNOTSUPP;
}

static const audio_pcm_ops_t test_pcm0 = {
    .struct_size = sizeof(test_pcm0),
    .flags = A20_AUDIO_PCM_PLAYBACK | A20_AUDIO_PCM_CAPTURE,
    .name = "A20 Test PCM 0",
    .caps = {
        .version = 1,
        .flags = A20_AUDIO_CAP_PCM,
        .min_rate = 8000,
        .max_rate = 48000,
    },
    .pcm_format = {.rate = 48000, .channels = 2,
                   .format = A20_AUDIO_FORMAT_S16_LE},
    .open = test_pcm_open,
    .close = test_pcm_close,
    .set_format = test_pcm_set_format,
    .write = test_pcm_write,
    .read = test_pcm_read,
    .stop = test_pcm_stop,
    .drain = test_pcm_drain,
    .poll = test_pcm_poll,
    .ioctl = test_pcm_ioctl,
};

static const audio_pcm_ops_t test_pcm1 = {
    .struct_size = sizeof(test_pcm1),
    .flags = A20_AUDIO_PCM_PLAYBACK | A20_AUDIO_PCM_CAPTURE,
    .name = "A20 Test PCM 1",
    .caps = {
        .version = 1,
        .flags = A20_AUDIO_CAP_PCM,
        .min_rate = 8000,
        .max_rate = 48000,
    },
    .pcm_format = {.rate = 48000, .channels = 2,
                   .format = A20_AUDIO_FORMAT_S16_LE},
    .open = test_pcm_open,
    .close = test_pcm_close,
    .set_format = test_pcm_set_format,
    .write = test_pcm_write,
    .read = test_pcm_read,
    .stop = test_pcm_stop,
    .drain = test_pcm_drain,
    .poll = test_pcm_poll,
    .ioctl = test_pcm_ioctl,
};

static const audio_pcm_ops_t *const test_pcms[] = {&test_pcm0, &test_pcm1};
static const audio_pcm_set_ops_t test_pcm_set = {
    .struct_size = sizeof(test_pcm_set),
    .count = 2,
    .pcm = test_pcms,
};

static const audio_dev_ops_t test_class_ops = {
    .caps = {
        .version = 1,
        .flags = A20_AUDIO_CAP_PCM,
        .min_rate = 8000,
        .max_rate = 48000,
    },
    .pcm_format = {.rate = 48000, .channels = 2,
                   .format = A20_AUDIO_FORMAT_S16_LE},
};

static const struct driver_protocol_descriptor test_protocol = {
    .info = {
        .id = DRIVER_PROTOCOL_AUDIO_PCM,
        .version = 1,
        .ops_size = sizeof(audio_pcm_set_ops_t),
        .capabilities = 0,
    },
    .ops = &test_pcm_set,
};

static int test_audio_probe(device_t *dev)
{
    int rc = device_add_protocol(dev, &test_protocol);
    if (rc)
        return rc;
    klog_event(KLOG_INFO, "AUDIO-PCM-TEST", "two PCM devices published\n");
    return 0;
}

static int test_audio_remove(device_t *dev)
{
    (void)dev;
    return 0;
}

static const firmware_device_id_t test_ids[] = {
    {.id = "a20,audio-pcm-test"}, {0}
};

static driver_t test_audio_driver = {
    .name = "audio-pcm-test",
    .bus = &platform_bus,
    .firmware_ids = test_ids,
    .probe = test_audio_probe,
    .remove = test_audio_remove,
    .class_type = DEV_CLASS_AUDIO,
    .class_ops = &test_class_ops,
};

static platform_device_t test_audio_device = {
    .dev = {
        .name = "audio-pcm-test",
        .software_id = "a20,audio-pcm-test",
    },
};

uintptr_t DriverEntry(void)
{
    const char *args = bootargs_get();
    if (!args || !strstr(args, "audio.pcm_test=1")) {
        klog_event(KLOG_INFO, "AUDIO-PCM-TEST", "inactive (no audio.pcm_test=1)\n");
        return 0;
    }
    int rc = platform_device_register(&test_audio_device);
    if (!rc)
        rc = drv_driver_register(&test_audio_driver);
    klog_event(KLOG_INFO, "AUDIO-PCM-TEST", "module load %d\n", rc);
    return rc == 0 ? 0 : 1;
}
