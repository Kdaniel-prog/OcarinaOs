/* Scheduler, SMP and timer test (glibc -static, run inside OcarinaOs by make test step 10); see docs/scheduler.md. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include "drm_thread_stress.h"

#define WORKER_COUNT             4
#define PARALLEL_NANOSECONDS     300000000L
#define AFFINITY_CPU             2
#define AFFINITY_ROUNDS          50
#define NICE_RUN_NANOSECONDS     400000000L
#define NICE_LOW_PRIORITY        10
#define NICE_MINIMUM_RATIO       3
#define SLEEP_ROUNDS             20
#define SLEEP_REQUEST            1000000L
#define SLEEP_MEDIAN_LIMIT       2000000L
#define EARLIEST_PLAUSIBLE_TIME  1735689600L   /* 2025-01-01 */
#define LATEST_PLAUSIBLE_TIME    4102444800L   /* 2100-01-01 */
#define NANOSECONDS_PER_SECOND   1000000000L
#define WORK_BETWEEN_CHECKS      200000
#define DRM_STRESS_ROUNDS        100

static void report(const char *area, int passed, const char *detail) {
    printf("OCARINA-SCHED-%s-%s %s\n", area, passed ? "OK" : "FAIL", detail);
    fflush(stdout);
}

static long clock_nanoseconds(clockid_t clock) {
    struct timespec now;
    clock_gettime(clock, &now);
    return now.tv_sec * NANOSECONDS_PER_SECOND + now.tv_nsec;
}

/* Pure user-mode work: syscalls take the kernel lock (docs/scheduler.md), so the loops below call the kernel rarely. */
static void busy_work(void) {
    for (volatile int iteration = 0; iteration < WORK_BETWEEN_CHECKS; iteration++) {}
}

/* ── Threads run on several CPUs at once ──────────────────────────────── */

struct worker {
    pthread_t thread;
    long cpu_time;
    unsigned long cpus_seen;
};

static atomic_int workers_started;

static void *spin_worker(void *argument) {
    struct worker *worker = argument;
    atomic_fetch_add(&workers_started, 1);
    while (atomic_load(&workers_started) < WORKER_COUNT) {}
    long end = clock_nanoseconds(CLOCK_MONOTONIC) + PARALLEL_NANOSECONDS;
    while (clock_nanoseconds(CLOCK_MONOTONIC) < end) {
        busy_work();
        worker->cpus_seen |= 1UL << sched_getcpu();
    }
    worker->cpu_time = clock_nanoseconds(CLOCK_THREAD_CPUTIME_ID);
    return NULL;
}

static void test_parallel(void) {
    struct worker workers[WORKER_COUNT] = { 0 };
    long started = clock_nanoseconds(CLOCK_MONOTONIC);
    for (int index = 0; index < WORKER_COUNT; index++)
        pthread_create(&workers[index].thread, NULL, spin_worker, &workers[index]);
    long total_cpu_time = 0;
    unsigned long cpus_seen = 0;
    for (int index = 0; index < WORKER_COUNT; index++) {
        pthread_join(workers[index].thread, NULL);
        total_cpu_time += workers[index].cpu_time;
        cpus_seen |= workers[index].cpus_seen;
    }
    long wall_time = clock_nanoseconds(CLOCK_MONOTONIC) - started;
    long parallelism_percent = total_cpu_time * 100 / wall_time;
    char detail[96];
    snprintf(detail, sizeof(detail), "cpus=%d parallelism=%ld%%", __builtin_popcountl(cpus_seen), parallelism_percent);
    report("PARALLEL", __builtin_popcountl(cpus_seen) > 1 && parallelism_percent > 150, detail);
}

/* ── sched_setaffinity pins a thread; sched_getaffinity reports the mask ─ */

static void test_affinity(void) {
    cpu_set_t pinned, reported, everything;
    CPU_ZERO(&pinned);
    CPU_SET(AFFINITY_CPU, &pinned);
    sched_getaffinity(0, sizeof(everything), &everything);
    int passed = sched_setaffinity(0, sizeof(pinned), &pinned) == 0;
    for (int round = 0; passed && round < AFFINITY_ROUNDS; round++) {
        sched_yield();
        passed = sched_getcpu() == AFFINITY_CPU;
    }
    passed = passed && sched_getaffinity(0, sizeof(reported), &reported) == 0 && CPU_EQUAL(&reported, &pinned);
    cpu_set_t offline;
    CPU_ZERO(&offline);
    CPU_SET(CPU_SETSIZE - 1, &offline);
    passed = passed && sched_setaffinity(0, sizeof(offline), &offline) < 0 && errno == EINVAL;
    sched_setaffinity(0, sizeof(everything), &everything);
    char detail[64];
    snprintf(detail, sizeof(detail), "online=%d pinned to cpu %d", CPU_COUNT(&everything), AFFINITY_CPU);
    report("AFFINITY", passed, detail);
}

