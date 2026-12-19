/* kernel/drivers/audio/alsa/sound_pcm.c — /dev/snd/pcmC<n>D0p and pcmC<n>D0c: the Linux ALSA PCM ioctl ABI over a sound card stream (see docs/drivers/audio.md). */
#include "sound_card.h"
#include "alsa_uapi.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "mm/heap/heap.h"
#include "compatibility/linux/linux_uapi.h"
#include "compatibility/linux/process/task.h"
#include "compatibility/linux/process/wait.h"
#include <stddef.h>

#define PCM_PAGE_SIZE               4096u
#define PCM_BUFFER_PAGES            (SOUND_BUFFER_BYTES_MAXIMUM / PCM_PAGE_SIZE)
#define PCM_PERIOD_FRAMES_STEP      32          /* 128 bytes: the HDA BDL alignment, also applied to virtio-snd */
#define PCM_PERIOD_FRAMES_MINIMUM   64
#define PCM_PERIODS_MINIMUM         2
#define PCM_BITS_PER_BYTE           8
#define PCM_REFINE_ROUNDS           16
#define PCM_MICROSECONDS_PER_SECOND 1000000ull
#define PCM_NANOSECONDS_PER_SECOND  1000000000ull
#define PCM_WRITE_TIMEOUT_TICKS     (10 * SYSTEM_TIMER_TICKS_PER_SECOND)   /* Linux gives up on a stalled stream after 10 s */
#define PCM_BOUNDARY_LIMIT          0x7FFFFFFFFFFFFFFFull
#define PCM_INTERVAL_COUNT          (SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL + 1)
#define PCM_NAME_LENGTH             16
#define PCM_FORMAT_WORDS            2           /* format mask words the core looks at: SNDRV_PCM_FORMAT_* below 64 */
#define PCM_BITS_PER_WORD           32

typedef struct {
    sound_card_t *card;
    int       direction;
    int       open;
    int       state;
    char      node_name[PCM_NAME_LENGTH];
    dma_buffer_t buffer;             /* SOUND_BUFFER_BYTES_MAXIMUM, allocated at the first HW_PARAMS, kept because it may be mapped */
    dma_buffer_t status_page;
    dma_buffer_t control_page;
    volatile struct snd_pcm_mmap_status  *status;
    volatile struct snd_pcm_mmap_control *control;
    uint32_t  access;
    uint32_t  rate;
    uint32_t  format;
    uint32_t  channels;
    uint32_t  sample_bits;
    uint32_t  frame_bytes;
    uint64_t  period_size;
    uint64_t  buffer_size;
    uint64_t  boundary;
    uint64_t  start_threshold;
    uint64_t  stop_threshold;
    uint32_t  timestamp_type;
    uint32_t  last_position;         /* frames into the buffer at the last update */
    uint64_t  interrupts_seen;
    uint64_t  interrupts_at_start;
    volatile uint64_t period_interrupts;
    uint64_t  avail_max;
    uint64_t  trigger_nanoseconds;
    linux_wait_queue_t queue;        /* woken by the services thread after a period interrupt and on state changes */
    uint32_t  wake_sequence;         /* counts those wake-ups, so a waiter that dropped the card lock misses none */
} sound_pcm_t;

/* Closed integer range used while refining; hw_params intervals convert to and from it. */
typedef struct { uint64_t minimum, maximum; } pcm_range_t;

typedef struct {
    uint32_t    access_bits;
    uint64_t    format_bits;
    uint32_t    subformat_bits;
    pcm_range_t intervals[PCM_INTERVAL_COUNT];
} pcm_constraints_t;

/* ── Time and pointers ────────────────────────────────────────────────── */

static uint64_t pcm_now(const sound_pcm_t *pcm) {
    uint64_t now = system_timer_nanoseconds();
    return pcm->timestamp_type == SNDRV_PCM_TSTAMP_TYPE_GETTIMEOFDAY ? now + (uint64_t)system_timer_realtime_offset() : now;
}

static void timespec_set(volatile struct alsa_timespec *timespec, uint64_t nanoseconds) {
    timespec->tv_sec = (int64_t)(nanoseconds / PCM_NANOSECONDS_PER_SECOND);
    timespec->tv_nsec = (int64_t)(nanoseconds % PCM_NANOSECONDS_PER_SECOND);
}

static void pcm_wake(sound_pcm_t *pcm) {
    __atomic_add_fetch(&pcm->wake_sequence, 1, __ATOMIC_RELEASE);
    linux_wait_queue_wake_all(&pcm->queue);
}

static void state_set(sound_pcm_t *pcm, int state) {
    pcm->state = state;
    pcm->status->state = state;
    pcm_wake(pcm);
}

/* Frames the application may write (playback) or read (capture) now. */
static uint64_t pcm_avail(const sound_pcm_t *pcm) {
    int64_t avail = (int64_t)pcm->status->hw_ptr - (int64_t)pcm->control->appl_ptr;
    if (pcm->direction == SOUND_DIRECTION_PLAYBACK) avail += (int64_t)pcm->buffer_size;
    if (avail < 0) avail += (int64_t)pcm->boundary;
    else if ((uint64_t)avail >= pcm->boundary) avail -= (int64_t)pcm->boundary;
    return (uint64_t)avail;
}

/* Frames queued for the hardware (playback) or free for it (capture). */
static uint64_t pcm_hardware_avail(const sound_pcm_t *pcm) {
    uint64_t avail = pcm_avail(pcm);
    return avail >= pcm->buffer_size ? 0 : pcm->buffer_size - avail;
}

static int pcm_running(const sound_pcm_t *pcm) {
    return pcm->state == SNDRV_PCM_STATE_RUNNING || pcm->state == SNDRV_PCM_STATE_DRAINING;
}

/* The new state is visible before the driver call, which may sleep. */
static void pcm_stop(sound_pcm_t *pcm, int new_state) {
    int was_active = pcm_running(pcm) || pcm->state == SNDRV_PCM_STATE_PAUSED;
    state_set(pcm, new_state);
    if (!was_active || pcm->card->disconnected) return;
    pcm->card->operations->stream_stop(pcm->card, pcm->direction);
    serial_puts("[ALSA] ");
    serial_puts(pcm->node_name);
    serial_puts(new_state == SNDRV_PCM_STATE_XRUN ? ": xrun after " : ": stopped after ");
    serial_put_decimal(__atomic_load_n(&pcm->period_interrupts, __ATOMIC_SEQ_CST) - pcm->interrupts_at_start);
    serial_puts(" period interrupts, hw_ptr ");
    serial_put_decimal(pcm->status->hw_ptr);
    serial_puts("\n");
}

typedef struct {
    sound_pcm_t *pcm;
    uint32_t     sequence;
} pcm_waiter_t;

static int pcm_woken(void *context) {
    const pcm_waiter_t *waiter = context;
    return __atomic_load_n(&waiter->pcm->wake_sequence, __ATOMIC_ACQUIRE) != waiter->sequence;
}

