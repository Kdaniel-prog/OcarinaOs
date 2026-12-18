/* kernel/sched/utilization.c — PELT-style utilization: 1024 µs periods, each one weighs y = 0.5^(1/32) of the next (see docs/kernel/scheduler.md). */
#include "utilization.h"

#define PERIOD_SHIFT          20                   /* 1 << 20 ns, Linux's 1024 µs PELT period */
#define PERIOD_NANOSECONDS    (1ULL << PERIOD_SHIFT)
#define HALF_LIFE_PERIODS     32
#define FRACTION_SHIFT        32
#define FORGOTTEN_PERIODS     (HALF_LIFE_PERIODS * 64)   /* the average has decayed to 0 */

/* y^n in 0.32 fixed point for n < 32 (Linux runnable_avg_yN_inv). */
static const uint32_t decay_factor[HALF_LIFE_PERIODS] = {
    0xffffffff, 0xfa83b2db, 0xf5257d15, 0xefe4b99b, 0xeac0c6e7, 0xe5b906e7, 0xe0ccdeec, 0xdbfbb797,
    0xd744fcca, 0xd2a81d91, 0xce248c15, 0xc9b9bd86, 0xc5672a11, 0xc12c4cca, 0xbd08a39f, 0xb8fbaf47,
    0xb504f333, 0xb123f581, 0xad583eea, 0xa9a15ab4, 0xa5fed6a9, 0xa2704303, 0x9ef53260, 0x9b8d39b9,
    0x9837f051, 0x94f4efa8, 0x91c3d373, 0x8ea4398b, 0x8b95c1e3, 0x88980e80, 0x85aac367, 0x82cd8698,
};

/* value * y^periods, O(1): whole half-lives are shifts, the rest comes from the table. */
static uint64_t decay(uint64_t value, uint64_t periods) {
    if (periods >= FORGOTTEN_PERIODS) return 0;
    value >>= periods / HALF_LIFE_PERIODS;
    return (value * decay_factor[periods % HALF_LIFE_PERIODS]) >> FRACTION_SHIFT;
}

/* Closes periods whole periods in which the CPU was busy for busy_share/PERIOD_NANOSECONDS of each. */
static void close_periods(utilization_t *utilization, uint64_t periods, uint64_t busy_share) {
    uint64_t kept = decay(utilization->average, periods);
    uint64_t added = (UTILIZATION_SCALE - decay(UTILIZATION_SCALE, periods)) * busy_share >> PERIOD_SHIFT;
    uint64_t average = kept + added;
    utilization->average = (uint32_t)(average > UTILIZATION_SCALE ? UTILIZATION_SCALE : average);
}

void utilization_update(utilization_t *utilization, uint64_t now, int busy) {
    if (now <= utilization->last_update) return;
    uint64_t delta = now - utilization->last_update;
    utilization->last_update = now;
    uint64_t to_boundary = PERIOD_NANOSECONDS - utilization->period_elapsed;
    if (delta < to_boundary) {
        utilization->period_elapsed += delta;
        if (busy) utilization->period_busy += delta;
        return;
    }
    close_periods(utilization, 1, utilization->period_busy + (busy ? to_boundary : 0));
    delta -= to_boundary;
    uint64_t whole_periods = delta >> PERIOD_SHIFT;
    if (whole_periods) close_periods(utilization, whole_periods, busy ? PERIOD_NANOSECONDS : 0);
    utilization->period_elapsed = delta & (PERIOD_NANOSECONDS - 1);
    utilization->period_busy = busy ? utilization->period_elapsed : 0;
}
