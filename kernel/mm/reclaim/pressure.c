/* kernel/mm/reclaim/pressure.c — memory pressure stall information like Linux PSI, averaged lazily so idle costs nothing. */
#include "pressure.h"
#include "mm/heap/heap.h"
#include "hal/cpu/spinlock.h"
#include "hal/platform/time/system_timer.h"
#include "sched/sched.h"
#include "compatibility/linux/linux_uapi.h"

#define PERIOD_NANOSECONDS          2000000000ULL   /* Linux PSI_FREQ */
#define FIXED_ONE                   2048ULL         /* 11-bit fixed point, Linux FIXED_1 */
#define AVERAGE_COUNT               3
#define WINDOW_MINIMUM_NANOSECONDS  500000000ULL
#define WINDOW_MAXIMUM_NANOSECONDS  10000000000ULL
#define NANOSECONDS_PER_MICROSECOND 1000ULL
#define PERCENT                     100ULL
#define TRIGGER_MAXIMUM             32
#define KIND_NAME_LENGTH            4

static const uint64_t decay[AVERAGE_COUNT] = { 1677, 1981, 2034 };   /* Linux EXP_10s, EXP_60s, EXP_300s */
static const char *const kind_names[PRESSURE_KIND_COUNT] = { "some", "full" };
static const char *const average_names[AVERAGE_COUNT] = { " avg10=", " avg60=", " avg300=" };

typedef struct {
    uint64_t total;                     /* stalled nanoseconds since boot */
    uint64_t since;                     /* start of the running stall, 0 = none */
    uint64_t period_total;              /* total at the start of the averaging period */
    uint64_t average[AVERAGE_COUNT];    /* percent * FIXED_ONE */
} pressure_state_t;

struct pressure_trigger {
    pressure_kind_t kind;
    uint64_t        threshold, window;
    uint64_t        window_start, window_total;
    uint64_t        last_event;
    int             event;
};

static spinlock_t          pressure_lock = SPINLOCK_INITIALIZER;
static pressure_state_t    states[PRESSURE_KIND_COUNT];
static uint32_t            stalled_threads;
static uint64_t            period_start;
static pressure_trigger_t *triggers[TRIGGER_MAXIMUM];
static void              (*trigger_notify)(void);

static uint64_t state_total(const pressure_state_t *state, uint64_t now) {
    return state->total + (state->since ? now - state->since : 0);
}

/* Linux calc_load: one decay step towards sample. */
static uint64_t average_step(uint64_t average, uint64_t factor, uint64_t sample) {
    return (average * factor + sample * (FIXED_ONE - factor) + FIXED_ONE / 2) / FIXED_ONE;
}

/* Catches up on the 2 s periods since the last update: missed periods decay towards 0, then the gap's share counts (Linux calc_avgs). */
static void averages_update(uint64_t now) {
    uint64_t elapsed = now - period_start;
    if (elapsed < PERIOD_NANOSECONDS) return;
    uint64_t periods = elapsed / PERIOD_NANOSECONDS;
    for (int kind = 0; kind < PRESSURE_KIND_COUNT; kind++) {
        pressure_state_t *state = &states[kind];
        uint64_t total = state_total(state, now);
        uint64_t stalled = total - state->period_total;
        uint64_t sample = (stalled > elapsed ? elapsed : stalled) * PERCENT * FIXED_ONE / elapsed;
        for (int index = 0; index < AVERAGE_COUNT; index++) {
            for (uint64_t missed = 1; missed < periods && state->average[index]; missed++)
                state->average[index] = average_step(state->average[index], decay[index], 0);
            state->average[index] = average_step(state->average[index], decay[index], sample);
        }
        state->period_total = total;
    }
    period_start = now;
}

/* Marks the triggers whose stall grew past the threshold within their window, at most one event per window. */
static int triggers_update(uint64_t now) {
    int fired = 0;
    for (int index = 0; index < TRIGGER_MAXIMUM; index++) {
        pressure_trigger_t *trigger = triggers[index];
        if (!trigger) continue;
        uint64_t total = state_total(&states[trigger->kind], now);
        if (now - trigger->window_start >= trigger->window) {
            trigger->window_start = now;
            trigger->window_total = total;
        }
        if (total - trigger->window_total < trigger->threshold) continue;
        if (trigger->last_event && now - trigger->last_event < trigger->window) continue;
        trigger->event = 1;
        trigger->last_event = now;
        fired = 1;
    }
    return fired;
}

/* Full: no thread outside the stall can run, sampled when a stall starts or ends. */
static void full_state_set(uint64_t now) {
    pressure_state_t *full = &states[PRESSURE_FULL];
    int stalled = stalled_threads && sched_busy_threads() <= stalled_threads;
    if (stalled && !full->since) full->since = now;
    if (!stalled && full->since) {
        full->total += now - full->since;
        full->since = 0;
    }
}

void pressure_stall_begin(void) {
    uint64_t now = system_timer_nanoseconds();
    uint64_t flags = spinlock_acquire_save(&pressure_lock);
    averages_update(now);
    if (stalled_threads++ == 0) states[PRESSURE_SOME].since = now;
    full_state_set(now);
    spinlock_release_restore(&pressure_lock, flags);
    sched_pressure_stall_begin(PRESSURE_MEMORY);   // the thread's cgroup counts the stall too
}