/* Waits for the services thread's wake-up without the card lock, which that thread needs to update the pointers. */
static int pcm_wait(sound_pcm_t *pcm, uint64_t deadline_tick) {
    pcm_waiter_t waiter = { pcm, __atomic_load_n(&pcm->wake_sequence, __ATOMIC_ACQUIRE) };
    sleep_lock_release(&pcm->card->lock);
    int result = linux_wait_queue_sleep_unless(&pcm->queue, deadline_tick, pcm_woken, &waiter);
    sleep_lock_acquire(&pcm->card->lock);
    return result;
}

/* Linux snd_pcm_update_hw_ptr: position register plus the period interrupt count, so a missed buffer wrap is still counted. */
static void pcm_update_hardware_pointer(sound_pcm_t *pcm) {
    if (!pcm_running(pcm)) return;
    if (pcm->card->disconnected) return;
    uint32_t position = pcm->card->operations->stream_position(pcm->card, pcm->direction) / pcm->frame_bytes;
    if (position >= pcm->buffer_size) position = 0;
    uint64_t interrupts = __atomic_load_n(&pcm->period_interrupts, __ATOMIC_SEQ_CST);
    uint64_t new_periods = interrupts - pcm->interrupts_seen;
    pcm->interrupts_seen = interrupts;
    uint64_t delta = (position + pcm->buffer_size - pcm->last_position) % pcm->buffer_size;
    while (delta + pcm->buffer_size <= new_periods * pcm->period_size) delta += pcm->buffer_size;
    pcm->last_position = position;
    pcm->status->hw_ptr = (pcm->status->hw_ptr + delta) % pcm->boundary;
    timespec_set(&pcm->status->tstamp, pcm_now(pcm));
    uint64_t period_nanoseconds = pcm->period_size * PCM_NANOSECONDS_PER_SECOND / pcm->rate;
    for (uint64_t period = 0; period < new_periods; period++) sound_timer_pcm_period(pcm->card, pcm->direction, period_nanoseconds);
    uint64_t avail = pcm_avail(pcm);
    if (avail > pcm->avail_max) pcm->avail_max = avail;
    if (pcm->state == SNDRV_PCM_STATE_DRAINING && avail >= pcm->buffer_size) pcm_stop(pcm, SNDRV_PCM_STATE_SETUP);
    else if (avail >= pcm->stop_threshold) pcm_stop(pcm, SNDRV_PCM_STATE_XRUN);
}

void sound_period_elapsed(sound_card_t *card, int direction) {
    sound_pcm_t *pcm = card->streams[direction];
    if (pcm) __atomic_add_fetch(&pcm->period_interrupts, 1, __ATOMIC_SEQ_CST);
}

void sound_pcm_service(sound_card_t *card, int direction) {
    sound_pcm_t *pcm = card->streams[direction];
    pcm_update_hardware_pointer(pcm);
    pcm_wake(pcm);
}

static void application_moved(sound_pcm_t *pcm) {
    if (pcm->card->operations->stream_application_moved)
        pcm->card->operations->stream_application_moved(pcm->card, pcm->direction, pcm->control->appl_ptr);
}

static int pcm_start(sound_pcm_t *pcm) {
    if (pcm->state != SNDRV_PCM_STATE_PREPARED) return -EBADFD;
    if (pcm->direction == SOUND_DIRECTION_PLAYBACK && !pcm_hardware_avail(pcm)) return -EPIPE;
    pcm->interrupts_seen = pcm->interrupts_at_start = __atomic_load_n(&pcm->period_interrupts, __ATOMIC_SEQ_CST);
    pcm->trigger_nanoseconds = pcm_now(pcm);
    state_set(pcm, SNDRV_PCM_STATE_RUNNING);
    pcm->card->operations->stream_start(pcm->card, pcm->direction);
    application_moved(pcm);
    return 0;
}

static int pcm_prepare(sound_pcm_t *pcm) {
    if (pcm->state == SNDRV_PCM_STATE_OPEN) return -EBADFD;
    if (pcm_running(pcm)) return -EBUSY;
    if (pcm->state == SNDRV_PCM_STATE_PAUSED) pcm_stop(pcm, SNDRV_PCM_STATE_SETUP);
    sound_stream_setup_t setup = {
        .rate = pcm->rate, .format = pcm->format, .channels = pcm->channels, .frame_bytes = pcm->frame_bytes,
        .buffer = pcm->buffer.virtual_address, .buffer_physical = pcm->buffer.physical_address, .buffer_bytes = (uint32_t)(pcm->buffer_size * pcm->frame_bytes),
        .period_bytes = (uint32_t)(pcm->period_size * pcm->frame_bytes),
    };
    if (pcm->card->operations->stream_prepare(pcm->card, pcm->direction, &setup) != 0) return -EIO;
    pcm->status->hw_ptr = 0;
    pcm->control->appl_ptr = 0;
    pcm->last_position = 0;
    pcm->avail_max = 0;
    state_set(pcm, SNDRV_PCM_STATE_PREPARED);
    return 0;
}

/* ── hw_params refinement (a small subset of the Linux constraint engine) ── */

static pcm_range_t interval_to_range(const struct snd_interval *interval) {
    pcm_range_t range = { interval->min, interval->max };
    if ((interval->flags & SNDRV_INTERVAL_OPEN_MINIMUM)) range.minimum++;
    if ((interval->flags & SNDRV_INTERVAL_OPEN_MAXIMUM) && range.maximum) range.maximum--;
    if (interval->flags & SNDRV_INTERVAL_EMPTY) range.minimum = range.maximum + 1;
    return range;
}

static void range_intersect(pcm_range_t *range, uint64_t minimum, uint64_t maximum) {
    if (minimum > range->minimum) range->minimum = minimum;
    if (maximum < range->maximum) range->maximum = maximum;
}

static uint64_t divide_up(uint64_t value, uint64_t divisor) { return divisor ? (value + divisor - 1) / divisor : value; }

/* Narrows rate to the smallest and largest rate of the direction's rates inside it. */
static void rate_round(const sound_stream_capabilities_t *capabilities, pcm_range_t *rate) {
    uint64_t minimum = UINT64_MAX, maximum = 0;
    for (unsigned index = 0; index < SOUND_RATE_COUNT; index++) {
        uint32_t value = sound_rate_values[index];
        if (!(capabilities->rates & (1u << index)) || value < rate->minimum || value > rate->maximum) continue;
        if (value < minimum) minimum = value;
        if (value > maximum) maximum = value;
    }
    rate->minimum = minimum;
    rate->maximum = maximum;
}

#define RANGE(parameter) constraints->intervals[(parameter) - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL]

