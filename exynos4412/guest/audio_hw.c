/*
 * MiniDroid (galaxys3): primary audio HAL for the emulated Galaxy S3.
 *
 * The S3's WM1811 codec is not emulated; the board has a QEMU "usb-audio"
 * device instead, which the stock kernel's snd-usb-audio driver exposes as
 * ALSA card 0, device 0, playback only, 48 kHz / stereo / 16 bit.  Samsung's
 * audio.primary.smdk4x12.so drives WM1811 mixer paths at 44.1 kHz and gets
 * no sound out of it, so s3-firmware.py installs this module in its place.
 *
 *  - Output: 48 kHz stereo S16_LE written to /dev/snd/pcmC0D0p with plain
 *    ALSA ioctls; AudioFlinger resamples and applies volume.  If the card is
 *    missing the stream still consumes data in real time, so audio timing
 *    (and everything that waits on it) behaves normally.
 *  - Input: the USB audio device has no microphone; reads return silence
 *    at the requested rate.
 *
 * The Android 4.1 HAL structures are declared here explicitly: the layout
 * (14-slot audio_stream, 96-byte audio_stream_out, 16 device slots after
 * hw_device_t) was taken from the firmware's own 4.1 audio HALs, which
 * differs from later libhardware headers.
 *
 * Built with the NDK for android-16 (scripts/build-guest-tools.sh).
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <sound/asound.h>
#include <android/log.h>

#define TAG "minidroid-audio"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

#define PCM_DEVICE      "/dev/snd/pcmC0D0p"
#define OUT_RATE        48000
#define OUT_CHANNELS    2
#define PERIOD_FRAMES   1024
#define PERIOD_COUNT    4
#define FRAME_BYTES     (OUT_CHANNELS * 2)

/* --- Android 4.1 HAL ABI --------------------------------------------------- */

#define MAKE_TAG(a, b, c, d) (((a) << 24) | ((b) << 16) | ((c) << 8) | (d))
#define HARDWARE_MODULE_TAG MAKE_TAG('H', 'W', 'M', 'T')
#define HARDWARE_DEVICE_TAG MAKE_TAG('H', 'W', 'D', 'T')
#define AUDIO_HARDWARE_INTERFACE "audio_hw_if"
#define AUDIO_DEVICE_API_VERSION_1_0 0x0100

#define AUDIO_FORMAT_PCM_16_BIT     1
#define AUDIO_CHANNEL_OUT_STEREO    0x3
#define AUDIO_CHANNEL_IN_MONO       0x10
#define AUDIO_CHANNEL_IN_STEREO     0xc

struct hw_module_t;
struct hw_device_t;

struct hw_module_methods_t {
    int (*open)(const struct hw_module_t *module, const char *id,
                struct hw_device_t **device);
};

struct hw_module_t {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char *id;
    const char *name;
    const char *author;
    struct hw_module_methods_t *methods;
    void *dso;
    uint32_t reserved[32 - 7];
};

struct hw_device_t {
    uint32_t tag;
    uint32_t version;
    struct hw_module_t *module;
    uint32_t reserved[12];
    int (*close)(struct hw_device_t *device);
};

typedef void *fn;   /* slots the 4.1 framework never calls (left NULL) */

struct audio_config {
    uint32_t sample_rate;
    uint32_t channel_mask;
    int format;
};

struct audio_stream {
    uint32_t (*get_sample_rate)(const struct audio_stream *s);
    int (*set_sample_rate)(struct audio_stream *s, uint32_t rate);
    size_t (*get_buffer_size)(const struct audio_stream *s);
    uint32_t (*get_channels)(const struct audio_stream *s);
    int (*get_format)(const struct audio_stream *s);
    int (*set_format)(struct audio_stream *s, int format);
    int (*standby)(struct audio_stream *s);
    int (*dump)(const struct audio_stream *s, int fd);
    fn get_device;
    fn set_device;
    int (*set_parameters)(struct audio_stream *s, const char *kv);
    char *(*get_parameters)(const struct audio_stream *s, const char *keys);
    int (*add_audio_effect)(const struct audio_stream *s, void *effect);
    int (*remove_audio_effect)(const struct audio_stream *s, void *effect);
};

