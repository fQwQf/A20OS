#include "drivers/audio/alsa.h"

#include "core/errno.h"
#include "core/timekeeping.h"
#include "core/string.h"
#include "core/stdio.h"
#include "core/poll.h"
#include "core/sync.h"
#include "core/timer.h"
#include "drivers/audio/audio_core.h"
#include "drivers/audio/backend.h"
#include "drivers/core/driver_class.h"
#include "drivers/core/protocol.h"
#include "fs/anonfd.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "mm/slab.h"
#include "proc/proc.h"
#include "sys/usercopy.h"

/*
 * Minimal ALSA-compatible PCM/control backend.
 *
 * The ALSA PCM ioctl flow that ALSA userland (aplay, alsa-lib) uses is:
 *   HW_PARAMS (describe/set format+rate+period) -> SW_PARAMS (start/avail
 *   thresholds) -> PREPARE -> WRITEI_FRAMES (transfer) -> START -> DRAIN.
 *
 * We map that onto the A20 audio_dev_ops_t:
 *   - HW_PARAMS records the negotiated format/rate/period size.
 *   - WRITEI_FRAMES copies user audio into the backend via ops->write.
 *   - START/DRAIN map to ops->start/drain (start via set_format then write).
 */

#define SNDRV_PCM_STATE_OPEN 0
#define SNDRV_PCM_STATE_SETUP 1
#define SNDRV_PCM_STATE_PREPARED 2
#define SNDRV_PCM_STATE_RUNNING 3
#define SNDRV_PCM_STATE_XRUN 4
#define SNDRV_PCM_STATE_DRAINING 5
#define SNDRV_PCM_STATE_PAUSED 6

#define SNDRV_PCM_FORMAT_S16_LE 2
#define SNDRV_PCM_FORMAT_U8 1
#define SNDRV_PCM_ACCESS_RW_INTERLEAVED 3
#define SNDRV_PCM_SUBFORMAT_STD 0

#define SNDRV_PCM_HW_PARAM_ACCESS 0
#define SNDRV_PCM_HW_PARAM_FORMAT 1
#define SNDRV_PCM_HW_PARAM_SUBFORMAT 2
#define SNDRV_PCM_HW_PARAM_FIRST_MASK 0
#define SNDRV_PCM_HW_PARAM_SAMPLE_BITS 8
#define SNDRV_PCM_HW_PARAM_FRAME_BITS 9
#define SNDRV_PCM_HW_PARAM_CHANNELS 10
#define SNDRV_PCM_HW_PARAM_RATE 11
#define SNDRV_PCM_HW_PARAM_PERIOD_TIME 12
#define SNDRV_PCM_HW_PARAM_PERIOD_SIZE 13
#define SNDRV_PCM_HW_PARAM_PERIOD_BYTES 14
#define SNDRV_PCM_HW_PARAM_PERIODS 15
#define SNDRV_PCM_HW_PARAM_BUFFER_TIME 16
#define SNDRV_PCM_HW_PARAM_BUFFER_SIZE 17
#define SNDRV_PCM_HW_PARAM_BUFFER_BYTES 18
#define SNDRV_PCM_HW_PARAM_TICK_TIME 19
#define SNDRV_PCM_HW_PARAM_FIRST_INTERVAL 8
#define SNDRV_PCM_HW_PARAM_LAST_INTERVAL 19

#define HW_PARAM_MASK_IDX(p) ((p) - SNDRV_PCM_HW_PARAM_FIRST_MASK)
#define HW_PARAM_INT_IDX(p) ((p) - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL)

#define SNDRV_PCM_INFO_BLOCK_TRANSFER 0x00010000
#define SNDRV_PCM_INFO_NO_REWINDS     0x20000000
#define ALSA_PCM_INFO_FLAGS           (SNDRV_PCM_INFO_BLOCK_TRANSFER | SNDRV_PCM_INFO_NO_REWINDS)

typedef struct {
    int playback;
    int state;
    uint32_t format;
    uint32_t rate;
    uint32_t channels;
    uint32_t period_size;
    uint32_t buffer_size;
    uint64_t hw_ptr;
    uint64_t appl_ptr;
    uint64_t submitted_frames;
    uint64_t played_frames;
    uint64_t avail_min;
    uint64_t start_threshold;
    uint64_t boundary;
    uint32_t underruns;
    int tstamp_type;
    mutex_t lock;
    unsigned card;
    unsigned class_index;
    unsigned device_index;
    class_device_t *device;
    audio_dev_ops_t *active_ops;
    const audio_pcm_ops_t *pcm_ops;
    struct driver_protocol_access pcm_access;
    driver_endpoint_t *pcm_endpoint;
    int pcm_protocol_active;
    int stream_open;
} alsa_pcm_ctx_t;

static int alsa_pcm_stream_set_format(alsa_pcm_ctx_t *ctx,
                                      const a20_audio_format_t *format);
static int alsa_pcm_stream_ioctl(alsa_pcm_ctx_t *ctx, unsigned long req,
                                 void *arg);
static int alsa_pcm_stream_write(alsa_pcm_ctx_t *ctx,
                                 const audio_backend_write_t *write);
static int alsa_pcm_stream_read(alsa_pcm_ctx_t *ctx, void *buf, size_t bytes);
static int alsa_pcm_stream_stop(alsa_pcm_ctx_t *ctx);
static int alsa_pcm_stream_drain(alsa_pcm_ctx_t *ctx);
static void alsa_pcm_stream_close(alsa_pcm_ctx_t *ctx);

/* ALSA wire structs (Linux ABI, 64-bit). */
struct snd_mask { uint32_t bits[8]; };
struct snd_interval {
    unsigned int min, max;
    unsigned int openmin:1, openmax:1, integer:1, empty:1;
};
struct snd_pcm_hw_params {
    unsigned int flags;
    struct snd_mask masks[3];
    struct snd_mask mres[5];
    struct snd_interval intervals[12];
    struct snd_interval ires[9];
    unsigned int rmask;
    unsigned int cmask;
    unsigned int info;
    unsigned int msbits;
    unsigned int rate_num;
    unsigned int rate_den;
    uint64_t fifo_size;
    unsigned char sync[16];
    unsigned char reserved[48];
};
struct snd_pcm_sw_params {
    int tstamp_mode;
    unsigned int period_step;
    unsigned int sleep_min;
    uint64_t avail_min;
    uint64_t xfer_align;
    uint64_t start_threshold;
    uint64_t stop_threshold;
    uint64_t silence_threshold;
    uint64_t silence_size;
    uint64_t boundary;
    unsigned int proto;
    unsigned int tstamp_type;
    unsigned char reserved[56];
};
struct snd_timespec { int64_t sec, nsec; };
struct snd_pcm_status {
    int state;
    int pad;
    struct snd_timespec trigger_tstamp;
    struct snd_timespec tstamp;
    uint64_t appl_ptr;
    uint64_t hw_ptr;
    int64_t delay;
    uint64_t avail;
    uint64_t avail_max;
    uint64_t overrange;
    int suspended_state;
    unsigned int audio_tstamp_data;
    struct snd_timespec audio_tstamp;
    struct snd_timespec driver_tstamp;
    unsigned int audio_tstamp_accuracy;
    unsigned char reserved[20];
};
struct snd_xferi {
    int64_t result;
    void *buf;
    uint64_t frames;
};
/* Linux UAPI layout (sound/asound.h).  alsa-lib encodes the struct size in
 * the ioctl number and reads fields by offset, so reserved_ is ABI. */
struct snd_ctl_card_info {
    int card;
    int pad;
    unsigned char id[16];
    unsigned char driver[16];
    unsigned char name[32];
    unsigned char longname[80];
    unsigned char reserved_[16];
    unsigned char mixername[80];
    unsigned char components[128];
};
struct snd_pcm_info {
    unsigned int device, subdevice;
    int stream, card;
    unsigned char id[64], name[80], subname[32];
    unsigned int dev_class, dev_subclass, subdevices_count, subdevices_avail;
    unsigned char pad1[16];
    unsigned char reserved[64];
};
struct snd_pcm_mmap_status {
    int state;
    int pad1;
    uint64_t hw_ptr;
    struct snd_timespec tstamp;
    int suspended_state;
    uint32_t pad3;
    struct snd_timespec audio_tstamp;
};
struct snd_pcm_mmap_control {
    uint64_t appl_ptr;
    uint64_t avail_min;
};
struct snd_pcm_sync_ptr {
    uint32_t flags;
    union {
        struct snd_pcm_mmap_status status;
        uint8_t reserved[64];
    } s;
    union {
        struct snd_pcm_mmap_control control;
        uint8_t reserved[64];
    } c;
};

/* Begin the optional multi-PCM protocol on a published audio card.  The
 * caller owns *endpoint_out and must driver_protocol_end()+put it. */
static int alsa_pcm_protocol_begin(class_device_t *cdev,
                                   driver_endpoint_t **endpoint_out,
                                   struct driver_protocol_access *access,
                                   const audio_pcm_set_ops_t **set_out)
{
    *endpoint_out = NULL;
    *set_out = NULL;
    if (!cdev || !cdev->dev)
        return -EINVAL;
    driver_endpoint_t *endpoint = device_endpoint_get(cdev->dev);
    if (!endpoint)
        return -ENODEV;
    const struct driver_protocol_requirement required = {
        .id = DRIVER_PROTOCOL_AUDIO_PCM,
        .version = 1,
        .ops_size = sizeof(audio_pcm_set_ops_t),
        .capabilities = 0,
    };
    int ret = driver_protocol_begin(endpoint, &required, access);
    if (ret) {
        driver_endpoint_put(endpoint);
        return ret;
    }
    const audio_pcm_set_ops_t *set = access->ops;
    if (!set || set->struct_size < sizeof(*set) || !set->count || !set->pcm) {
        driver_protocol_end(access);
        driver_endpoint_put(endpoint);
        return -EINVAL;
    }
    *endpoint_out = endpoint;
    *set_out = set;
    return 0;
}

int alsa_pcm_device_count(class_device_t *cdev)
{
    driver_endpoint_t *endpoint;
    struct driver_protocol_access access;
    const audio_pcm_set_ops_t *set;
    int ret = alsa_pcm_protocol_begin(cdev, &endpoint, &access, &set);
    if (ret == 0) {
        unsigned count = set->count;
        driver_protocol_end(&access);
        driver_endpoint_put(endpoint);
        return (int)count;
    }
    if (ret != -EOPNOTSUPP)
        return 0;
    const void *table;
    if (!cdev || class_device_ops_begin(cdev, DEV_CLASS_AUDIO, &table) != 0)
        return 0;
    const audio_dev_ops_t *ops = table;
    int pcm = ops && (ops->caps.flags & A20_AUDIO_CAP_PCM);
    class_device_call_end(cdev);
    return pcm ? 1 : 0;
}

int alsa_pcm_device_info(class_device_t *cdev, unsigned device,
                         uint32_t *flags, const char **name)
{
    if (!cdev)
        return -EINVAL;
    driver_endpoint_t *endpoint;
    struct driver_protocol_access access;
    const audio_pcm_set_ops_t *set;
    int ret = alsa_pcm_protocol_begin(cdev, &endpoint, &access, &set);
    if (ret == 0) {
        if (device >= set->count || !set->pcm[device] ||
            set->pcm[device]->struct_size < sizeof(audio_pcm_ops_t)) {
            driver_protocol_end(&access);
            driver_endpoint_put(endpoint);
            return -ENOENT;
        }
        const audio_pcm_ops_t *pcm = set->pcm[device];
        if (flags)
            *flags = pcm->flags ? pcm->flags
                                : (A20_AUDIO_PCM_PLAYBACK | A20_AUDIO_PCM_CAPTURE);
        if (name)
            *name = pcm->name ? pcm->name : "A20 PCM";
        driver_protocol_end(&access);
        driver_endpoint_put(endpoint);
        return 0;
    }
    if (ret != -EOPNOTSUPP)
        return ret;
    const void *table;
    if (class_device_ops_begin(cdev, DEV_CLASS_AUDIO, &table) != 0)
        return -ENODEV;
    const audio_dev_ops_t *ops = table;
    int pcm = ops && (ops->caps.flags & A20_AUDIO_CAP_PCM);
    class_device_call_end(cdev);
    if (!pcm || device != 0)
        return -ENOENT;
    if (flags)
        *flags = A20_AUDIO_PCM_PLAYBACK | A20_AUDIO_PCM_CAPTURE;
    if (name)
        *name = "A20 PCM";
    return 0;
}

