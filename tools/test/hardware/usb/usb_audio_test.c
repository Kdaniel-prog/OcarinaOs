/* USB audio smoke test (glibc -static, autostart of tools/test/hardware/usb/usb_audio.sh): UAC1 and UAC2 cards through the Linux ALSA ioctls,
   then unplug while streaming. Runs unchanged on Linux. See docs/testing.md. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <sound/asound.h>
#include <sound/tlv.h>

#define CARD_MAXIMUM          8
#define WAIT_SECONDS          120
#define PATH_LENGTH           64
#define PERIOD_FRAMES         1024
#define PERIODS               4
#define BUFFER_FRAMES         (PERIOD_FRAMES * PERIODS)
#define CHANNELS_MAXIMUM      8
#define SAMPLE_BYTES_MAXIMUM  4
#define TONE_HERTZ            1000
#define TONE_AMPLITUDE        8000
#define RAMP_MASK             0x7FFF
#define RAMP_BREAKS_ALLOWED   3          /* packets the user-space device generator may drop when the host is busy */
#define UNPLUG_SECONDS        30
#define RACE_THREADS          3
#define RACE_PAUSE_MICROSECONDS 500
#define BITS_PER_BYTE         8

typedef enum { PATTERN_TONE, PATTERN_RAMP } pattern_t;

typedef struct {
    int card;
    char name[80];
} card_t;

typedef struct {
    int format;
    unsigned channels;
    unsigned rate;
} stream_format_t;

static int failures;

static void report(const char *name, int passed, const char *detail) {
    if (passed) printf("OCARINA-USB-AUDIO-%s-OK\n", name);
    else {
        printf("OCARINA-USB-AUDIO-%s-FAIL: %s (errno %d)\n", name, detail, errno);
        failures++;
    }
    fflush(stdout);
}

static const char *device_path(char *path, const char *kind, int card, const char *suffix) {
    snprintf(path, PATH_LENGTH, "/dev/snd/%sC%d%s", kind, card, suffix);
    return path;
}

static int control_open(int card) {
    char path[PATH_LENGTH];
    return open(device_path(path, "control", card, ""), O_RDWR | O_CLOEXEC);
}

/* Every USB-Audio card by name; returns how many there are. */
static int cards_find(card_t *cards) {
    int count = 0;
    for (int card = 0; card < CARD_MAXIMUM; card++) {
        int control = control_open(card);
        if (control < 0) continue;
        struct snd_ctl_card_info info;
        if (ioctl(control, SNDRV_CTL_IOCTL_CARD_INFO, &info) == 0 && strcmp((char *)info.driver, "USB-Audio") == 0) {
            cards[count].card = card;
            snprintf(cards[count].name, sizeof(cards[count].name), "%s", (char *)info.name);
            count++;
        }
        close(control);
    }
    return count;
}

static const card_t *card_named(const card_t *cards, int count, const char *name) {
    for (int index = 0; index < count; index++)
        if (strcmp(cards[index].name, name) == 0) return &cards[index];
    return NULL;
}

/* The QEMU usb-audio boot has one card; the usb-redir boot has the headset and the microphone. */
static int cards_complete(const card_t *cards, int count) {
    if (card_named(cards, count, "QEMU USB Audio")) return 1;
    return card_named(cards, count, "Uac2Headset") && card_named(cards, count, "Uac1Microphone");
}

/* ── Card and mixer ───────────────────────────────────────────────────── */

static void card_info_check(const card_t *card, const char *check) {
    int control = control_open(card->card);
    struct snd_ctl_card_info info;
    int passed = control >= 0 && ioctl(control, SNDRV_CTL_IOCTL_CARD_INFO, &info) == 0 && strstr((char *)info.longname, " at usb-")
              && strstr((char *)info.longname, " speed") && strcmp((char *)info.mixername, "USB Mixer") == 0;
    if (passed) printf("[usb-audio-test] card %d: %s\n", card->card, (char *)info.longname);
    report(check, passed, "CARD_INFO driver, long name or mixer name");
    if (control >= 0) close(control);
}