struct audio_stream_out {
    struct audio_stream common;
    uint32_t (*get_latency)(const struct audio_stream_out *s);
    int (*set_volume)(struct audio_stream_out *s, float l, float r);
    ssize_t (*write)(struct audio_stream_out *s, const void *buf, size_t bytes);
    int (*get_render_position)(const struct audio_stream_out *s, uint32_t *frames);
    fn reserved1[4];
    int (*get_next_write_timestamp)(const struct audio_stream_out *s, int64_t *ts);
    fn reserved2;
};

struct audio_stream_in {
    struct audio_stream common;
    int (*set_gain)(struct audio_stream_in *s, float gain);
    ssize_t (*read)(struct audio_stream_in *s, void *buf, size_t bytes);
    uint32_t (*get_input_frames_lost)(struct audio_stream_in *s);
};

struct audio_hw_device {
    struct hw_device_t common;
    uint32_t (*get_supported_devices)(const struct audio_hw_device *d);
    int (*init_check)(const struct audio_hw_device *d);
    int (*set_voice_volume)(struct audio_hw_device *d, float v);
    int (*set_master_volume)(struct audio_hw_device *d, float v);
    int (*get_master_volume)(struct audio_hw_device *d, float *v);
    int (*set_mode)(struct audio_hw_device *d, int mode);
    int (*set_mic_mute)(struct audio_hw_device *d, bool state);
    int (*get_mic_mute)(const struct audio_hw_device *d, bool *state);
    int (*set_parameters)(struct audio_hw_device *d, const char *kv);
    char *(*get_parameters)(const struct audio_hw_device *d, const char *keys);
    size_t (*get_input_buffer_size)(const struct audio_hw_device *d,
                                    const struct audio_config *config);
    int (*open_output_stream)(struct audio_hw_device *d, int handle,
                              uint32_t devices, uint32_t flags,
                              struct audio_config *config,
                              struct audio_stream_out **out);
    void (*close_output_stream)(struct audio_hw_device *d, struct audio_stream_out *out);
    int (*open_input_stream)(struct audio_hw_device *d, int handle,
                             uint32_t devices, struct audio_config *config,
                             struct audio_stream_in **in);
    void (*close_input_stream)(struct audio_hw_device *d, struct audio_stream_in *in);
    int (*dump)(const struct audio_hw_device *d, int fd);
};

/* --- time ------------------------------------------------------------------ */

static int64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* sleep until 'frames' at 'rate' have passed since *start (real-time pacing) */
static void pace(int64_t *start, uint64_t *done, size_t frames, uint32_t rate)
{
    int64_t now = now_us(), due;

    if (*start == 0 || now - *start > 1000000 + (int64_t)(*done * 1000000 / rate)) {
        *start = now;           /* first call, or after a long pause */
        *done = 0;
    }
    *done += frames;
    due = *start + (int64_t)(*done * 1000000 / rate);
    if (due > now) {
        usleep(due - now);
    }
}

/* --- ALSA playback --------------------------------------------------------- */

static struct snd_mask *param_mask(struct snd_pcm_hw_params *p, int n)
{
    return &p->masks[n - SNDRV_PCM_HW_PARAM_FIRST_MASK];
}