/* ── Nice weights: two threads share one CPU about 9:1 at nice 0 and 10 ── */

struct nice_worker {
    pthread_t thread;
    int nice;
    long cpu_time;
};

static atomic_int nice_workers_ready;

static void *nice_worker_main(void *argument) {
    struct nice_worker *worker = argument;
    cpu_set_t pinned;
    CPU_ZERO(&pinned);
    CPU_SET(AFFINITY_CPU, &pinned);
    sched_setaffinity(0, sizeof(pinned), &pinned);
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), worker->nice);
    atomic_fetch_add(&nice_workers_ready, 1);
    while (atomic_load(&nice_workers_ready) < 2) sched_yield();
    long end = clock_nanoseconds(CLOCK_MONOTONIC) + NICE_RUN_NANOSECONDS;
    while (clock_nanoseconds(CLOCK_MONOTONIC) < end) busy_work();
    worker->cpu_time = clock_nanoseconds(CLOCK_THREAD_CPUTIME_ID);
    return NULL;
}

static void test_nice(void) {
    struct nice_worker workers[2] = { { .nice = 0 }, { .nice = NICE_LOW_PRIORITY } };
    for (int index = 0; index < 2; index++) pthread_create(&workers[index].thread, NULL, nice_worker_main, &workers[index]);
    for (int index = 0; index < 2; index++) pthread_join(workers[index].thread, NULL);
    long ratio_tenths = workers[1].cpu_time ? workers[0].cpu_time * 10 / workers[1].cpu_time : 0;
    char detail[64];
    snprintf(detail, sizeof(detail), "nice 0 : nice %d = %ld.%ld : 1", NICE_LOW_PRIORITY, ratio_tenths / 10, ratio_tenths % 10);
    report("NICE", workers[1].cpu_time > 0 && ratio_tenths >= NICE_MINIMUM_RATIO * 10, detail);
}

/* ── nanosleep(1 ms) accuracy ─────────────────────────────────────────── */

/* The median ignores single outliers from a loaded host (make test runs every QEMU boot at once). */
static void test_sleep(void) {
    long elapsed[SLEEP_ROUNDS];
    for (int round = 0; round < SLEEP_ROUNDS; round++) {
        struct timespec request = { 0, SLEEP_REQUEST };
        long before = clock_nanoseconds(CLOCK_MONOTONIC);
        nanosleep(&request, NULL);
        long sample = clock_nanoseconds(CLOCK_MONOTONIC) - before;
        int position = round;
        for (; position > 0 && elapsed[position - 1] > sample; position--) elapsed[position] = elapsed[position - 1];
        elapsed[position] = sample;
    }
    long median = elapsed[SLEEP_ROUNDS / 2];
    char detail[96];
    snprintf(detail, sizeof(detail), "1 ms sleep: min %ld us, median %ld us, max %ld us",
             elapsed[0] / 1000, median / 1000, elapsed[SLEEP_ROUNDS - 1] / 1000);
    report("SLEEP", elapsed[0] >= SLEEP_REQUEST && median <= SLEEP_MEDIAN_LIMIT, detail);
}

/* ── CLOCK_REALTIME comes from the CMOS clock ─────────────────────────── */

static void test_realtime(void) {
    struct timespec wall;
    clock_gettime(CLOCK_REALTIME, &wall);
    time_t seconds = wall.tv_sec;
    struct tm calendar;
    gmtime_r(&seconds, &calendar);
    char detail[64];
    strftime(detail, sizeof(detail), "%Y-%m-%d %H:%M:%S UTC", &calendar);
    report("REALTIME", wall.tv_sec > EARLIEST_PLAUSIBLE_TIME && wall.tv_sec < LATEST_PLAUSIBLE_TIME, detail);
}

/* Runs last so the timing tests above are not disturbed; the step-10 boot has a virtio-gpu (REV-4). */
static void test_drm_threads(void) {
    int card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (card < 0) { report("DRM", 0, "no /dev/dri/card0"); return; }
    int failures = drm_thread_stress(card, DRM_STRESS_ROUNDS);
    close(card);
    char detail[64];
    snprintf(detail, sizeof(detail), "%d threads, %d rounds, %d failed checks", DRM_STRESS_THREADS, DRM_STRESS_ROUNDS, failures);
    report("DRM", failures == 0, detail);
}

int main(void) {
    test_parallel();
    test_affinity();
    test_nice();
    test_sleep();
    test_realtime();
    test_drm_threads();
    return 0;
}
