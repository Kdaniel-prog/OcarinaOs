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
#define PCM_SAMPLE_BITS             16
#define PCM_FRAME_BITS              (SOUND_FRAME_BYTES * 8)
#define PCM_REFINE_ROUNDS           16
#define PCM_MICROSECONDS_PER_SECOND 1000000ull
#define PCM_NANOSECONDS_PER_SECOND  1000000000ull
#define PCM_WRITE_TIMEOUT_TICKS     (10 * SYSTEM_TIMER_TICKS_PER_SECOND)   /* Linux gives up on a stalled stream after 10 s */
#define PCM_BOUNDARY_LIMIT          0x7FFFFFFFFFFFFFFFull
#define PCM_INTERVAL_COUNT          (SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL + 1)
#define PCM_NAME_LENGTH             16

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
} sound_pcm_t;

/* Closed integer range used while refining; hw_params intervals convert to and from it. */
typedef struct { uint64_t minimum, maximum; } pcm_range_t;

typedef struct {
    uint32_t    access_bits;
    uint32_t    format_bits;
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

static void state_set(sound_pcm_t *pcm, int state) {
    pcm->state = state;
    pcm->status->state = state;
    linux_wait_queue_wake_all(&pcm->queue);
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
    if (!was_active) return;
    pcm->card->operations->stream_stop(pcm->card, pcm->direction);
    serial_puts("[ALSA] ");
    serial_puts(pcm->node_name);
    serial_puts(new_state == SNDRV_PCM_STATE_XRUN ? ": xrun after " : ": stopped after ");
    serial_put_decimal(__atomic_load_n(&pcm->period_interrupts, __ATOMIC_SEQ_CST) - pcm->interrupts_at_start);
    serial_puts(" period interrupts, hw_ptr ");
    serial_put_decimal(pcm->status->hw_ptr);
    serial_puts("\n");
}

/* Waits for the services thread's wake-up without the card lock, which that thread needs to update the pointers. */
static int pcm_wait(sound_pcm_t *pcm, uint64_t deadline_tick) {
    sleep_lock_release(&pcm->card->lock);
    int result = linux_wait_queue_sleep(&pcm->queue, deadline_tick);
    sleep_lock_acquire(&pcm->card->lock);
    return result;
}

/* Linux snd_pcm_update_hw_ptr: position register plus the period interrupt count, so a missed buffer wrap is still counted. */
static void pcm_update_hardware_pointer(sound_pcm_t *pcm) {
    if (!pcm_running(pcm)) return;
    uint32_t position = pcm->card->operations->stream_position(pcm->card, pcm->direction) / SOUND_FRAME_BYTES;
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
    linux_wait_queue_wake_all(&pcm->queue);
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
        .rate = pcm->rate, .buffer_physical = pcm->buffer.physical_address,
        .buffer_bytes = (uint32_t)(pcm->buffer_size * SOUND_FRAME_BYTES), .period_bytes = (uint32_t)(pcm->period_size * SOUND_FRAME_BYTES),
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

static const uint32_t pcm_rates[] = { 44100, 48000 };

static void rate_round(const sound_card_t *card, pcm_range_t *rate) {
    uint64_t minimum = UINT64_MAX, maximum = 0;
    for (unsigned index = 0; index < sizeof(pcm_rates) / sizeof(pcm_rates[0]); index++) {
        if (!(card->rates & (1u << index)) || pcm_rates[index] < rate->minimum || pcm_rates[index] > rate->maximum) continue;
        if (pcm_rates[index] < minimum) minimum = pcm_rates[index];
        if (pcm_rates[index] > maximum) maximum = pcm_rates[index];
    }
    rate->minimum = minimum;
    rate->maximum = maximum;
}

#define RANGE(parameter) constraints->intervals[(parameter) - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL]

/* Narrows every range until the relations size = bytes / 4 = time * rate and buffer = period * periods hold; 0 or -EINVAL. */
static int constraints_refine(const sound_card_t *card, pcm_constraints_t *constraints) {
    constraints->access_bits &= (1u << SNDRV_PCM_ACCESS_MMAP_INTERLEAVED) | (1u << SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    constraints->format_bits &= 1u << SNDRV_PCM_FORMAT_S16_LE;
    constraints->subformat_bits &= 1u << SNDRV_PCM_SUBFORMAT_STD;
    if (!constraints->access_bits || !constraints->format_bits || !constraints->subformat_bits) return -EINVAL;
    range_intersect(&RANGE(SNDRV_PCM_HW_PARAM_SAMPLE_BITS), PCM_SAMPLE_BITS, PCM_SAMPLE_BITS);
    range_intersect(&RANGE(SNDRV_PCM_HW_PARAM_FRAME_BITS), PCM_FRAME_BITS, PCM_FRAME_BITS);
    range_intersect(&RANGE(SNDRV_PCM_HW_PARAM_CHANNELS), SOUND_CHANNELS, SOUND_CHANNELS);
    range_intersect(&RANGE(SNDRV_PCM_HW_PARAM_PERIODS), PCM_PERIODS_MINIMUM, SOUND_PERIODS_MAXIMUM);
    range_intersect(&RANGE(SNDRV_PCM_HW_PARAM_BUFFER_BYTES), PCM_PERIOD_FRAMES_MINIMUM * PCM_PERIODS_MINIMUM * SOUND_FRAME_BYTES,
                    SOUND_BUFFER_BYTES_MAXIMUM);
    range_intersect(&RANGE(SNDRV_PCM_HW_PARAM_PERIOD_BYTES), PCM_PERIOD_FRAMES_MINIMUM * SOUND_FRAME_BYTES,
                    SOUND_BUFFER_BYTES_MAXIMUM / PCM_PERIODS_MINIMUM);
    pcm_range_t *rate = &RANGE(SNDRV_PCM_HW_PARAM_RATE), *periods = &RANGE(SNDRV_PCM_HW_PARAM_PERIODS);
    pcm_range_t *period = &RANGE(SNDRV_PCM_HW_PARAM_PERIOD_SIZE), *buffer = &RANGE(SNDRV_PCM_HW_PARAM_BUFFER_SIZE);
    pcm_range_t *period_bytes = &RANGE(SNDRV_PCM_HW_PARAM_PERIOD_BYTES), *buffer_bytes = &RANGE(SNDRV_PCM_HW_PARAM_BUFFER_BYTES);
    pcm_range_t *period_time = &RANGE(SNDRV_PCM_HW_PARAM_PERIOD_TIME), *buffer_time = &RANGE(SNDRV_PCM_HW_PARAM_BUFFER_TIME);
    for (int round = 0; round < PCM_REFINE_ROUNDS; round++) {
        pcm_constraints_t before = *constraints;
        rate_round(card, rate);
        if (rate->minimum > rate->maximum) return -EINVAL;
        range_intersect(period, divide_up(period_bytes->minimum, SOUND_FRAME_BYTES), period_bytes->maximum / SOUND_FRAME_BYTES);
        range_intersect(buffer, divide_up(buffer_bytes->minimum, SOUND_FRAME_BYTES), buffer_bytes->maximum / SOUND_FRAME_BYTES);
        range_intersect(period, divide_up(period_time->minimum * rate->minimum, PCM_MICROSECONDS_PER_SECOND),
                        period_time->maximum * rate->maximum / PCM_MICROSECONDS_PER_SECOND);
        range_intersect(buffer, divide_up(buffer_time->minimum * rate->minimum, PCM_MICROSECONDS_PER_SECOND),
                        buffer_time->maximum * rate->maximum / PCM_MICROSECONDS_PER_SECOND);
        period->minimum = divide_up(period->minimum, PCM_PERIOD_FRAMES_STEP) * PCM_PERIOD_FRAMES_STEP;
        period->maximum = period->maximum / PCM_PERIOD_FRAMES_STEP * PCM_PERIOD_FRAMES_STEP;
        range_intersect(buffer, period->minimum * periods->minimum, period->maximum * periods->maximum);
        range_intersect(period, divide_up(buffer->minimum, periods->maximum), periods->minimum ? buffer->maximum / periods->minimum : buffer->maximum);
        range_intersect(periods, divide_up(buffer->minimum, period->maximum), period->minimum ? buffer->maximum / period->minimum : periods->maximum);
        range_intersect(period_bytes, period->minimum * SOUND_FRAME_BYTES, period->maximum * SOUND_FRAME_BYTES);
        range_intersect(buffer_bytes, buffer->minimum * SOUND_FRAME_BYTES, buffer->maximum * SOUND_FRAME_BYTES);
        if (rate->maximum) {
            range_intersect(period_time, period->minimum * PCM_MICROSECONDS_PER_SECOND / rate->maximum,
                            divide_up(period->maximum * PCM_MICROSECONDS_PER_SECOND, rate->minimum));
            range_intersect(buffer_time, buffer->minimum * PCM_MICROSECONDS_PER_SECOND / rate->maximum,
                            divide_up(buffer->maximum * PCM_MICROSECONDS_PER_SECOND, rate->minimum));
        }
        for (int index = 0; index < PCM_INTERVAL_COUNT; index++)
            if (constraints->intervals[index].minimum > constraints->intervals[index].maximum) return -EINVAL;
        int changed = 0;
        for (int index = 0; index < PCM_INTERVAL_COUNT; index++)
            changed |= before.intervals[index].minimum != constraints->intervals[index].minimum ||
                       before.intervals[index].maximum != constraints->intervals[index].maximum;
        if (!changed) break;
    }
    return 0;
}

static void constraints_read(pcm_constraints_t *constraints, const struct snd_pcm_hw_params *params) {
    constraints->access_bits = params->masks[SNDRV_PCM_HW_PARAM_ACCESS].bits[0];
    constraints->format_bits = params->masks[SNDRV_PCM_HW_PARAM_FORMAT].bits[0];
    constraints->subformat_bits = params->masks[SNDRV_PCM_HW_PARAM_SUBFORMAT].bits[0];
    for (int index = 0; index < PCM_INTERVAL_COUNT; index++) constraints->intervals[index] = interval_to_range(&params->intervals[index]);
}

static int interval_inexact(int parameter) {
    return parameter == SNDRV_PCM_HW_PARAM_PERIOD_TIME || parameter == SNDRV_PCM_HW_PARAM_BUFFER_TIME ||
           parameter == SNDRV_PCM_HW_PARAM_TICK_TIME;
}

static void constraints_write(const pcm_constraints_t *constraints, struct snd_pcm_hw_params *params, const sound_card_t *card) {
    uint32_t changed = 0;
    uint32_t *masks[] = { &params->masks[SNDRV_PCM_HW_PARAM_ACCESS].bits[0], &params->masks[SNDRV_PCM_HW_PARAM_FORMAT].bits[0],
                          &params->masks[SNDRV_PCM_HW_PARAM_SUBFORMAT].bits[0] };
    uint32_t values[] = { constraints->access_bits, constraints->format_bits, constraints->subformat_bits };
    for (int mask = 0; mask < 3; mask++) {
        int differs = *masks[mask] != values[mask];
        for (int word = 1; word < 8; word++) differs |= params->masks[mask].bits[word] != 0;
        if (differs) changed |= 1u << mask;
        sound_bytes_zero(&params->masks[mask], sizeof(params->masks[mask]));
        *masks[mask] = values[mask];
    }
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
    params->msbits = PCM_SAMPLE_BITS;
    pcm_range_t rate = constraints->intervals[SNDRV_PCM_HW_PARAM_RATE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
    params->rate_num = rate.minimum == rate.maximum ? (uint32_t)rate.minimum : 0;
    params->rate_den = rate.minimum == rate.maximum ? 1 : 0;
    params->fifo_size = 0;
}

static int64_t pcm_hw_refine(sound_pcm_t *pcm, uint64_t argument) {
    struct snd_pcm_hw_params params;
    if (copy_from_user(&params, argument, sizeof(params))) return -EFAULT;
    pcm_constraints_t constraints;
    constraints_read(&constraints, &params);
    if (constraints_refine(pcm->card, &constraints) != 0) return -EINVAL;
    constraints_write(&constraints, &params, pcm->card);
    return copy_to_user(argument, &params, sizeof(params));
}

static void range_fix(pcm_range_t *range, uint64_t value) { range->minimum = range->maximum = value; }

/* Linux snd_pcm_hw_params_choose: first access, smallest rate and period, then the largest buffer. */
static int64_t pcm_hw_params(sound_pcm_t *pcm, uint64_t argument) {
    if (pcm_running(pcm) || pcm->state == SNDRV_PCM_STATE_PAUSED) return -EBADFD;
    struct snd_pcm_hw_params params;
    if (copy_from_user(&params, argument, sizeof(params))) return -EFAULT;
    pcm_constraints_t chosen;
    pcm_constraints_t *choice = &chosen;
    constraints_read(choice, &params);
    if (constraints_refine(pcm->card, choice) != 0) return -EINVAL;
    choice->access_bits &= -choice->access_bits;
    pcm_range_t *rate = &choice->intervals[SNDRV_PCM_HW_PARAM_RATE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
    pcm_range_t *period = &choice->intervals[SNDRV_PCM_HW_PARAM_PERIOD_SIZE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
    pcm_range_t *buffer = &choice->intervals[SNDRV_PCM_HW_PARAM_BUFFER_SIZE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
    range_fix(rate, rate->minimum);
    if (constraints_refine(pcm->card, choice) != 0) return -EINVAL;
    range_fix(period, period->minimum);
    if (constraints_refine(pcm->card, choice) != 0) return -EINVAL;
    range_fix(buffer, buffer->maximum);
    if (constraints_refine(pcm->card, choice) != 0) return -EINVAL;
    if (!pcm->buffer.virtual_address && !dma_allocate(PCM_BUFFER_PAGES, pcm->card->dma_limit, &pcm->buffer)) return -ENOMEM;
    sound_bytes_zero(pcm->buffer.virtual_address, SOUND_BUFFER_BYTES_MAXIMUM);
    pcm->access = choice->access_bits == (1u << SNDRV_PCM_ACCESS_MMAP_INTERLEAVED) ? SNDRV_PCM_ACCESS_MMAP_INTERLEAVED : SNDRV_PCM_ACCESS_RW_INTERLEAVED;
    pcm->rate = (uint32_t)rate->minimum;
    pcm->period_size = period->minimum;
    pcm->buffer_size = buffer->minimum;
    pcm->boundary = pcm->buffer_size;
    while (pcm->boundary * 2 <= PCM_BOUNDARY_LIMIT - pcm->buffer_size) pcm->boundary *= 2;
    pcm->start_threshold = 1;
    pcm->stop_threshold = pcm->buffer_size;
    pcm->control->avail_min = pcm->period_size;
    state_set(pcm, SNDRV_PCM_STATE_SETUP);
    constraints_write(choice, &params, pcm->card);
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
        uint8_t *ring = (uint8_t *)pcm->buffer.virtual_address + offset * SOUND_FRAME_BYTES;
        uint64_t user = transfer.buf + done * SOUND_FRAME_BYTES;
        if ((is_playback ? copy_from_user(ring, user, chunk * SOUND_FRAME_BYTES)
                         : copy_to_user(user, ring, chunk * SOUND_FRAME_BYTES)) < 0) { error = -EFAULT; break; }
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
    return 0;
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
    if (channel.channel >= SOUND_CHANNELS) return -EINVAL;
    channel.offset = SNDRV_PCM_MMAP_OFFSET_DATA;
    channel.first = channel.channel * PCM_SAMPLE_BITS;
    channel.step = PCM_FRAME_BITS;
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
    int64_t result = pcm_ioctl_locked(pcm, request, argument);
    sleep_lock_release(&pcm->card->lock);
    return result;
}

/* Linux snd_pcm_poll: ready once avail_min frames can move; error outside the running states. */
static int pcm_poll_events(sound_pcm_t *pcm) {
    int ready = pcm->direction == SOUND_DIRECTION_PLAYBACK ? POLLOUT | POLLWRNORM : POLLIN | POLLRDNORM;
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

static uint64_t pcm_mmap_physical(vnode_t *vnode, uint64_t offset, uint64_t *size) {
    sound_pcm_t *pcm = vnode->private;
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
    if (!pcm->buffer.virtual_address || pcm->state == SNDRV_PCM_STATE_OPEN || offset >= SOUND_BUFFER_BYTES_MAXIMUM) return 0;
    *size = SOUND_BUFFER_BYTES_MAXIMUM - offset;
    return pcm->buffer.physical_address + offset;
}

static int pcm_open_locked(sound_pcm_t *pcm) {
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
    (void)file;
    sound_pcm_t *pcm = vnode->private;
    sleep_lock_acquire(&pcm->card->lock);
    int result = pcm_open_locked(pcm);
    sleep_lock_release(&pcm->card->lock);
    return result;
}

static void pcm_close(vnode_t *vnode, struct open_file *file) {
    (void)file;
    sound_pcm_t *pcm = vnode->private;
    sleep_lock_acquire(&pcm->card->lock);
    pcm_stop(pcm, SNDRV_PCM_STATE_OPEN);
    if (pcm->card->operations->stream_close) pcm->card->operations->stream_close(pcm->card, pcm->direction);
    pcm->open = 0;
    sleep_lock_release(&pcm->card->lock);
}

static vnode_ops_t pcm_operations = {
    .open = pcm_open, .close = pcm_close, .poll = pcm_poll, .ioctl = pcm_ioctl, .mmap_phys = pcm_mmap_physical,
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