static struct snd_interval *param_interval(struct snd_pcm_hw_params *p, int n)
{
    return &p->intervals[n - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

static void param_set_mask(struct snd_pcm_hw_params *p, int n, unsigned bit)
{
    struct snd_mask *m = param_mask(p, n);
    memset(m->bits, 0, sizeof(m->bits));
    m->bits[bit >> 5] |= 1u << (bit & 31);
}

static void param_set_int(struct snd_pcm_hw_params *p, int n, unsigned val)
{
    struct snd_interval *i = param_interval(p, n);
    i->min = i->max = val;
    i->integer = 1;
}

static void param_init(struct snd_pcm_hw_params *p)
{
    memset(p, 0, sizeof(*p));
    for (int n = SNDRV_PCM_HW_PARAM_FIRST_MASK; n <= SNDRV_PCM_HW_PARAM_LAST_MASK; n++) {
        memset(param_mask(p, n)->bits, 0xff, sizeof(param_mask(p, n)->bits));
    }
    for (int n = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; n <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; n++) {
        struct snd_interval *i = param_interval(p, n);
        i->min = 0;
        i->max = ~0u;
    }
    p->rmask = ~0u;
    p->info = ~0u;
}

static int pcm_open_playback(void)
{
    struct snd_pcm_hw_params hw;
    struct snd_pcm_sw_params sw;
    int fd = open(PCM_DEVICE, O_RDWR);

    if (fd < 0) {
        return -1;
    }
    param_init(&hw);
    param_set_mask(&hw, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    param_set_mask(&hw, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
    param_set_mask(&hw, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
    param_set_int(&hw, SNDRV_PCM_HW_PARAM_SAMPLE_BITS, 16);
    param_set_int(&hw, SNDRV_PCM_HW_PARAM_FRAME_BITS, 16 * OUT_CHANNELS);
    param_set_int(&hw, SNDRV_PCM_HW_PARAM_CHANNELS, OUT_CHANNELS);
    param_set_int(&hw, SNDRV_PCM_HW_PARAM_RATE, OUT_RATE);
    param_set_int(&hw, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, PERIOD_FRAMES);
    param_set_int(&hw, SNDRV_PCM_HW_PARAM_PERIODS, PERIOD_COUNT);
    if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw) < 0) {
        LOGW("HW_PARAMS on " PCM_DEVICE ": %s", strerror(errno));
        close(fd);
        return -1;
    }
    memset(&sw, 0, sizeof(sw));
    sw.tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
    sw.period_step = 1;
    sw.avail_min = PERIOD_FRAMES;
    sw.start_threshold = PERIOD_FRAMES * 2;
    sw.stop_threshold = PERIOD_FRAMES * PERIOD_COUNT;
    sw.xfer_align = PERIOD_FRAMES / 2;
    sw.silence_size = 0;
    sw.silence_threshold = 0;
    sw.boundary = PERIOD_FRAMES * PERIOD_COUNT;
    while (sw.boundary * 2 <= 0x7fffffffu - PERIOD_FRAMES * PERIOD_COUNT) {
        sw.boundary *= 2;
    }
    if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) < 0) {
        LOGW("SW_PARAMS: %s", strerror(errno));
    }
    if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) {
        LOGW("PREPARE: %s", strerror(errno));
        close(fd);
        return -1;
    }
    LOGI("opened " PCM_DEVICE " (%d Hz, %d ch, %d x %d frames)",
         OUT_RATE, OUT_CHANNELS, PERIOD_COUNT, PERIOD_FRAMES);
    return fd;
}

/* --- output stream --------------------------------------------------------- */

struct out_stream {
    struct audio_stream_out stream;
    pthread_mutex_t lock;
    int fd;                 /* PCM, -1 in standby */
    int64_t start_us;       /* pacing when no PCM */
    uint64_t done;
    uint32_t written;       /* frames, for get_render_position */
    int64_t retry_us;       /* next PCM open attempt after a failure */
};

static uint32_t out_get_sample_rate(const struct audio_stream *s) { (void)s; return OUT_RATE; }
static int out_set_sample_rate(struct audio_stream *s, uint32_t r) { (void)s; (void)r; return -ENOSYS; }
static size_t out_get_buffer_size(const struct audio_stream *s) { (void)s; return PERIOD_FRAMES * FRAME_BYTES; }
static uint32_t out_get_channels(const struct audio_stream *s) { (void)s; return AUDIO_CHANNEL_OUT_STEREO; }
static int out_get_format(const struct audio_stream *s) { (void)s; return AUDIO_FORMAT_PCM_16_BIT; }
static int out_set_format(struct audio_stream *s, int f) { (void)s; (void)f; return -ENOSYS; }
static int stream_dump(const struct audio_stream *s, int fd) { (void)s; (void)fd; return 0; }
static int stream_set_parameters(struct audio_stream *s, const char *kv) { (void)s; (void)kv; return 0; }
static char *stream_get_parameters(const struct audio_stream *s, const char *k) { (void)s; (void)k; return strdup(""); }
static int stream_add_effect(const struct audio_stream *s, void *e) { (void)s; (void)e; return 0; }
static int stream_remove_effect(const struct audio_stream *s, void *e) { (void)s; (void)e; return 0; }