void pressure_stall_end(void) {
    uint64_t now = system_timer_nanoseconds();
    uint64_t flags = spinlock_acquire_save(&pressure_lock);
    pressure_state_t *some = &states[PRESSURE_SOME];
    if (--stalled_threads == 0) {
        some->total += now - some->since;
        some->since = 0;
    }
    full_state_set(now);
    averages_update(now);
    int fired = triggers_update(now);
    spinlock_release_restore(&pressure_lock, flags);
    sched_pressure_stall_end(PRESSURE_MEMORY);
    if (fired && trigger_notify) trigger_notify();
}

/* "avg10=1.23": percent with two decimals, from FIXED_ONE fixed point. */
static void average_append(text_t *text, const char *name, uint64_t average) {
    uint64_t hundredths = (average * PERCENT + FIXED_ONE / 2) / FIXED_ONE;
    text_append(text, name);
    text_append_signed_decimal(text, (int64_t)(hundredths / PERCENT));
    text_append(text, hundredths % PERCENT < 10 ? ".0" : ".");
    text_append_signed_decimal(text, (int64_t)(hundredths % PERCENT));
}

uint64_t pressure_format(text_t *text) {
    uint64_t now = system_timer_nanoseconds();
    uint64_t flags = spinlock_acquire_save(&pressure_lock);
    averages_update(now);
    pressure_state_t snapshot[PRESSURE_KIND_COUNT] = { states[PRESSURE_SOME], states[PRESSURE_FULL] };
    spinlock_release_restore(&pressure_lock, flags);
    for (int kind = 0; kind < PRESSURE_KIND_COUNT; kind++) {
        text_append(text, kind_names[kind]);
        for (int index = 0; index < AVERAGE_COUNT; index++) average_append(text, average_names[index], snapshot[kind].average[index]);
        text_append(text, " total=");
        text_append_signed_decimal(text, (int64_t)(state_total(&snapshot[kind], now) / NANOSECONDS_PER_MICROSECOND));
        text_append_character(text, '\n');
    }
    return text->length;
}

static int number_parse(const char **cursor, const char *end, uint64_t *value) {
    while (*cursor < end && **cursor == ' ') (*cursor)++;
    if (*cursor >= end || **cursor < '0' || **cursor > '9') return 0;
    for (*value = 0; *cursor < end && **cursor >= '0' && **cursor <= '9'; (*cursor)++)
        *value = *value * 10 + (uint64_t)(**cursor - '0');
    return 1;
}

static int kind_parse(const char *text, uint64_t length, pressure_kind_t *kind) {
    for (int index = 0; index < PRESSURE_KIND_COUNT; index++) {
        int match = length > KIND_NAME_LENGTH && text[KIND_NAME_LENGTH] == ' ';
        for (int character = 0; match && character < KIND_NAME_LENGTH; character++)
            match = text[character] == kind_names[index][character];
        if (match) { *kind = (pressure_kind_t)index; return 1; }
    }
    return 0;
}

/* Linux psi_trigger_create: "some 150000 1000000" stalls 150 ms within any 1 s window. */
static int trigger_parse(const char *text, uint64_t length, pressure_trigger_t *trigger) {
    const char *cursor = text + KIND_NAME_LENGTH, *end = text + length;
    if (!kind_parse(text, length, &trigger->kind)) return 0;
    if (!number_parse(&cursor, end, &trigger->threshold) || !number_parse(&cursor, end, &trigger->window)) return 0;
    while (cursor < end && (*cursor == ' ' || *cursor == '\n' || *cursor == '\0')) cursor++;
    trigger->threshold *= NANOSECONDS_PER_MICROSECOND;
    trigger->window *= NANOSECONDS_PER_MICROSECOND;
    return cursor == end && trigger->window >= WINDOW_MINIMUM_NANOSECONDS && trigger->window <= WINDOW_MAXIMUM_NANOSECONDS &&
           trigger->threshold && trigger->threshold <= trigger->window;
}

pressure_trigger_t *pressure_trigger_create(const char *text, uint64_t length, int *error) {
    pressure_trigger_t parsed = { 0 };
    if (!trigger_parse(text, length, &parsed)) { *error = -EINVAL; return NULL; }
    pressure_trigger_t *trigger = kmalloc(sizeof(*trigger));
    if (!trigger) { *error = -ENOMEM; return NULL; }
    uint64_t now = system_timer_nanoseconds();
    uint64_t flags = spinlock_acquire_save(&pressure_lock);
    int slot = 0;
    while (slot < TRIGGER_MAXIMUM && triggers[slot]) slot++;
    if (slot < TRIGGER_MAXIMUM) {
        *trigger = parsed;
        trigger->window_start = now;
        trigger->window_total = state_total(&states[parsed.kind], now);
        triggers[slot] = trigger;
    }
    spinlock_release_restore(&pressure_lock, flags);
    if (slot == TRIGGER_MAXIMUM) { kfree(trigger); *error = -EBUSY; return NULL; }
    return trigger;
}

void pressure_trigger_destroy(pressure_trigger_t *trigger) {
    uint64_t flags = spinlock_acquire_save(&pressure_lock);
    for (int slot = 0; slot < TRIGGER_MAXIMUM; slot++)
        if (triggers[slot] == trigger) triggers[slot] = NULL;
    spinlock_release_restore(&pressure_lock, flags);
    kfree(trigger);
}

int pressure_trigger_take_event(pressure_trigger_t *trigger) {
    return __atomic_exchange_n(&trigger->event, 0, __ATOMIC_ACQ_REL);
}

void pressure_set_trigger_notify(void (*notify)(void)) { trigger_notify = notify; }