static int alsa_pcm_wait_tick(void)
{
    uint64_t tick = MS_TO_TICKS(1);
    proc_wait_token_t token = proc_park_prepare(
        PROC_WAIT_INTERRUPTIBLE, timer_get_ticks() + (tick ? tick : 1));
    if (!token.task)
        return -EAGAIN;
    proc_wake_reason_t reason = proc_park_commit(token);
    proc_park_finish(token);
    if (proc_wake_reason_is_task_interrupt(reason))
        return -ERESTARTSYS;
    return 0;
}

static int alsa_pcm_backend_ioctl_retry(alsa_pcm_ctx_t *ctx,
                                        unsigned long req,
                                        void *arg,
                                        int allow_retry)
{
    int ret = -EAGAIN;
    unsigned max_attempts = allow_retry ? 512U : 1U;
    for (unsigned attempt = 0; attempt < max_attempts; attempt++) {
        ret = alsa_pcm_stream_ioctl(ctx, req, arg);
        if (ret != -EAGAIN || !allow_retry)
            break;
        if (attempt < 32U) {
            proc_yield();
        } else {
            int w = alsa_pcm_wait_tick();
            if (w < 0)
                return w;
        }
    }
    return ret;
}

static int alsa_pcm_snapshot_opts(alsa_pcm_ctx_t *ctx,
                                  audio_backend_status_t *status,
                                  int allow_retry)
{
    if (!ctx->playback)
        return -EOPNOTSUPP;
    int ret = alsa_pcm_backend_ioctl_retry(ctx, AUDIO_BACKEND_QUERY, status,
                                           allow_retry);
    if (ret < 0)
        return ret == -ENOTTY ? -EOPNOTSUPP : ret;
    if (!status->frame_bytes || status->queued_bytes > status->capacity_bytes ||
        status->queued_bytes % status->frame_bytes)
        return -EIO;
    if (!ctx->channels && status->queued_bytes)
        return -EBUSY;
    if (ctx->channels) {
        uint64_t queued = status->queued_bytes / status->frame_bytes;
        if (status->frame_bytes != ctx->channels * 2 ||
            queued > ctx->submitted_frames)
            return -EIO;
        ctx->played_frames = ctx->submitted_frames - queued;
        ctx->appl_ptr = ctx->submitted_frames % ctx->boundary;
        ctx->hw_ptr = ctx->played_frames % ctx->boundary;
        if (ctx->state == SNDRV_PCM_STATE_RUNNING &&
            status->underruns != ctx->underruns)
            ctx->state = SNDRV_PCM_STATE_XRUN;
    }
    ctx->underruns = status->underruns;
    return 0;
}

static int alsa_pcm_snapshot(alsa_pcm_ctx_t *ctx, audio_backend_status_t *status)
{
    return alsa_pcm_snapshot_opts(ctx, status, 1);
}

static uint64_t alsa_pcm_avail(const alsa_pcm_ctx_t *ctx,
                              const audio_backend_status_t *status)
{
    uint64_t queued = status->queued_bytes / status->frame_bytes;
    uint64_t physical = (status->capacity_bytes - status->queued_bytes) /
                         status->frame_bytes;
    uint64_t logical = queued < ctx->buffer_size ? ctx->buffer_size - queued : 0;
    return physical < logical ? physical : logical;
}

static int alsa_pcm_limit_buffer(alsa_pcm_ctx_t *ctx, struct snd_pcm_hw_params *hp)
{
    audio_backend_status_t status;
    int ret = alsa_pcm_snapshot(ctx, &status);
    if (ret < 0)
        return ret;
    struct snd_interval *bytes = &hp->intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_BUFFER_BYTES)];
    if (status.capacity_bytes < bytes->max)
        bytes->max = (uint32_t)status.capacity_bytes;
    return bytes->min > bytes->max ? -EINVAL : 0;
}

/* ---- PCM ioctls ---- */

static void hw_params_mask_set(struct snd_mask *mask, unsigned int value)
{
    memset(mask, 0, sizeof(*mask));
    mask->bits[value / 32] |= 1u << (value % 32);
}

static void hw_params_interval_set(struct snd_interval *itv, unsigned int lo,
                                   unsigned int hi)
{
    memset(itv, 0, sizeof(*itv));
    itv->min = lo;
    itv->max = hi;
    itv->integer = 1;
}

static const a20_audio_caps_t *alsa_stream_caps(alsa_pcm_ctx_t *ctx)
{
    if (ctx->pcm_ops && (ctx->pcm_ops->caps.flags & A20_AUDIO_CAP_PCM))
        return &ctx->pcm_ops->caps;
    return &ctx->active_ops->caps;
}

static const a20_audio_format_t *alsa_stream_format(alsa_pcm_ctx_t *ctx)
{
    if (ctx->pcm_ops &&
        (ctx->pcm_ops->pcm_format.rate || ctx->pcm_ops->pcm_format.channels ||
         ctx->pcm_ops->pcm_format.format))
        return &ctx->pcm_ops->pcm_format;
    return &ctx->active_ops->pcm_format;
}

static void hw_params_fill_supported(struct snd_pcm_hw_params *hp,
                                     alsa_pcm_ctx_t *ctx)
{
    const a20_audio_caps_t *caps = alsa_stream_caps(ctx);
    const a20_audio_format_t *format = alsa_stream_format(ctx);
    unsigned int rate_min = caps->min_rate ? caps->min_rate : 8000;
    unsigned int rate_max = caps->max_rate ? caps->max_rate : 48000;
    unsigned int channels_min = 1, channels_max = 2;
    if (format->rate)
        rate_min = rate_max = format->rate;
    if (format->channels)
        channels_min = channels_max = format->channels;

    hw_params_mask_set(&hp->masks[HW_PARAM_MASK_IDX(SNDRV_PCM_HW_PARAM_ACCESS)],
                       SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    hw_params_mask_set(&hp->masks[HW_PARAM_MASK_IDX(SNDRV_PCM_HW_PARAM_FORMAT)],
                       SNDRV_PCM_FORMAT_S16_LE);
    hw_params_mask_set(&hp->masks[HW_PARAM_MASK_IDX(SNDRV_PCM_HW_PARAM_SUBFORMAT)],
                       SNDRV_PCM_SUBFORMAT_STD);
    hw_params_interval_set(&hp->intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_SAMPLE_BITS)], 16, 16);
    hw_params_interval_set(&hp->intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_FRAME_BITS)], 16 * channels_min, 16 * channels_max);
    hw_params_interval_set(&hp->intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_CHANNELS)], channels_min, channels_max);
    hw_params_interval_set(&hp->intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_RATE)], rate_min, rate_max);
    hw_params_interval_set(&hp->intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_PERIOD_TIME)], 0, 0xffffffffu);
    hw_params_interval_set(&hp->intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_PERIOD_SIZE)], 16, 1u << 20);
    hw_params_interval_set(&hp->intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_PERIOD_BYTES)], 16, 1u << 20);
    hw_params_interval_set(&hp->intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_PERIODS)], 2, 1024);
    hw_params_interval_set(&hp->intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_BUFFER_TIME)], 0, 0xffffffffu);
    hw_params_interval_set(&hp->intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_BUFFER_SIZE)], 16, 1u << 22);
    hw_params_interval_set(&hp->intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_BUFFER_BYTES)], 16, 1u << 22);
    hw_params_interval_set(&hp->intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_TICK_TIME)], 0, 0);
    /* Durations are rational microseconds, unlike integral frame counts. */
    hp->intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_PERIOD_TIME)].integer = 0;
    hp->intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_BUFFER_TIME)].integer = 0;

    hp->flags = 0;
    hp->rmask = 0x000fffff;
    hp->cmask = 0x000fffff;
    hp->info = ALSA_PCM_INFO_FLAGS;
    hp->msbits = 16;
    hp->fifo_size = 0;
}

static int hw_params_mask_refine(struct snd_mask *mask,
                                 const struct snd_mask *limit)
{
    unsigned int any = 0;
    for (unsigned i = 0; i < 8; i++) {
        mask->bits[i] &= limit->bits[i];
        any |= mask->bits[i];
    }
    return any ? 0 : -EINVAL;
}

static int hw_params_interval_intersect(struct snd_interval *itv,
                                        const struct snd_interval *limit)
{
    if (itv->empty || limit->empty)
        return -EINVAL;
    if (itv->min < limit->min) {
        itv->min = limit->min;
        itv->openmin = limit->openmin;
    } else if (itv->min == limit->min) {
        itv->openmin |= limit->openmin;
    }
    if (itv->max > limit->max) {
        itv->max = limit->max;
        itv->openmax = limit->openmax;
    } else if (itv->max == limit->max) {
        itv->openmax |= limit->openmax;
    }
    itv->integer |= limit->integer;
    if (itv->integer) {
        if ((itv->openmin && itv->min == 0xffffffffU) ||
            (itv->openmax && !itv->max))
            return -EINVAL;
        itv->min += itv->openmin;
        itv->max -= itv->openmax;
        itv->openmin = itv->openmax = 0;
    }
    if (itv->min > itv->max ||
        (itv->min == itv->max && (itv->openmin || itv->openmax)))
        return -EINVAL;
    return 0;
}

static uint64_t hw_params_div_ceil(uint64_t n, uint64_t d)
{
    return n / d + (n % d != 0);
}

static int hw_params_interval_bound(struct snd_interval *itv,
                                    uint64_t lo, uint64_t hi)
{
    if (lo > 0xffffffffU || lo > hi)
        return -EINVAL;
    struct snd_interval limit = {
        .min = (unsigned int)lo,
        .max = hi > 0xffffffffU ? 0xffffffffU : (unsigned int)hi,
        .integer = 1,
    };
    return hw_params_interval_intersect(itv, &limit);
}

/* Positive integer relation c = a*b/div. Propagate both directions, keeping
 * every application's exact/near constraint; no client-specific geometry. */
static int hw_params_product(struct snd_pcm_hw_params *hp,
                              unsigned a_id, unsigned b_id, unsigned c_id,
                              unsigned div)
{
    struct snd_interval *a = &hp->intervals[HW_PARAM_INT_IDX(a_id)];
    struct snd_interval *b = &hp->intervals[HW_PARAM_INT_IDX(b_id)];
    struct snd_interval *c = &hp->intervals[HW_PARAM_INT_IDX(c_id)];
    if (!a->min || !b->min)
        return -EINVAL;
    if (hw_params_interval_bound(c,
            hw_params_div_ceil((uint64_t)a->min * b->min, div),
            (uint64_t)a->max * b->max / div) < 0 ||
        hw_params_interval_bound(a,
            hw_params_div_ceil((uint64_t)c->min * div, b->max),
            (uint64_t)c->max * div / b->min) < 0 ||
        hw_params_interval_bound(b,
            hw_params_div_ceil((uint64_t)c->min * div, a->max),
            (uint64_t)c->max * div / a->min) < 0)
        return -EINVAL;
    return 0;
}

