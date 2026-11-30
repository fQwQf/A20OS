#ifndef _DRIVERS_AUDIO_AUDIO_CORE_H
#define _DRIVERS_AUDIO_AUDIO_CORE_H

#include "drivers/core/driver_core.h"
#include "uapi/a20/audio.h"

typedef struct audio_dev_ops {
    a20_audio_caps_t caps;
    a20_audio_format_t pcm_format;
    int (*read)(device_t *dev, void *buf, size_t count);
    int (*write)(device_t *dev, const void *buf, size_t count);
    int (*set_format)(device_t *dev, const a20_audio_format_t *format);
    int (*tone)(device_t *dev, const a20_audio_tone_t *tone);
    int (*stop)(device_t *dev);
    int (*drain)(device_t *dev);
    int (*poll)(device_t *dev, short events);
    int (*ioctl)(device_t *dev, unsigned long req, void *arg);
    int (*close)(device_t *dev);
} audio_dev_ops_t;

/* Optional multi-PCM description for a card.  A driver that publishes an
 * audio class device without this protocol has exactly one PCM (device 0)
 * backed by audio_dev_ops_t.  A driver with independent PCM instances adds
 * this protocol in probe; each entry owns its own stream callbacks and flags,
 * so /dev/snd/pcmC<card>D<device>{p,c} maps to a real PCM, not an alias. */
#define A20_AUDIO_PCM_PLAYBACK (1U << 0)
#define A20_AUDIO_PCM_CAPTURE  (1U << 1)

typedef struct audio_pcm_ops {
    uint32_t struct_size;
    uint32_t flags;                 /* A20_AUDIO_PCM_* */
    const char *name;
    a20_audio_caps_t caps;
    a20_audio_format_t pcm_format;
    int (*open)(device_t *dev, int playback);
    int (*close)(device_t *dev);
    int (*set_format)(device_t *dev, const a20_audio_format_t *format);
    int (*write)(device_t *dev, const void *buf, size_t count);
    int (*read)(device_t *dev, void *buf, size_t count);
    int (*stop)(device_t *dev);
    int (*drain)(device_t *dev);
    int (*poll)(device_t *dev, short events);
    int (*ioctl)(device_t *dev, unsigned long req, void *arg);
} audio_pcm_ops_t;

typedef struct audio_pcm_set_ops {
    uint32_t struct_size;
    unsigned count;
    const audio_pcm_ops_t *const *pcm;
} audio_pcm_set_ops_t;

int audio_device_ioctl(device_t *dev, const audio_dev_ops_t *ops,
                       unsigned long req, void *arg);
int audio_device_close(device_t *dev, const audio_dev_ops_t *ops);

#endif