static int out_standby(struct audio_stream *s)
{
    struct out_stream *out = (struct out_stream *)s;

    pthread_mutex_lock(&out->lock);
    if (out->fd >= 0) {
        close(out->fd);
        out->fd = -1;
    }
    out->start_us = 0;
    pthread_mutex_unlock(&out->lock);
    return 0;
}

static uint32_t out_get_latency(const struct audio_stream_out *s)
{
    (void)s;
    return PERIOD_FRAMES * PERIOD_COUNT * 1000 / OUT_RATE;
}

static int out_set_volume(struct audio_stream_out *s, float l, float r)
{
    (void)s; (void)l; (void)r;
    return -ENOSYS;         /* AudioFlinger applies volume in software */
}

static ssize_t out_write(struct audio_stream_out *s, const void *buf, size_t bytes)
{
    struct out_stream *out = (struct out_stream *)s;
    size_t frames = bytes / FRAME_BYTES;

    pthread_mutex_lock(&out->lock);
    if (out->fd < 0 && now_us() >= out->retry_us) {
        out->fd = pcm_open_playback();
        if (out->fd < 0) {
            out->retry_us = now_us() + 5000000;
        }
    }
    if (out->fd >= 0) {
        struct snd_xferi x = { 0, (void *)buf, frames };
        int tries = 0;
        while (ioctl(out->fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x) < 0) {
            if (errno == EPIPE && tries++ < 2) {
                ioctl(out->fd, SNDRV_PCM_IOCTL_PREPARE);    /* underrun */
                continue;
            }
            LOGW("write: %s; continuing without the card", strerror(errno));
            close(out->fd);
            out->fd = -1;
            out->retry_us = now_us() + 5000000;
            break;
        }
    }
    if (out->fd < 0) {
        pace(&out->start_us, &out->done, frames, OUT_RATE);
    }
    out->written += frames;
    pthread_mutex_unlock(&out->lock);
    return bytes;
}

static int out_get_render_position(const struct audio_stream_out *s, uint32_t *frames)
{
    (void)s; (void)frames;
    return -EINVAL;
}

static int out_get_next_write_timestamp(const struct audio_stream_out *s, int64_t *ts)
{
    (void)s; (void)ts;
    return -EINVAL;
}

/* --- input stream (silence) ------------------------------------------------ */

struct in_stream {
    struct audio_stream_in stream;
    uint32_t rate;
    uint32_t channels;      /* channel mask */
    int64_t start_us;
    uint64_t done;
};

static int in_channel_count(uint32_t mask) { return mask == AUDIO_CHANNEL_IN_STEREO ? 2 : 1; }
static uint32_t in_get_sample_rate(const struct audio_stream *s) { return ((const struct in_stream *)s)->rate; }
static int in_set_sample_rate(struct audio_stream *s, uint32_t r) { (void)s; (void)r; return 0; }
static size_t in_buffer_bytes(uint32_t rate, int channels) { return (rate / 50) * channels * 2; } /* 20 ms */
static size_t in_get_buffer_size(const struct audio_stream *s)
{
    const struct in_stream *in = (const struct in_stream *)s;
    return in_buffer_bytes(in->rate, in_channel_count(in->channels));
}
static uint32_t in_get_channels(const struct audio_stream *s) { return ((const struct in_stream *)s)->channels; }
static int in_get_format(const struct audio_stream *s) { (void)s; return AUDIO_FORMAT_PCM_16_BIT; }
static int in_set_format(struct audio_stream *s, int f) { (void)s; (void)f; return 0; }
static int in_standby(struct audio_stream *s) { ((struct in_stream *)s)->start_us = 0; return 0; }
static int in_set_gain(struct audio_stream_in *s, float g) { (void)s; (void)g; return 0; }
static uint32_t in_get_input_frames_lost(struct audio_stream_in *s) { (void)s; return 0; }

static ssize_t in_read(struct audio_stream_in *s, void *buf, size_t bytes)
{
    struct in_stream *in = (struct in_stream *)s;

    memset(buf, 0, bytes);
    pace(&in->start_us, &in->done, bytes / (in_channel_count(in->channels) * 2), in->rate);
    return bytes;
}

/* --- device ---------------------------------------------------------------- */

struct mini_device {
    struct audio_hw_device device;
    bool mic_mute;
};

