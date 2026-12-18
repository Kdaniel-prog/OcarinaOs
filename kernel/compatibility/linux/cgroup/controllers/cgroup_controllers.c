/* kernel/compatibility/linux/cgroup/controllers/cgroup_controllers.c — the cgroup v2 cpu and pids controllers; see docs/kernel/linux-abi.md ("cgroup v2") and docs/kernel/scheduler.md. */
#include "compatibility/linux/cgroup/cgroup_internal.h"
#include "hal/platform/time/system_timer.h"

#define NICE_0_WEIGHT                1024     /* Linux scale_load_down(NICE_0_LOAD): cpu.weight 100 */
#define CPU_WEIGHT_DEFAULT           100
#define CPU_WEIGHT_MINIMUM           1
#define CPU_WEIGHT_MAXIMUM           10000
#define NICE_LEVELS                  40
#define PERIOD_MINIMUM_MICROSECONDS  1000         /* Linux min_cfs_quota_period */
#define PERIOD_MAXIMUM_MICROSECONDS  1000000      /* max_cfs_quota_period */
#define QUOTA_MINIMUM_MICROSECONDS   1000
#define QUOTA_MAXIMUM_MICROSECONDS   ((1ULL << 44) - 1)   /* max_cfs_runtime: MAX_BW with BW_SHIFT 20 */
#define DEFAULT_PERIOD_MICROSECONDS  100000
#define NANOSECONDS_PER_MICROSECOND  1000
#define PIDS_MAXIMUM                 4194305      /* Linux PIDS_MAX = PID_MAX_LIMIT + 1, shown as "max" */

static uint64_t divide_rounded(uint64_t dividend, uint64_t divisor) { return (dividend + divisor / 2) / divisor; }

/* ── cpu ─────────────────────────────────────────────────────────────── */

static void weight_set(cgroup_t *cgroup, uint32_t weight) {
    if (cgroup->cpu.weight != weight) sched_group_set_weight(&cgroup->cpu, weight);
}

/* Linux sched_weight_to_cgroup: 1024 is cpu.weight 100. */
static void weight_show(cgroup_t *cgroup, cgroup_text_t *text) {
    uint64_t weight = divide_rounded((uint64_t)cgroup->cpu.weight * CPU_WEIGHT_DEFAULT, NICE_0_WEIGHT);
    if (weight < CPU_WEIGHT_MINIMUM) weight = CPU_WEIGHT_MINIMUM;
    if (weight > CPU_WEIGHT_MAXIMUM) weight = CPU_WEIGHT_MAXIMUM;
    cgroup_text_append_decimal(text, weight);
    cgroup_text_append(text, "\n");
}

static int weight_write(cgroup_t *cgroup, char *command) {
    uint64_t weight;
    int parsed = cgroup_parse_decimal(command, &weight);
    if (parsed < 0) return parsed;
    if (weight < CPU_WEIGHT_MINIMUM || weight > CPU_WEIGHT_MAXIMUM) return -ERANGE;
    weight_set(cgroup, (uint32_t)divide_rounded(weight * NICE_0_WEIGHT, CPU_WEIGHT_DEFAULT));
    return 0;
}

/* Linux cpu_weight_nice_read_s64: the nice level whose weight is closest. */
static void weight_nice_show(cgroup_t *cgroup, cgroup_text_t *text) {
    uint64_t last_delta = UINT64_MAX;
    int level = 0;
    for (; level < NICE_LEVELS; level++) {
        uint64_t weight = sched_nice_weight(level + SCHED_NICE_MINIMUM);
        uint64_t delta = weight > cgroup->cpu.weight ? weight - cgroup->cpu.weight : cgroup->cpu.weight - weight;
        if (delta >= last_delta) break;
        last_delta = delta;
    }
    int nice = level - 1 + SCHED_NICE_MINIMUM;
    if (nice < 0) cgroup_text_append(text, "-");
    cgroup_text_append_decimal(text, (uint64_t)(nice < 0 ? -nice : nice));
    cgroup_text_append(text, "\n");
}

static int weight_nice_write(cgroup_t *cgroup, char *command) {
    int negative = command[0] == '-';
    uint64_t magnitude;
    int parsed = cgroup_parse_decimal(command + negative, &magnitude);
    if (parsed < 0) return parsed;
    if (negative ? magnitude > (uint64_t)-SCHED_NICE_MINIMUM : magnitude > SCHED_NICE_MAXIMUM) return -ERANGE;
    weight_set(cgroup, sched_nice_weight(negative ? -(int)magnitude : (int)magnitude));
    return 0;
}