static int hw_params_duration(struct snd_pcm_hw_params *hp,
                               unsigned size_id, unsigned time_id)
{
    struct snd_interval *rate = &hp->intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_RATE)];
    struct snd_interval *size = &hp->intervals[HW_PARAM_INT_IDX(size_id)];
    struct snd_interval *time = &hp->intervals[HW_PARAM_INT_IDX(time_id)];
    uint64_t min = (uint64_t)size->min * 1000000U;
    uint64_t max = (uint64_t)size->max * 1000000U;
    struct snd_interval limit = {
        .min = (unsigned int)(min / rate->max),
        .max = hw_params_div_ceil(max, rate->min) > 0xffffffffU ?
                    0xffffffffU : (unsigned int)hw_params_div_ceil(max, rate->min),
        .openmin = min % rate->max != 0,
        .openmax = max % rate->min != 0 && max / rate->min < 0xffffffffU,
    };
    if (min / rate->max > 0xffffffffU ||
        hw_params_interval_intersect(time, &limit) < 0)
        return -EINVAL;
    min = (uint64_t)time->min * rate->min;
    max = (uint64_t)time->max * rate->max;
    return hw_params_interval_bound(size,
        hw_params_div_ceil(min, 1000000U) +
            (time->openmin && min % 1000000U == 0),
        max / 1000000U - (time->openmax && max % 1000000U == 0));
}

static int hw_params_refine_constraints(struct snd_pcm_hw_params *hp,
                                         alsa_pcm_ctx_t *ctx)
{
    struct snd_pcm_hw_params supported;
    memset(&supported, 0, sizeof(supported));
    hw_params_fill_supported(&supported, ctx);
    for (unsigned i = 0; i < 3; i++)
        if (hw_params_mask_refine(&hp->masks[i], &supported.masks[i]) < 0)
            return -EINVAL;
    for (unsigned i = 0; i < 12; i++)
        if (hw_params_interval_intersect(&hp->intervals[i],
                                         &supported.intervals[i]) < 0)
            return -EINVAL;
    /* Monotonic interval contraction. All products fit in 64 bits because
     * each wire operand is 32 bits. Refuse malformed nonconvergence. */
    for (unsigned pass = 0; pass < 64; pass++) {
        struct snd_interval before[12];
        memcpy(before, hp->intervals, sizeof(before));
        if (hw_params_product(hp, SNDRV_PCM_HW_PARAM_SAMPLE_BITS,
                SNDRV_PCM_HW_PARAM_CHANNELS, SNDRV_PCM_HW_PARAM_FRAME_BITS, 1) < 0 ||
            hw_params_product(hp, SNDRV_PCM_HW_PARAM_PERIOD_SIZE,
                SNDRV_PCM_HW_PARAM_FRAME_BITS, SNDRV_PCM_HW_PARAM_PERIOD_BYTES, 8) < 0 ||
            hw_params_product(hp, SNDRV_PCM_HW_PARAM_BUFFER_SIZE,
                SNDRV_PCM_HW_PARAM_FRAME_BITS, SNDRV_PCM_HW_PARAM_BUFFER_BYTES, 8) < 0 ||
            hw_params_product(hp, SNDRV_PCM_HW_PARAM_PERIOD_SIZE,
                SNDRV_PCM_HW_PARAM_PERIODS, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, 1) < 0 ||
            hw_params_duration(hp, SNDRV_PCM_HW_PARAM_PERIOD_SIZE,
                SNDRV_PCM_HW_PARAM_PERIOD_TIME) < 0 ||
            hw_params_duration(hp, SNDRV_PCM_HW_PARAM_BUFFER_SIZE,
                SNDRV_PCM_HW_PARAM_BUFFER_TIME) < 0)
            return -EINVAL;
        if (memcmp(before, hp->intervals, sizeof(before)) == 0)
            return 0;
    }
    return -EINVAL;
}

static int alsa_pcm_hw_refine(alsa_pcm_ctx_t *ctx, void *arg)
{
    struct snd_pcm_hw_params hp;
    int r;

    if (copy_from_user(&hp, arg, sizeof(hp)) < 0)
        return -EFAULT;
    if (!(alsa_stream_caps(ctx)->flags & A20_AUDIO_CAP_PCM))
        return -EOPNOTSUPP;

    /* Refine must intersect the application's constraints with what the
     * hardware supports; replacing them (as an earlier version did) silently
     * widens an exact channel count back to a range and alsa-lib then rejects
     * the object. */
    r = alsa_pcm_limit_buffer(ctx, &hp);
    if (r == 0)
        r = hw_params_refine_constraints(&hp, ctx);
    if (r < 0)
        return r;
    hp.flags = 0;
    hp.rmask = 0;
    hp.cmask = 0;
    hp.info = ALSA_PCM_INFO_FLAGS;
    return copy_to_user(arg, &hp, sizeof(hp)) < 0 ? -EFAULT : 0;
}

static int alsa_pcm_info(alsa_pcm_ctx_t *ctx, void *arg)
{
    struct snd_pcm_info info;

    memset(&info, 0, sizeof(info));
    memcpy(info.id, "A20PCM", 6);
    memcpy(info.name, "A20OS Audio", 11);
    memcpy(info.subname, "A20 PCM", 7);
    info.card = ctx->card;
    info.device = ctx->device_index;
    info.stream = ctx->playback ? 0 : 1;
    info.subdevices_count = 1;
    info.subdevices_avail = 1;
    return copy_to_user(arg, &info, sizeof(info)) < 0 ? -EFAULT : 0;
}

static int hw_params_interval_allows(const struct snd_interval *itv,
                                     unsigned int value)
{
    if (itv->empty)
        return 0;
    if (value < itv->min || value > itv->max)
        return 0;
    if (itv->openmin && value == itv->min)
        return 0;
    if (itv->openmax && value == itv->max)
        return 0;
    return 1;
}

static int hw_params_mask_has(const struct snd_mask *mask, unsigned int value)
{
    return !!(mask->bits[value / 32] & (1u << (value % 32)));
}

static int alsa_pcm_hw_params(alsa_pcm_ctx_t *ctx, void *arg)
{
    struct snd_pcm_hw_params hp;
    if (copy_from_user(&hp, arg, sizeof(hp)) < 0)
        return -EFAULT;

    int r;
    if (!(alsa_stream_caps(ctx)->flags & A20_AUDIO_CAP_PCM))
        return -EOPNOTSUPP;

    r = alsa_pcm_limit_buffer(ctx, &hp);
    if (r == 0)
        r = hw_params_refine_constraints(&hp, ctx);
    if (r < 0)
        return r;

    if (!hw_params_mask_has(&hp.masks[HW_PARAM_MASK_IDX(SNDRV_PCM_HW_PARAM_ACCESS)],
                            SNDRV_PCM_ACCESS_RW_INTERLEAVED) ||
        !hw_params_mask_has(&hp.masks[HW_PARAM_MASK_IDX(SNDRV_PCM_HW_PARAM_FORMAT)],
                            SNDRV_PCM_FORMAT_S16_LE))
        return -EINVAL;

    const struct snd_interval *ch_itv =
        &hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_CHANNELS)];
    const struct snd_interval *rate_itv =
        &hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_RATE)];
    const struct snd_interval *period_itv =
        &hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_PERIOD_SIZE)];
    const struct snd_interval *buffer_itv =
        &hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_BUFFER_SIZE)];
    /* Every negotiated parameter must become a single value inside the range
     * the application offered; alsa-lib validates the returned params and
     * rejects a range where it asked for a value. */
    unsigned int channels = ch_itv->min;
    unsigned int rate = rate_itv->min;
    unsigned int period = period_itv->min;
    hw_params_interval_set(&hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_CHANNELS)], channels, channels);
    hw_params_interval_set(&hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_RATE)], rate, rate);
    hw_params_interval_set(&hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_PERIOD_SIZE)], period, period);
    if (hw_params_refine_constraints(&hp, ctx) < 0)
        return -EINVAL;
    uint64_t buffer_candidate = hw_params_div_ceil(buffer_itv->min, period) * period;
    if (buffer_candidate > 0xffffffffU)
        return -EINVAL;
    unsigned int buffer = (unsigned int)buffer_candidate;
    if (!hw_params_interval_allows(buffer_itv, buffer))
        return -EINVAL;
    hw_params_interval_set(&hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_BUFFER_SIZE)], buffer, buffer);
    if (hw_params_refine_constraints(&hp, ctx) < 0)
        return -EINVAL;

    ctx->format = SNDRV_PCM_FORMAT_S16_LE;
    ctx->channels = channels;
    ctx->rate = rate;
    ctx->period_size = period;
    ctx->buffer_size = buffer;
    ctx->avail_min = period;
    ctx->start_threshold = 1;

    hw_params_mask_set(&hp.masks[HW_PARAM_MASK_IDX(SNDRV_PCM_HW_PARAM_ACCESS)],
                       SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    hw_params_mask_set(&hp.masks[HW_PARAM_MASK_IDX(SNDRV_PCM_HW_PARAM_FORMAT)],
                       SNDRV_PCM_FORMAT_S16_LE);
    hw_params_mask_set(&hp.masks[HW_PARAM_MASK_IDX(SNDRV_PCM_HW_PARAM_SUBFORMAT)],
                       SNDRV_PCM_SUBFORMAT_STD);
    hw_params_interval_set(&hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_SAMPLE_BITS)], 16, 16);
    hw_params_interval_set(&hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_FRAME_BITS)],
                           16 * channels, 16 * channels);
    hw_params_interval_set(&hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_CHANNELS)],
                           channels, channels);
    hw_params_interval_set(&hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_RATE)],
                           rate, rate);
    hw_params_interval_set(&hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_PERIOD_SIZE)],
                           period, period);
    hw_params_interval_set(&hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_PERIOD_BYTES)],
                           period * channels * 2, period * channels * 2);
    hw_params_interval_set(&hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_PERIODS)],
                           buffer / period, buffer / period);
    hw_params_interval_set(&hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_BUFFER_SIZE)],
                           buffer, buffer);
    hw_params_interval_set(&hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_BUFFER_BYTES)],
                           buffer * channels * 2, buffer * channels * 2);
    hw_params_interval_set(&hp.intervals[HW_PARAM_INT_IDX(SNDRV_PCM_HW_PARAM_TICK_TIME)], 0, 0);
    hp.flags = 0;
    hp.rmask = 0;
    hp.cmask = 0;
    hp.info = ALSA_PCM_INFO_FLAGS;
    hp.msbits = 16;
    hp.rate_num = rate;
    hp.rate_den = 1;
    hp.fifo_size = 0;

    /* Configure the A20 backend. */
    a20_audio_format_t fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.rate = ctx->rate;
    fmt.channels = (uint16_t)ctx->channels;
    fmt.format = A20_AUDIO_FORMAT_S16_LE;
    r = alsa_pcm_stream_set_format(ctx, &fmt);
    if (r < 0)
        return r;

    ctx->state = SNDRV_PCM_STATE_SETUP;
    return copy_to_user(arg, &hp, sizeof(hp)) < 0 ? -EFAULT : 0;
}

static int alsa_pcm_sw_params(alsa_pcm_ctx_t *ctx, void *arg)
{
    struct snd_pcm_sw_params sp;
    if (copy_from_user(&sp, arg, sizeof(sp)) < 0)
        return -EFAULT;
    if (!ctx->buffer_size || !sp.avail_min || sp.avail_min > ctx->buffer_size ||
        sp.boundary < (uint64_t)ctx->buffer_size * 2 ||
        sp.boundary > 0x7fffffffffffffffULL || sp.tstamp_type > 2)
        return -EINVAL;
    ctx->avail_min = sp.avail_min;
    ctx->start_threshold = sp.start_threshold;
    ctx->boundary = sp.boundary;
    ctx->tstamp_type = sp.tstamp_type;
    return copy_to_user(arg, &sp, sizeof(sp)) < 0 ? -EFAULT : 0;
}

