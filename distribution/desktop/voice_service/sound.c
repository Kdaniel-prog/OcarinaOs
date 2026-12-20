/* distribution/desktop/voice_service/sound.c — ALSA playback with the kernel's raw PCM ioctls: S16 stereo at 48 or 44.1 kHz (docs/drivers/audio.md). */
#include "voice_service.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <sound/asound.h>

#define CARD_LIMIT          4             /* the kernel's SOUND_CARD_MAXIMUM */
#define DEVICE_PATH_FORMAT  "/dev/snd/pcmC%dD0p"
#define DEVICE_PATH_LENGTH  24
#define CHANNELS            2
#define PERIOD_FRAMES       1024          /* about 21 ms at 48 kHz */
#define PERIODS             4
#define PREFERRED_RATE      48000u
#define FALLBACK_RATE       44100u
#define BOUNDARY_LIMIT      0x7FFFFFFFFFFFFFFFull

struct sound_output {
    int     descriptor;
    double  step;                         /* source samples per output frame */
    double  position;                     /* in the current chunk; -1 is the previous chunk's last sample */
    int16_t previous;
    int16_t frames[PERIOD_FRAMES * CHANNELS];
    int     frame_count;
};

static struct snd_interval *interval_of(struct snd_pcm_hw_params *parameters, int parameter) {
    return &parameters->intervals[parameter - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

static void parameters_any(struct snd_pcm_hw_params *parameters) {
    memset(parameters, 0, sizeof(*parameters));
    for (int mask = 0; mask <= SNDRV_PCM_HW_PARAM_LAST_MASK; mask++) memset(&parameters->masks[mask], 0xFF, sizeof(parameters->masks[mask]));
    for (int parameter = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; parameter <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; parameter++)
        interval_of(parameters, parameter)->max = 0xFFFFFFFFu;
    parameters->rmask = 0xFFFFFFFFu;
}

static void interval_set(struct snd_pcm_hw_params *parameters, int parameter, unsigned value) {
    struct snd_interval *interval = interval_of(parameters, parameter);
    interval->min = interval->max = value;
    interval->integer = 1;
}

static void mask_set(struct snd_pcm_hw_params *parameters, int parameter, unsigned bit) {
    memset(&parameters->masks[parameter - SNDRV_PCM_HW_PARAM_FIRST_MASK], 0, sizeof(parameters->masks[0]));
    parameters->masks[parameter - SNDRV_PCM_HW_PARAM_FIRST_MASK].bits[0] = 1u << bit;
}

/* 48 kHz when the card offers it, else 44.1 kHz; 0 when it offers neither. */
static unsigned rate_choose(int descriptor) {
    static struct snd_pcm_hw_params parameters;
    parameters_any(&parameters);
    if (ioctl(descriptor, SNDRV_PCM_IOCTL_HW_REFINE, &parameters) < 0) return 0;
    const struct snd_interval *rate = interval_of(&parameters, SNDRV_PCM_HW_PARAM_RATE);
    if (rate->min <= PREFERRED_RATE && rate->max >= PREFERRED_RATE) return PREFERRED_RATE;
    return rate->min <= FALLBACK_RATE && rate->max >= FALLBACK_RATE ? FALLBACK_RATE : 0;
}

static int software_configure(int descriptor) {
    struct snd_pcm_sw_params software = { .avail_min = PERIOD_FRAMES, .start_threshold = PERIOD_FRAMES,
                                          .stop_threshold = PERIOD_FRAMES * PERIODS, .boundary = PERIOD_FRAMES * PERIODS,
                                          .proto = SNDRV_PCM_VERSION, .tstamp_type = SNDRV_PCM_TSTAMP_TYPE_MONOTONIC };
    while (software.boundary * 2 <= BOUNDARY_LIMIT - PERIOD_FRAMES * PERIODS) software.boundary *= 2;
    return ioctl(descriptor, SNDRV_PCM_IOCTL_SW_PARAMS, &software);
}

static unsigned device_configure(int descriptor) {
    static struct snd_pcm_hw_params parameters;
    unsigned rate = rate_choose(descriptor);
    if (!rate) return 0;
    parameters_any(&parameters);
    mask_set(&parameters, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    mask_set(&parameters, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
    interval_set(&parameters, SNDRV_PCM_HW_PARAM_CHANNELS, CHANNELS);
    interval_set(&parameters, SNDRV_PCM_HW_PARAM_RATE, rate);
    interval_set(&parameters, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, PERIOD_FRAMES);
    interval_set(&parameters, SNDRV_PCM_HW_PARAM_PERIODS, PERIODS);
    if (ioctl(descriptor, SNDRV_PCM_IOCTL_HW_PARAMS, &parameters) < 0 || software_configure(descriptor) < 0) return 0;
    return ioctl(descriptor, SNDRV_PCM_IOCTL_PREPARE) < 0 ? 0 : rate;
}

/* The first card with a playback device; logged once, so reading every Tab does not fill the log. */
static int device_open(char *path) {
    int descriptor = -1, saved_error = ENOENT;
    for (int card = 0; card < CARD_LIMIT && descriptor < 0; card++) {
        snprintf(path, DEVICE_PATH_LENGTH, DEVICE_PATH_FORMAT, card);
        descriptor = open(path, O_RDWR | O_CLOEXEC);
        if (descriptor < 0 && errno != ENOENT) saved_error = errno;
    }
    static int reported;
    if (descriptor < 0 && !reported++) fprintf(stderr, "[voice] no sound card: %s\n", strerror(saved_error));
    return descriptor;
}

sound_output_t *sound_open(int source_rate) {
    char path[DEVICE_PATH_LENGTH];
    int descriptor = device_open(path);
    if (descriptor < 0) return NULL;
    unsigned rate = device_configure(descriptor);
    sound_output_t *output = rate ? calloc(1, sizeof(*output)) : NULL;
    if (!output) { fprintf(stderr, "[voice] %s takes no S16 stereo at 44.1 or 48 kHz\n", path); close(descriptor); return NULL; }
    output->descriptor = descriptor;
    output->step = (double)source_rate / rate;
    static int reported;
    if (!reported++) fprintf(stderr, "[voice] sound on %s, %u Hz\n", path, rate);
    return output;
}

/* An underrun (the speaker paused longer than the buffer) stops the stream: prepare it again and retry once. */
static int frames_flush(sound_output_t *output) {
    if (output->frame_count == 0) return 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        struct snd_xferi transfer = { 0, output->frames, (snd_pcm_uframes_t)output->frame_count };
        if (ioctl(output->descriptor, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &transfer) == 0) { output->frame_count = 0; return 0; }
        if (errno != EPIPE || ioctl(output->descriptor, SNDRV_PCM_IOCTL_PREPARE) < 0) break;
    }
    return -1;
}

/* Linear interpolation from the speaker's rate to the card's; plenty for a voice. */
int sound_write(sound_output_t *output, const int16_t *samples, int count) {
    for (; output->position < count - 1; output->position += output->step) {
        int index = (int)(output->position >= 0 ? output->position : -1);
        double fraction = output->position - index;
        int16_t first = index < 0 ? output->previous : samples[index], second = samples[index + 1];
        int16_t value = (int16_t)(first + (second - first) * fraction);
        output->frames[output->frame_count * CHANNELS] = output->frames[output->frame_count * CHANNELS + 1] = value;
        if (++output->frame_count == PERIOD_FRAMES && frames_flush(output) < 0) return -1;
    }
    output->position -= count;
    output->previous = samples[count - 1];
    return 0;
}

void sound_close(sound_output_t *output, int interrupted) {
    if (!output) return;
    if (interrupted) ioctl(output->descriptor, SNDRV_PCM_IOCTL_DROP);
    else if (frames_flush(output) == 0) ioctl(output->descriptor, SNDRV_PCM_IOCTL_DRAIN);
    close(output->descriptor);
    free(output);
}