/* "$MAX $PERIOD" in microseconds; "max" is no limit. */
static void maximum_show(cgroup_t *cgroup, cgroup_text_t *text) {
    uint64_t quota = cgroup->cpu.quota_nanoseconds;
    cgroup_text_append_limit(text, quota ? quota / NANOSECONDS_PER_MICROSECOND : CGROUP_LIMIT_MAXIMUM);
    cgroup_text_append(text, " ");
    cgroup_text_append_decimal(text, cgroup->cpu.period_nanoseconds / NANOSECONDS_PER_MICROSECOND);
    cgroup_text_append(text, "\n");
}

/* Linux cpu_period_quota_parse and tg_set_bandwidth: the period stays when only the quota is given. */
static int maximum_write(cgroup_t *cgroup, char *command) {
    uint64_t quota, period = cgroup->cpu.period_nanoseconds / NANOSECONDS_PER_MICROSECOND, given_period;
    if (cgroup_parse_limit(cgroup_word_take(&command), &quota) < 0) return -EINVAL;
    if (cgroup_parse_decimal(cgroup_word_take(&command), &given_period) == 0) period = given_period;
    if (period < PERIOD_MINIMUM_MICROSECONDS || period > PERIOD_MAXIMUM_MICROSECONDS) return -EINVAL;
    if (quota != CGROUP_LIMIT_MAXIMUM && (quota < QUOTA_MINIMUM_MICROSECONDS || quota > QUOTA_MAXIMUM_MICROSECONDS)) return -EINVAL;
    uint64_t quota_nanoseconds = quota == CGROUP_LIMIT_MAXIMUM ? 0 : quota * NANOSECONDS_PER_MICROSECOND;
    sched_group_set_bandwidth(&cgroup->cpu, quota_nanoseconds, period * NANOSECONDS_PER_MICROSECOND);
    return 0;
}

static void stat_line(cgroup_text_t *text, const char *key, uint64_t value) {
    cgroup_text_append(text, key);
    cgroup_text_append(text, " ");
    cgroup_text_append_decimal(text, value);
    cgroup_text_append(text, "\n");
}

/* Core cpu.stat; user and system time are not told apart, so all of it counts as user time. */
void cgroup_cpu_stat_show(cgroup_t *cgroup, cgroup_text_t *text) {
    uint64_t usage = __atomic_load_n(&cgroup->cpu.usage_nanoseconds, __ATOMIC_RELAXED) / NANOSECONDS_PER_MICROSECOND;
    stat_line(text, "usage_usec", usage);
    stat_line(text, "user_usec", usage);
    stat_line(text, "system_usec", 0);
    if (!cgroup->parent || !(cgroup->controllers & (1u << CGROUP_CONTROLLER_CPU))) return;
    stat_line(text, "nr_periods", cgroup->cpu.periods);
    stat_line(text, "nr_throttled", cgroup->cpu.throttled_periods);
    stat_line(text, "throttled_usec", cgroup->cpu.throttled_nanoseconds / NANOSECONDS_PER_MICROSECOND);
    stat_line(text, "nr_bursts", 0);
    stat_line(text, "burst_usec", 0);
}

/* ── Pressure (PSI) files ───────────────────────────────────────────── */

/* Linux LOAD_INT and LOAD_FRAC: a fixed-point percentage with two decimals. */
static void percent_append(cgroup_text_t *text, uint64_t fixed) {
    uint64_t fraction = ((fixed & (PRESSURE_FIXED_ONE - 1)) * 100) / PRESSURE_FIXED_ONE;
    cgroup_text_append_decimal(text, fixed / PRESSURE_FIXED_ONE);
    cgroup_text_append(text, fraction < 10 ? ".0" : ".");
    cgroup_text_append_decimal(text, fraction);
}

/* Linux psi_show; CPU "full" is undefined for the whole system, so the root shows zeros there. */
static void pressure_show(cgroup_t *cgroup, cgroup_text_t *text, pressure_resource_t resource) {
    static const char *const kinds[PRESSURE_KIND_COUNT] = { "some", "full" };
    static const char *const windows[PRESSURE_AVERAGE_COUNT] = { " avg10=", " avg60=", " avg300=" };
    pressure_reading_t reading;
    pressure_group_read(&cgroup->cpu.pressure, resource, system_timer_nanoseconds(), &reading);
    for (uint32_t kind = 0; kind < PRESSURE_KIND_COUNT; kind++) {
        int undefined = !cgroup->parent && resource == PRESSURE_CPU && kind == PRESSURE_FULL;
        cgroup_text_append(text, kinds[kind]);
        for (uint32_t window = 0; window < PRESSURE_AVERAGE_COUNT; window++) {
            cgroup_text_append(text, windows[window]);
            percent_append(text, undefined ? 0 : reading.average[kind][window]);
        }
        cgroup_text_append(text, " total=");
        cgroup_text_append_decimal(text, undefined ? 0 : reading.total_microseconds[kind]);
        cgroup_text_append(text, "\n");
    }
}