static uint32_t adev_get_supported_devices(const struct audio_hw_device *d)
{
    (void)d;
    return 0xffffffffu;
}
static int adev_init_check(const struct audio_hw_device *d) { (void)d; return 0; }
static int adev_set_voice_volume(struct audio_hw_device *d, float v) { (void)d; (void)v; return 0; }
static int adev_set_master_volume(struct audio_hw_device *d, float v) { (void)d; (void)v; return -ENOSYS; }
static int adev_get_master_volume(struct audio_hw_device *d, float *v) { (void)d; (void)v; return -ENOSYS; }
static int adev_set_mode(struct audio_hw_device *d, int mode) { (void)d; (void)mode; return 0; }
static int adev_set_mic_mute(struct audio_hw_device *d, bool m) { ((struct mini_device *)d)->mic_mute = m; return 0; }
static int adev_get_mic_mute(const struct audio_hw_device *d, bool *m) { *m = ((const struct mini_device *)d)->mic_mute; return 0; }
static int adev_set_parameters(struct audio_hw_device *d, const char *kv) { (void)d; (void)kv; return 0; }
static char *adev_get_parameters(const struct audio_hw_device *d, const char *k) { (void)d; (void)k; return strdup(""); }
static int adev_dump(const struct audio_hw_device *d, int fd) { (void)d; (void)fd; return 0; }

static size_t adev_get_input_buffer_size(const struct audio_hw_device *d,
                                         const struct audio_config *c)
{
    (void)d;
    if (c->format != AUDIO_FORMAT_PCM_16_BIT ||
        (c->channel_mask != AUDIO_CHANNEL_IN_MONO &&
         c->channel_mask != AUDIO_CHANNEL_IN_STEREO)) {
        return 0;
    }
    return in_buffer_bytes(c->sample_rate, in_channel_count(c->channel_mask));
}

static int adev_open_output_stream(struct audio_hw_device *d, int handle,
                                   uint32_t devices, uint32_t flags,
                                   struct audio_config *config,
                                   struct audio_stream_out **stream_out)
{
    struct out_stream *out = calloc(1, sizeof(*out));

    (void)d; (void)handle; (void)flags;
    if (!out) {
        return -ENOMEM;
    }
    out->stream.common.get_sample_rate = out_get_sample_rate;
    out->stream.common.set_sample_rate = out_set_sample_rate;
    out->stream.common.get_buffer_size = out_get_buffer_size;
    out->stream.common.get_channels = out_get_channels;
    out->stream.common.get_format = out_get_format;
    out->stream.common.set_format = out_set_format;
    out->stream.common.standby = out_standby;
    out->stream.common.dump = stream_dump;
    out->stream.common.set_parameters = stream_set_parameters;
    out->stream.common.get_parameters = stream_get_parameters;
    out->stream.common.add_audio_effect = stream_add_effect;
    out->stream.common.remove_audio_effect = stream_remove_effect;
    out->stream.get_latency = out_get_latency;
    out->stream.set_volume = out_set_volume;
    out->stream.write = out_write;
    out->stream.get_render_position = out_get_render_position;
    out->stream.get_next_write_timestamp = out_get_next_write_timestamp;
    pthread_mutex_init(&out->lock, NULL);
    out->fd = -1;

    config->format = AUDIO_FORMAT_PCM_16_BIT;
    config->channel_mask = AUDIO_CHANNEL_OUT_STEREO;
    config->sample_rate = OUT_RATE;
    *stream_out = &out->stream;
    LOGI("output stream opened (devices %#x)", devices);
    return 0;
}

static void adev_close_output_stream(struct audio_hw_device *d, struct audio_stream_out *s)
{
    (void)d;
    out_standby(&s->common);
    pthread_mutex_destroy(&((struct out_stream *)s)->lock);
    free(s);
}

static int adev_open_input_stream(struct audio_hw_device *d, int handle,
                                  uint32_t devices, struct audio_config *config,
                                  struct audio_stream_in **stream_in)
{
    struct in_stream *in;