static void alsa_pcm_now(const alsa_pcm_ctx_t *ctx, struct snd_timespec *ts)
{
    uint64_t now[2];
    if (ctx->tstamp_type == 0)
        timekeeping_get_realtime(now);
    else
        timekeeping_get_monotonic(now);
    ts->sec = (int64_t)now[0];
    ts->nsec = (int64_t)now[1];
}

static int alsa_pcm_status(alsa_pcm_ctx_t *ctx, void *arg)
{
    audio_backend_status_t status;
    int ret = alsa_pcm_snapshot(ctx, &status);
    if (ret < 0)
        return ret;
    struct snd_pcm_status st;
    memset(&st, 0, sizeof(st));
    st.state = ctx->state;
    alsa_pcm_now(ctx, &st.trigger_tstamp);
    st.tstamp = st.trigger_tstamp;
    st.hw_ptr = ctx->hw_ptr;
    st.appl_ptr = ctx->appl_ptr;
    st.delay = status.queued_bytes / status.frame_bytes;
    st.avail = alsa_pcm_avail(ctx, &status);
    st.avail_max = ctx->buffer_size;
    return copy_to_user(arg, &st, sizeof(st)) < 0 ? -EFAULT : 0;
}

static int alsa_pcm_writei(alsa_pcm_ctx_t *ctx, void *arg)
{
    struct snd_xferi x;
    if (copy_from_user(&x, arg, sizeof(x)) < 0)
        return -EFAULT;
    if (!x.buf || x.frames == 0) {
        x.result = 0;
        return copy_to_user(arg, &x, sizeof(x)) < 0 ? -EFAULT : 0;
    }

    int r;
    if (ctx->state != SNDRV_PCM_STATE_PREPARED &&
        ctx->state != SNDRV_PCM_STATE_RUNNING)
        return ctx->state == SNDRV_PCM_STATE_XRUN ? -EPIPE : -EBADFD;
    audio_backend_status_t status;
    r = alsa_pcm_snapshot(ctx, &status);
    if (r < 0)
        return r;
    if (ctx->state == SNDRV_PCM_STATE_XRUN)
        return -EPIPE;
    uint64_t frames = alsa_pcm_avail(ctx, &status);
    if (!frames)
        return -EAGAIN;
    if (frames > x.frames)
        frames = x.frames;
    size_t frame_bytes = ctx->channels * (ctx->format == SNDRV_PCM_FORMAT_S16_LE ? 2 : 1);
    size_t bytes = (size_t)frames * frame_bytes;
    char *kbuf = proc_scratch_buffer(bytes ? bytes : 1);
    if (!kbuf)
        return -ENOMEM;
    if (copy_from_user(kbuf, x.buf, bytes) < 0)
        return -EFAULT;
    audio_backend_write_t write = {.data = kbuf, .bytes = bytes};
    if (ctx->state == SNDRV_PCM_STATE_PREPARED) {
        uint64_t need = ctx->submitted_frames < ctx->start_threshold ?
                        ctx->start_threshold - ctx->submitted_frames : 1;
        if (need <= bytes / frame_bytes)
            write.start_after_bytes = (size_t)need * frame_bytes;
    }
    int n = -EAGAIN;
    for (unsigned attempt = 0; attempt < 512U; attempt++) {
        n = alsa_pcm_stream_write(ctx, &write);
        if (n != -EAGAIN)
            break;
        if (attempt < 32U) {
            proc_yield();
        } else {
            int w = alsa_pcm_wait_tick();
            if (w < 0)
                return w;
        }
        /* Distinguish backend lock contention (e.g. hda_progress) from a
         * genuinely full ring: if space is gone, surface -EAGAIN immediately. */
        audio_backend_status_t cur_status;
        int sr = alsa_pcm_snapshot(ctx, &cur_status);
        if (sr < 0)
            return sr;
        if (ctx->state == SNDRV_PCM_STATE_XRUN)
            return -EPIPE;
        if (!alsa_pcm_avail(ctx, &cur_status))
            return -EAGAIN;
    }
    if (n < 0)
        return n;
    if ((size_t)n > bytes || (size_t)n % frame_bytes)
        return -EIO;
    ctx->submitted_frames += (size_t)n / frame_bytes;
    ctx->appl_ptr = ctx->submitted_frames % ctx->boundary;
    if (write.start_after_bytes && (size_t)n >= write.start_after_bytes)
        ctx->state = SNDRV_PCM_STATE_RUNNING;
    x.result = (int64_t)((size_t)n / frame_bytes);
    return copy_to_user(arg, &x, sizeof(x)) < 0 ? -EFAULT : 0;
}

static int alsa_pcm_readi(alsa_pcm_ctx_t *ctx, void *arg)
{
    struct snd_xferi x;
    if (copy_from_user(&x, arg, sizeof(x)) < 0)
        return -EFAULT;
    if (!x.buf || x.frames == 0) {
        x.result = 0;
        return copy_to_user(arg, &x, sizeof(x)) < 0 ? -EFAULT : 0;
    }
    size_t frame_bytes = ctx->channels * (ctx->format == SNDRV_PCM_FORMAT_S16_LE ? 2 : 1);
    size_t bytes = (size_t)x.frames * frame_bytes;
    char *kbuf = proc_scratch_buffer(bytes ? bytes : 1);
    if (!kbuf)
        return -ENOMEM;
    int n = alsa_pcm_stream_read(ctx, kbuf, bytes);
    if (n < 0)
        return n;
    if (n > 0 && copy_to_user(x.buf, kbuf, (size_t)n) < 0)
        return -EFAULT;
    ctx->hw_ptr += (uint64_t)(n / (frame_bytes ? frame_bytes : 1));
    x.result = (int64_t)(n / (frame_bytes ? frame_bytes : 1));
    return copy_to_user(arg, &x, sizeof(x)) < 0 ? -EFAULT : 0;
}

static int alsa_pcm_ioctl_core(vfile_t *vf, unsigned long req, void *arg)
{
    alsa_pcm_ctx_t *ctx = vf ? vf->priv : NULL;
    if (!ctx)
        return -EBADF;

    switch (req) {
    case SNDRV_PCM_IOCTL_PVERSION: {
        int version = SNDRV_PCM_VERSION;
        return copy_to_user(arg, &version, sizeof(version)) < 0 ? -EFAULT : 0;
    }
    case SNDRV_PCM_IOCTL_INFO:
        return alsa_pcm_info(ctx, arg);
    case SNDRV_PCM_IOCTL_HW_REFINE:
        return alsa_pcm_hw_refine(ctx, arg);
    case SNDRV_PCM_IOCTL_HW_PARAMS:
        return alsa_pcm_hw_params(ctx, arg);
    case SNDRV_PCM_IOCTL_SW_PARAMS:
        return alsa_pcm_sw_params(ctx, arg);
    case SNDRV_PCM_IOCTL_STATUS:
        return alsa_pcm_status(ctx, arg);
    case SNDRV_PCM_IOCTL_WRITEI_FRAMES:
        if (!ctx->playback)
            return -EBADF;
        return alsa_pcm_writei(ctx, arg);
    case SNDRV_PCM_IOCTL_READI_FRAMES:
        if (ctx->playback)
            return -EBADF;
        return alsa_pcm_readi(ctx, arg);
    case SNDRV_PCM_IOCTL_PREPARE:
    case SNDRV_PCM_IOCTL_RESET: {
        int ret = alsa_pcm_stream_stop(ctx);
        if (ret < 0)
            return ret;
        ctx->submitted_frames = ctx->played_frames = ctx->hw_ptr = ctx->appl_ptr = 0;
        ctx->state = SNDRV_PCM_STATE_PREPARED;
        audio_backend_status_t status;
        return alsa_pcm_snapshot(ctx, &status);
    }
    case SNDRV_PCM_IOCTL_START: {
        /* Linux pcm_native.c:snd_pcm_pre_start rejects an empty playback
         * stream without changing PREPARED. SDL3 deliberately attempts this
         * once in ALSA_ThreadInit before its first write. Claiming RUNNING
         * here makes alsa-lib detect an immediate underrun and prevents that
         * first buffer from ever reaching the hardware. */
        if (ctx->state != SNDRV_PCM_STATE_PREPARED)
            return -EBADFD;
        if (ctx->playback && ctx->submitted_frames == 0)
            return -EPIPE;
        int ret = alsa_pcm_backend_ioctl_retry(ctx, AUDIO_BACKEND_START, NULL, 1);
        if (ret < 0)
            return ret;
        ctx->state = SNDRV_PCM_STATE_RUNNING;
        return 0;
    }
    case SNDRV_PCM_IOCTL_XRUN:
    case SNDRV_PCM_IOCTL_DROP:
    case SNDRV_PCM_IOCTL_HW_FREE: {
        int ret = alsa_pcm_stream_stop(ctx);
        if (ret < 0)
            return ret;
        ctx->hw_ptr = ctx->appl_ptr = ctx->submitted_frames = ctx->played_frames = 0;
        ctx->state = req == SNDRV_PCM_IOCTL_XRUN ? SNDRV_PCM_STATE_XRUN :
            req == SNDRV_PCM_IOCTL_HW_FREE ? SNDRV_PCM_STATE_OPEN : SNDRV_PCM_STATE_SETUP;
        return 0;
    }
    case SNDRV_PCM_IOCTL_DRAIN: {
        ctx->state = SNDRV_PCM_STATE_DRAINING;
        int ret = alsa_pcm_stream_drain(ctx);
        if (ret < 0)
            return ret;
        ctx->hw_ptr = ctx->appl_ptr;
        ctx->state = SNDRV_PCM_STATE_SETUP;
        return 0;
    }
    case SNDRV_PCM_IOCTL_PAUSE:
        return -EOPNOTSUPP;
    case SNDRV_PCM_IOCTL_REWIND:
    case SNDRV_PCM_IOCTL_FORWARD: {
        uint64_t frames = 0;
        if (copy_from_user(&frames, arg, sizeof(frames)) < 0)
            return -EFAULT;
        /* Monotonic RW backend (SNDRV_PCM_INFO_NO_REWINDS): 0 frames moved. */
        return 0;
    }
    case SNDRV_PCM_IOCTL_TSTAMP: {
        int mode = 0;
        return copy_to_user(arg, &mode, sizeof(mode)) < 0 ? -EFAULT : 0;
    }
    case SNDRV_PCM_IOCTL_TTSTAMP: {
        int type;
        if (copy_from_user(&type, arg, sizeof(type)) < 0)
            return -EFAULT;
        if (type < 0 || type > 2)
            return -EINVAL;
        ctx->tstamp_type = type;
        return 0;
    }
    case SNDRV_PCM_IOCTL_USER_PVERSION: {
        /* alsa-lib announces the UAPI version it was built against; it is
         * advisory, and rejecting it fails every snd_pcm_open. */
        unsigned int version;
        if (copy_from_user(&version, arg, sizeof(version)) < 0)
            return -EFAULT;
        return 0;
    }
    case SNDRV_PCM_IOCTL_SYNC_PTR: {
        struct snd_pcm_sync_ptr sp;
        if (copy_from_user(&sp, arg, sizeof(sp)) < 0)
            return -EFAULT;
        if (sp.flags & ~7U)
            return -EINVAL;
        /* SYNC_PTR APPL/AVAIL_MIN mean GET, not SET. The RW backend owns
         * appl_ptr; arbitrary mmap-style cursor changes are unsupported. */
        if (!(sp.flags & 2U) && sp.c.control.appl_ptr != ctx->appl_ptr)
            return -EINVAL;
        if (!(sp.flags & 4U)) {
            if (!sp.c.control.avail_min ||
                (ctx->buffer_size && sp.c.control.avail_min > ctx->buffer_size))
                return -EINVAL;
            ctx->avail_min = sp.c.control.avail_min;
        }
        audio_backend_status_t status;
        int ret = alsa_pcm_snapshot(ctx, &status);
        if (ret < 0)
            return ret;
        sp.s.status.state = ctx->state;
        sp.s.status.hw_ptr = ctx->hw_ptr;
        sp.s.status.suspended_state = 0;
        alsa_pcm_now(ctx, &sp.s.status.tstamp);
        sp.s.status.audio_tstamp = sp.s.status.tstamp;
        sp.c.control.appl_ptr = ctx->appl_ptr;
        sp.c.control.avail_min = ctx->avail_min;
        return copy_to_user(arg, &sp, sizeof(sp)) < 0 ? -EFAULT : 0;
    }
    case SNDRV_PCM_IOCTL_STATUS_EXT:
        return alsa_pcm_status(ctx, arg);
    case SNDRV_PCM_IOCTL_DELAY: {
        audio_backend_status_t status;
        int ret = alsa_pcm_snapshot(ctx, &status);
        if (ret < 0)
            return ret;
        int64_t delay = (int64_t)(status.queued_bytes / status.frame_bytes);
        return copy_to_user(arg, &delay, sizeof(delay)) < 0 ? -EFAULT : 0;
    }
    default:
        return -EINVAL;
    }
}