/* The format mask and the sample width range narrow each other (Linux snd_pcm_hw_rule_format and _sample_bits). */
static int format_refine(const sound_stream_capabilities_t *capabilities, pcm_constraints_t *constraints) {
    constraints->format_bits &= capabilities->formats;
    pcm_range_t *sample_bits = &RANGE(SNDRV_PCM_HW_PARAM_SAMPLE_BITS);
    uint64_t minimum = UINT64_MAX, maximum = 0, kept = 0;
    for (uint32_t format = 0; format < PCM_FORMAT_WORDS * PCM_BITS_PER_WORD; format++) {
        uint32_t width = sound_format_width(format);
        if (!(constraints->format_bits & SOUND_FORMAT_BIT(format)) || width < sample_bits->minimum || width > sample_bits->maximum) continue;
        kept |= SOUND_FORMAT_BIT(format);
        if (width < minimum) minimum = width;
        if (width > maximum) maximum = width;
    }
    constraints->format_bits = kept;
    range_intersect(sample_bits, minimum, maximum);
    return kept ? 0 : -EINVAL;
}

/* frame bits = sample bits x channels, in both directions. */
static void frame_refine(pcm_constraints_t *constraints) {
    pcm_range_t *sample_bits = &RANGE(SNDRV_PCM_HW_PARAM_SAMPLE_BITS), *channels = &RANGE(SNDRV_PCM_HW_PARAM_CHANNELS);
    pcm_range_t *frame_bits = &RANGE(SNDRV_PCM_HW_PARAM_FRAME_BITS);
    range_intersect(frame_bits, sample_bits->minimum * channels->minimum, sample_bits->maximum * channels->maximum);
    if (sample_bits->maximum && sample_bits->minimum)
        range_intersect(channels, divide_up(frame_bits->minimum, sample_bits->maximum), frame_bits->maximum / sample_bits->minimum);
}

/* bytes = frames x frame bits / 8 for the period and the buffer. */
static void bytes_refine(pcm_constraints_t *constraints, int frames_parameter, int bytes_parameter) {
    const pcm_range_t *frame_bits = &RANGE(SNDRV_PCM_HW_PARAM_FRAME_BITS);
    pcm_range_t *frames = &RANGE(frames_parameter), *bytes = &RANGE(bytes_parameter);
    if (!frame_bits->minimum) return;
    range_intersect(frames, divide_up(bytes->minimum * PCM_BITS_PER_BYTE, frame_bits->maximum), bytes->maximum * PCM_BITS_PER_BYTE / frame_bits->minimum);
    range_intersect(bytes, frames->minimum * frame_bits->minimum / PCM_BITS_PER_BYTE, divide_up(frames->maximum * frame_bits->maximum, PCM_BITS_PER_BYTE));
}

/* time (microseconds) = frames / rate for the period and the buffer. */
static void time_refine(pcm_constraints_t *constraints, int frames_parameter, int time_parameter) {
    const pcm_range_t *rate = &RANGE(SNDRV_PCM_HW_PARAM_RATE);
    pcm_range_t *frames = &RANGE(frames_parameter), *time = &RANGE(time_parameter);
    range_intersect(frames, divide_up(time->minimum * rate->minimum, PCM_MICROSECONDS_PER_SECOND), time->maximum * rate->maximum / PCM_MICROSECONDS_PER_SECOND);
    if (rate->maximum)
        range_intersect(time, frames->minimum * PCM_MICROSECONDS_PER_SECOND / rate->maximum,
                        divide_up(frames->maximum * PCM_MICROSECONDS_PER_SECOND, rate->minimum));
}

/* buffer = period x periods, with the period a multiple of PCM_PERIOD_FRAMES_STEP. */
static void periods_refine(pcm_constraints_t *constraints) {
    pcm_range_t *periods = &RANGE(SNDRV_PCM_HW_PARAM_PERIODS);
    pcm_range_t *period = &RANGE(SNDRV_PCM_HW_PARAM_PERIOD_SIZE), *buffer = &RANGE(SNDRV_PCM_HW_PARAM_BUFFER_SIZE);
    period->minimum = divide_up(period->minimum, PCM_PERIOD_FRAMES_STEP) * PCM_PERIOD_FRAMES_STEP;
    period->maximum = period->maximum / PCM_PERIOD_FRAMES_STEP * PCM_PERIOD_FRAMES_STEP;
    range_intersect(buffer, period->minimum * periods->minimum, period->maximum * periods->maximum);
    range_intersect(period, divide_up(buffer->minimum, periods->maximum), periods->minimum ? buffer->maximum / periods->minimum : buffer->maximum);
    range_intersect(periods, divide_up(buffer->minimum, period->maximum), period->minimum ? buffer->maximum / period->minimum : periods->maximum);
}

static int ranges_empty(const pcm_constraints_t *constraints) {
    for (int index = 0; index < PCM_INTERVAL_COUNT; index++)
        if (constraints->intervals[index].minimum > constraints->intervals[index].maximum) return 1;
    return 0;
}

static int ranges_changed(const pcm_constraints_t *before, const pcm_constraints_t *after) {
    int changed = before->format_bits != after->format_bits;
    for (int index = 0; index < PCM_INTERVAL_COUNT; index++)
        changed |= before->intervals[index].minimum != after->intervals[index].minimum ||
                   before->intervals[index].maximum != after->intervals[index].maximum;
    return changed;
}