    (void)d; (void)handle; (void)devices;
    if (config->format != AUDIO_FORMAT_PCM_16_BIT) {
        config->format = AUDIO_FORMAT_PCM_16_BIT;
        return -EINVAL;
    }
    if (config->channel_mask != AUDIO_CHANNEL_IN_MONO &&
        config->channel_mask != AUDIO_CHANNEL_IN_STEREO) {
        config->channel_mask = AUDIO_CHANNEL_IN_MONO;
        return -EINVAL;
    }
    if (config->sample_rate < 8000 || config->sample_rate > 48000) {
        config->sample_rate = 44100;
        return -EINVAL;
    }
    in = calloc(1, sizeof(*in));
    if (!in) {
        return -ENOMEM;
    }
    in->rate = config->sample_rate;
    in->channels = config->channel_mask;
    in->stream.common.get_sample_rate = in_get_sample_rate;
    in->stream.common.set_sample_rate = in_set_sample_rate;
    in->stream.common.get_buffer_size = in_get_buffer_size;
    in->stream.common.get_channels = in_get_channels;
    in->stream.common.get_format = in_get_format;
    in->stream.common.set_format = in_set_format;
    in->stream.common.standby = in_standby;
    in->stream.common.dump = stream_dump;
    in->stream.common.set_parameters = stream_set_parameters;
    in->stream.common.get_parameters = stream_get_parameters;
    in->stream.common.add_audio_effect = stream_add_effect;
    in->stream.common.remove_audio_effect = stream_remove_effect;
    in->stream.set_gain = in_set_gain;
    in->stream.read = in_read;
    in->stream.get_input_frames_lost = in_get_input_frames_lost;
    *stream_in = &in->stream;
    LOGI("input stream opened (silence, %u Hz)", in->rate);
    return 0;
}

static void adev_close_input_stream(struct audio_hw_device *d, struct audio_stream_in *s)
{
    (void)d;
    free(s);
}

static int adev_close(struct hw_device_t *d)
{
    free(d);
    return 0;
}

static int adev_open(const struct hw_module_t *module, const char *name,
                     struct hw_device_t **device)
{
    struct mini_device *adev;

    if (strcmp(name, AUDIO_HARDWARE_INTERFACE)) {
        return -EINVAL;
    }
    adev = calloc(1, sizeof(*adev));
    if (!adev) {
        return -ENOMEM;
    }
    adev->device.common.tag = HARDWARE_DEVICE_TAG;
    adev->device.common.version = AUDIO_DEVICE_API_VERSION_1_0;
    adev->device.common.module = (struct hw_module_t *)module;
    adev->device.common.close = adev_close;
    adev->device.get_supported_devices = adev_get_supported_devices;
    adev->device.init_check = adev_init_check;
    adev->device.set_voice_volume = adev_set_voice_volume;
    adev->device.set_master_volume = adev_set_master_volume;
    adev->device.get_master_volume = adev_get_master_volume;
    adev->device.set_mode = adev_set_mode;
    adev->device.set_mic_mute = adev_set_mic_mute;
    adev->device.get_mic_mute = adev_get_mic_mute;
    adev->device.set_parameters = adev_set_parameters;
    adev->device.get_parameters = adev_get_parameters;
    adev->device.get_input_buffer_size = adev_get_input_buffer_size;
    adev->device.open_output_stream = adev_open_output_stream;
    adev->device.close_output_stream = adev_close_output_stream;
    adev->device.open_input_stream = adev_open_input_stream;
    adev->device.close_input_stream = adev_close_input_stream;
    adev->device.dump = adev_dump;
    *device = &adev->device.common;
    LOGI("MiniDroid audio HAL: USB audio card, " PCM_DEVICE);
    return 0;
}

static struct hw_module_methods_t hal_methods = { .open = adev_open };

_Static_assert(sizeof(struct audio_stream) == 56, "4.1 audio_stream layout");
_Static_assert(sizeof(struct audio_stream_out) == 96, "4.1 audio_stream_out layout");
_Static_assert(sizeof(struct audio_stream_in) == 68, "4.1 audio_stream_in layout");
_Static_assert(sizeof(struct audio_hw_device) == 128, "4.1 audio_hw_device layout");

/* the HAL loader looks the module up by this symbol name */
__attribute__((visibility("default")))
struct hw_module_t HMI = {
    .tag = HARDWARE_MODULE_TAG,
    .module_api_version = 0x0001,
    .hal_api_version = 0x0100,
    .id = "audio",
    .name = "MiniDroid audio HAL (QEMU USB audio)",
    .author = "MiniDroid",
    .methods = &hal_methods,
};