static int alsa_pcm_stream_set_format(alsa_pcm_ctx_t *ctx,
                                      const a20_audio_format_t *format)
{
    if (ctx->pcm_ops)
        return ctx->pcm_ops->set_format
                   ? ctx->pcm_ops->set_format(ctx->device->dev, format) : 0;
    return ctx->active_ops->set_format
               ? ctx->active_ops->set_format(ctx->device->dev, format) : 0;
}

static int alsa_pcm_stream_ioctl(alsa_pcm_ctx_t *ctx, unsigned long req,
                                 void *arg)
{
    if (ctx->pcm_ops)
        return ctx->pcm_ops->ioctl
                   ? ctx->pcm_ops->ioctl(ctx->device->dev, req, arg)
                   : -EOPNOTSUPP;
    return ctx->active_ops->ioctl
               ? ctx->active_ops->ioctl(ctx->device->dev, req, arg)
               : -EOPNOTSUPP;
}

static int alsa_pcm_stream_write(alsa_pcm_ctx_t *ctx,
                                 const audio_backend_write_t *write)
{
    if (ctx->pcm_ops) {
        if (ctx->pcm_ops->ioctl)
            return ctx->pcm_ops->ioctl(ctx->device->dev,
                                       AUDIO_BACKEND_WRITE_NONBLOCK,
                                       (void *)write);
        return ctx->pcm_ops->write
                   ? ctx->pcm_ops->write(ctx->device->dev, write->data,
                                         write->bytes)
                   : -EOPNOTSUPP;
    }
    return ctx->active_ops->ioctl
               ? ctx->active_ops->ioctl(ctx->device->dev,
                                        AUDIO_BACKEND_WRITE_NONBLOCK,
                                        (void *)write)
               : -EOPNOTSUPP;
}

static int alsa_pcm_stream_read(alsa_pcm_ctx_t *ctx, void *buf, size_t bytes)
{
    if (ctx->pcm_ops)
        return ctx->pcm_ops->read
                   ? ctx->pcm_ops->read(ctx->device->dev, buf, bytes)
                   : -EOPNOTSUPP;
    return ctx->active_ops->read
               ? ctx->active_ops->read(ctx->device->dev, buf, bytes)
               : -EOPNOTSUPP;
}

static int alsa_pcm_stream_stop(alsa_pcm_ctx_t *ctx)
{
    if (ctx->pcm_ops)
        return ctx->pcm_ops->stop
                   ? ctx->pcm_ops->stop(ctx->device->dev) : -EOPNOTSUPP;
    return ctx->active_ops->stop
               ? ctx->active_ops->stop(ctx->device->dev) : -EOPNOTSUPP;
}

static int alsa_pcm_stream_drain(alsa_pcm_ctx_t *ctx)
{
    if (ctx->pcm_ops)
        return ctx->pcm_ops->drain
                   ? ctx->pcm_ops->drain(ctx->device->dev) : -EOPNOTSUPP;
    return ctx->active_ops->drain
               ? ctx->active_ops->drain(ctx->device->dev) : -EOPNOTSUPP;
}

static void alsa_pcm_stream_close(alsa_pcm_ctx_t *ctx)
{
    if (ctx->pcm_ops) {
        if (!ctx->stream_open)
            return;
        if (ctx->pcm_ops->close)
            (void)ctx->pcm_ops->close(ctx->device->dev);
        ctx->stream_open = 0;
    } else if (ctx->active_ops && ctx->active_ops->close) {
        /* Legacy single-PCM card: audio_dev_ops_t::close owns the backend
         * shutdown even though there is no per-PCM open callback. */
        (void)ctx->active_ops->close(ctx->device->dev);
    }
}

static void alsa_pcm_end(alsa_pcm_ctx_t *ctx)
{
    ctx->active_ops = NULL;
    ctx->pcm_ops = NULL;
    if (ctx->pcm_protocol_active) {
        driver_protocol_end(&ctx->pcm_access);
        driver_endpoint_put(ctx->pcm_endpoint);
        ctx->pcm_endpoint = NULL;
        ctx->pcm_protocol_active = 0;
    }
    if (ctx->device)
        class_device_call_end(ctx->device);
}

static int alsa_pcm_begin(alsa_pcm_ctx_t *ctx)
{
    if (!ctx->device) {
        ctx->device = class_device_get_by_index(DEV_CLASS_AUDIO,
                                                ctx->class_index);
        if (!ctx->device)
            return -ENODEV;
    }
    const void *table;
    int ret = class_device_ops_begin(ctx->device, DEV_CLASS_AUDIO, &table);
    if (ret)
        return ret;
    ctx->active_ops = (audio_dev_ops_t *)table;

    if (!ctx->pcm_protocol_active) {
        driver_endpoint_t *endpoint;
        struct driver_protocol_access access;
        const audio_pcm_set_ops_t *set;
        int protocol = alsa_pcm_protocol_begin(ctx->device, &endpoint, &access,
                                               &set);
        if (protocol == 0) {
            if (ctx->device_index >= set->count || !set->pcm[ctx->device_index] ||
                set->pcm[ctx->device_index]->struct_size <
                    sizeof(audio_pcm_ops_t)) {
                driver_protocol_end(&access);
                driver_endpoint_put(endpoint);
                goto failed;
            }
            ctx->pcm_ops = set->pcm[ctx->device_index];
            ctx->pcm_access = access;
            ctx->pcm_endpoint = endpoint;
            ctx->pcm_protocol_active = 1;
        } else if (protocol != -EOPNOTSUPP) {
            goto failed;
        }
    }
    if (!ctx->pcm_ops && ctx->device_index != 0)
        goto failed;
    if (ctx->pcm_ops) {
        uint32_t flags = ctx->pcm_ops->flags
                             ? ctx->pcm_ops->flags
                             : (A20_AUDIO_PCM_PLAYBACK | A20_AUDIO_PCM_CAPTURE);
        uint32_t need = ctx->playback ? A20_AUDIO_PCM_PLAYBACK
                                      : A20_AUDIO_PCM_CAPTURE;
        if (!(flags & need))
            goto failed;
        if (!ctx->stream_open) {
            if (ctx->pcm_ops->open) {
                ret = ctx->pcm_ops->open(ctx->device->dev, ctx->playback);
                if (ret)
                    goto failed;
            }
            ctx->stream_open = 1;
        }
    }
    return 0;
failed:
    alsa_pcm_end(ctx);
    return -ENODEV;
}

static int alsa_pcm_ioctl(vfile_t *vf, unsigned long req, void *arg)
{
    alsa_pcm_ctx_t *ctx = vf ? vf->priv : NULL;
    if (!ctx)
        return -EBADF;
    mutex_lock(&ctx->lock);
    int ret = alsa_pcm_begin(ctx);
    if (ret == 0) {
        for (;;) {
            ret = alsa_pcm_ioctl_core(vf, req, arg);
            if (ret != -EAGAIN || req != SNDRV_PCM_IOCTL_WRITEI_FRAMES ||
                (vf->flags & O_NONBLOCK))
                break;
            uint64_t tick = MS_TO_TICKS(1);
            proc_wait_token_t token = proc_park_prepare(PROC_WAIT_INTERRUPTIBLE,
                timer_get_ticks() + (tick ? tick : 1));
            if (!token.task) { ret = -EAGAIN; break; }
            proc_wake_reason_t reason = proc_park_commit(token);
            proc_park_finish(token);
            if (proc_wake_reason_is_task_interrupt(reason)) {
                ret = -ERESTARTSYS;
                break;
            }
        }
        alsa_pcm_end(ctx);
    }
    mutex_unlock(&ctx->lock);
    return ret;
}

static int alsa_pcm_poll(vfile_t *vf, short events)
{
    alsa_pcm_ctx_t *ctx = vf ? vf->priv : NULL;
    if (!ctx)
        return POLLERR;
    if (!mutex_trylock(&ctx->lock))
        return 0;
    int ready = 0;
    int ret = alsa_pcm_begin(ctx);
    if (ret == 0) {
        audio_backend_status_t status;
        ret = alsa_pcm_snapshot_opts(ctx, &status, 0);
        if (ret == 0) {
            if (ctx->state == SNDRV_PCM_STATE_XRUN)
                ready = POLLERR;
            else if ((events & POLLOUT) && ctx->buffer_size &&
                     alsa_pcm_avail(ctx, &status) >= ctx->avail_min)
                ready = POLLOUT;
        }
        alsa_pcm_end(ctx);
    }
    if (ret < 0 && ret != -EAGAIN)
        ready = POLLERR;
    mutex_unlock(&ctx->lock);
    return ready;
}

static int alsa_pcm_read(vfile_t *vf, char *buf, size_t count)
{
    (void)vf;
    (void)buf;
    (void)count;
    return 0;
}

static int alsa_pcm_write(vfile_t *vf, const char *buf, size_t count)
{
    (void)vf; (void)buf; (void)count;
    /* PCM transfers use WRITEI; never pretend that discarded samples played. */
    return -EOPNOTSUPP;
}

#define ALSA_PCM_REG_SLOTS 16
static alsa_pcm_ctx_t *g_alsa_pcm_reg[ALSA_PCM_REG_SLOTS];
#ifdef MUTEX_INIT
static mutex_t g_alsa_pcm_reg_lock = MUTEX_INIT;
#else
static mutex_t g_alsa_pcm_reg_lock;
#endif

static void alsa_pcm_reg_add(alsa_pcm_ctx_t *ctx)
{
    mutex_lock(&g_alsa_pcm_reg_lock);
    for (unsigned i = 0; i < ALSA_PCM_REG_SLOTS; i++) {
        if (!g_alsa_pcm_reg[i]) {
            g_alsa_pcm_reg[i] = ctx;
            break;
        }
    }
    mutex_unlock(&g_alsa_pcm_reg_lock);
}

static void alsa_pcm_reg_remove(alsa_pcm_ctx_t *ctx)
{
    mutex_lock(&g_alsa_pcm_reg_lock);
    for (unsigned i = 0; i < ALSA_PCM_REG_SLOTS; i++) {
        if (g_alsa_pcm_reg[i] == ctx) {
            g_alsa_pcm_reg[i] = NULL;
            break;
        }
    }
    mutex_unlock(&g_alsa_pcm_reg_lock);
}