typedef struct {
    const char *name;
    int maximum;
    int decibel_minimum;          /* 0.01 dB */
    int decibel_step;
    int written;
} volume_expectation_t;

static int element_info(int control, const char *name, struct snd_ctl_elem_info *info) {
    memset(info, 0, sizeof(*info));
    info->id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
    snprintf((char *)info->id.name, sizeof(info->id.name), "%s", name);
    return ioctl(control, SNDRV_CTL_IOCTL_ELEM_INFO, info);
}

static int switch_present(int control, const char *name) {
    struct snd_ctl_elem_info info;
    return element_info(control, name, &info) == 0 && info.type == SNDRV_CTL_ELEM_TYPE_BOOLEAN;
}

/* The element's range, its TLV_DB_SCALE, then a write that reads back. */
static int volume_check(int control, const volume_expectation_t *expected) {
    struct snd_ctl_elem_info info;
    if (element_info(control, expected->name, &info) != 0 || info.type != SNDRV_CTL_ELEM_TYPE_INTEGER
        || info.value.integer.min != 0 || info.value.integer.max != expected->maximum) return 0;
    unsigned tlv_buffer[2 + 4];
    struct snd_ctl_tlv *tlv = (struct snd_ctl_tlv *)tlv_buffer;
    tlv->numid = info.id.numid;
    tlv->length = 4 * sizeof(unsigned);
    if (ioctl(control, SNDRV_CTL_IOCTL_TLV_READ, tlv) != 0 || tlv->tlv[0] != SNDRV_CTL_TLVT_DB_SCALE
        || (int)tlv->tlv[2] != expected->decibel_minimum || (int)(tlv->tlv[3] & 0xFFFF) != expected->decibel_step) return 0;
    struct snd_ctl_elem_value value;
    memset(&value, 0, sizeof(value));
    value.id = info.id;
    value.value.integer.value[0] = expected->written;
    if (ioctl(control, SNDRV_CTL_IOCTL_ELEM_WRITE, &value) != 0) return 0;
    memset(&value.value, 0, sizeof(value.value));
    return ioctl(control, SNDRV_CTL_IOCTL_ELEM_READ, &value) == 0 && value.value.integer.value[0] == expected->written;
}

static void mixer_check(const card_t *card, const char *check, const volume_expectation_t *volume, const char *switch_name) {
    int control = control_open(card->card);
    int passed = control >= 0 && volume_check(control, volume) && switch_present(control, switch_name);
    report(check, passed, "volume range, dB scale, write/read back or switch");
    if (control >= 0) close(control);
}

/* ── PCM ──────────────────────────────────────────────────────────────── */

static void parameters_any(struct snd_pcm_hw_params *params) {
    memset(params, 0, sizeof(*params));
    for (int mask = 0; mask <= SNDRV_PCM_HW_PARAM_LAST_MASK; mask++) memset(&params->masks[mask], 0xFF, sizeof(params->masks[mask]));
    for (int index = 0; index <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; index++)
        params->intervals[index].max = 0xFFFFFFFFu;
    params->rmask = 0xFFFFFFFFu;
}

