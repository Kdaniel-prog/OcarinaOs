/* distribution/userspace/alsa_test/alsa_test.c — ALSA smoke test with raw ioctls on every card: mixer, PCM playback with period interrupts, then the timer (see docs/drivers/audio.md). */
#include "syscall.h"
#include "alsa_uapi.h"

#define SYS_ioctl              16
#define O_RDWR                 2
#define MMAP_FAILED_LIMIT      ((uint64_t)-4096)
#define RATE                   48000
#define CHANNELS               2
#define PERIOD_FRAMES          1024
#define PERIODS                4
#define PLAY_PERIODS           24          /* about half a second */
#define TONE_HALF_PERIOD       55          /* frames: a 436 Hz square wave */
#define TONE_AMPLITUDE         3000
#define TIMER_TICKS            2
#define POLL_TIMEOUT_MILLISECONDS 2000
#define ELEMENT_SPACE          8
#define ERROR_NO_ENTRY         2        /* ENOENT */
#define ERROR_BUSY             16       /* EBUSY */
#define CARD_MAXIMUM           4        /* the kernel's SOUND_CARD_MAXIMUM */
#define DEVICE_PATH_LENGTH     24
#define BOUNDARY_LIMIT         0x7FFFFFFFFFFFFFFFull
#define TLV_HEADER_WORDS       2

static int64_t alsa_ioctl(int file_descriptor, uint32_t request, void *argument) {
    return sc3(SYS_ioctl, file_descriptor, request, argument);
}

static void log_line(const char *first, uint32_t number, const char *second) {
    char line[160];
    char *end = line;
    for (const char *text = "[alsa-test] "; *text; text++) *end++ = *text;
    for (const char *text = first; *text; text++) *end++ = *text;
    end = u32_to_dec(end, number);
    for (const char *text = second; *text; text++) *end++ = *text;
    *end++ = '\n';
    *end = '\0';
    serial_log(line);
}

static int fail(const char *step) {
    log_line(step, 0, " FAILED");
    return 0;
}

static int text_same(const uint8_t *first, const char *second) {
    while (*first && *first == (uint8_t)*second) { first++; second++; }
    return *first == (uint8_t)*second;
}

/* ── Control ──────────────────────────────────────────────────────────── */

static int control_test(int control) {
    int32_t version = 0;
    struct snd_ctl_card_info card;
    if (alsa_ioctl(control, SNDRV_CTL_IOCTL_PVERSION, &version) || version != SNDRV_CTL_VERSION) return fail("CTL PVERSION");
    if (alsa_ioctl(control, SNDRV_CTL_IOCTL_CARD_INFO, &card)) return fail("CTL CARD_INFO");
    struct snd_ctl_elem_id ids[ELEMENT_SPACE];
    struct snd_ctl_elem_list list;
    mem_set(&list, 0, sizeof(list));
    list.space = ELEMENT_SPACE;
    list.pids = (uint64_t)ids;
    if (alsa_ioctl(control, SNDRV_CTL_IOCTL_ELEM_LIST, &list)) return fail("CTL ELEM_LIST");
    int32_t device = -1;
    if (alsa_ioctl(control, SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, &device) || device != 0) return fail("CTL PCM_NEXT_DEVICE");
    int volume_checked = 0;
    for (uint32_t index = 0; index < list.used; index++) {
        if (!text_same(ids[index].name, "Master Playback Volume")) continue;
        struct snd_ctl_elem_info info;
        static struct snd_ctl_elem_value value;
        mem_set(&info, 0, sizeof(info));
        info.id = ids[index];
        if (alsa_ioctl(control, SNDRV_CTL_IOCTL_ELEM_INFO, &info) || info.type != SNDRV_CTL_ELEM_TYPE_INTEGER) return fail("CTL ELEM_INFO");
        mem_set(&value, 0, sizeof(value));
        value.id = ids[index];
        value.value.integer[0] = info.value.integer.max / 2;
        if (alsa_ioctl(control, SNDRV_CTL_IOCTL_ELEM_WRITE, &value)) return fail("CTL ELEM_WRITE");
        value.value.integer[0] = -1;
        if (alsa_ioctl(control, SNDRV_CTL_IOCTL_ELEM_READ, &value) || value.value.integer[0] != info.value.integer.max / 2)
            return fail("CTL ELEM_READ");
        uint32_t tlv_buffer[TLV_HEADER_WORDS + 4];
        struct snd_ctl_tlv *tlv = (struct snd_ctl_tlv *)tlv_buffer;
        tlv->numid = ids[index].numid;
        tlv->length = sizeof(tlv_buffer) - sizeof(struct snd_ctl_tlv);
        if (alsa_ioctl(control, SNDRV_CTL_IOCTL_TLV_READ, tlv) || tlv->tlv[0] != SNDRV_CTL_TLVT_DB_SCALE) return fail("CTL TLV_READ");
        volume_checked = 1;
    }
    log_line("control: ", list.count, volume_checked ? " mixer elements, Master Playback Volume set and read back, dB scale TLV"
                                                     : " mixer elements");
    return 1;
}