static int alsa_pcm_close(vfile_t *vf)
{
    alsa_pcm_ctx_t *ctx = vf ? vf->priv : NULL;
    if (ctx) {
        alsa_pcm_reg_remove(ctx);
        mutex_lock(&ctx->lock);
        if (ctx->device && alsa_pcm_begin(ctx) == 0) {
            (void)alsa_pcm_stream_stop(ctx);
            alsa_pcm_stream_close(ctx);
            alsa_pcm_end(ctx);
        }
        if (ctx->device)
            class_device_put(ctx->device);
        mutex_unlock(&ctx->lock);
        kfree(ctx);
        vf->priv = NULL;
    }
    return 0;
}

static vfile_ops_t g_alsa_pcm_ops = {
    .read = alsa_pcm_read,
    .write = alsa_pcm_write,
    .ioctl = alsa_pcm_ioctl,
    .close = alsa_pcm_close,
    .poll = alsa_pcm_poll,
};

/* ---- control ioctls ---- */

typedef struct {
    unsigned card;
    class_device_t *device;
} alsa_ctl_ctx_t;

static int alsa_ctl_close(vfile_t *vf)
{
    alsa_ctl_ctx_t *ctx = vf ? vf->priv : NULL;
    if (ctx) {
        if (ctx->device)
            class_device_put(ctx->device);
        kfree(ctx);
        vf->priv = NULL;
    }
    return 0;
}

static int alsa_control_ioctl(vfile_t *vf, unsigned long req, void *arg)
{
    alsa_ctl_ctx_t *ctx = vf ? vf->priv : NULL;
    if (!ctx || !ctx->device)
        return -ENODEV;
    switch (req) {
    case SNDRV_CTL_IOCTL_PVERSION: {
        int ver = SNDRV_CTL_VERSION;
        return copy_to_user(arg, &ver, sizeof(ver)) < 0 ? -EFAULT : 0;
    }
    case SNDRV_CTL_IOCTL_CARD_INFO: {
        struct snd_ctl_card_info info;
        memset(&info, 0, sizeof(info));
        info.card = ctx->card;
        strncpy((char *)info.id, "a20", sizeof(info.id) - 1);
        strncpy((char *)info.driver, "a20sound", sizeof(info.driver) - 1);
        strncpy((char *)info.name, "A20OS Audio", sizeof(info.name) - 1);
        strncpy((char *)info.longname, "A20OS Audio Device",
                sizeof(info.longname) - 1);
        return copy_to_user(arg, &info, sizeof(info)) < 0 ? -EFAULT : 0;
    }
    case SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE: {
        int dev;
        if (copy_from_user(&dev, arg, sizeof(dev)) < 0)
            return -EFAULT;
        int count = alsa_pcm_device_count(ctx->device);
        int next = dev < 0 ? 0 : dev + 1;
        uint32_t flags = 0;
        while (next < count &&
               alsa_pcm_device_info(ctx->device, (unsigned)next, &flags,
                                    NULL) < 0)
            next++;
        dev = next < count ? next : -1;
        return copy_to_user(arg, &dev, sizeof(dev)) < 0 ? -EFAULT : 0;
    }
    case SNDRV_CTL_IOCTL_PCM_INFO: {
        struct snd_pcm_info info;
        if (copy_from_user(&info, arg, sizeof(info)) < 0)
            return -EFAULT;
        if (info.stream != 0 && info.stream != 1)
            return -EINVAL;
        uint32_t flags = 0;
        const char *name = NULL;
        if (alsa_pcm_device_info(ctx->device, info.device, &flags, &name) < 0)
            return -ENOENT;
        uint32_t need = info.stream == 0 ? A20_AUDIO_PCM_PLAYBACK
                                         : A20_AUDIO_PCM_CAPTURE;
        if (!(flags & need))
            return -ENOENT;
        info.subdevice = 0;
        info.card = ctx->card;
        memset(info.id, 0, sizeof(info.id));
        memset(info.name, 0, sizeof(info.name));
        memset(info.subname, 0, sizeof(info.subname));
        snprintf((char *)info.id, sizeof(info.id), "A20PCM");
        snprintf((char *)info.name, sizeof(info.name), "%s",
                 name ? name : "A20OS Audio");
        snprintf((char *)info.subname, sizeof(info.subname), "A20 PCM");
        info.dev_class = 0;
        info.dev_subclass = 0;
        info.subdevices_count = 1;
        info.subdevices_avail = 1;
        return copy_to_user(arg, &info, sizeof(info)) < 0 ? -EFAULT : 0;
    }
    case SNDRV_CTL_IOCTL_PCM_PREFER_SUBDEVICE: {
        int subdevice;
        if (copy_from_user(&subdevice, arg, sizeof(subdevice)) < 0)
            return -EFAULT;
        /* alsa-lib calls this with -1 ("no preference") before opening the
         * PCM; only a real subdevice beyond the single one we expose is
         * refused. */
        return subdevice < 0 || subdevice == 0 ? 0 : -ENODEV;
    }
    default:
        return -EINVAL;
    }
}

static vfile_ops_t g_alsa_ctl_ops = {
    .read = alsa_pcm_read,
    .write = alsa_pcm_write,
    .ioctl = alsa_control_ioctl,
    .close = alsa_ctl_close,
};

int alsa_pcm_create_file(unsigned card, unsigned device, int playback)
{
    vfile_t *vf = alsa_pcm_create_vfile(card, device, playback);
    if (!vf)
        return -ENOMEM;
    return anonfd_install_vfile(vf, 0);
}

vfile_t *alsa_pcm_create_vfile_for_card(unsigned card, unsigned class_index,
                                        unsigned device, int playback)
{
    alsa_pcm_ctx_t *ctx = kcalloc(1, sizeof(*ctx));
    vfile_t *vf = vfile_alloc();
    if (!ctx || !vf) {
        if (ctx) kfree(ctx);
        if (vf) vfile_free(vf);
        return NULL;
    }
    ctx->card = card;
    ctx->class_index = class_index;
    ctx->device_index = device;
    ctx->device = class_device_get_by_index(DEV_CLASS_AUDIO, class_index);
    uint32_t flags = 0;
    if (!ctx->device ||
        alsa_pcm_device_info(ctx->device, device, &flags, NULL) != 0 ||
        !(flags & (playback ? A20_AUDIO_PCM_PLAYBACK
                            : A20_AUDIO_PCM_CAPTURE))) {
        if (ctx->device)
            class_device_put(ctx->device);
        kfree(ctx);
        vfile_free(vf);
        return NULL;
    }
    ctx->playback = playback;
    ctx->state = SNDRV_PCM_STATE_OPEN;
    ctx->boundary = 1ULL << 62;
    ctx->avail_min = 1;
    mutex_init(&ctx->lock);
    vfile_ref_init(vf, 1);
    vf->flags = playback ? O_WRONLY : O_RDONLY;
    vf->ops = &g_alsa_pcm_ops;
    vf->priv = ctx;
    alsa_pcm_reg_add(ctx);
    return vf;
}

vfile_t *alsa_pcm_create_vfile(unsigned card, unsigned device, int playback)
{
    return alsa_pcm_create_vfile_for_card(card, card, device, playback);
}

int alsa_control_create_file(unsigned card)
{
    vfile_t *vf = alsa_control_create_vfile(card);
    if (!vf)
        return -ENOMEM;
    return anonfd_install_vfile(vf, 0);
}

vfile_t *alsa_control_create_vfile_for_card(unsigned card, unsigned class_index)
{
    alsa_ctl_ctx_t *ctx = kcalloc(1, sizeof(*ctx));
    vfile_t *vf = vfile_alloc();
    if (!ctx || !vf) {
        kfree(ctx);
        if (vf)
            vfile_free(vf);
        return NULL;
    }
    ctx->device = class_device_get_by_index(DEV_CLASS_AUDIO, class_index);
    if (!ctx->device) {
        kfree(ctx);
        vfile_free(vf);
        return NULL;
    }
    ctx->card = card;
    vfile_ref_init(vf, 1);
    vf->flags = O_RDWR;
    vf->ops = &g_alsa_ctl_ops;
    vf->priv = ctx;
    return vf;
}

vfile_t *alsa_control_create_vfile(unsigned card)
{
    return alsa_control_create_vfile_for_card(card, card);
}

/* ---- /dev/snd/timer (ALSA PCM period timer for alsa-lib period_event) ---- */

#define SNDRV_TIMER_CLASS_GLOBAL     1
#define SNDRV_TIMER_CLASS_PCM        3

#define SNDRV_TIMER_PSFLG_AUTO        (1U << 0)
#define SNDRV_TIMER_PSFLG_EARLY_EVENT (1U << 2)

#define SNDRV_TIMER_EVENT_RESOLUTION 0U
#define SNDRV_TIMER_EVENT_TICK       1U
#define SNDRV_TIMER_EVENT_START      2U
#define SNDRV_TIMER_EVENT_STOP       3U
#define SNDRV_TIMER_EVENT_CONTINUE   4U
#define SNDRV_TIMER_EVENT_EARLY      6U

struct snd_timer_id {
    int dev_class;
    int dev_sclass;
    int card;
    int device;
    int subdevice;
};

struct snd_timer_select {
    struct snd_timer_id id;
    unsigned char reserved[32];
};

struct snd_timer_info {
    unsigned int flags;
    int card;
    unsigned char id[64];
    unsigned char name[80];
    uint64_t reserved0;
    uint64_t resolution;
    unsigned char reserved[64];
};

struct snd_timer_params {
    unsigned int flags;
    unsigned int ticks;
    unsigned int queue_size;
    unsigned int reserved0;
    unsigned int filter;
    unsigned char reserved[60];
};

struct snd_timer_status {
    struct snd_timespec tstamp;
    unsigned int resolution;
    unsigned int lost;
    unsigned int overrun;
    unsigned int queue;
    unsigned char reserved[64];
};

struct snd_timer_read {
    unsigned int resolution;
    unsigned int ticks;
};

struct snd_timer_tread {
    int event;
    int pad1;
    struct snd_timespec tstamp;
    unsigned int val;
    unsigned int pad2;
};

_Static_assert(sizeof(struct snd_timer_select) == 0x34, "snd_timer_select size");
_Static_assert(sizeof(struct snd_timer_info) == 0xe8, "snd_timer_info size");
_Static_assert(sizeof(struct snd_timer_params) == 0x50, "snd_timer_params size");
_Static_assert(sizeof(struct snd_timer_status) == 0x60, "snd_timer_status size");
_Static_assert(sizeof(struct snd_timer_read) == 8, "snd_timer_read size");
_Static_assert(sizeof(struct snd_timer_tread) == 32, "snd_timer_tread size");

#define ALSA_TIMER_Q_CAP 64U

typedef struct {
    int selected;
    int tread;
    int running;
    int paused;
    int dev_class;
    unsigned card;
    unsigned device;
    int playback;
    uint32_t flags;
    uint32_t ticks;
    uint32_t filter;
    uint32_t resolution_ns;
    uint32_t overrun;
    uint64_t last_pcm_frames;
    uint64_t paused_pcm_rem_frames;
    int pcm_rebase_pending;
    uint64_t last_ns;
    uint64_t paused_elapsed_ns;
    int last_ns_valid;
    int last_pcm_state;
    int pcm_xrun;
    unsigned q_head;
    unsigned q_tail;
    unsigned q_count;
    struct snd_timer_tread queue[ALSA_TIMER_Q_CAP];
    wait_queue_t waitq;
    mutex_t lock;
} alsa_timer_ctx_t;

static uint64_t alsa_timer_mono_ns(void)
{
    uint64_t now[2];
    timekeeping_get_monotonic(now);
    return now[0] * 1000000000ULL + now[1];
}