void cgroup_io_pressure_show(cgroup_t *cgroup, cgroup_text_t *text) { pressure_show(cgroup, text, PRESSURE_IO); }

void cgroup_memory_pressure_show(cgroup_t *cgroup, cgroup_text_t *text) { pressure_show(cgroup, text, PRESSURE_MEMORY); }

void cgroup_cpu_pressure_show(cgroup_t *cgroup, cgroup_text_t *text) { pressure_show(cgroup, text, PRESSURE_CPU); }

static void cpu_defaults(cgroup_t *cgroup) {
    weight_set(cgroup, NICE_0_WEIGHT);
    sched_group_set_bandwidth(&cgroup->cpu, 0, DEFAULT_PERIOD_MICROSECONDS * NANOSECONDS_PER_MICROSECOND);
}

static const cgroup_file_t cpu_files[] = {
    { "cpu.weight",      CGROUP_FILE_NOT_ON_ROOT, weight_show,      weight_write },
    { "cpu.weight.nice", CGROUP_FILE_NOT_ON_ROOT, weight_nice_show, weight_nice_write },
    { "cpu.max",         CGROUP_FILE_NOT_ON_ROOT, maximum_show,     maximum_write },
};

const cgroup_controller_t cgroup_cpu_controller = {
    .name = "cpu", .files = cpu_files, .file_count = sizeof(cpu_files) / sizeof(cpu_files[0]),
    .enable = cpu_defaults, .disable = cpu_defaults,
};

/* ── pids ────────────────────────────────────────────────────────────── */

static void pids_maximum_show(cgroup_t *cgroup, cgroup_text_t *text) {
    cgroup_text_append_limit(text, cgroup->pids.maximum);
    cgroup_text_append(text, "\n");
}

/* Linux pids_max_write: "max" or 0 .. PIDS_MAX - 1. */
static int pids_maximum_write(cgroup_t *cgroup, char *command) {
    uint64_t limit;
    if (cgroup_parse_limit(command, &limit) < 0) return -EINVAL;
    if (limit != CGROUP_LIMIT_MAXIMUM && limit >= PIDS_MAXIMUM) return -EINVAL;
    cgroup->pids.maximum = limit;
    return 0;
}

static void pids_current_show(cgroup_t *cgroup, cgroup_text_t *text) {
    cgroup_text_append_decimal(text, cgroup->task_count);
    cgroup_text_append(text, "\n");
}

static void pids_peak_show(cgroup_t *cgroup, cgroup_text_t *text) {
    cgroup_text_append_decimal(text, cgroup->pids.peak);
    cgroup_text_append(text, "\n");
}

static void pids_events_show(cgroup_t *cgroup, cgroup_text_t *text) {
    cgroup_text_append(text, "max ");
    cgroup_text_append_decimal(text, cgroup->pids.events_maximum);
    cgroup_text_append(text, "\n");
}

/* Linux pids_try_charge: fork and clone fail with EAGAIN at the limit. */
static int pids_can_fork(cgroup_t *cgroup) {
    if (cgroup->pids.maximum == CGROUP_LIMIT_MAXIMUM || cgroup->task_count < cgroup->pids.maximum) return 0;
    cgroup->pids.events_maximum++;
    return -EAGAIN;
}

static void pids_enable(cgroup_t *cgroup) {
    cgroup->pids = (cgroup_pids_t){ .maximum = CGROUP_LIMIT_MAXIMUM, .peak = cgroup->task_count };
}

static const cgroup_file_t pids_files[] = {
    { "pids.max",     CGROUP_FILE_NOT_ON_ROOT, pids_maximum_show, pids_maximum_write },
    { "pids.current", CGROUP_FILE_NOT_ON_ROOT, pids_current_show, NULL },
    { "pids.peak",    CGROUP_FILE_NOT_ON_ROOT, pids_peak_show,    NULL },
    { "pids.events",  CGROUP_FILE_NOT_ON_ROOT, pids_events_show,  NULL },
};

const cgroup_controller_t cgroup_pids_controller = {
    .name = "pids", .files = pids_files, .file_count = sizeof(pids_files) / sizeof(pids_files[0]),
    .enable = pids_enable, .can_fork = pids_can_fork,
};