/* ── PCM ──────────────────────────────────────────────────────────────── */

static void hw_params_any(struct snd_pcm_hw_params *params) {
    mem_set(params, 0, sizeof(*params));
    for (int mask = 0; mask <= SNDRV_PCM_HW_PARAM_LAST_MASK; mask++) mem_set(&params->masks[mask], 0xFF, sizeof(params->masks[mask]));
    for (int index = 0; index <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; index++) {
        params->intervals[index].min = 0;
        params->intervals[index].max = 0xFFFFFFFFu;
    }
    params->rmask = 0xFFFFFFFFu;
}

static void interval_set(struct snd_pcm_hw_params *params, int parameter, uint32_t value) {
    struct snd_interval *interval = &params->intervals[parameter - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
    interval->min = interval->max = value;
    interval->flags = SNDRV_INTERVAL_INTEGER;
}

static void mask_set(struct snd_pcm_hw_params *params, int parameter, uint32_t bit) {
    mem_set(&params->masks[parameter], 0, sizeof(params->masks[parameter]));
    params->masks[parameter].bits[0] = 1u << bit;
}

static int pcm_configure(int pcm, uint64_t *buffer_frames) {
    static struct snd_pcm_hw_params params;
    hw_params_any(&params);
    if (alsa_ioctl(pcm, SNDRV_PCM_IOCTL_HW_REFINE, &params)) return fail("PCM HW_REFINE");
    const struct snd_interval *rate = &params.intervals[SNDRV_PCM_HW_PARAM_RATE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
    if (rate->min > RATE || rate->max < RATE) return fail("PCM HW_REFINE rate range");
    hw_params_any(&params);
    mask_set(&params, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    mask_set(&params, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
    interval_set(&params, SNDRV_PCM_HW_PARAM_CHANNELS, CHANNELS);
    interval_set(&params, SNDRV_PCM_HW_PARAM_RATE, RATE);
    interval_set(&params, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, PERIOD_FRAMES);
    interval_set(&params, SNDRV_PCM_HW_PARAM_PERIODS, PERIODS);
    if (alsa_ioctl(pcm, SNDRV_PCM_IOCTL_HW_PARAMS, &params)) return fail("PCM HW_PARAMS");
    *buffer_frames = params.intervals[SNDRV_PCM_HW_PARAM_BUFFER_SIZE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].min;
    if (*buffer_frames != PERIOD_FRAMES * PERIODS) return fail("PCM HW_PARAMS buffer size");
    struct snd_pcm_sw_params software;
    mem_set(&software, 0, sizeof(software));
    software.avail_min = PERIOD_FRAMES;
    software.start_threshold = *buffer_frames;
    software.stop_threshold = *buffer_frames;
    software.boundary = *buffer_frames;
    while (software.boundary * 2 <= BOUNDARY_LIMIT - *buffer_frames) software.boundary *= 2;
    software.proto = SNDRV_PCM_VERSION;
    software.tstamp_type = SNDRV_PCM_TSTAMP_TYPE_MONOTONIC;
    if (alsa_ioctl(pcm, SNDRV_PCM_IOCTL_SW_PARAMS, &software)) return fail("PCM SW_PARAMS");
    int32_t timestamp_type = SNDRV_PCM_TSTAMP_TYPE_MONOTONIC;
    if (alsa_ioctl(pcm, SNDRV_PCM_IOCTL_TTSTAMP, &timestamp_type)) return fail("PCM TTSTAMP");
    struct snd_pcm_channel_info channel = { .channel = 1 };
    if (alsa_ioctl(pcm, SNDRV_PCM_IOCTL_CHANNEL_INFO, &channel) || channel.first != 16 || channel.step != 32) return fail("PCM CHANNEL_INFO");
    return 1;
}

static int pcm_play(int pcm) {
    static int16_t samples[PERIOD_FRAMES * CHANNELS];
    volatile struct snd_pcm_mmap_status *status =
        sys_mmap(0, 4096, PROT_READ, MAP_SHARED, pcm, SNDRV_PCM_MMAP_OFFSET_STATUS_OLD);
    if ((uint64_t)status >= MMAP_FAILED_LIMIT) return fail("PCM mmap status page");
    if (alsa_ioctl(pcm, SNDRV_PCM_IOCTL_PREPARE, 0) || status->state != SNDRV_PCM_STATE_PREPARED) return fail("PCM PREPARE");
    uint32_t frame = 0;
    for (int period = 0; period < PLAY_PERIODS; period++) {
        for (int index = 0; index < PERIOD_FRAMES; index++, frame++) {
            int16_t level = (frame / TONE_HALF_PERIOD) % 2 ? TONE_AMPLITUDE : -TONE_AMPLITUDE;
            samples[index * CHANNELS] = samples[index * CHANNELS + 1] = level;
        }
        struct snd_xferi transfer = { 0, (uint64_t)samples, PERIOD_FRAMES };
        if (alsa_ioctl(pcm, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &transfer) || transfer.result != PERIOD_FRAMES) return fail("PCM WRITEI");
    }
    struct snd_pcm_sync_ptr sync;
    mem_set(&sync, 0, sizeof(sync));
    sync.flags = SNDRV_PCM_SYNC_PTR_HWSYNC | SNDRV_PCM_SYNC_PTR_APPL | SNDRV_PCM_SYNC_PTR_AVAIL_MIN;
    if (alsa_ioctl(pcm, SNDRV_PCM_IOCTL_SYNC_PTR, &sync) || sync.s.status.state != SNDRV_PCM_STATE_RUNNING ||
        sync.c.control.appl_ptr != frame) return fail("PCM SYNC_PTR");
    int64_t delay = 0;
    if (alsa_ioctl(pcm, SNDRV_PCM_IOCTL_DELAY, &delay) || delay <= 0) return fail("PCM DELAY");
    if (alsa_ioctl(pcm, SNDRV_PCM_IOCTL_DRAIN, 0)) return fail("PCM DRAIN");
    static struct snd_pcm_status pcm_status;
    if (alsa_ioctl(pcm, SNDRV_PCM_IOCTL_STATUS, &pcm_status) || pcm_status.state != SNDRV_PCM_STATE_SETUP || pcm_status.hw_ptr < frame)
        return fail("PCM STATUS after DRAIN");
    if (status->state != SNDRV_PCM_STATE_SETUP) return fail("PCM status page state");
    sys_munmap((void *)status, 4096);
    log_line("playback: ", frame, " frames written with WRITEI and drained, hw_ptr matches");
    return 1;
}

/* "/dev/snd/" + prefix + card digit + suffix, such as /dev/snd/pcmC1D0p. */
static const char *device_path(char path[DEVICE_PATH_LENGTH], const char *prefix, int card, const char *suffix) {
    char *end = path;
    for (const char *text = "/dev/snd/"; *text; text++) *end++ = *text;
    for (const char *text = prefix; *text; text++) *end++ = *text;
    *end++ = (char)('0' + card);
    for (const char *text = suffix; *text; text++) *end++ = *text;
    *end = '\0';
    return path;
}

static int pcm_test(int card) {
    char path[DEVICE_PATH_LENGTH];
    int pcm = (int)sys_open(device_path(path, "pcmC", card, "D0p"), O_RDWR);
    if (pcm == -ERROR_NO_ENTRY) {
        log_line("card ", (uint32_t)card, ": no playback stream, PCM skipped");
        return 1;
    }
    if (pcm < 0) {
        log_line("card ", (uint32_t)card, ": opening the playback PCM FAILED");
        return 0;
    }
    int64_t second = sys_open(path, O_RDWR);   /* busy: must fail and leave the first stream alone */
    if (second != -ERROR_BUSY) {
        if (second >= 0) sys_close((int)second);
        sys_close(pcm);
        return fail("second open of a busy PCM is not EBUSY");
    }
    int32_t version = 0;
    struct snd_pcm_info info;
    uint64_t buffer_frames = 0;
    int passed = !alsa_ioctl(pcm, SNDRV_PCM_IOCTL_PVERSION, &version) && version == SNDRV_PCM_VERSION &&
                 !alsa_ioctl(pcm, SNDRV_PCM_IOCTL_INFO, &info) && info.stream == SNDRV_PCM_STREAM_PLAYBACK;
    if (!passed) fail("PCM PVERSION/INFO");
    passed = passed && pcm_configure(pcm, &buffer_frames) && pcm_play(pcm);
    sys_close(pcm);
    return passed;
}

/* ── Timer ────────────────────────────────────────────────────────────── */

static int timer_test(void) {
    int timer = (int)sys_open("/dev/snd/timer", O_RDWR);
    if (timer < 0) return fail("open /dev/snd/timer");
    struct snd_timer_id id = { SNDRV_TIMER_CLASS_NONE, 0, 0, 0, 0 };
    struct snd_timer_select select;
    struct snd_timer_info info;
    struct snd_timer_params params;
    struct snd_timer_read event = { 0, 0 };
    int passed = !alsa_ioctl(timer, SNDRV_TIMER_IOCTL_NEXT_DEVICE, &id) && id.dev_class == SNDRV_TIMER_CLASS_GLOBAL;
    mem_set(&select, 0, sizeof(select));
    select.id = id;
    mem_set(&params, 0, sizeof(params));
    params.flags = SNDRV_TIMER_FLG_AUTO;
    params.ticks = TIMER_TICKS;
    passed = passed && !alsa_ioctl(timer, SNDRV_TIMER_IOCTL_SELECT, &select) && !alsa_ioctl(timer, SNDRV_TIMER_IOCTL_INFO, &info) &&
             !alsa_ioctl(timer, SNDRV_TIMER_IOCTL_PARAMS, &params) && !alsa_ioctl(timer, SNDRV_TIMER_IOCTL_START, 0);
    pollfd_t descriptor = { timer, POLLIN, 0 };
    passed = passed && sys_poll(&descriptor, 1, POLL_TIMEOUT_MILLISECONDS) == 1 && sys_read(timer, &event, sizeof(event)) == sizeof(event) &&
             event.ticks >= TIMER_TICKS && !alsa_ioctl(timer, SNDRV_TIMER_IOCTL_STOP, 0);
    sys_close(timer);
    if (!passed) return fail("timer");
    log_line("timer: system timer, resolution ", (uint32_t)info.resolution, " ns, tick event read after poll");
    return 1;
}

static int card_test(int card, int control) {
    log_line("card ", (uint32_t)card, ": mixer and playback");
    int passed = control_test(control);
    sys_close(control);
    return passed && pcm_test(card);
}

void alsa_test_main(void) {
    char path[DEVICE_PATH_LENGTH];
    int cards = 0, passed = 1;
    for (int card = 0; card < CARD_MAXIMUM; card++, cards++) {
        int control = (int)sys_open(device_path(path, "controlC", card, ""), O_RDWR);
        if (control < 0) break;
        passed = card_test(card, control) && passed;
    }
    if (!cards) {
        serial_log("[alsa-test] no /dev/snd/controlC0, skipped\n");
        return;
    }
    if (passed && timer_test()) serial_log("[alsa-test] all checks passed\n");
}