static uint64_t alsa_timer_period_ns(const alsa_timer_ctx_t *t)
{
    return (uint64_t)(t->resolution_ns ? t->resolution_ns : 10000000U) *
           (uint64_t)(t->ticks ? t->ticks : 1U);
}

/* Returns: 1 = fresh backend snapshot obtained, 0 = no matching PCM registered,
 * < 0 = PCM registry/stream lock busy (-EAGAIN) or backend query failure. */
static int alsa_timer_snapshot_pcm(const alsa_timer_ctx_t *t,
                                   uint64_t *played_out,
                                   uint64_t *avail_out,
                                   uint64_t *avail_min_out,
                                   uint32_t *period_out,
                                   uint32_t *rate_out,
                                   int *state_out)
{
    int status = 0;
    uint64_t played = 0;
    uint64_t avail = 0;
    uint64_t avail_min = 1;
    uint32_t period = 0;
    uint32_t rate = 48000;
    int state = SNDRV_PCM_STATE_OPEN;

    if (!mutex_trylock(&g_alsa_pcm_reg_lock))
        return -EAGAIN;
    for (unsigned i = 0; i < ALSA_PCM_REG_SLOTS; i++) {
        alsa_pcm_ctx_t *pcm = g_alsa_pcm_reg[i];
        if (!pcm || pcm->card != t->card ||
            pcm->device_index != t->device ||
            pcm->playback != t->playback)
            continue;
        if (mutex_trylock(&pcm->lock)) {
            int begin_rc = alsa_pcm_begin(pcm);
            if (begin_rc == 0) {
                audio_backend_status_t st;
                int qrc = alsa_pcm_snapshot_opts(pcm, &st, 0);
                if (qrc == 0) {
                    avail = alsa_pcm_avail(pcm, &st);
                    played = pcm->played_frames;
                    avail_min = pcm->avail_min ? pcm->avail_min : 1ULL;
                    period = pcm->period_size;
                    rate = pcm->rate ? pcm->rate : 48000U;
                    state = pcm->state;
                    status = 1;
                } else {
                    status = qrc < 0 ? qrc : -EIO;
                }
                alsa_pcm_end(pcm);
            } else {
                status = begin_rc < 0 ? begin_rc : -ENODEV;
            }
            mutex_unlock(&pcm->lock);
        } else {
            status = -EAGAIN;
        }
        break;
    }
    mutex_unlock(&g_alsa_pcm_reg_lock);
    if (status != 1)
        return status;
    if (played_out) *played_out = played;
    if (avail_out) *avail_out = avail;
    if (avail_min_out) *avail_min_out = avail_min;
    if (period_out) *period_out = period;
    if (rate_out) *rate_out = rate;
    if (state_out) *state_out = state;
    return 1;
}

static void alsa_timer_start_baseline_locked(alsa_timer_ctx_t *t)
{
    t->running = 1;
    t->paused = 0;
    t->paused_elapsed_ns = 0;
    t->paused_pcm_rem_frames = 0;
    t->pcm_rebase_pending = 0;
    t->last_ns = alsa_timer_mono_ns();
    t->last_ns_valid = 1;
    if (t->dev_class == SNDRV_TIMER_CLASS_PCM) {
        uint64_t played = 0;
        uint32_t period = 0, rate = 48000;
        int state = SNDRV_PCM_STATE_OPEN;
        if (alsa_timer_snapshot_pcm(t, &played, NULL, NULL,
                                    &period, &rate, &state) == 1) {
            if (period && rate)
                t->resolution_ns = (uint32_t)(((uint64_t)period * 1000000000ULL) / rate);
            t->last_pcm_state = state;
            t->last_pcm_frames = (state == SNDRV_PCM_STATE_RUNNING) ? played : 0;
        } else {
            t->pcm_rebase_pending = 1;
        }
    }
}

static void alsa_timer_now(struct snd_timespec *ts)
{
    uint64_t now[2];
    timekeeping_get_monotonic(now);
    ts->sec = (int64_t)now[0];
    ts->nsec = (int64_t)now[1];
}

static void alsa_timer_enqueue_ex(alsa_timer_ctx_t *t, unsigned int ev,
                                  uint32_t val, int bypass_filter)
{
    if (!bypass_filter && t->filter && ev < 32U && !(t->filter & (1U << ev)))
        return;
    if (t->q_count >= ALSA_TIMER_Q_CAP) {
        t->overrun++;
        return;
    }
    struct snd_timer_tread *slot = &t->queue[t->q_tail];
    memset(slot, 0, sizeof(*slot));
    slot->event = (int)ev;
    alsa_timer_now(&slot->tstamp);
    slot->val = val;
    t->q_tail = (t->q_tail + 1U) % ALSA_TIMER_Q_CAP;
    t->q_count++;
}

static void alsa_timer_enqueue(alsa_timer_ctx_t *t, unsigned int ev,
                               uint32_t val)
{
    alsa_timer_enqueue_ex(t, ev, val, 0);
}

static void alsa_timer_apply_pcm_snapshot_locked(alsa_timer_ctx_t *t,
                                                 uint64_t played,
                                                 uint64_t avail,
                                                 uint64_t avail_min,
                                                 uint32_t period,
                                                 uint32_t rate,
                                                 int state)
{
    t->pcm_xrun = 0;
    if (period && rate)
        t->resolution_ns = (uint32_t)(((uint64_t)period * 1000000000ULL) / rate);
    if (t->pcm_rebase_pending) {
        t->last_pcm_state = state;
        if (state == SNDRV_PCM_STATE_RUNNING) {
            t->last_pcm_frames = (played >= t->paused_pcm_rem_frames)
                                     ? (played - t->paused_pcm_rem_frames) : 0;
        } else {
            t->last_pcm_frames = 0;
        }
        t->paused_pcm_rem_frames = 0;
        t->pcm_rebase_pending = 0;
    }
    if (state == SNDRV_PCM_STATE_RUNNING && period > 0) {
        if (t->last_pcm_state != SNDRV_PCM_STATE_RUNNING ||
            played < t->last_pcm_frames)
            t->last_pcm_frames = played;
        uint32_t step = t->ticks ? t->ticks : 1U;
        uint64_t step_frames = (uint64_t)period * (uint64_t)step;
        uint64_t delta_frames = played - t->last_pcm_frames;
        if (step_frames > 0 && delta_frames >= step_frames && avail >= avail_min) {
            if (t->flags & SNDRV_TIMER_PSFLG_AUTO) {
                uint64_t expirations = delta_frames / step_frames;
                t->last_pcm_frames += expirations * step_frames;
                uint64_t total_ticks = expirations > (UINT32_MAX / step)
                                           ? UINT32_MAX : expirations * (uint64_t)step;
                alsa_timer_enqueue(t, SNDRV_TIMER_EVENT_TICK, (uint32_t)total_ticks);
            } else {
                t->last_pcm_frames += step_frames;
                alsa_timer_enqueue(t, SNDRV_TIMER_EVENT_TICK, step);
                t->running = 0;
            }
        }
    } else if (state == SNDRV_PCM_STATE_XRUN) {
        t->pcm_xrun = 1;
        if (t->last_pcm_state != SNDRV_PCM_STATE_XRUN) {
            alsa_timer_enqueue(t, SNDRV_TIMER_EVENT_STOP, 0);
            if (t->q_count == 0)
                alsa_timer_enqueue(t, SNDRV_TIMER_EVENT_TICK, 1);
        }
    } else if (state == SNDRV_PCM_STATE_PREPARED) {
        t->last_pcm_frames = 0;
    }
    t->last_pcm_state = state;
}

static void alsa_timer_sync_locked(alsa_timer_ctx_t *t)
{
    if (!t->selected || !t->running)
        return;
    t->pcm_xrun = 0;
    if (t->dev_class == SNDRV_TIMER_CLASS_PCM) {
        uint64_t played = 0;
        uint64_t avail = 0;
        uint64_t avail_min = 1;
        uint32_t period = 0;
        uint32_t rate = 48000;
        int state = SNDRV_PCM_STATE_OPEN;

        if (alsa_timer_snapshot_pcm(t, &played, &avail, &avail_min,
                                    &period, &rate, &state) != 1)
            return;
        alsa_timer_apply_pcm_snapshot_locked(t, played, avail, avail_min,
                                             period, rate, state);
        return;
    }

    /* Global timer: tick off monotonic clock from the START/CONTINUE baseline.
     * Report elapsed base ticks (each resolution_ns) consistently for both
     * periodic AUTO and one-shot modes. */
    uint64_t now_ns = alsa_timer_mono_ns();
    uint32_t step = t->ticks ? t->ticks : 1U;
    uint64_t period_ns = alsa_timer_period_ns(t);
    if (!t->last_ns_valid) {
        t->last_ns = now_ns;
        t->last_ns_valid = 1;
    } else if (now_ns >= t->last_ns && period_ns > 0 &&
               (now_ns - t->last_ns) >= period_ns) {
        uint64_t periods = (now_ns - t->last_ns) / period_ns;
        if (t->flags & SNDRV_TIMER_PSFLG_AUTO) {
            t->last_ns += periods * period_ns;
            uint64_t total_ticks = periods > (UINT32_MAX / step)
                                       ? UINT32_MAX : periods * (uint64_t)step;
            alsa_timer_enqueue(t, SNDRV_TIMER_EVENT_TICK, (uint32_t)total_ticks);
        } else {
            t->last_ns += period_ns;
            alsa_timer_enqueue(t, SNDRV_TIMER_EVENT_TICK, step);
            t->running = 0;
        }
    }
}

static int alsa_timer_read(vfile_t *vf, char *buf, size_t count)
{
    alsa_timer_ctx_t *t = vf ? vf->priv : NULL;
    if (!t || !buf)
        return -EBADF;
    mutex_lock(&t->lock);
    for (;;) {
        size_t unit = t->tread ? sizeof(struct snd_timer_tread)
                               : sizeof(struct snd_timer_read);
        if (count < unit) {
            mutex_unlock(&t->lock);
            return -EINVAL;
        }
        alsa_timer_sync_locked(t);
        if (t->q_count > 0) {
            size_t done = 0;
            while (done + unit <= count && t->q_count > 0) {
                struct snd_timer_tread ev = t->queue[t->q_head];
                t->q_head = (t->q_head + 1U) % ALSA_TIMER_Q_CAP;
                t->q_count--;
                if (t->tread) {
                    memcpy(buf + done, &ev, sizeof(ev));
                } else {
                    struct snd_timer_read r = {
                        .resolution = t->resolution_ns,
                        .ticks = (ev.event == SNDRV_TIMER_EVENT_EARLY)
                                     ? 0U : (ev.val ? ev.val : 1U),
                    };
                    memcpy(buf + done, &r, sizeof(r));
                }
                done += unit;
            }
            mutex_unlock(&t->lock);
            return (int)done;
        }
        if (vf->flags & O_NONBLOCK) {
            mutex_unlock(&t->lock);
            return -EAGAIN;
        }
        if (!t->running) {
            /* Prepare and link on t->waitq while holding t->lock (after
             * checking q_count == 0 && !running) so we never call blocking
             * mutex_lock() while a park token is active, and any concurrent
             * START/CONTINUE/EARLY_EVENT under t->lock is guaranteed to see
             * this waiter before waking t->waitq. */
            proc_wait_token_t token = proc_park_prepare(PROC_WAIT_INTERRUPTIBLE, 0);
            if (!token.task) {
                mutex_unlock(&t->lock);
                return -ENOMEM;
            }
            wait_queue_entry_t entry = {0};
            bool linked = wait_queue_link(&t->waitq, &entry, token, 0);
            mutex_unlock(&t->lock);
            proc_wake_reason_t reason;
            if (linked)
                reason = proc_park_commit(token);
            else {
                (void)proc_park_cancel(token);
                reason = PROC_WAKE_CANCEL;
            }
            wait_queue_unlink(&t->waitq, &entry);
            proc_park_finish(token);
            if (proc_wake_reason_is_task_interrupt(reason))
                return -ERESTARTSYS;
            mutex_lock(&t->lock);
            continue;
        }
        mutex_unlock(&t->lock);
        int w = alsa_pcm_wait_tick();
        if (w < 0)
            return w;
        mutex_lock(&t->lock);
    }
}