/* Narrows every range until the relations between format, channels, bytes, frames, time and periods hold; 0 or -EINVAL. */
static int constraints_refine(const sound_stream_capabilities_t *capabilities, pcm_constraints_t *constraints) {
    constraints->access_bits &= (1u << SNDRV_PCM_ACCESS_MMAP_INTERLEAVED) | (1u << SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    constraints->subformat_bits &= 1u << SNDRV_PCM_SUBFORMAT_STD;
    if (!constraints->access_bits || !constraints->subformat_bits) return -EINVAL;
    range_intersect(&RANGE(SNDRV_PCM_HW_PARAM_CHANNELS), capabilities->channels_minimum, capabilities->channels_maximum);
    range_intersect(&RANGE(SNDRV_PCM_HW_PARAM_PERIODS), PCM_PERIODS_MINIMUM, SOUND_PERIODS_MAXIMUM);
    range_intersect(&RANGE(SNDRV_PCM_HW_PARAM_BUFFER_BYTES), 0, SOUND_BUFFER_BYTES_MAXIMUM);
    range_intersect(&RANGE(SNDRV_PCM_HW_PARAM_PERIOD_BYTES), 0, SOUND_BUFFER_BYTES_MAXIMUM / PCM_PERIODS_MINIMUM);
    range_intersect(&RANGE(SNDRV_PCM_HW_PARAM_PERIOD_SIZE), PCM_PERIOD_FRAMES_MINIMUM, UINT64_MAX);
    for (int round = 0; round < PCM_REFINE_ROUNDS; round++) {
        pcm_constraints_t before = *constraints;
        rate_round(capabilities, &RANGE(SNDRV_PCM_HW_PARAM_RATE));
        if (format_refine(capabilities, constraints) != 0) return -EINVAL;
        frame_refine(constraints);
        bytes_refine(constraints, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, SNDRV_PCM_HW_PARAM_PERIOD_BYTES);
        bytes_refine(constraints, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, SNDRV_PCM_HW_PARAM_BUFFER_BYTES);
        time_refine(constraints, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, SNDRV_PCM_HW_PARAM_PERIOD_TIME);
        time_refine(constraints, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, SNDRV_PCM_HW_PARAM_BUFFER_TIME);
        periods_refine(constraints);
        if (ranges_empty(constraints)) return -EINVAL;
        if (!ranges_changed(&before, constraints)) break;
    }
    return 0;
}

static void constraints_read(pcm_constraints_t *constraints, const struct snd_pcm_hw_params *params) {
    constraints->access_bits = params->masks[SNDRV_PCM_HW_PARAM_ACCESS].bits[0];
    const uint32_t *format_words = params->masks[SNDRV_PCM_HW_PARAM_FORMAT].bits;
    constraints->format_bits = format_words[0] | (uint64_t)format_words[1] << PCM_BITS_PER_WORD;
    constraints->subformat_bits = params->masks[SNDRV_PCM_HW_PARAM_SUBFORMAT].bits[0];
    for (int index = 0; index < PCM_INTERVAL_COUNT; index++) constraints->intervals[index] = interval_to_range(&params->intervals[index]);
}

static int interval_inexact(int parameter) {
    return parameter == SNDRV_PCM_HW_PARAM_PERIOD_TIME || parameter == SNDRV_PCM_HW_PARAM_BUFFER_TIME ||
           parameter == SNDRV_PCM_HW_PARAM_TICK_TIME;
}

/* Writes one refined mask (two words for formats) and reports whether it changed. */
static int mask_write(struct snd_mask *mask, uint64_t value, int words) {
    int differs = 0;
    for (int word = 0; word < 8; word++) {
        uint32_t refined = word < words ? (uint32_t)(value >> (word * PCM_BITS_PER_WORD)) : 0;
        differs |= mask->bits[word] != refined;
        mask->bits[word] = refined;
    }
    return differs;
}

static uint32_t constraints_sample_bits(const pcm_constraints_t *constraints) {
    return (uint32_t)constraints->intervals[SNDRV_PCM_HW_PARAM_SAMPLE_BITS - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].maximum;
}

static void constraints_write(const pcm_constraints_t *constraints, struct snd_pcm_hw_params *params, const sound_card_t *card) {
    uint32_t changed = 0;
    if (mask_write(&params->masks[SNDRV_PCM_HW_PARAM_ACCESS], constraints->access_bits, 1)) changed |= 1u << SNDRV_PCM_HW_PARAM_ACCESS;
    if (mask_write(&params->masks[SNDRV_PCM_HW_PARAM_FORMAT], constraints->format_bits, PCM_FORMAT_WORDS)) changed |= 1u << SNDRV_PCM_HW_PARAM_FORMAT;
    if (mask_write(&params->masks[SNDRV_PCM_HW_PARAM_SUBFORMAT], constraints->subformat_bits, 1)) changed |= 1u << SNDRV_PCM_HW_PARAM_SUBFORMAT;
    for (int index = 0; index < PCM_INTERVAL_COUNT; index++) {
        int parameter = index + SNDRV_PCM_HW_PARAM_FIRST_INTERVAL;
        struct snd_interval *interval = &params->intervals[index];
        const pcm_range_t *range = &constraints->intervals[index];
        if (parameter == SNDRV_PCM_HW_PARAM_TICK_TIME) continue;
        struct snd_interval refined = { (uint32_t)range->minimum, range->maximum > UINT32_MAX ? UINT32_MAX : (uint32_t)range->maximum,
                                        interval_inexact(parameter) ? 0 : SNDRV_INTERVAL_INTEGER };
        if (refined.min != interval->min || refined.max != interval->max || refined.flags != interval->flags) changed |= 1u << parameter;
        *interval = refined;
    }
    params->cmask = changed;
    params->rmask = 0;
    params->info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID | SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BLOCK_TRANSFER |
                   (card->can_pause ? SNDRV_PCM_INFO_PAUSE : 0) |
                   (card->operations->stream_application_moved ? SNDRV_PCM_INFO_SYNC_APPLPTR : 0);
    params->msbits = constraints_sample_bits(constraints);
    pcm_range_t rate = constraints->intervals[SNDRV_PCM_HW_PARAM_RATE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
    params->rate_num = rate.minimum == rate.maximum ? (uint32_t)rate.minimum : 0;
    params->rate_den = rate.minimum == rate.maximum ? 1 : 0;
    params->fifo_size = 0;
}

static const sound_stream_capabilities_t *pcm_capabilities(const sound_pcm_t *pcm) { return &pcm->card->capabilities[pcm->direction]; }

static int64_t pcm_hw_refine(sound_pcm_t *pcm, uint64_t argument) {
    struct snd_pcm_hw_params params;
    if (copy_from_user(&params, argument, sizeof(params))) return -EFAULT;
    pcm_constraints_t constraints = { 0 };
    constraints_read(&constraints, &params);
    if (constraints_refine(pcm_capabilities(pcm), &constraints) != 0) return -EINVAL;
    constraints_write(&constraints, &params, pcm->card);
    return copy_to_user(argument, &params, sizeof(params));
}

static void range_fix(pcm_range_t *range, uint64_t value) { range->minimum = range->maximum = value; }

/* Linux snd_pcm_hw_params_choose: first access and format, fewest channels, smallest rate and period, then the largest buffer. */
static int constraints_choose(const sound_stream_capabilities_t *capabilities, pcm_constraints_t *choice) {
    if (constraints_refine(capabilities, choice) != 0) return -EINVAL;
    choice->access_bits &= -choice->access_bits;
    choice->format_bits &= -choice->format_bits;
    static const int fixed_to_minimum[] = { SNDRV_PCM_HW_PARAM_CHANNELS, SNDRV_PCM_HW_PARAM_RATE, SNDRV_PCM_HW_PARAM_PERIOD_SIZE };
    for (unsigned index = 0; index < sizeof(fixed_to_minimum) / sizeof(fixed_to_minimum[0]); index++) {
        pcm_range_t *range = &choice->intervals[fixed_to_minimum[index] - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
        range_fix(range, range->minimum);
        if (constraints_refine(capabilities, choice) != 0) return -EINVAL;
    }
    pcm_range_t *buffer = &choice->intervals[SNDRV_PCM_HW_PARAM_BUFFER_SIZE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
    range_fix(buffer, buffer->maximum);
    return constraints_refine(capabilities, choice);
}

static uint32_t chosen_value(const pcm_constraints_t *choice, int parameter) {
    return (uint32_t)choice->intervals[parameter - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].minimum;
}

/* The chosen geometry, or -EINVAL when the driver has no stream for this rate, format and channel count. */
static int pcm_geometry_set(sound_pcm_t *pcm, const pcm_constraints_t *choice) {
    uint32_t format = (uint32_t)__builtin_ctzll(choice->format_bits);
    uint32_t channels = chosen_value(choice, SNDRV_PCM_HW_PARAM_CHANNELS);
    sound_stream_setup_t setup = { .rate = chosen_value(choice, SNDRV_PCM_HW_PARAM_RATE), .format = format, .channels = channels,
                                   .frame_bytes = sound_format_width(format) / PCM_BITS_PER_BYTE * channels };
    if (pcm->card->operations->stream_supported && !pcm->card->operations->stream_supported(pcm->card, pcm->direction, &setup)) return -EINVAL;
    pcm->access = choice->access_bits == (1u << SNDRV_PCM_ACCESS_MMAP_INTERLEAVED) ? SNDRV_PCM_ACCESS_MMAP_INTERLEAVED : SNDRV_PCM_ACCESS_RW_INTERLEAVED;
    pcm->rate = setup.rate;
    pcm->format = format;
    pcm->channels = channels;
    pcm->sample_bits = sound_format_width(format);
    pcm->frame_bytes = setup.frame_bytes;
    pcm->period_size = chosen_value(choice, SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
    pcm->buffer_size = chosen_value(choice, SNDRV_PCM_HW_PARAM_BUFFER_SIZE);
    return 0;
}

/* mmap reads the buffer without the card lock (it runs under the address-space lock), so the address is published last. */
static int pcm_buffer_allocate(sound_pcm_t *pcm) {
    dma_buffer_t buffer;
    if (!dma_allocate(PCM_BUFFER_PAGES, pcm->card->dma_limit, &buffer)) return -1;
    pcm->buffer.physical_address = buffer.physical_address;
    __atomic_store_n(&pcm->buffer.virtual_address, buffer.virtual_address, __ATOMIC_RELEASE);
    return 0;
}

static int64_t pcm_hw_params(sound_pcm_t *pcm, uint64_t argument) {
    if (pcm_running(pcm) || pcm->state == SNDRV_PCM_STATE_PAUSED) return -EBADFD;
    struct snd_pcm_hw_params params;
    if (copy_from_user(&params, argument, sizeof(params))) return -EFAULT;
    pcm_constraints_t choice = { 0 };
    constraints_read(&choice, &params);
    if (constraints_choose(pcm_capabilities(pcm), &choice) != 0 || pcm_geometry_set(pcm, &choice) != 0) return -EINVAL;
    if (!pcm->buffer.virtual_address && pcm_buffer_allocate(pcm) != 0) return -ENOMEM;
    sound_bytes_zero(pcm->buffer.virtual_address, SOUND_BUFFER_BYTES_MAXIMUM);
    pcm->boundary = pcm->buffer_size;
    while (pcm->boundary * 2 <= PCM_BOUNDARY_LIMIT - pcm->buffer_size) pcm->boundary *= 2;
    pcm->start_threshold = 1;
    pcm->stop_threshold = pcm->buffer_size;
    pcm->control->avail_min = pcm->period_size;
    state_set(pcm, SNDRV_PCM_STATE_SETUP);
    constraints_write(&choice, &params, pcm->card);
    return copy_to_user(argument, &params, sizeof(params));
}

static int64_t pcm_sw_params(sound_pcm_t *pcm, uint64_t argument) {
    if (pcm->state == SNDRV_PCM_STATE_OPEN) return -EBADFD;
    struct snd_pcm_sw_params params;
    if (copy_from_user(&params, argument, sizeof(params))) return -EFAULT;
    if (params.tstamp_mode < 0 || params.tstamp_mode > 1 || params.tstamp_type > SNDRV_PCM_TSTAMP_TYPE_MONOTONIC_RAW ||
        params.avail_min == 0) return -EINVAL;
    pcm->timestamp_type = params.tstamp_type;
    pcm->start_threshold = params.start_threshold;
    pcm->stop_threshold = params.stop_threshold;
    pcm->control->avail_min = params.avail_min;
    return 0;
}

/* ── Status ───────────────────────────────────────────────────────────── */

static int64_t pcm_status(sound_pcm_t *pcm, uint64_t argument) {
    struct snd_pcm_status status;
    sound_bytes_zero(&status, sizeof(status));
    pcm_update_hardware_pointer(pcm);
    status.state = pcm->state;
    timespec_set(&status.trigger_tstamp, pcm->trigger_nanoseconds);
    timespec_set(&status.tstamp, pcm_now(pcm));
    status.appl_ptr = pcm->control->appl_ptr;
    status.hw_ptr = pcm->status->hw_ptr;
    if (pcm->state != SNDRV_PCM_STATE_OPEN) {
        status.avail = pcm_avail(pcm);
        status.delay = pcm->direction == SOUND_DIRECTION_PLAYBACK ? (int64_t)pcm_hardware_avail(pcm) : (int64_t)status.avail;
    }
    status.avail_max = status.avail > pcm->avail_max ? status.avail : pcm->avail_max;
    pcm->avail_max = 0;
    timespec_set(&status.driver_tstamp, pcm_now(pcm));
    return copy_to_user(argument, &status, sizeof(status));
}

static int64_t pcm_sync_pointer(sound_pcm_t *pcm, uint64_t argument) {
    struct snd_pcm_sync_ptr sync;
    if (copy_from_user(&sync, argument, sizeof(sync))) return -EFAULT;
    if (sync.flags & SNDRV_PCM_SYNC_PTR_HWSYNC) pcm_update_hardware_pointer(pcm);
    if (!(sync.flags & SNDRV_PCM_SYNC_PTR_APPL)) {
        if (sync.c.control.appl_ptr != pcm->control->appl_ptr) {
            pcm->control->appl_ptr = sync.c.control.appl_ptr % (pcm->boundary ? pcm->boundary : 1);
            application_moved(pcm);
        }
    } else {
        sync.c.control.appl_ptr = pcm->control->appl_ptr;
    }
    if (!(sync.flags & SNDRV_PCM_SYNC_PTR_AVAIL_MIN)) pcm->control->avail_min = sync.c.control.avail_min;
    else sync.c.control.avail_min = pcm->control->avail_min;
    sync.s.status.state = pcm->state;
    sync.s.status.hw_ptr = pcm->status->hw_ptr;
    sync.s.status.tstamp.tv_sec = pcm->status->tstamp.tv_sec;
    sync.s.status.tstamp.tv_nsec = pcm->status->tstamp.tv_nsec;
    sync.s.status.suspended_state = SNDRV_PCM_STATE_OPEN;
    return copy_to_user(argument, &sync, sizeof(sync));
}

/* ── Transfers ────────────────────────────────────────────────────────── */

static int pcm_transfer_allowed(const sound_pcm_t *pcm) {
    switch (pcm->state) {
    case SNDRV_PCM_STATE_PREPARED:
    case SNDRV_PCM_STATE_RUNNING:
    case SNDRV_PCM_STATE_PAUSED: return 0;
    case SNDRV_PCM_STATE_XRUN:   return -EPIPE;
    case SNDRV_PCM_STATE_DISCONNECTED: return -ENODEV;
    default:                     return -EBADFD;
    }
}

/* WRITEI / READI. Blocks while the ring is full (empty) like a blocking ALSA file: device files cannot see O_NONBLOCK yet. */
static int64_t pcm_transfer(sound_pcm_t *pcm, uint64_t argument) {
    struct snd_xferi transfer;
    if (copy_from_user(&transfer, argument, sizeof(transfer))) return -EFAULT;
    int allowed = pcm_transfer_allowed(pcm);
    if (allowed) return allowed;
    int is_playback = pcm->direction == SOUND_DIRECTION_PLAYBACK;
    if (!is_playback && pcm->state == SNDRV_PCM_STATE_PREPARED && transfer.frames >= pcm->start_threshold) pcm_start(pcm);
    uint64_t done = 0;
    int64_t error = 0;
    uint64_t deadline = tick_count + PCM_WRITE_TIMEOUT_TICKS;
    while (done < transfer.frames) {
        pcm_update_hardware_pointer(pcm);
        if ((error = pcm_transfer_allowed(pcm))) break;
        uint64_t avail = pcm_avail(pcm);
        if (!avail) {
            if (tick_count >= deadline) { error = -EIO; break; }
            if (pcm_wait(pcm, deadline) == WAIT_INTERRUPTED) { error = -EINTR; break; }
            continue;
        }
        deadline = tick_count + PCM_WRITE_TIMEOUT_TICKS;
        uint64_t offset = pcm->control->appl_ptr % pcm->buffer_size;
        uint64_t chunk = transfer.frames - done;
        if (chunk > avail) chunk = avail;
        if (chunk > pcm->buffer_size - offset) chunk = pcm->buffer_size - offset;
        uint8_t *ring = (uint8_t *)pcm->buffer.virtual_address + offset * pcm->frame_bytes;
        uint64_t user = transfer.buf + done * pcm->frame_bytes;
        if ((is_playback ? copy_from_user(ring, user, chunk * pcm->frame_bytes)
                         : copy_to_user(user, ring, chunk * pcm->frame_bytes)) < 0) { error = -EFAULT; break; }
        pcm->control->appl_ptr = (pcm->control->appl_ptr + chunk) % pcm->boundary;
        done += chunk;
        application_moved(pcm);
        if (is_playback && pcm->state == SNDRV_PCM_STATE_PREPARED && pcm_hardware_avail(pcm) >= pcm->start_threshold) pcm_start(pcm);
    }
    transfer.result = done ? (int64_t)done : error;
    if (copy_to_user(argument, &transfer, sizeof(transfer))) return -EFAULT;
    return done ? 0 : error;
}

static int64_t pcm_drain(sound_pcm_t *pcm) {
    if (pcm->state == SNDRV_PCM_STATE_OPEN) return -EBADFD;
    if (pcm->direction == SOUND_DIRECTION_CAPTURE || pcm->state != SNDRV_PCM_STATE_RUNNING) {
        pcm_stop(pcm, SNDRV_PCM_STATE_SETUP);
        return 0;
    }
    state_set(pcm, SNDRV_PCM_STATE_DRAINING);
    while (pcm->state == SNDRV_PCM_STATE_DRAINING) {
        pcm_update_hardware_pointer(pcm);
        if (pcm->state != SNDRV_PCM_STATE_DRAINING) break;
        if (pcm_wait(pcm, tick_count + PCM_WRITE_TIMEOUT_TICKS) == WAIT_INTERRUPTED) return -EINTR;
    }
    return pcm->state == SNDRV_PCM_STATE_DISCONNECTED ? -ENODEV : 0;
}

/* REWIND and FORWARD move appl_ptr and write the frames actually moved back through the pointer. */
static int64_t pcm_move_application(sound_pcm_t *pcm, uint64_t argument, int forward) {
    uint64_t frames;
    if (copy_from_user(&frames, argument, sizeof(frames))) return -EFAULT;
    if (pcm->state == SNDRV_PCM_STATE_OPEN || pcm->state == SNDRV_PCM_STATE_SETUP) return -EBADFD;
    pcm_update_hardware_pointer(pcm);
    uint64_t limit = forward ? pcm_avail(pcm) : pcm_hardware_avail(pcm);
    if (frames > limit) frames = limit;
    pcm->control->appl_ptr = (pcm->control->appl_ptr + (forward ? frames : pcm->boundary - frames)) % pcm->boundary;
    application_moved(pcm);
    return copy_to_user(argument, &frames, sizeof(frames));
}

static int64_t pcm_info(sound_pcm_t *pcm, uint64_t argument) {
    struct snd_pcm_info info;
    sound_bytes_zero(&info, sizeof(info));
    info.stream = pcm->direction == SOUND_DIRECTION_PLAYBACK ? SNDRV_PCM_STREAM_PLAYBACK : SNDRV_PCM_STREAM_CAPTURE;
    info.card = pcm->card->index;
    sound_text_copy(info.id, pcm->card->driver, sizeof(info.id));
    sound_text_copy(info.name, pcm->card->name, sizeof(info.name));
    sound_text_copy(info.subname, "subdevice #0", sizeof(info.subname));
    info.subdevices_count = 1;
    info.subdevices_avail = pcm->open ? 0 : 1;
    return copy_to_user(argument, &info, sizeof(info));
}

int64_t sound_pcm_card_info(sound_card_t *card, uint64_t argument) {
    struct snd_pcm_info request;
    if (copy_from_user(&request, argument, sizeof(request))) return -EFAULT;
    if (request.device != 0 || request.subdevice != 0 || request.stream < 0 || request.stream >= SOUND_DIRECTION_COUNT) return -ENXIO;
    sound_pcm_t *pcm = card->streams[request.stream];
    return pcm ? pcm_info(pcm, argument) : -ENOENT;
}

static int64_t write_integer(uint64_t argument, int64_t value, uint64_t size) {
    return copy_to_user(argument, &value, size);
}

static int64_t pcm_channel_info(sound_pcm_t *pcm, uint64_t argument) {
    struct snd_pcm_channel_info channel;
    if (copy_from_user(&channel, argument, sizeof(channel))) return -EFAULT;
    if (pcm->state == SNDRV_PCM_STATE_OPEN) return -EBADFD;
    if (channel.channel >= pcm->channels) return -EINVAL;
    channel.offset = SNDRV_PCM_MMAP_OFFSET_DATA;
    channel.first = channel.channel * pcm->sample_bits;
    channel.step = pcm->frame_bytes * PCM_BITS_PER_BYTE;
    return copy_to_user(argument, &channel, sizeof(channel));
}

static int64_t pcm_reset(sound_pcm_t *pcm) {
    if (pcm->state == SNDRV_PCM_STATE_OPEN || pcm->state == SNDRV_PCM_STATE_SETUP) return -EBADFD;
    pcm_update_hardware_pointer(pcm);
    pcm->control->appl_ptr = pcm->status->hw_ptr;
    application_moved(pcm);
    return 0;
}

static int64_t pcm_pause(sound_pcm_t *pcm, uint64_t argument) {
    int32_t pause;
    if (!pcm->card->can_pause) return -ENOSYS;
    if (copy_from_user(&pause, argument, sizeof(pause))) return -EFAULT;
    if (pause && pcm->state == SNDRV_PCM_STATE_RUNNING) {
        pcm_update_hardware_pointer(pcm);
        state_set(pcm, SNDRV_PCM_STATE_PAUSED);
        pcm->card->operations->stream_stop(pcm->card, pcm->direction);
        return 0;
    }
    if (!pause && pcm->state == SNDRV_PCM_STATE_PAUSED) {
        pcm->interrupts_seen = __atomic_load_n(&pcm->period_interrupts, __ATOMIC_SEQ_CST);
        state_set(pcm, SNDRV_PCM_STATE_RUNNING);
        pcm->card->operations->stream_start(pcm->card, pcm->direction);
        return 0;
    }
    return -EBADFD;
}

static int64_t pcm_ioctl_locked(sound_pcm_t *pcm, uint64_t request, uint64_t argument) {
    int32_t integer;
    switch ((uint32_t)request) {
    case SNDRV_PCM_IOCTL_PVERSION:      return write_integer(argument, SNDRV_PCM_VERSION, sizeof(int32_t));
    case SNDRV_PCM_IOCTL_INFO:          return pcm_info(pcm, argument);
    case SNDRV_PCM_IOCTL_TSTAMP:        return 0;
    case SNDRV_PCM_IOCTL_USER_PVERSION: return copy_from_user(&integer, argument, sizeof(integer));
    case SNDRV_PCM_IOCTL_TTSTAMP:
        if (copy_from_user(&integer, argument, sizeof(integer))) return -EFAULT;
        if (integer < 0 || integer > SNDRV_PCM_TSTAMP_TYPE_MONOTONIC_RAW) return -EINVAL;
        pcm->timestamp_type = (uint32_t)integer;
        return 0;
    case SNDRV_PCM_IOCTL_HW_REFINE:     return pcm_hw_refine(pcm, argument);
    case SNDRV_PCM_IOCTL_HW_PARAMS:     return pcm_hw_params(pcm, argument);
    case SNDRV_PCM_IOCTL_HW_FREE:
        if (pcm_running(pcm) || pcm->state == SNDRV_PCM_STATE_PAUSED) return -EBADFD;
        state_set(pcm, SNDRV_PCM_STATE_OPEN);
        return 0;
    case SNDRV_PCM_IOCTL_SW_PARAMS:     return pcm_sw_params(pcm, argument);
    case SNDRV_PCM_IOCTL_STATUS:
    case SNDRV_PCM_IOCTL_STATUS_EXT:    return pcm_status(pcm, argument);
    case SNDRV_PCM_IOCTL_SYNC_PTR:      return pcm_sync_pointer(pcm, argument);
    case SNDRV_PCM_IOCTL_HWSYNC:
        if (pcm->state == SNDRV_PCM_STATE_XRUN) return -EPIPE;
        pcm_update_hardware_pointer(pcm);
        return 0;
    case SNDRV_PCM_IOCTL_DELAY:
        if (pcm->state == SNDRV_PCM_STATE_XRUN) return -EPIPE;
        if (pcm->state == SNDRV_PCM_STATE_OPEN || pcm->state == SNDRV_PCM_STATE_SETUP) return -EBADFD;
        pcm_update_hardware_pointer(pcm);
        return write_integer(argument, (int64_t)(pcm->direction == SOUND_DIRECTION_PLAYBACK ? pcm_hardware_avail(pcm) : pcm_avail(pcm)),
                             sizeof(int64_t));
    case SNDRV_PCM_IOCTL_CHANNEL_INFO:  return pcm_channel_info(pcm, argument);
    case SNDRV_PCM_IOCTL_PREPARE:       return pcm_prepare(pcm);
    case SNDRV_PCM_IOCTL_RESET:         return pcm_reset(pcm);
    case SNDRV_PCM_IOCTL_START:         return pcm_start(pcm);
    case SNDRV_PCM_IOCTL_DROP:
        if (pcm->state == SNDRV_PCM_STATE_OPEN) return -EBADFD;
        pcm_stop(pcm, SNDRV_PCM_STATE_SETUP);
        return 0;
    case SNDRV_PCM_IOCTL_DRAIN:         return pcm_drain(pcm);
    case SNDRV_PCM_IOCTL_PAUSE:         return pcm_pause(pcm, argument);
    case SNDRV_PCM_IOCTL_REWIND:        return pcm_move_application(pcm, argument, 0);
    case SNDRV_PCM_IOCTL_FORWARD:       return pcm_move_application(pcm, argument, 1);
    case SNDRV_PCM_IOCTL_RESUME:        return -ENOSYS;
    case SNDRV_PCM_IOCTL_XRUN:
        if (pcm->state == SNDRV_PCM_STATE_OPEN || pcm->state == SNDRV_PCM_STATE_SETUP) return -EBADFD;
        pcm_stop(pcm, SNDRV_PCM_STATE_XRUN);
        return 0;
    case SNDRV_PCM_IOCTL_WRITEI_FRAMES:
        return pcm->direction == SOUND_DIRECTION_PLAYBACK ? pcm_transfer(pcm, argument) : -EINVAL;
    case SNDRV_PCM_IOCTL_READI_FRAMES:
        return pcm->direction == SOUND_DIRECTION_CAPTURE ? pcm_transfer(pcm, argument) : -EINVAL;
    default:                            return -ENOTTY;
    }
}

static int64_t pcm_ioctl(vnode_t *vnode, uint64_t request, uint64_t argument) {
    sound_pcm_t *pcm = vnode->private;
    sleep_lock_acquire(&pcm->card->lock);
    int64_t result = pcm->card->disconnected ? -ENODEV : pcm_ioctl_locked(pcm, request, argument);
    sleep_lock_release(&pcm->card->lock);
    return result;
}

/* Linux snd_pcm_poll: ready once avail_min frames can move; error outside the running states. */
static int pcm_poll_events(sound_pcm_t *pcm) {
    int ready = pcm->direction == SOUND_DIRECTION_PLAYBACK ? POLLOUT | POLLWRNORM : POLLIN | POLLRDNORM;
    if (pcm->card->disconnected) return ready | POLLERR | POLLHUP;
    pcm_update_hardware_pointer(pcm);
    switch (pcm->state) {
    case SNDRV_PCM_STATE_RUNNING:
    case SNDRV_PCM_STATE_PREPARED:
    case SNDRV_PCM_STATE_PAUSED:   return pcm_avail(pcm) >= pcm->control->avail_min ? ready : 0;
    case SNDRV_PCM_STATE_DRAINING: return ready;
    default:                       return ready | POLLERR;
    }
}

static int pcm_poll(vnode_t *vnode, int events, poll_table_t *table) {
    (void)events;
    sound_pcm_t *pcm = vnode->private;
    poll_wait(table, &pcm->queue);
    sleep_lock_acquire(&pcm->card->lock);
    int ready = pcm_poll_events(pcm);
    sleep_lock_release(&pcm->card->lock);
    return ready;
}

/* Without the card lock: a card-lock holder may fault on user memory, which needs the address-space lock mmap holds. */
static uint64_t pcm_mmap_physical(vnode_t *vnode, uint64_t offset, uint64_t *size) {
    sound_pcm_t *pcm = vnode->private;
    if (__atomic_load_n(&pcm->card->disconnected, __ATOMIC_ACQUIRE)) return 0;
    if (offset == SNDRV_PCM_MMAP_OFFSET_STATUS_OLD || offset == SNDRV_PCM_MMAP_OFFSET_STATUS_NEW) {
        *size = PCM_PAGE_SIZE;
        return pcm->status_page.physical_address;
    }
    if (offset == SNDRV_PCM_MMAP_OFFSET_CONTROL_OLD || offset == SNDRV_PCM_MMAP_OFFSET_CONTROL_NEW) {
        // Drivers that queue periods must see every appl_ptr move, so alsa-lib falls back to SYNC_PTR (Linux SYNC_APPLPTR).
        if (pcm->card->operations->stream_application_moved) return 0;
        *size = PCM_PAGE_SIZE;
        return pcm->control_page.physical_address;
    }
    if (!__atomic_load_n(&pcm->buffer.virtual_address, __ATOMIC_ACQUIRE) || __atomic_load_n(&pcm->state, __ATOMIC_RELAXED) == SNDRV_PCM_STATE_OPEN
        || offset >= SOUND_BUFFER_BYTES_MAXIMUM) return 0;
    *size = SOUND_BUFFER_BYTES_MAXIMUM - offset;
    return pcm->buffer.physical_address + offset;
}

static int pcm_open_locked(sound_pcm_t *pcm) {
    if (pcm->card->disconnected) return -ENODEV;
    if (pcm->open) return -EBUSY;
    if (!pcm->status_page.virtual_address) {
        if (!dma_allocate(1, DMA_LIMIT_64_BIT, &pcm->status_page)) return -ENOMEM;
        if (!dma_allocate(1, DMA_LIMIT_64_BIT, &pcm->control_page)) {
            dma_free(pcm->status_page.physical_address, 1);
            pcm->status_page.virtual_address = NULL;
            return -ENOMEM;
        }
        pcm->status = pcm->status_page.virtual_address;
        pcm->control = pcm->control_page.virtual_address;
    }
    sound_bytes_zero(pcm->status_page.virtual_address, PCM_PAGE_SIZE);
    sound_bytes_zero(pcm->control_page.virtual_address, PCM_PAGE_SIZE);
    pcm->open = 1;
    pcm->timestamp_type = SNDRV_PCM_TSTAMP_TYPE_GETTIMEOFDAY;
    state_set(pcm, SNDRV_PCM_STATE_OPEN);
    return 0;
}

static int pcm_open(vnode_t *vnode, struct open_file *file) {
    sound_pcm_t *pcm = vnode->private;
    sleep_lock_acquire(&pcm->card->lock);
    int result = pcm_open_locked(pcm);
    sleep_lock_release(&pcm->card->lock);
    if (result == 0) sound_file_attach(file);
    return result;
}

static void pcm_close(vnode_t *vnode, struct open_file *file) {
    (void)file;
    sound_pcm_t *pcm = vnode->private;
    sleep_lock_acquire(&pcm->card->lock);
    if (!pcm->card->disconnected) {
        pcm_stop(pcm, SNDRV_PCM_STATE_OPEN);
        if (pcm->card->operations->stream_close) pcm->card->operations->stream_close(pcm->card, pcm->direction);
    }
    pcm->open = 0;
    sleep_lock_release(&pcm->card->lock);
}

static void pcm_release(vnode_t *vnode) {
    sound_pcm_t *pcm = vnode->private;
    sound_node_release(vnode, pcm->card);
}

static vnode_ops_t pcm_operations = {
    .open = pcm_open, .close = pcm_close, .release = pcm_release, .poll = pcm_poll, .ioctl = pcm_ioctl,
    .mmap_phys = pcm_mmap_physical,
};

int sound_pcm_create(sound_card_t *card, int direction, void *directory) {
    sound_pcm_t *pcm = kmalloc(sizeof(sound_pcm_t));
    if (!pcm) return -1;
    sound_bytes_zero(pcm, sizeof(*pcm));
    pcm->card = card;
    pcm->direction = direction;
    const char name[] = { 'p', 'c', 'm', 'C', (char)('0' + card->index), 'D', '0', direction == SOUND_DIRECTION_PLAYBACK ? 'p' : 'c', 0 };
    sound_bytes_copy(pcm->node_name, name, sizeof(name));
    uint32_t minor = (uint32_t)card->index * SOUND_MINORS_PER_CARD +
                     (direction == SOUND_DIRECTION_PLAYBACK ? SOUND_MINOR_PLAYBACK : SOUND_MINOR_CAPTURE);
    if (sound_node_create(&(sound_node_t){ directory, pcm->node_name, &pcm_operations, pcm, &card->pcm_devices[direction],
                                           &card->device, minor }) != 0) {
        kfree(pcm);
        return -1;
    }
    card->streams[direction] = pcm;
    return 0;
}

void sound_pcm_disconnect(sound_card_t *card, int direction) {
    sound_pcm_t *pcm = card->streams[direction];
    if (pcm->open) state_set(pcm, SNDRV_PCM_STATE_DISCONNECTED);
    pcm_wake(pcm);
}

/* The last card reference is gone: no file, mapping or service pass can reach the stream. */
void sound_pcm_free(sound_card_t *card, int direction) {
    sound_pcm_t *pcm = card->streams[direction];
    if (!pcm) return;
    if (pcm->buffer.virtual_address) dma_free(pcm->buffer.physical_address, PCM_BUFFER_PAGES);
    if (pcm->status_page.virtual_address) {
        dma_free(pcm->status_page.physical_address, 1);
        dma_free(pcm->control_page.physical_address, 1);
    }
    linux_wait_queue_destroy(&pcm->queue);
    kfree(pcm);
    card->streams[direction] = NULL;
}

uint64_t sound_pcm_application_pointer(sound_card_t *card, int direction) {
    sound_pcm_t *pcm = card->streams[direction];
    return pcm->control->appl_ptr;
}