static struct snd_interval *interval_of(struct snd_pcm_hw_params *params, int parameter) {
    return &params->intervals[parameter - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

static void interval_set(struct snd_pcm_hw_params *params, int parameter, unsigned value) {
    struct snd_interval *interval = interval_of(params, parameter);
    interval->min = interval->max = value;
    interval->integer = 1;
}

static void mask_set(struct snd_pcm_hw_params *params, int parameter, unsigned bit) {
    memset(&params->masks[parameter - SNDRV_PCM_HW_PARAM_FIRST_MASK], 0, sizeof(struct snd_mask));
    params->masks[parameter - SNDRV_PCM_HW_PARAM_FIRST_MASK].bits[bit / 32] = 1u << (bit % 32);
}

static int pcm_open(int card, int playback) {
    char path[PATH_LENGTH];
    return open(device_path(path, "pcm", card, playback ? "D0p" : "D0c"), O_RDWR | O_CLOEXEC);
}

typedef struct {
    uint64_t formats;
    unsigned rate_minimum, rate_maximum;
    unsigned channels_minimum, channels_maximum;
} refined_t;

static int refine(int pcm, refined_t *refined) {
    struct snd_pcm_hw_params params;
    parameters_any(&params);
    if (ioctl(pcm, SNDRV_PCM_IOCTL_HW_REFINE, &params) != 0) return 0;
    const struct snd_mask *formats = &params.masks[SNDRV_PCM_HW_PARAM_FORMAT - SNDRV_PCM_HW_PARAM_FIRST_MASK];
    refined->formats = formats->bits[0] | (uint64_t)formats->bits[1] << 32;
    refined->rate_minimum = interval_of(&params, SNDRV_PCM_HW_PARAM_RATE)->min;
    refined->rate_maximum = interval_of(&params, SNDRV_PCM_HW_PARAM_RATE)->max;
    refined->channels_minimum = interval_of(&params, SNDRV_PCM_HW_PARAM_CHANNELS)->min;
    refined->channels_maximum = interval_of(&params, SNDRV_PCM_HW_PARAM_CHANNELS)->max;
    return 1;
}

static void refine_check(const card_t *card, int playback, const char *check, const refined_t *expected) {
    int pcm = pcm_open(card->card, playback);
    refined_t refined;
    int passed = pcm >= 0 && refine(pcm, &refined) && refined.formats == expected->formats
              && refined.rate_minimum == expected->rate_minimum && refined.rate_maximum == expected->rate_maximum
              && refined.channels_minimum == expected->channels_minimum && refined.channels_maximum == expected->channels_maximum;
    if (pcm >= 0 && !passed)
        printf("[usb-audio-test] %s refined: formats %#llx, rate %u..%u, channels %u..%u\n", check, (unsigned long long)refined.formats,
               refined.rate_minimum, refined.rate_maximum, refined.channels_minimum, refined.channels_maximum);
    report(check, passed, "HW_REFINE formats, rates or channels");
    if (pcm >= 0) close(pcm);
}

static unsigned sample_bytes(int format) {
    return format == SNDRV_PCM_FORMAT_S24_3LE ? 3 : (format == SNDRV_PCM_FORMAT_S32_LE ? 4 : 2);
}

/* RW interleaved, PERIODS periods of PERIOD_FRAMES; the stream starts with the first write or read. */
static int pcm_configure(int pcm, const stream_format_t *format) {
    struct snd_pcm_hw_params params;
    parameters_any(&params);
    mask_set(&params, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    mask_set(&params, SNDRV_PCM_HW_PARAM_FORMAT, (unsigned)format->format);
    interval_set(&params, SNDRV_PCM_HW_PARAM_CHANNELS, format->channels);
    interval_set(&params, SNDRV_PCM_HW_PARAM_RATE, format->rate);
    interval_set(&params, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, PERIOD_FRAMES);
    interval_set(&params, SNDRV_PCM_HW_PARAM_PERIODS, PERIODS);
    if (ioctl(pcm, SNDRV_PCM_IOCTL_HW_PARAMS, &params) != 0) return 0;
    struct snd_pcm_sw_params software;
    memset(&software, 0, sizeof(software));
    software.avail_min = PERIOD_FRAMES;
    software.start_threshold = PERIOD_FRAMES;
    software.stop_threshold = BUFFER_FRAMES;
    software.boundary = BUFFER_FRAMES;
    while (software.boundary * 2 <= 0x7FFFFFFFFFFFFFFFull - BUFFER_FRAMES) software.boundary *= 2;
    software.proto = SNDRV_PCM_VERSION;
    return ioctl(pcm, SNDRV_PCM_IOCTL_SW_PARAMS, &software) == 0 && ioctl(pcm, SNDRV_PCM_IOCTL_PREPARE) == 0;
}

/* Tone: a square wave in every channel. Ramp: the frame number (15 bits) in the top 16 bits of every sample. */
static void period_fill(uint8_t *buffer, const stream_format_t *format, pattern_t pattern, uint64_t first_frame) {
    unsigned bytes = sample_bytes(format->format), half_period = format->rate / (2 * TONE_HERTZ);
    for (unsigned frame = 0; frame < PERIOD_FRAMES; frame++) {
        uint64_t number = first_frame + frame;
        int value = pattern == PATTERN_RAMP ? (int)(number & RAMP_MASK) : ((number / half_period) % 2 ? TONE_AMPLITUDE : -TONE_AMPLITUDE);
        for (unsigned channel = 0; channel < format->channels; channel++) {
            uint8_t *sample = buffer + ((uint64_t)frame * format->channels + channel) * bytes;
            memset(sample, 0, bytes);
            sample[bytes - 2] = (uint8_t)value;
            sample[bytes - 1] = (uint8_t)((unsigned)value >> BITS_PER_BYTE);
        }
    }
}

static int pcm_write_period(int pcm, uint8_t *buffer, uint64_t *written) {
    struct snd_xferi transfer = { 0, buffer, PERIOD_FRAMES };
    if (ioctl(pcm, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &transfer) != 0 || transfer.result != PERIOD_FRAMES) return 0;
    *written += PERIOD_FRAMES;
    return 1;
}

static int play(int card, const stream_format_t *format, pattern_t pattern, unsigned periods) {
    static uint8_t buffer[PERIOD_FRAMES * CHANNELS_MAXIMUM * SAMPLE_BYTES_MAXIMUM];
    int pcm = pcm_open(card, 1);
    if (pcm < 0 || !pcm_configure(pcm, format)) {
        if (pcm >= 0) close(pcm);
        return 0;
    }
    uint64_t written = 0;
    int passed = 1;
    for (unsigned period = 0; period < periods && passed; period++) {
        period_fill(buffer, format, pattern, written);
        passed = pcm_write_period(pcm, buffer, &written);
    }
    struct snd_pcm_status status;
    memset(&status, 0, sizeof(status));
    passed = passed && ioctl(pcm, SNDRV_PCM_IOCTL_DRAIN) == 0 && ioctl(pcm, SNDRV_PCM_IOCTL_STATUS, &status) == 0
          && status.state == SNDRV_PCM_STATE_SETUP && status.hw_ptr >= written;
    close(pcm);
    return passed;
}

static void play_check(const card_t *card, const char *check, const stream_format_t *format, pattern_t pattern, unsigned periods) {
    report(check, play(card->card, format, pattern, periods), "WRITEI, DRAIN or the hardware pointer");
}

/* The device's ramp must arrive in order; a dropped packet shows as a break. */
static int capture_frames(int pcm, unsigned periods, unsigned *breaks) {
    static int16_t samples[PERIOD_FRAMES];
    int previous = -1, nonzero = 0;
    *breaks = 0;
    for (unsigned period = 0; period < periods; period++) {
        struct snd_xferi transfer = { 0, samples, PERIOD_FRAMES };
        if (ioctl(pcm, SNDRV_PCM_IOCTL_READI_FRAMES, &transfer) != 0 || transfer.result != PERIOD_FRAMES) return 0;
        for (unsigned frame = 0; frame < PERIOD_FRAMES; frame++) {
            int value = samples[frame] & RAMP_MASK;
            if (previous >= 0 && value != ((previous + 1) & RAMP_MASK)) (*breaks)++;
            nonzero |= value != 0;
            previous = value;
        }
    }
    return nonzero;
}

static int capture(int card, const stream_format_t *format, unsigned periods, unsigned *breaks) {
    int pcm = pcm_open(card, 0);
    if (pcm < 0 || !pcm_configure(pcm, format)) {
        if (pcm >= 0) close(pcm);
        return 0;
    }
    int captured = capture_frames(pcm, periods, breaks);
    ioctl(pcm, SNDRV_PCM_IOCTL_DROP);
    close(pcm);
    return captured;
}

static void capture_check(const card_t *card, const char *check, const stream_format_t *format, unsigned periods) {
    unsigned breaks = 0;
    int captured = capture(card->card, format, periods, &breaks);
    printf("[usb-audio-test] %s: %u frames at %u Hz, %u ramp breaks\n", check, periods * PERIOD_FRAMES, format->rate, breaks);
    report(check, captured && breaks <= RAMP_BREAKS_ALLOWED, "READI or the ramp");
}

/* ── Concurrency ──────────────────────────────────────────────────────── */

typedef struct {
    int pcm;
    int control;
    struct snd_ctl_elem_id volume;
    int stop;
    int errors;
} race_t;

/* One of the threads that use the stream and its card while the main thread reads frames: no file lock serializes them. */
static void *race_hammer(void *argument) {
    race_t *race = argument;
    while (!__atomic_load_n(&race->stop, __ATOMIC_RELAXED)) {
        struct snd_pcm_status status;
        struct snd_ctl_elem_value value;
        struct pollfd entry = { race->pcm, POLLIN, 0 };
        memset(&status, 0, sizeof(status));
        memset(&value, 0, sizeof(value));
        value.id = race->volume;
        int passed = ioctl(race->pcm, SNDRV_PCM_IOCTL_STATUS, &status) == 0 && poll(&entry, 1, 0) >= 0
                  && ioctl(race->control, SNDRV_CTL_IOCTL_ELEM_READ, &value) == 0
                  && ioctl(race->control, SNDRV_CTL_IOCTL_ELEM_WRITE, &value) >= 0;
        if (!passed) __atomic_add_fetch(&race->errors, 1, __ATOMIC_RELAXED);
        usleep(RACE_PAUSE_MICROSECONDS);
    }
    return NULL;
}

static int capture_race(const card_t *card, const stream_format_t *format, unsigned periods) {
    race_t race = { .pcm = pcm_open(card->card, 0), .control = control_open(card->card) };
    struct snd_ctl_elem_info info = { 0 };
    int passed = race.pcm >= 0 && race.control >= 0 && pcm_configure(race.pcm, format)
              && element_info(race.control, "Mic Capture Volume", &info) == 0;
    race.volume = info.id;
    pthread_t threads[RACE_THREADS];
    int started = 0;
    while (passed && started < RACE_THREADS && pthread_create(&threads[started], NULL, race_hammer, &race) == 0) started++;
    unsigned breaks = 0;
    passed = passed && started == RACE_THREADS && capture_frames(race.pcm, periods, &breaks);
    __atomic_store_n(&race.stop, 1, __ATOMIC_RELAXED);
    for (int index = 0; index < started; index++) pthread_join(threads[index], NULL);
    if (race.pcm >= 0) {
        ioctl(race.pcm, SNDRV_PCM_IOCTL_DROP);
        close(race.pcm);
    }
    if (race.control >= 0) close(race.control);
    printf("[usb-audio-test] race: %u frames with %d threads, %d failed calls\n", periods * PERIOD_FRAMES, started, race.errors);
    return passed && race.errors == 0;
}

/* ── Unplug ───────────────────────────────────────────────────────────── */

typedef struct {
    const card_t *card;
    stream_format_t format;
    int playback;
    pattern_t pattern;
    const char *check;
} unplug_t;

/* Streams until the card goes: the transfer fails with ENODEV, poll reports POLLERR, the nodes are gone. */
static int stream_until_unplug(const unplug_t *stream, int ready) {
    int card = stream->card->card, playback = stream->playback;
    const stream_format_t *format = &stream->format;
    static uint8_t buffer[PERIOD_FRAMES * CHANNELS_MAXIMUM * SAMPLE_BYTES_MAXIMUM];
    int pcm = pcm_open(card, playback), control = control_open(card);
    if (pcm < 0 || control < 0 || !pcm_configure(pcm, format)) return 0;
    uint64_t moved = 0;
    int announced = 0;
    alarm(UNPLUG_SECONDS);
    for (;;) {
        struct snd_xferi transfer = { 0, buffer, PERIOD_FRAMES };
        if (playback) period_fill(buffer, format, stream->pattern, moved);
        if (ioctl(pcm, playback ? SNDRV_PCM_IOCTL_WRITEI_FRAMES : SNDRV_PCM_IOCTL_READI_FRAMES, &transfer) != 0) break;
        moved += PERIOD_FRAMES;
        if (!announced && moved >= BUFFER_FRAMES) {
            announced = write(ready, "s", 1) == 1;
        }
    }
    int transfer_error = errno;
    struct pollfd poll_file = { pcm, playback ? POLLOUT : POLLIN, 0 };
    char path[PATH_LENGTH];
    struct stat node;
    struct snd_ctl_card_info info;
    int passed = transfer_error == ENODEV && poll(&poll_file, 1, 0) == 1 && (poll_file.revents & POLLERR)
              && stat(device_path(path, "pcm", card, playback ? "D0p" : "D0c"), &node) != 0 && errno == ENOENT
              && ioctl(control, SNDRV_CTL_IOCTL_CARD_INFO, &info) != 0 && errno == ENODEV;
    printf("[usb-audio-test] card %d unplugged after %llu frames, transfer errno %d, poll %#x\n", card, (unsigned long long)moved,
           transfer_error, poll_file.revents);
    close(pcm);
    close(control);
    return passed;
}

/* One child per stream; the host unplugs once every child has moved a whole buffer. */
static void unplug_check(const unplug_t *streams, int count) {
    int ready[2];
    if (pipe(ready) != 0) return;
    pid_t children[CARD_MAXIMUM];
    for (int index = 0; index < count; index++) {
        children[index] = fork();
        if (children[index] == 0) {
            close(ready[0]);
            _exit(stream_until_unplug(&streams[index], ready[1]) ? 0 : 1);
        }
    }
    close(ready[1]);
    char byte;
    int started = 0;
    while (started < count && read(ready[0], &byte, 1) == 1) started++;
    close(ready[0]);
    printf("OCARINA-USB-AUDIO-UNPLUG-READY\n");
    fflush(stdout);
    for (int index = 0; index < count; index++) {
        int status = 0;
        waitpid(children[index], &status, 0);
        report(streams[index].check, WIFEXITED(status) && WEXITSTATUS(status) == 0, "unplug while streaming");
    }
}

/* ── Scenarios ────────────────────────────────────────────────────────── */

/* QEMU usb-audio, multi=on: UAC1, full speed, S16_LE 48 kHz playback in 2, 6 and 8 channels. */
static void qemu_usb_audio(const card_t *card) {
    card_info_check(card, "QEMU-CARD");
    volume_expectation_t volume = { "PCM Playback Volume", 255, -12799, 53, 241 };   /* -3.9 dB: the tone stays loud in the host's WAV */
    mixer_check(card, "QEMU-MIXER", &volume, "PCM Playback Switch");
    refined_t refined = { 1ull << SNDRV_PCM_FORMAT_S16_LE, 48000, 48000, 2, 8 };
    refine_check(card, 1, "QEMU-REFINE", &refined);
    int capture_node = pcm_open(card->card, 0);
    report("QEMU-NO-CAPTURE", capture_node < 0 && errno == ENOENT, "a capture node on a playback-only device");
    if (capture_node >= 0) close(capture_node);
    static const unsigned channel_counts[] = { 2, 6, 8 };
    static const char *checks[] = { "QEMU-PLAYBACK-2CH", "QEMU-PLAYBACK-6CH", "QEMU-PLAYBACK-8CH" };
    for (unsigned index = 0; index < 3; index++) {
        stream_format_t format = { SNDRV_PCM_FORMAT_S16_LE, channel_counts[index], 48000 };
        play_check(card, checks[index], &format, PATTERN_TONE, index ? 24 : 96);
    }
    unplug_t unplug = { card, { SNDRV_PCM_FORMAT_S16_LE, 2, 48000 }, 1, PATTERN_TONE, "QEMU-UNPLUG-PLAYBACK" };
    unplug_check(&unplug, 1);
}

/* The usb-redir devices of tools/test/usb_redirect_device.py: a UAC2 headset with feedback and a UAC1 microphone. */
static void redirected_devices(const card_t *headset, const card_t *microphone) {
    card_info_check(headset, "UAC2-CARD");
    card_info_check(microphone, "UAC1-CARD");
    volume_expectation_t headset_volume = { "PCM Playback Volume", 120, -6000, 50, 60 };
    mixer_check(headset, "UAC2-MIXER", &headset_volume, "PCM Playback Switch");
    volume_expectation_t headset_microphone = { "Mic Capture Volume", 120, -6000, 50, 120 };
    mixer_check(headset, "UAC2-CAPTURE-MIXER", &headset_microphone, "Mic Capture Switch");
    volume_expectation_t microphone_volume = { "Mic Capture Volume", 30, -2400, 100, 20 };
    mixer_check(microphone, "UAC1-MIXER", &microphone_volume, "Mic Capture Switch");
    refined_t playback = { 1ull << SNDRV_PCM_FORMAT_S16_LE | 1ull << SNDRV_PCM_FORMAT_S24_3LE, 44100, 96000, 2, 2 };
    refine_check(headset, 1, "UAC2-REFINE-PLAYBACK", &playback);
    refined_t recording = { 1ull << SNDRV_PCM_FORMAT_S16_LE, 44100, 96000, 1, 1 };
    refine_check(headset, 0, "UAC2-REFINE-CAPTURE", &recording);
    refined_t microphone_formats = { 1ull << SNDRV_PCM_FORMAT_S16_LE, 16000, 48000, 1, 1 };
    refine_check(microphone, 0, "UAC1-REFINE", &microphone_formats);
    stream_format_t sixteen = { SNDRV_PCM_FORMAT_S16_LE, 2, 48000 }, twenty_four = { SNDRV_PCM_FORMAT_S24_3LE, 2, 96000 };
    play_check(headset, "UAC2-PLAYBACK-16BIT", &sixteen, PATTERN_RAMP, 96);
    play_check(headset, "UAC2-PLAYBACK-24BIT", &twenty_four, PATTERN_RAMP, 128);
    stream_format_t mono = { SNDRV_PCM_FORMAT_S16_LE, 1, 48000 }, mono_slow = { SNDRV_PCM_FORMAT_S16_LE, 1, 16000 };
    capture_check(headset, "UAC2-CAPTURE", &mono, 48);
    capture_check(microphone, "UAC1-CAPTURE-16K", &mono_slow, 16);
    capture_check(microphone, "UAC1-CAPTURE-48K", &mono, 48);
    report("UAC1-RACE", capture_race(microphone, &mono, 48), "STATUS, poll or the volume from other threads during capture");
    unplug_t unplug[] = {
        { headset, sixteen, 1, PATTERN_RAMP, "UAC2-UNPLUG-PLAYBACK" },
        { microphone, mono, 0, PATTERN_RAMP, "UAC1-UNPLUG-CAPTURE" },
    };
    unplug_check(unplug, 2);
}

int main(void) {
    card_t cards[CARD_MAXIMUM];
    int count = 0;
    for (int second = 0; second < WAIT_SECONDS && !cards_complete(cards, count); second++) {
        sleep(1);
        count = cards_find(cards);
    }
    const card_t *qemu = card_named(cards, count, "QEMU USB Audio");
    const card_t *headset = card_named(cards, count, "Uac2Headset"), *microphone = card_named(cards, count, "Uac1Microphone");
    if (qemu) qemu_usb_audio(qemu);
    else if (headset && microphone) redirected_devices(headset, microphone);
    else report("CARDS", 0, "no USB audio card appeared");
    printf("OCARINA-USB-AUDIO-TEST-DONE %d failures\n", failures);
    fflush(stdout);
    for (;;) pause();
}