static int alsa_timer_poll(vfile_t *vf, short events)
{
    alsa_timer_ctx_t *t = vf ? vf->priv : NULL;
    if (!t)
        return POLLERR;
    if (!mutex_trylock(&t->lock))
        return 0;
    alsa_timer_sync_locked(t);
    int ready = 0;
    if (t->pcm_xrun)
        ready |= POLLERR | (events & POLLIN);
    else if ((events & POLLIN) && t->q_count > 0)
        ready |= POLLIN;
    mutex_unlock(&t->lock);
    return ready;
}

static int alsa_timer_ioctl(vfile_t *vf, unsigned long req, void *arg)
{
    alsa_timer_ctx_t *t = vf ? vf->priv : NULL;
    if (!t)
        return -EBADF;
    mutex_lock(&t->lock);
    int ret = 0;
    switch (req) {
    case SNDRV_TIMER_IOCTL_PVERSION: {
        int ver = SNDRV_TIMER_VERSION;
        ret = copy_to_user(arg, &ver, sizeof(ver)) < 0 ? -EFAULT : 0;
        break;
    }
    case SNDRV_TIMER_IOCTL_TREAD_OLD:
    case SNDRV_TIMER_IOCTL_TREAD64: {
        int tread = 0;
        if (copy_from_user(&tread, arg, sizeof(tread)) < 0) {
            ret = -EFAULT;
            break;
        }
        t->tread = tread ? 1 : 0;
        break;
    }
    case SNDRV_TIMER_IOCTL_SELECT: {
        struct snd_timer_select sel;
        if (copy_from_user(&sel, arg, sizeof(sel)) < 0) {
            ret = -EFAULT;
            break;
        }
        if (sel.id.dev_class != SNDRV_TIMER_CLASS_PCM &&
            sel.id.dev_class != SNDRV_TIMER_CLASS_GLOBAL) {
            ret = -ENODEV;
            break;
        }
        t->selected = 1;
        t->dev_class = sel.id.dev_class;
        t->card = sel.id.card >= 0 ? (unsigned)sel.id.card : 0U;
        t->device = sel.id.device >= 0 ? (unsigned)sel.id.device : 0U;
        t->playback = (sel.id.subdevice & 1) == 0;
        t->resolution_ns = 10000000U;
        t->last_pcm_frames = 0;
        t->paused_pcm_rem_frames = 0;
        t->pcm_rebase_pending = 0;
        t->last_pcm_state = SNDRV_PCM_STATE_OPEN;
        t->q_head = t->q_tail = t->q_count = 0;
        break;
    }
    case SNDRV_TIMER_IOCTL_INFO: {
        if (!t->selected) {
            ret = -EBADFD;
            break;
        }
        struct snd_timer_info info;
        memset(&info, 0, sizeof(info));
        info.card = (int)t->card;
        memcpy(info.id, "A20PCM", 6);
        memcpy(info.name, "A20OS PCM Timer", 15);
        info.resolution = t->resolution_ns ? t->resolution_ns : 10000000U;
        ret = copy_to_user(arg, &info, sizeof(info)) < 0 ? -EFAULT : 0;
        break;
    }
    case SNDRV_TIMER_IOCTL_PARAMS: {
        if (!t->selected) {
            ret = -EBADFD;
            break;
        }
        struct snd_timer_params p;
        if (copy_from_user(&p, arg, sizeof(p)) < 0) {
            ret = -EFAULT;
            break;
        }
        if (p.ticks == 0)
            p.ticks = 1;
        t->flags = p.flags;
        t->ticks = p.ticks;
        t->filter = p.filter ? p.filter : (1U << SNDRV_TIMER_EVENT_TICK);
        t->q_head = t->q_tail = t->q_count = 0;
        if (p.flags & SNDRV_TIMER_PSFLG_EARLY_EVENT) {
            /* Explicitly requested early notification bypasses the default
             * tick-only filter (matching Linux snd_timer_user_params()). */
            alsa_timer_enqueue_ex(t, SNDRV_TIMER_EVENT_EARLY, 0, 1);
            wait_queue_wake_all(&t->waitq, 0, PROC_WAKE_EVENT);
        }
        /* SNDRV_TIMER_PSFLG_AUTO configures periodic auto-reload mode rather
         * than starting the timer during PARAMS; START/CONTINUE arms it. */
        ret = copy_to_user(arg, &p, sizeof(p)) < 0 ? -EFAULT : 0;
        break;
    }
    case SNDRV_TIMER_IOCTL_STATUS:
    case SNDRV_TIMER_IOCTL_STATUS_OLD: {
        if (!t->selected) {
            ret = -EBADFD;
            break;
        }
        alsa_timer_sync_locked(t);
        struct snd_timer_status st;
        memset(&st, 0, sizeof(st));
        alsa_timer_now(&st.tstamp);
        st.resolution = t->resolution_ns ? t->resolution_ns : 10000000U;
        st.overrun = t->overrun;
        st.queue = t->q_count;
        ret = copy_to_user(arg, &st, sizeof(st)) < 0 ? -EFAULT : 0;
        break;
    }
    case SNDRV_TIMER_IOCTL_START:
    case SNDRV_TIMER_IOCTL_START_OLD:
        if (!t->selected) {
            ret = -EBADFD;
            break;
        }
        alsa_timer_start_baseline_locked(t);
        wait_queue_wake_all(&t->waitq, 0, PROC_WAKE_EVENT);
        break;
    case SNDRV_TIMER_IOCTL_CONTINUE:
    case SNDRV_TIMER_IOCTL_CONTINUE_OLD:
        if (!t->selected) {
            ret = -EBADFD;
            break;
        }
        if (t->paused) {
            uint64_t now = alsa_timer_mono_ns();
            t->last_ns = now >= t->paused_elapsed_ns ? (now - t->paused_elapsed_ns) : 0;
            t->last_ns_valid = 1;
            if (t->dev_class == SNDRV_TIMER_CLASS_PCM) {
                uint64_t played = 0;
                uint32_t period = 0, rate = 48000;
                int state = SNDRV_PCM_STATE_OPEN;
                int snap = alsa_timer_snapshot_pcm(t, &played, NULL, NULL,
                                                   &period, &rate, &state);
                if (snap == 1) {
                    if (period && rate)
                        t->resolution_ns = (uint32_t)(((uint64_t)period * 1000000000ULL) / rate);
                    t->last_pcm_state = state;
                    t->last_pcm_frames = (played >= t->paused_pcm_rem_frames)
                                             ? (played - t->paused_pcm_rem_frames) : 0;
                    t->paused_pcm_rem_frames = 0;
                    t->pcm_rebase_pending = 0;
                } else {
                    /* PCM lock contended or stream not yet registered: keep
                     * paused_pcm_rem_frames intact and defer rebase to the
                     * first uncontended sync so paused frames are never charged. */
                    t->pcm_rebase_pending = 1;
                }
            } else {
                t->paused_pcm_rem_frames = 0;
                t->pcm_rebase_pending = 0;
            }
            t->paused = 0;
            t->paused_elapsed_ns = 0;
            t->running = 1;
        } else {
            alsa_timer_start_baseline_locked(t);
        }
        wait_queue_wake_all(&t->waitq, 0, PROC_WAKE_EVENT);
        break;
    case SNDRV_TIMER_IOCTL_PAUSE:
        if (!t->selected) {
            ret = -EBADFD;
            break;
        }
        if (t->running) {
            if (t->dev_class == SNDRV_TIMER_CLASS_PCM) {
                /* Use one coherent PCM snapshot for both completed-expiration
                 * accounting and sub-step remainder capture so transient
                 * backend contention can never discard completed ticks. */
                uint64_t played = 0, avail = 0, avail_min = 1;
                uint32_t period = 0, rate = 48000;
                int state = SNDRV_PCM_STATE_OPEN;
                int snap = alsa_timer_snapshot_pcm(t, &played, &avail,
                                                   &avail_min, &period,
                                                   &rate, &state);
                if (snap < 0) {
                    ret = snap;
                    break;
                }
                if (snap == 1) {
                    alsa_timer_apply_pcm_snapshot_locked(t, played, avail,
                                                         avail_min, period,
                                                         rate, state);
                    if (!t->running)
                        break;
                    uint64_t rem = 0;
                    if (state == SNDRV_PCM_STATE_RUNNING && period > 0 &&
                        played >= t->last_pcm_frames) {
                        uint32_t step = t->ticks ? t->ticks : 1U;
                        uint64_t step_frames = (uint64_t)period * (uint64_t)step;
                        rem = played - t->last_pcm_frames;
                        if (step_frames && rem >= step_frames)
                            rem %= step_frames;
                    }
                    t->paused_pcm_rem_frames = rem;
                } else {
                    t->paused_pcm_rem_frames = 0;
                }
            } else {
                alsa_timer_sync_locked(t);
                if (!t->running)
                    break;
            }
            uint64_t now = alsa_timer_mono_ns();
            uint64_t period_ns = alsa_timer_period_ns(t);
            uint64_t elapsed = (t->last_ns_valid && now > t->last_ns)
                                   ? (now - t->last_ns) : 0;
            if (period_ns && elapsed >= period_ns)
                elapsed %= period_ns;
            t->paused_elapsed_ns = elapsed;
            t->running = 0;
            t->paused = 1;
        }
        break;
    case SNDRV_TIMER_IOCTL_STOP:
    case SNDRV_TIMER_IOCTL_STOP_OLD:
        if (!t->selected) {
            ret = -EBADFD;
            break;
        }
        t->running = 0;
        t->paused = 0;
        t->paused_elapsed_ns = 0;
        t->paused_pcm_rem_frames = 0;
        t->pcm_rebase_pending = 0;
        t->last_pcm_frames = 0;
        t->last_ns = 0;
        t->last_ns_valid = 0;
        break;
    default:
        ret = -EINVAL;
        break;
    }
    mutex_unlock(&t->lock);
    return ret;
}

static int alsa_timer_close(vfile_t *vf)
{
    alsa_timer_ctx_t *t = vf ? vf->priv : NULL;
    if (t) {
        kfree(t);
        vf->priv = NULL;
    }
    return 0;
}

static vfile_ops_t g_alsa_timer_ops = {
    .read = alsa_timer_read,
    .ioctl = alsa_timer_ioctl,
    .close = alsa_timer_close,
    .poll = alsa_timer_poll,
};

vfile_t *alsa_timer_create_vfile(void)
{
    alsa_timer_ctx_t *t = kcalloc(1, sizeof(*t));
    vfile_t *vf = vfile_alloc();
    if (!t || !vf) {
        if (t) kfree(t);
        if (vf) vfile_free(vf);
        return NULL;
    }
    t->ticks = 1;
    t->filter = 1U << SNDRV_TIMER_EVENT_TICK;
    t->resolution_ns = 10000000U;
    t->last_pcm_state = SNDRV_PCM_STATE_OPEN;
    wait_queue_init(&t->waitq);
    mutex_init(&t->lock);
    vfile_ref_init(vf, 1);
    vf->flags = O_RDONLY;
    vf->ops = &g_alsa_timer_ops;
    vf->priv = t;
    return vf;
}
