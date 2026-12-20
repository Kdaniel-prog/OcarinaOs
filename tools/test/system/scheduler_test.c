/* Scheduler, SMP and timer test (glibc -static, run inside OcarinaOs by make test step 10); see docs/kernel/scheduler.md. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <linux/io_uring.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include "common/host_load.h"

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
#define EXEC_CHILD_STATUS        42
#define STORM_ROUNDS             200
#define STORM_WARM_UP_ROUNDS     8
#define STORM_MEASURED_TRIES     3
#define STORM_CHILD_THREADS      3
#define AVAILABLE_TOLERANCE_KB   256
#define HEAP_TOLERANCE_BYTES     16384
#define SETTLE_STEP_NANOSECONDS  200000000L
#define SETTLE_STEPS             25
#define TEXT_CAPACITY            8192
#define SHOOTDOWN_PAGES          16
#define PAGES_PER_STORM_THREAD   8
#define PAGE_BYTES               4096
#define FAILED_OPERATION         0xDEADBEEFu
#define SHOOTDOWN_ROUNDS         2000
#define PING_PONG_ROUNDS         5000
#define STRESS_LIMIT_SECONDS     60
#define FUTEX_ROUNDS             20000
#define FUTEX_SETTLE_NANOSECONDS 100000000L
#define REQUEUE_WAITERS          3
#define REQUEUE_ATTEMPTS         3
#define SIGN_EXTENDED_MINUS_ONE  0xFFF
#define SHIFT_PAST_31            35
#define CPUFREQ_POLICY           "/sys/devices/system/cpu/cpufreq/policy"
#define FREQUENCY_TEXT_CAPACITY  128
#define LOAD_NANOSECONDS         300000000L
#define IDLE_NANOSECONDS         400000000L
#define CPUFREQ_CPU_COUNT        4
#define PASSIVE_WAIT_STEPS       30
#define PASSIVE_STEP_NANOSECONDS 500000000L
#define SCALING_NANOSECONDS      200000000L
#define VDSO_READS_PER_THREAD    200000
#define VDSO_TIMED_CALLS         100000
#define VDSO_MINIMUM_SPEEDUP     3
#define REALTIME_AGREEMENT       1000000L   /* nanoseconds between the vDSO's and the system call's CLOCK_REALTIME */
#define SCALING_MINIMUM_PERCENT  250
#define DUP_SCALING_MINIMUM_PERCENT 150   /* one lock per descriptor table: Linux itself makes about 200 */
#define SCALING_BATCH            4096

static void report(const char *area, int passed, const char *detail) {
    printf("OCARINA-SCHED-%s-%s %s\n", area, passed ? "OK" : "FAIL", detail);
    fflush(stdout);
}

static long clock_nanoseconds(clockid_t clock) {
    struct timespec now;
    clock_gettime(clock, &now);
    return now.tv_sec * NANOSECONDS_PER_SECOND + now.tv_nsec;
}

/* Pure user-mode work: most syscalls take the kernel lock (docs/kernel/scheduler.md), so the loops below call the kernel rarely. */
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

/* ── Lock-free system calls run on every CPU at once ───────────────────── */

typedef void (*system_call_t)(uint32_t *word);

struct syscall_counter {
    pthread_t     thread;
    system_call_t call;
    uint32_t      word;
    long          calls;
};

static atomic_int counters_ready;
static atomic_int counters_go;

static void call_gettid(uint32_t *word) { (void)word; syscall(SYS_gettid); }

/* A wake with no waiter: glibc's mutex unlock path, keyed by a private word with no region lookup. */
static void call_futex_wake(uint32_t *word) { syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0); }

/* Raw system calls until the deadline, with no emulated clock device (an HPET read takes QEMU's global lock) in the
   loop: the clock is read once per batch. */
static long count_lock_free_calls(struct syscall_counter *counter) {
    long calls = 0, end = clock_nanoseconds(CLOCK_MONOTONIC) + SCALING_NANOSECONDS;
    while (clock_nanoseconds(CLOCK_MONOTONIC) < end)
        for (int index = 0; index < SCALING_BATCH; index++, calls++) counter->call(&counter->word);
    return calls;
}

static void *counting_worker(void *argument) {
    struct syscall_counter *counter = argument;
    atomic_fetch_add(&counters_ready, 1);
    while (!atomic_load(&counters_go)) {}
    counter->calls = count_lock_free_calls(counter);
    return NULL;
}

/* Calls of WORKER_COUNT threads together, in percent of one thread alone: about 100 under one kernel lock. */
static long syscall_scaling_percent(system_call_t call) {
    struct syscall_counter single = { .call = call };
    long alone = count_lock_free_calls(&single), together = 0;
    struct syscall_counter counters[WORKER_COUNT] = { 0 };
    atomic_store(&counters_ready, 0);
    atomic_store(&counters_go, 0);
    for (int index = 0; index < WORKER_COUNT; index++) {
        counters[index].call = call;
        pthread_create(&counters[index].thread, NULL, counting_worker, &counters[index]);
    }
    while (atomic_load(&counters_ready) < WORKER_COUNT) {}
    atomic_store(&counters_go, 1);
    for (int index = 0; index < WORKER_COUNT; index++) {
        pthread_join(counters[index].thread, NULL);
        together += counters[index].calls;
    }
    return alone > 0 ? together * 100 / alone : 0;
}

/* name is the check (SYSCALL-SCALING), call_name what the detail line counts. */
static void scaling_check(const char *name, const char *call_name, system_call_t call, long minimum_percent) {
    long percent = syscall_scaling_percent(call);
    if (percent < minimum_percent) {
        long again = syscall_scaling_percent(call);
        if (again > percent) percent = again;
    }
    char detail[128];
    snprintf(detail, sizeof(detail), "%d threads make %ld%% of one thread's %s calls (needs %ld%%)",
             WORKER_COUNT, percent, call_name, minimum_percent);
    long slowdown = percent < minimum_percent ? host_slowdown_percent() : 0;
    if (slowdown >= HOST_BUSY_PERCENT) {
        printf("OCARINA-SCHED-%s-SKIP %s; the host slowed the vCPU to %ld%% (a CPU probe)\n", name, detail, slowdown);
        fflush(stdout);
        return;
    }
    report(name, percent >= minimum_percent, detail);
}

/* Each thread's own file, made on its first call; word holds descriptor + 1 (two 16-bit halves for a pipe). */
static void call_eventfd_round_trip(uint32_t *word) {
    if (!*word) *word = (uint32_t)eventfd(0, 0) + 1;
    uint64_t value = 1;
    if (write((int)*word - 1, &value, sizeof(value)) == sizeof(value)) (void)!read((int)*word - 1, &value, sizeof(value));
}

static void call_pipe_round_trip(uint32_t *word) {
    int ends[2];
    if (!*word && pipe(ends) == 0) *word = (uint32_t)(ends[0] + 1) | (uint32_t)(ends[1] + 1) << 16;
    char byte = 0;
    if (write((int)(*word >> 16) - 1, &byte, 1) == 1) (void)!read((int)(*word & 0xFFFF) - 1, &byte, 1);
}

static void call_unix_round_trip(uint32_t *word) {
    int ends[2];
    if (!*word && socketpair(AF_UNIX, SOCK_STREAM, 0, ends) == 0) *word = (uint32_t)(ends[0] + 1) | (uint32_t)(ends[1] + 1) << 16;
    char byte = 0;
    if (send((int)(*word >> 16) - 1, &byte, 1, 0) == 1) (void)!recv((int)(*word & 0xFFFF) - 1, &byte, 1, 0);
}

static void call_dup_close(uint32_t *word) {
    if (!*word) *word = (uint32_t)eventfd(0, 0) + 1;
    close(dup((int)*word - 1));
}

/* Wine's esync makes an eventfd per synchronization object. */
static void call_eventfd_create_close(uint32_t *word) {
    (void)word;
    close(eventfd(0, EFD_CLOEXEC));
}

/* Block and unblock SIGUSR2 the way Wine brackets its calls into the wineserver. */
static void call_signal_mask_round_trip(uint32_t *word) {
    (void)word;
    uint64_t blocked = 1ULL << (SIGUSR2 - 1);
    syscall(SYS_rt_sigprocmask, SIG_BLOCK, &blocked, NULL, sizeof(blocked));
    syscall(SYS_rt_sigprocmask, SIG_UNBLOCK, &blocked, NULL, sizeof(blocked));
}

/* A level-triggered epoll on an eventfd that stays readable: every epoll_wait reports it. */
static void call_epoll_wait_ready(uint32_t *word) {
    if (!*word) {
        int event_fd = eventfd(1, 0), epoll_fd = epoll_create1(0);
        struct epoll_event interest = { .events = EPOLLIN };
        epoll_ctl(epoll_fd, EPOLL_CTL_ADD, event_fd, &interest);
        *word = (uint32_t)epoll_fd + 1;
    }
    struct epoll_event ready;
    epoll_wait((int)*word - 1, &ready, 1, 0);
}

static void test_syscall_scaling(void) {
    scaling_check("SYSCALL-SCALING", "gettid", call_gettid, SCALING_MINIMUM_PERCENT);
    scaling_check("FUTEX-SCALING", "futex wake", call_futex_wake, SCALING_MINIMUM_PERCENT);
    scaling_check("EVENTFD-SCALING", "eventfd write and read", call_eventfd_round_trip, SCALING_MINIMUM_PERCENT);
    scaling_check("PIPE-SCALING", "pipe write and read", call_pipe_round_trip, SCALING_MINIMUM_PERCENT);
    scaling_check("EPOLL-SCALING", "epoll_wait", call_epoll_wait_ready, SCALING_MINIMUM_PERCENT);
    scaling_check("UNIX-SCALING", "AF_UNIX send and recv", call_unix_round_trip, SCALING_MINIMUM_PERCENT);
    scaling_check("DUP-SCALING", "dup and close", call_dup_close, DUP_SCALING_MINIMUM_PERCENT);
    scaling_check("SIGMASK-SCALING", "rt_sigprocmask", call_signal_mask_round_trip, SCALING_MINIMUM_PERCENT);
    scaling_check("CREATE-SCALING", "eventfd and close", call_eventfd_create_close, DUP_SCALING_MINIMUM_PERCENT);
}

/* ── Page faults run on every CPU at once: no kernel lock on anonymous memory ── */

#define FAULT_PAGES_PER_THREAD        4096   /* 16 MiB of fresh anonymous memory per thread */
#define FAULT_SCALING_MINIMUM_PERCENT 200

struct fault_worker {
    pthread_t thread;
    char     *memory;
    long      started, finished;
};

/* Each write is the first touch of its page, so each one is an anonymous page fault. */
static void touch_pages(char *memory) {
    for (long page = 0; page < FAULT_PAGES_PER_THREAD; page++) ((volatile char *)memory)[page * PAGE_BYTES] = 1;
}

static void *fault_worker_run(void *argument) {
    struct fault_worker *worker = argument;
    atomic_fetch_add(&counters_ready, 1);
    while (!atomic_load(&counters_go)) {}
    worker->started = clock_nanoseconds(CLOCK_MONOTONIC);
    touch_pages(worker->memory);
    worker->finished = clock_nanoseconds(CLOCK_MONOTONIC);
    return NULL;
}

static char *fresh_memory(void) {
    char *memory = mmap(NULL, FAULT_PAGES_PER_THREAD * PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return memory == MAP_FAILED ? NULL : memory;
}

/* Faults per second of WORKER_COUNT threads together, in percent of one thread alone: about 100 under one kernel lock. */
static long fault_scaling_percent(void) {
    struct fault_worker workers[WORKER_COUNT] = { 0 };
    char *alone = fresh_memory();
    for (int index = 0; index < WORKER_COUNT; index++) workers[index].memory = fresh_memory();
    long alone_started = clock_nanoseconds(CLOCK_MONOTONIC);
    if (alone) touch_pages(alone);
    long alone_nanoseconds = clock_nanoseconds(CLOCK_MONOTONIC) - alone_started;
    atomic_store(&counters_ready, 0);
    atomic_store(&counters_go, 0);
    for (int index = 0; index < WORKER_COUNT; index++)
        if (workers[index].memory) pthread_create(&workers[index].thread, NULL, fault_worker_run, &workers[index]);
    while (atomic_load(&counters_ready) < WORKER_COUNT) {}
    atomic_store(&counters_go, 1);
    long first_start = LONG_MAX, last_finish = 0;
    for (int index = 0; index < WORKER_COUNT; index++) {
        pthread_join(workers[index].thread, NULL);
        if (workers[index].started < first_start) first_start = workers[index].started;
        if (workers[index].finished > last_finish) last_finish = workers[index].finished;
        munmap(workers[index].memory, FAULT_PAGES_PER_THREAD * PAGE_BYTES);
    }
    if (alone) munmap(alone, FAULT_PAGES_PER_THREAD * PAGE_BYTES);
    long together_nanoseconds = last_finish - first_start;
    return alone && together_nanoseconds > 0 ? WORKER_COUNT * alone_nanoseconds * 100 / together_nanoseconds : 0;
}

static void test_fault_scaling(void) {
    long percent = fault_scaling_percent();
    if (percent < FAULT_SCALING_MINIMUM_PERCENT) {
        long again = fault_scaling_percent();
        if (again > percent) percent = again;
    }
    char detail[128];
    snprintf(detail, sizeof(detail), "%d threads fault %ld%% of one thread's pages per second (needs %d%%)",
             WORKER_COUNT, percent, FAULT_SCALING_MINIMUM_PERCENT);
    long slowdown = percent < FAULT_SCALING_MINIMUM_PERCENT ? host_slowdown_percent() : 0;
    if (slowdown >= HOST_BUSY_PERCENT) {
        printf("OCARINA-SCHED-FAULT-SCALING-SKIP %s; the host slowed the vCPU to %ld%% (a CPU probe)\n", detail, slowdown);
        fflush(stdout);
        return;
    }
    report("FAULT-SCALING", percent >= FAULT_SCALING_MINIMUM_PERCENT, detail);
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

/* ── Thread, zombie and address-space teardown on 4 CPUs (REV-3) ──────── */

static char self_path[PATH_MAX];

static void *storm_thread_main(void *argument) {
    (void)argument;
    for (;;) { busy_work(); sched_yield(); }
    return NULL;
}

/* A multithreaded child that leaves by exit_group from a thread or by execve while its threads run. */
static void storm_child(int round) {
    pthread_t threads[STORM_CHILD_THREADS];
    for (int index = 0; index < STORM_CHILD_THREADS; index++) pthread_create(&threads[index], NULL, storm_thread_main, NULL);
    sched_yield();
    if (round % 2) {
        char *arguments[] = { self_path, "exec-child", NULL };
        execv(self_path, arguments);
        _exit(1);
    }
    _exit(EXEC_CHILD_STATUS);
}

static int storm_round(int round) {
    pid_t child = fork();
    if (child == 0) storm_child(round);
    int status = 0;
    return child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == EXEC_CHILD_STATUS;
}

struct storm_worker {
    pthread_t thread;
    int first_round, round_count, failures;
};

static void *storm_worker_main(void *argument) {
    struct storm_worker *worker = argument;
    for (int round = 0; round < worker->round_count; round++)
        if (!storm_round(worker->first_round + round)) worker->failures++;
    return NULL;
}

/* Four threads fork at once, so children die and exec on every CPU while others are created. */
static int storm(int rounds) {
    struct storm_worker workers[WORKER_COUNT];
    for (int index = 0; index < WORKER_COUNT; index++) {
        workers[index] = (struct storm_worker){ .first_round = index, .round_count = rounds / WORKER_COUNT };
        pthread_create(&workers[index].thread, NULL, storm_worker_main, &workers[index]);
    }
    int failures = 0;
    for (int index = 0; index < WORKER_COUNT; index++) {
        pthread_join(workers[index].thread, NULL);
        failures += workers[index].failures;
    }
    return failures;
}

static size_t read_text(const char *path, char *text, size_t capacity) {
    int file = open(path, O_RDONLY | O_CLOEXEC);
    size_t length = 0;
    ssize_t count;
    if (file < 0) { text[0] = '\0'; return 0; }
    while (length + 1 < capacity && (count = read(file, text + length, capacity - 1 - length)) > 0) length += (size_t)count;
    close(file);
    text[length] = '\0';
    return length;
}

struct memory_reading { long available_kilobytes, heap_bytes; };

static struct memory_reading memory_read(void) {
    static char text[TEXT_CAPACITY];
    struct memory_reading reading = { -1, -1 };
    read_text("/proc/meminfo", text, sizeof(text));
    char *line = strstr(text, "MemAvailable:");
    if (line) reading.available_kilobytes = strtol(line + strlen("MemAvailable:"), NULL, 10);
    read_text("/proc/memory_tags", text, sizeof(text));
    line = strstr(text, "\ntotal");
    long pages;
    if (line && sscanf(line + strlen("\ntotal"), "%ld %ld", &pages, &reading.heap_bytes) != 2) reading.heap_bytes = -1;
    return reading;
}

/* The reaper frees dead threads after the switch away: wait until the counters stop moving. */
static struct memory_reading memory_read_settled(void) {
    struct memory_reading previous = memory_read();
    for (int step = 0; step < SETTLE_STEPS; step++) {
        struct timespec pause = { 0, SETTLE_STEP_NANOSECONDS };
        nanosleep(&pause, NULL);
        struct memory_reading current = memory_read();
        if (current.available_kilobytes == previous.available_kilobytes && current.heap_bytes == previous.heap_bytes) break;
        previous = current;
    }
    return previous;
}

static atomic_int exec_race_ready;

static void *exec_race_main(void *argument) {
    (void)argument;
    atomic_fetch_add(&exec_race_ready, 1);
    while (atomic_load(&exec_race_ready) < 2) {}
    char *arguments[] = { self_path, "exec-child", NULL };
    execv(self_path, arguments);
    return NULL;
}

/* Two threads call execve at the same moment: one wins, the other fails or dies, nobody spins (B18). */
static int exec_race(void) {
    pid_t child = fork();
    if (child == 0) {
        pthread_t threads[2];
        for (int index = 0; index < 2; index++) pthread_create(&threads[index], NULL, exec_race_main, NULL);
        for (int index = 0; index < 2; index++) pthread_join(threads[index], NULL);
        _exit(1);
    }
    int status = 0;
    return child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == EXEC_CHILD_STATUS;
}

static void test_teardown(void) {
    if (readlink("/proc/self/exe", self_path, sizeof(self_path) - 1) <= 0) { report("TEARDOWN", 0, "readlink /proc/self/exe"); return; }
    int failures = storm(STORM_WARM_UP_ROUNDS);
    int races = 0;
    for (int race = 0; race < WORKER_COUNT; race++) races += exec_race();
    struct memory_reading before = { 0 }, after = { 0 };
    int steady = 0;
    for (int attempt = 0; attempt < STORM_MEASURED_TRIES && !steady && !failures; attempt++) {
        before = memory_read_settled();
        failures += storm(STORM_ROUNDS);
        after = memory_read_settled();
        steady = before.available_kilobytes >= 0 && before.heap_bytes >= 0 &&
                 before.available_kilobytes - after.available_kilobytes <= AVAILABLE_TOLERANCE_KB &&
                 after.heap_bytes - before.heap_bytes <= HEAP_TOLERANCE_BYTES;
    }
    char detail[160];
    snprintf(detail, sizeof(detail), "%d forks, %d failed, exec race %d/%d, MemAvailable %ld -> %ld kB, heap %ld -> %ld bytes",
             STORM_ROUNDS, failures, races, WORKER_COUNT, before.available_kilobytes, after.available_kilobytes,
             before.heap_bytes, after.heap_bytes);
    report("TEARDOWN", !failures && races == WORKER_COUNT && steady, detail);
}

/* ── TLB shootdown storm while wake-ups fly between CPUs (REV-17) ─────── */

static volatile uint8_t *shootdown_pages;
static atomic_int shootdown_errors;

/* Each storm thread owns its pages, so every increment must land: a lost IPI or stale TLB entry shows up. */
static void *mprotect_storm_main(void *argument) {
    int first_page = (int)(intptr_t)argument * PAGES_PER_STORM_THREAD;
    for (int round = 0; round < SHOOTDOWN_ROUNDS; round++) {
        volatile uint8_t *page = shootdown_pages + (first_page + round % PAGES_PER_STORM_THREAD) * PAGE_BYTES;
        if (mprotect((void *)page, PAGE_BYTES, PROT_READ) < 0) atomic_fetch_add(&shootdown_errors, 1);
        uint8_t seen = page[0];
        if (mprotect((void *)page, PAGE_BYTES, PROT_READ | PROT_WRITE) < 0) atomic_fetch_add(&shootdown_errors, 1);
        page[0] = (uint8_t)(seen + 1);
    }
    return NULL;
}

static int ping_pong_pipes[2][2];

static void *ping_pong_main(void *argument) {
    int side = (int)(intptr_t)argument;
    char byte = 'p';
    for (int round = 0; round < PING_PONG_ROUNDS; round++) {
        if (side == 0 && write(ping_pong_pipes[0][1], &byte, 1) != 1) atomic_fetch_add(&shootdown_errors, 1);
        if (read(ping_pong_pipes[1 - side][0], &byte, 1) != 1) atomic_fetch_add(&shootdown_errors, 1);
        if (side == 1 && write(ping_pong_pipes[1][1], &byte, 1) != 1) atomic_fetch_add(&shootdown_errors, 1);
    }
    return NULL;
}

static int join_before(pthread_t thread, const struct timespec *deadline) { return pthread_timedjoin_np(thread, NULL, deadline) == 0; }

static void test_shootdown(void) {
    shootdown_pages = mmap(NULL, SHOOTDOWN_PAGES * PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (shootdown_pages == MAP_FAILED || pipe(ping_pong_pipes[0]) < 0 || pipe(ping_pong_pipes[1]) < 0) {
        report("SHOOTDOWN", 0, "setup");
        return;
    }
    pthread_t threads[WORKER_COUNT];
    for (int index = 0; index < 2; index++) pthread_create(&threads[index], NULL, mprotect_storm_main, (void *)(intptr_t)index);
    for (int index = 0; index < 2; index++) pthread_create(&threads[2 + index], NULL, ping_pong_main, (void *)(intptr_t)index);
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += STRESS_LIMIT_SECONDS;
    int finished = 0;
    for (int index = 0; index < WORKER_COUNT; index++) finished += join_before(threads[index], &deadline);
    int lost_writes = 0;
    for (int page = 0; page < SHOOTDOWN_PAGES; page++)
        lost_writes += shootdown_pages[page * PAGE_BYTES] != (uint8_t)(SHOOTDOWN_ROUNDS / PAGES_PER_STORM_THREAD);
    char detail[128];
    snprintf(detail, sizeof(detail), "%d mprotect pairs, %d wake-up round trips, %d/%d threads done, errors %d, pages wrong %d",
             2 * SHOOTDOWN_ROUNDS, PING_PONG_ROUNDS, finished, WORKER_COUNT, atomic_load(&shootdown_errors), lost_writes);
    report("SHOOTDOWN", finished == WORKER_COUNT && !atomic_load(&shootdown_errors) && !lost_writes, detail);
}

/* ── futex: atomic FUTEX_WAKE_OP, its encoding, and requeue counts (REV-11) ── */

static long futex_call(uint32_t *word, int operation, uint32_t value, uintptr_t count_or_timeout, uint32_t *second, uint32_t third) {
    return syscall(SYS_futex, word, operation, value, count_or_timeout, second, third);
}

static uint32_t wake_op_counter, wake_op_other;

static void *wake_op_main(void *argument) {
    (void)argument;
    for (int round = 0; round < FUTEX_ROUNDS; round++)
        futex_call(&wake_op_other, FUTEX_WAKE_OP_PRIVATE, 1, 1, &wake_op_counter, FUTEX_OP(FUTEX_OP_ADD, 1, FUTEX_OP_CMP_EQ, 0));
    return NULL;
}

static uint32_t encoded_result(uint32_t encoded_operation, uint32_t start) {
    uint32_t word = start, other = 0;
    long result = futex_call(&other, FUTEX_WAKE_OP_PRIVATE, 1, 1, &word, encoded_operation);
    return result < 0 ? FAILED_OPERATION : word;
}

static int encoding_checks(void) {
    uint32_t word = 0, other = 0;
    int unknown_operation = futex_call(&other, FUTEX_WAKE_OP_PRIVATE, 1, 1, &word, (6u << 28)) < 0 && errno == ENOSYS;
    int unknown_comparison = futex_call(&other, FUTEX_WAKE_OP_PRIVATE, 1, 1, &word, (7u << 24)) < 0 && errno == ENOSYS;
    return encoded_result(FUTEX_OP(FUTEX_OP_SET, SIGN_EXTENDED_MINUS_ONE, FUTEX_OP_CMP_EQ, 0), 0) == UINT32_MAX &&
           encoded_result(FUTEX_OP((FUTEX_OP_SET | FUTEX_OP_OPARG_SHIFT), 31, FUTEX_OP_CMP_EQ, 0), 0) == 0x80000000u &&
           encoded_result(FUTEX_OP((FUTEX_OP_SET | FUTEX_OP_OPARG_SHIFT), SHIFT_PAST_31, FUTEX_OP_CMP_EQ, 0), 0) == 8 &&
           encoded_result(FUTEX_OP(FUTEX_OP_ANDN, 1, FUTEX_OP_CMP_EQ, 0), 3) == 2 && unknown_operation && unknown_comparison;
}

static uint32_t requeue_word, requeue_target;
static atomic_int requeue_woken;

static void *requeue_waiter_main(void *argument) {
    uint32_t *word = argument;
    if (futex_call(word, FUTEX_WAIT_PRIVATE, 0, 0, NULL, 0) == 0) atomic_fetch_add(&requeue_woken, 1);
    return NULL;
}

static void settle(void) {
    struct timespec pause = { 0, FUTEX_SETTLE_NANOSECONDS };
    nanosleep(&pause, NULL);
}

/* A waiter on the second word sees whether the comparison of the old value held (sign-extended compare argument). */
static int comparison_check(void) {
    uint32_t word = 0, other = 0;
    pthread_t waiter;
    pthread_create(&waiter, NULL, requeue_waiter_main, &word);
    settle();
    long not_held = futex_call(&other, FUTEX_WAKE_OP_PRIVATE, 1, 1, &word, FUTEX_OP(FUTEX_OP_SET, SIGN_EXTENDED_MINUS_ONE, FUTEX_OP_CMP_NE, 0));
    long held = futex_call(&other, FUTEX_WAKE_OP_PRIVATE, 1, 1, &word, FUTEX_OP(FUTEX_OP_ADD, 0, FUTEX_OP_CMP_EQ, SIGN_EXTENDED_MINUS_ONE));
    if (held != 1) futex_call(&word, FUTEX_WAKE_PRIVATE, 1, 0, NULL, 0);
    pthread_join(waiter, NULL);
    return not_held == 0 && held == 1;
}

static int requeue_checks(void) {
    pthread_t waiters[REQUEUE_WAITERS];
    atomic_store(&requeue_woken, 0);
    for (int index = 0; index < REQUEUE_WAITERS; index++) pthread_create(&waiters[index], NULL, requeue_waiter_main, &requeue_word);
    settle();
    int stale = futex_call(&requeue_word, FUTEX_CMP_REQUEUE_PRIVATE, 1, 1, &requeue_target, 1) < 0 && errno == EAGAIN;
    int negative = futex_call(&requeue_word, FUTEX_CMP_REQUEUE_PRIVATE, 1, (uintptr_t)-1, &requeue_target, 0) < 0 && errno == EINVAL;
    long moved = futex_call(&requeue_word, FUTEX_CMP_REQUEUE_PRIVATE, 1, 1, &requeue_target, 0);
    settle();
    long on_target = futex_call(&requeue_target, FUTEX_WAKE_PRIVATE, REQUEUE_WAITERS, 0, NULL, 0);
    long left = futex_call(&requeue_word, FUTEX_WAKE_PRIVATE, REQUEUE_WAITERS, 0, NULL, 0);
    for (int index = 0; index < REQUEUE_WAITERS; index++) pthread_join(waiters[index], NULL);
    return stale && negative && moved == 2 && on_target == 1 && left == 1 && atomic_load(&requeue_woken) == REQUEUE_WAITERS;
}

/* A loaded host can leave a waiter not yet asleep after the settle pause; a real bug fails every attempt. */
static int passes_within_attempts(int (*check)(void)) {
    for (int attempt = 0; attempt < REQUEUE_ATTEMPTS; attempt++) if (check()) return 1;
    return 0;
}

static void test_futex(void) {
    pthread_t threads[WORKER_COUNT];
    for (int index = 0; index < WORKER_COUNT; index++) pthread_create(&threads[index], NULL, wake_op_main, NULL);
    for (int index = 0; index < WORKER_COUNT; index++) pthread_join(threads[index], NULL);
    int encoding = encoding_checks(), comparison = passes_within_attempts(comparison_check);
    int requeue = passes_within_attempts(requeue_checks);
    char detail[128];
    snprintf(detail, sizeof(detail), "WAKE_OP counter %u of %d, encoding %s, comparison %s, requeue %s", wake_op_counter,
             WORKER_COUNT * FUTEX_ROUNDS, encoding ? "ok" : "wrong", comparison ? "ok" : "wrong", requeue ? "ok" : "wrong");
    report("FUTEX", wake_op_counter == (uint32_t)(WORKER_COUNT * FUTEX_ROUNDS) && encoding && comparison && requeue, detail);
}

/* ── vDSO: clock_gettime and getcpu in user mode (step 10 boots with tsc=reliable) ── */

static atomic_long vdso_latest;
static atomic_int  vdso_backwards;

static long system_call_clock(clockid_t clock) {
    struct timespec now;
    syscall(SYS_clock_gettime, clock, &now);
    return now.tv_sec * NANOSECONDS_PER_SECOND + now.tv_nsec;
}

/* Each read must not be older than the newest one any thread published before it: one clock on every CPU. */
static void *vdso_reader(void *argument) {
    (void)argument;
    for (int read = 0; read < VDSO_READS_PER_THREAD; read++) {
        long before = atomic_load(&vdso_latest), now = clock_nanoseconds(CLOCK_MONOTONIC);
        if (now < before) atomic_fetch_add(&vdso_backwards, 1);
        while (now > before && !atomic_compare_exchange_weak(&vdso_latest, &before, now)) {}
    }
    return NULL;
}

static int vdso_monotonic_on_every_cpu(void) {
    pthread_t threads[WORKER_COUNT];
    atomic_store(&vdso_latest, 0);
    atomic_store(&vdso_backwards, 0);
    for (int index = 0; index < WORKER_COUNT; index++) pthread_create(&threads[index], NULL, vdso_reader, NULL);
    for (int index = 0; index < WORKER_COUNT; index++) pthread_join(threads[index], NULL);
    return atomic_load(&vdso_backwards) == 0;
}

static int vdso_agrees_with_system_calls(void) {
    long first = clock_nanoseconds(CLOCK_MONOTONIC), kernel = system_call_clock(CLOCK_MONOTONIC);
    long last = clock_nanoseconds(CLOCK_MONOTONIC);
    long realtime_difference = clock_nanoseconds(CLOCK_REALTIME) - system_call_clock(CLOCK_REALTIME);
    return first <= kernel && kernel <= last && labs(realtime_difference) < REALTIME_AGREEMENT;
}

/* clock_gettime through the vDSO against the system call: without the TSC path both enter the kernel. */
static long vdso_speedup(void) {
    long started = system_call_clock(CLOCK_MONOTONIC);
    for (int call = 0; call < VDSO_TIMED_CALLS; call++) clock_nanoseconds(CLOCK_MONOTONIC);
    long vdso = system_call_clock(CLOCK_MONOTONIC) - started;
    started = system_call_clock(CLOCK_MONOTONIC);
    for (int call = 0; call < VDSO_TIMED_CALLS; call++) system_call_clock(CLOCK_MONOTONIC);
    long kernel = system_call_clock(CLOCK_MONOTONIC) - started;
    return vdso > 0 ? kernel / vdso : 0;
}

/* getcpu (the vDSO's RDTSCP) on each CPU the thread is pinned to. */
static int vdso_getcpu_right(void) {
    cpu_set_t original, pinned;
    sched_getaffinity(0, sizeof(original), &original);
    int right = 1;
    for (int cpu = 0; cpu < WORKER_COUNT; cpu++) {
        CPU_ZERO(&pinned);
        CPU_SET(cpu, &pinned);
        if (sched_setaffinity(0, sizeof(pinned), &pinned) < 0) return 0;
        unsigned vdso_cpu = UINT32_MAX, kernel_cpu = UINT32_MAX;
        getcpu(&vdso_cpu, NULL);
        syscall(SYS_getcpu, &kernel_cpu, NULL, NULL);
        right &= vdso_cpu == (unsigned)cpu && kernel_cpu == (unsigned)cpu;
    }
    sched_setaffinity(0, sizeof(original), &original);
    return right;
}

static void test_vdso(void) {
    const unsigned char *image = (const unsigned char *)getauxval(AT_SYSINFO_EHDR);
    char maps[TEXT_CAPACITY];
    read_text("/proc/self/maps", maps, sizeof(maps));
    int mapped = image && memcmp(image, "\177ELF", 4) == 0 && strstr(maps, "[vdso]") && strstr(maps, "[vvar]");
    int monotonic = mapped && vdso_monotonic_on_every_cpu(), agrees = mapped && vdso_agrees_with_system_calls();
    long speedup = mapped ? vdso_speedup() : 0;
    int getcpu_right = mapped && vdso_getcpu_right();
    char detail[160];
    snprintf(detail, sizeof(detail), "mapped %s, monotonic %s, agrees %s, %ldx faster than the system call (needs %d), getcpu %s",
             mapped ? "yes" : "no", monotonic ? "yes" : "no", agrees ? "yes" : "no", speedup, VDSO_MINIMUM_SPEEDUP,
             getcpu_right ? "ok" : "wrong");
    report("VDSO", mapped && monotonic && agrees && speedup >= VDSO_MINIMUM_SPEEDUP && getcpu_right, detail);
}

/* ── cpufreq and thermal sysfs with the THERMAL test SSDT (tools/test/acpi/acpi_test_tables.asl) ── */

static int file_equals(const char *path, const char *expected) {
    char text[FREQUENCY_TEXT_CAPACITY];
    read_text(path, text, sizeof(text));
    return strcmp(text, expected) == 0;
}

static int write_text(const char *path, const char *text) {
    int file = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (file < 0) return 0;
    int written = write(file, text, strlen(text)) == (ssize_t)strlen(text);
    close(file);
    return written;
}

static void sleep_nanoseconds(long nanoseconds) {
    struct timespec duration = { nanoseconds / NANOSECONDS_PER_SECOND, nanoseconds % NANOSECONDS_PER_SECOND };
    nanosleep(&duration, NULL);
}

static void run_busy(void) {
    long end = clock_nanoseconds(CLOCK_MONOTONIC) + LOAD_NANOSECONDS;
    while (clock_nanoseconds(CLOCK_MONOTONIC) < end) busy_work();
}

static int frequency_of_cpu_is(int cpu, const char *expected) {
    char path[96];
    snprintf(path, sizeof(path), CPUFREQ_POLICY "%d/scaling_cur_freq", cpu);
    return file_equals(path, expected);
}

static void pin_to_cpu(int cpu) {
    cpu_set_t only_cpu;
    CPU_ZERO(&only_cpu);
    CPU_SET(cpu, &only_cpu);
    sched_setaffinity(0, sizeof(only_cpu), &only_cpu);
}

/* Runs CPU 0 busy, then reads its frequency while the load is still on. */
static int frequency_under_load(const char *expected) {
    run_busy();
    return frequency_of_cpu_is(0, expected);
}

/* A loaded CPU must fall back to 800 MHz when idle. A boot program (the compositor) can keep CPU 0 busy for a while on a slow host,
   so any CPU that falls proves the governor; one that never falls fails on all four. */
static int idle_frequency_reached(void) {
    int reached = 0;
    for (int cpu = 0; cpu < CPUFREQ_CPU_COUNT && !reached; cpu++) {
        pin_to_cpu(cpu);
        run_busy();
        sleep_nanoseconds(IDLE_NANOSECONDS);
        reached = frequency_of_cpu_is(cpu, "800000\n");
        if (!reached) printf("[sched-test] CPU %d did not fall to 800 MHz after 400 ms idle\n", cpu);
    }
    pin_to_cpu(0);
    return reached;
}

static void test_cpu_frequency(void) {
    cpu_set_t first_cpu, all_cpus;
    CPU_ZERO(&first_cpu);
    CPU_SET(0, &first_cpu);
    sched_getaffinity(0, sizeof(all_cpus), &all_cpus);
    sched_setaffinity(0, sizeof(first_cpu), &first_cpu);
    int layout = file_equals(CPUFREQ_POLICY "0/scaling_driver", "acpi-cpufreq\n") &&
                 file_equals(CPUFREQ_POLICY "0/scaling_governor", "schedutil\n") &&
                 file_equals(CPUFREQ_POLICY "0/cpuinfo_max_freq", "3200000\n") &&
                 file_equals(CPUFREQ_POLICY "0/scaling_available_frequencies", "3200000 2400000 1600000 800000 \n") &&
                 file_equals("/sys/devices/system/cpu/cpu3/cpufreq/affected_cpus", "3\n");
    int busy = frequency_under_load("3200000\n");
    int idle = idle_frequency_reached();
    int limited = write_text(CPUFREQ_POLICY "0/scaling_max_freq", "1600000\n") && frequency_under_load("1600000\n");
    int restored = write_text(CPUFREQ_POLICY "0/scaling_max_freq", "3200000") && write_text(CPUFREQ_POLICY "0/scaling_governor", "powersave") &&
                   frequency_under_load("800000\n") && write_text(CPUFREQ_POLICY "0/scaling_governor", "schedutil\n");
    sched_setaffinity(0, sizeof(all_cpus), &all_cpus);
    char detail[160];
    snprintf(detail, sizeof(detail), "sysfs layout %s, busy 3.2 GHz %s, idle 800 MHz %s, scaling_max_freq %s, powersave %s",
             layout ? "ok" : "wrong", busy ? "ok" : "no", idle ? "ok" : "no", limited ? "ok" : "ignored", restored ? "ok" : "no");
    long slowdown = layout && busy && limited && restored && !idle ? host_slowdown_percent() : 0;
    if (slowdown >= HOST_BUSY_PERCENT) {
        printf("OCARINA-SCHED-CPUFREQ-SKIP %s; the host slowed the vCPU to %ld%% (a CPU probe), so a boot program may have kept every CPU busy\n", detail, slowdown);
        fflush(stdout);
        return;
    }
    report("CPUFREQ", layout && busy && idle && limited && restored, detail);
}

static void test_thermal(void) {
    int zone = file_equals("/sys/class/thermal/thermal_zone0/type", "acpitz\n") &&
               file_equals("/sys/class/thermal/thermal_zone0/trip_point_0_type", "critical\n") &&
               file_equals("/sys/class/thermal/thermal_zone0/trip_point_0_temp", "105000\n") &&
               file_equals("/sys/class/thermal/thermal_zone0/trip_point_1_type", "active\n") &&
               file_equals("/sys/class/thermal/thermal_zone0/trip_point_1_temp", "50000\n");
    int fan = file_equals("/sys/class/thermal/cooling_device0/type", "Fan\n") &&
              file_equals("/sys/class/thermal/cooling_device0/cur_state", "0\n") &&
              file_equals("/sys/class/thermal/thermal_zone0/temp", "40000\n");
    int passive = 0;
    for (int step = 0; step < PASSIVE_WAIT_STEPS && !passive; step++) {
        passive = file_equals(CPUFREQ_POLICY "1/scaling_max_freq", "800000\n");
        if (!passive) sleep_nanoseconds(PASSIVE_STEP_NANOSECONDS);
    }
    char detail[160];
    snprintf(detail, sizeof(detail), "zone and trip points %s, fan cooled the zone to 40 C and stopped %s, passive zone limits CPU 1 to 800 MHz %s",
             zone ? "ok" : "wrong", fan ? "ok" : "no", passive ? "ok" : "no");
    report("THERMAL", zone && fan && passive, detail);
}

/* ── Files without the kernel lock stay correct under races ──────────── */

#define PIPE_MESSAGE_BYTES   64
#define PIPE_MESSAGES        2000
#define CLOSE_RACE_ROUNDS    20000
#define EPOLL_WAKE_ROUNDS    2000

static int stress_pipe[2];

/* Each message is the writer's index and sequence number repeated: a split or mixed message shows up as a mismatch. */
static void *pipe_message_writer(void *argument) {
    uint8_t writer = (uint8_t)(uintptr_t)argument, message[PIPE_MESSAGE_BYTES];
    for (int sequence = 0; sequence < PIPE_MESSAGES; sequence++) {
        for (int index = 0; index < PIPE_MESSAGE_BYTES; index += 2) { message[index] = writer; message[index + 1] = (uint8_t)sequence; }
        if (write(stress_pipe[1], message, sizeof(message)) != sizeof(message)) return NULL;
    }
    return NULL;
}

static int pipe_messages_intact(void) {
    if (pipe(stress_pipe) < 0) return 0;
    pthread_t writers[WORKER_COUNT];
    for (int index = 0; index < WORKER_COUNT; index++) pthread_create(&writers[index], NULL, pipe_message_writer, (void *)(uintptr_t)index);
    int next_sequence[WORKER_COUNT] = { 0 }, intact = 1;
    for (int received = 0; received < WORKER_COUNT * PIPE_MESSAGES && intact; received++) {
        uint8_t message[PIPE_MESSAGE_BYTES];
        if (read(stress_pipe[0], message, sizeof(message)) != sizeof(message) || message[0] >= WORKER_COUNT) { intact = 0; break; }
        for (int index = 0; index < PIPE_MESSAGE_BYTES; index += 2)
            if (message[index] != message[0] || message[index + 1] != (uint8_t)next_sequence[message[0]]) intact = 0;
        next_sequence[message[0]]++;
    }
    for (int index = 0; index < WORKER_COUNT; index++) pthread_join(writers[index], NULL);
    close(stress_pipe[0]);
    close(stress_pipe[1]);
    return intact;
}

static atomic_int close_race_done;
static atomic_int close_race_bad_results;
static int close_race_fd;

/* Reads race with the descriptor being closed and replaced: only EBADF, EAGAIN or a full value are allowed. */
static void *close_race_reader(void *argument) {
    (void)argument;
    while (!atomic_load(&close_race_done)) {
        uint64_t value;
        ssize_t result = read(close_race_fd, &value, sizeof(value));
        if (result != sizeof(value) && !(result < 0 && (errno == EBADF || errno == EAGAIN))) atomic_fetch_add(&close_race_bad_results, 1);
    }
    return NULL;
}

static int close_races_survived(void) {
    close_race_fd = eventfd(1, EFD_NONBLOCK);
    atomic_store(&close_race_done, 0);
    atomic_store(&close_race_bad_results, 0);
    pthread_t reader;
    pthread_create(&reader, NULL, close_race_reader, NULL);
    for (int round = 0; round < CLOSE_RACE_ROUNDS; round++) {
        int replacement = eventfd(1, EFD_NONBLOCK);
        dup2(replacement, close_race_fd);
        close(replacement);
        if (round % 2) close(close_race_fd);
    }
    atomic_store(&close_race_done, 1);
    pthread_join(reader, NULL);
    close(close_race_fd);
    return atomic_load(&close_race_bad_results) == 0;
}

#define EPOLL_WAIT_MILLISECONDS 100

static int epoll_wake_fd, epoll_wait_fd;
static atomic_int epoll_wakes_seen;
static atomic_int epoll_writes_done;

/* Blocks in epoll_wait on a level-triggered eventfd, drains it and waits again until the writer is done. */
static void *epoll_blocking_waiter(void *argument) {
    (void)argument;
    struct epoll_event ready;
    while (!atomic_load(&epoll_writes_done)) {
        if (epoll_wait(epoll_wait_fd, &ready, 1, EPOLL_WAIT_MILLISECONDS) == 1) atomic_fetch_add(&epoll_wakes_seen, 1);
        uint64_t value;
        (void)!read(epoll_wake_fd, &value, sizeof(value));
    }
    return NULL;
}

static int epoll_waiters_woken(void) {
    epoll_wake_fd = eventfd(0, EFD_NONBLOCK);
    epoll_wait_fd = epoll_create1(0);
    struct epoll_event interest = { .events = EPOLLIN };
    epoll_ctl(epoll_wait_fd, EPOLL_CTL_ADD, epoll_wake_fd, &interest);
    atomic_store(&epoll_wakes_seen, 0);
    atomic_store(&epoll_writes_done, 0);
    pthread_t waiters[WORKER_COUNT];
    for (int index = 0; index < WORKER_COUNT; index++) pthread_create(&waiters[index], NULL, epoll_blocking_waiter, NULL);
    for (int round = 0; round < EPOLL_WAKE_ROUNDS; round++) {
        uint64_t value = 1;
        (void)!write(epoll_wake_fd, &value, sizeof(value));
        sched_yield();
    }
    atomic_store(&epoll_writes_done, 1);
    for (int index = 0; index < WORKER_COUNT; index++) pthread_join(waiters[index], NULL);
    close(epoll_wait_fd);
    close(epoll_wake_fd);
    return atomic_load(&epoll_wakes_seen) > 0;
}

#define UNIX_STREAM_BYTES (256 * 1024)
#define UNIX_PIECE_MAXIMUM 3000

static int stream_ends[2];

/* Pieces of changing sizes, so sends and receives split the counting pattern at different places. */
static void *unix_stream_writer(void *argument) {
    (void)argument;
    uint8_t piece[UNIX_PIECE_MAXIMUM];
    for (int sent = 0, size = 1; sent < UNIX_STREAM_BYTES; size = size % UNIX_PIECE_MAXIMUM + 7) {
        int length = size < UNIX_STREAM_BYTES - sent ? size : UNIX_STREAM_BYTES - sent;
        for (int index = 0; index < length; index++) piece[index] = (uint8_t)(sent + index);
        ssize_t written = send(stream_ends[0], piece, (size_t)length, 0);
        if (written <= 0) return NULL;
        sent += (int)written;
    }
    return NULL;
}

static int unix_stream_intact(void) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, stream_ends) < 0) return 0;
    pthread_t writer;
    pthread_create(&writer, NULL, unix_stream_writer, NULL);
    uint8_t piece[UNIX_PIECE_MAXIMUM];
    int received = 0, intact = 1;
    for (int size = 5; received < UNIX_STREAM_BYTES && intact; size = size % UNIX_PIECE_MAXIMUM + 11) {
        ssize_t length = recv(stream_ends[1], piece, (size_t)size, 0);
        if (length <= 0) { intact = 0; break; }
        for (ssize_t index = 0; index < length; index++) if (piece[index] != (uint8_t)(received + index)) intact = 0;
        received += (int)length;
    }
    pthread_join(writer, NULL);
    close(stream_ends[0]);
    close(stream_ends[1]);
    return intact;
}

static void *blocked_receiver(void *argument) {
    char byte;
    *(ssize_t *)argument = recv(stream_ends[1], &byte, 1, 0);
    return NULL;
}

/* A receive blocked on an empty socket ends with end of file when the other end closes. */
static int unix_hangup_wakes_receiver(void) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, stream_ends) < 0) return 0;
    ssize_t result = -2;
    pthread_t receiver;
    pthread_create(&receiver, NULL, blocked_receiver, &result);
    usleep(20000);
    close(stream_ends[0]);
    pthread_join(receiver, NULL);
    close(stream_ends[1]);
    return result == 0;
}

/* SCM_RIGHTS on the lock-free path: an eventfd crosses the socket and its counter is read on the other side. */
static int unix_rights_pass(void) {
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ends) < 0) return 0;
    int passed = eventfd(7, 0);
    char byte = 'x', control[CMSG_SPACE(sizeof(int))] = { 0 };
    struct iovec vector = { &byte, 1 };
    struct msghdr message = { .msg_iov = &vector, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    *header = (struct cmsghdr){ .cmsg_len = CMSG_LEN(sizeof(int)), .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS };
    memcpy(CMSG_DATA(header), &passed, sizeof(int));
    int sent = sendmsg(ends[0], &message, 0) == 1;
    close(passed);
    memset(control, 0, sizeof(control));
    message.msg_controllen = sizeof(control);
    int received_fd = -1;
    if (sent && recvmsg(ends[1], &message, 0) == 1 && (header = CMSG_FIRSTHDR(&message)) && header->cmsg_type == SCM_RIGHTS)
        memcpy(&received_fd, CMSG_DATA(header), sizeof(int));
    uint64_t value = 0;
    int counted = received_fd >= 0 && read(received_fd, &value, sizeof(value)) == sizeof(value) && value == 7;
    if (received_fd >= 0) close(received_fd);
    close(ends[0]);
    close(ends[1]);
    return counted;
}

#define DUP_ROUNDS     5000
#define DESCRIPTOR_SPAN 1024

static atomic_int descriptor_owned[DESCRIPTOR_SPAN];
static atomic_int descriptors_shared;

/* Every dup must return a descriptor no other thread holds; dup2 to 127, 255, 511 and 1023 grows the table meanwhile. */
static void *dup_close_worker(void *argument) {
    int index = (int)(intptr_t)argument;
    for (int round = 0; round < DUP_ROUNDS; round++) {
        int fd = dup(0);
        if (fd < 0 || fd >= DESCRIPTOR_SPAN) continue;
        if (atomic_exchange(&descriptor_owned[fd], 1)) atomic_fetch_add(&descriptors_shared, 1);
        if (round % 1000 == index) dup2(0, (128 << index) - 1);
        atomic_store(&descriptor_owned[fd], 0);
        close(fd);
    }
    return NULL;
}

static int descriptors_unique(void) {
    int baseline = dup(0);
    close(baseline);
    pthread_t workers[WORKER_COUNT];
    for (int index = 0; index < WORKER_COUNT; index++) pthread_create(&workers[index], NULL, dup_close_worker, (void *)(intptr_t)index);
    for (int index = 0; index < WORKER_COUNT; index++) pthread_join(workers[index], NULL);
    for (int index = 0; index < WORKER_COUNT; index++) close((128 << index) - 1);
    int after = dup(0);
    close(after);
    return atomic_load(&descriptors_shared) == 0 && after == baseline;
}

static void test_file_races(void) {
    int pipe_intact = pipe_messages_intact(), close_survived = close_races_survived(), epoll_woken = epoll_waiters_woken();
    int stream_intact = unix_stream_intact(), hangup = unix_hangup_wakes_receiver(), rights = unix_rights_pass();
    int unique = descriptors_unique();
    char detail[320];
    snprintf(detail, sizeof(detail), "pipe messages from %d writers intact %s, reads racing close and dup2 %s, epoll_wait waiters woken %s, "
             "AF_UNIX stream intact %s, hangup wakes a receiver %s, SCM_RIGHTS %s, concurrent dup gives unique descriptors %s",
             WORKER_COUNT, pipe_intact ? "yes" : "no", close_survived ? "ok" : "wrong", epoll_woken ? "yes" : "no",
             stream_intact ? "yes" : "no", hangup ? "yes" : "no", rights ? "ok" : "wrong", unique ? "yes" : "no");
    report("FILE-RACES", pipe_intact && close_survived && epoll_woken && stream_intact && hangup && rights && unique, detail);
}

#define INET_ROUNDS     64
#define INET_PIECE      4096
#define INET_DATAGRAMS  64

static int loopback_listener(struct sockaddr_in *address) {
    socklen_t length = sizeof(*address);
    *address = (struct sockaddr_in){ .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0 || bind(listener, (struct sockaddr *)address, sizeof(*address)) < 0 || listen(listener, 1) < 0 ||
        getsockname(listener, (struct sockaddr *)address, &length) < 0) { if (listener >= 0) close(listener); return -1; }
    return listener;
}

/* ends[0] is the connecting side, ends[1] the accepted one; 0 on success. */
static int tcp_loopback_pair(int ends[2]) {
    struct sockaddr_in address;
    int listener = loopback_listener(&address);
    if (listener < 0) return -1;
    ends[0] = socket(AF_INET, SOCK_STREAM, 0);
    int connected = ends[0] >= 0 && connect(ends[0], (struct sockaddr *)&address, sizeof(address)) == 0;
    ends[1] = connected ? accept(listener, NULL, NULL) : -1;
    close(listener);
    if (ends[1] >= 0) return 0;
    if (ends[0] >= 0) close(ends[0]);
    return -1;
}

static int receive_exactly(int fd, uint8_t *buffer, int length) {
    for (int received = 0; received < length; ) {
        ssize_t got = recv(fd, buffer + received, (size_t)(length - received), 0);
        if (got <= 0) return 0;
        received += (int)got;
    }
    return 1;
}

static int tcp_stream_intact(int seed) {
    int ends[2];
    if (tcp_loopback_pair(ends) < 0) return 0;
    uint8_t piece[INET_PIECE], back[INET_PIECE];
    int intact = 1;
    for (int round = 0; round < INET_ROUNDS && intact; round++) {
        for (int index = 0; index < INET_PIECE; index++) piece[index] = (uint8_t)(seed + round + index);
        intact = send(ends[0], piece, sizeof(piece), 0) == (ssize_t)sizeof(piece) && receive_exactly(ends[1], back, INET_PIECE) &&
                 !memcmp(piece, back, sizeof(piece));
    }
    close(ends[0]);
    close(ends[1]);
    return intact;
}

static int udp_datagrams_intact(int seed) {
    struct sockaddr_in address = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t length = sizeof(address);
    int receiver = socket(AF_INET, SOCK_DGRAM, 0), sender = socket(AF_INET, SOCK_DGRAM, 0), intact = receiver >= 0 && sender >= 0;
    if (intact) intact = bind(receiver, (struct sockaddr *)&address, sizeof(address)) == 0 &&
                         getsockname(receiver, (struct sockaddr *)&address, &length) == 0;
    for (int datagram = 0; datagram < INET_DATAGRAMS && intact; datagram++) {
        int value = seed * INET_DATAGRAMS + datagram, got = -1;
        intact = sendto(sender, &value, sizeof(value), 0, (struct sockaddr *)&address, sizeof(address)) == sizeof(value) &&
                 recv(receiver, &got, sizeof(got), 0) == sizeof(got) && got == value;
    }
    if (receiver >= 0) close(receiver);
    if (sender >= 0) close(sender);
    return intact;
}

static atomic_int inet_failures;

static void *inet_worker(void *argument) {
    int seed = (int)(intptr_t)argument;
    if (!tcp_stream_intact(seed) || !udp_datagrams_intact(seed)) atomic_fetch_add(&inet_failures, 1);
    return NULL;
}

/* A TCP receive blocked under the network lock ends with end of file when the peer closes. */
static int tcp_hangup_wakes_receiver(void) {
    if (tcp_loopback_pair(stream_ends) < 0) return 0;
    ssize_t result = -2;
    pthread_t receiver;
    pthread_create(&receiver, NULL, blocked_receiver, &result);
    usleep(20000);
    close(stream_ends[0]);
    pthread_join(receiver, NULL);
    close(stream_ends[1]);
    return result == 0;
}

/* AF_INET runs under the network stack's own lock: transfers on every CPU at once stay intact. */
static void test_inet_races(void) {
    pthread_t workers[WORKER_COUNT];
    for (int index = 0; index < WORKER_COUNT; index++) pthread_create(&workers[index], NULL, inet_worker, (void *)(intptr_t)index);
    for (int index = 0; index < WORKER_COUNT; index++) pthread_join(workers[index], NULL);
    int hangup = tcp_hangup_wakes_receiver();
    char detail[160];
    snprintf(detail, sizeof(detail), "%d threads: loopback TCP streams and UDP datagrams intact %s, hangup wakes a TCP receiver %s",
             WORKER_COUNT, atomic_load(&inet_failures) ? "no" : "yes", hangup ? "yes" : "no");
    report("INET-RACES", !atomic_load(&inet_failures) && hangup, detail);
}

#define SOCKET_ROUNDS     150
#define SOCKET_NAME       "ocarina-socket-races"
#define SOCKET_FLAP_NAME  "ocarina-socket-flap"

static atomic_int socket_race_failures;
static atomic_int socket_flapping;

/* An abstract AF_UNIX address: a NUL byte, then the name (no socket file). */
static socklen_t abstract_address(struct sockaddr_un *address, const char *name) {
    memset(address, 0, sizeof(*address));
    address->sun_family = AF_UNIX;
    size_t length = strlen(name);
    memcpy(address->sun_path + 1, name, length);
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + length);
}

/* A full accept queue gives EAGAIN, as on Linux for a non-blocking connect; the client tries again. */
static int connect_retrying(int fd, const char *name) {
    struct sockaddr_un address;
    socklen_t length = abstract_address(&address, name);
    int result;
    while ((result = connect(fd, (struct sockaddr *)&address, length)) < 0 && errno == EAGAIN) sched_yield();
    return result;
}

static void *socket_client(void *argument) {
    int seed = (int)(intptr_t)argument;
    for (int round = 0; round < SOCKET_ROUNDS; round++) {
        int value = seed * SOCKET_ROUNDS + round, fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0 || connect_retrying(fd, SOCKET_NAME) < 0 || send(fd, &value, sizeof(value), 0) != sizeof(value))
            atomic_fetch_add(&socket_race_failures, 1);
        if (fd >= 0) close(fd);
        int flap = socket(AF_UNIX, SOCK_STREAM, 0);
        if (flap < 0 || (connect_retrying(flap, SOCKET_FLAP_NAME) < 0 && errno != ECONNREFUSED)) atomic_fetch_add(&socket_race_failures, 1);
        if (flap >= 0) close(flap);
    }
    return NULL;
}

/* A second listener binds, listens and closes again and again while the clients connect to it (refused or queued). */
static void *socket_flapper(void *argument) {
    (void)argument;
    struct sockaddr_un address;
    socklen_t length = abstract_address(&address, SOCKET_FLAP_NAME);
    while (atomic_load(&socket_flapping)) {
        int listener = socket(AF_UNIX, SOCK_STREAM, 0);
        if (listener < 0 || bind(listener, (struct sockaddr *)&address, length) < 0 || listen(listener, 4) < 0)
            atomic_fetch_add(&socket_race_failures, 1);
        sched_yield();
        if (listener >= 0) close(listener);
    }
    return NULL;
}

/* fcntl and ioctl on a shared descriptor table: each thread's close-on-exec flag stays its own. */
static void *descriptor_flag_worker(void *argument) {
    (void)argument;
    while (atomic_load(&socket_flapping)) {
        int fd = dup(0);
        if (fd < 0) continue;
        int set = fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC;
        int cleared = ioctl(fd, FIONCLEX) == 0 && fcntl(fd, F_GETFD) == 0;
        if (!set || !cleared) atomic_fetch_add(&socket_race_failures, 1);
        close(fd);
    }
    return NULL;
}

/* Every connection is accepted once with its value; the accepted end names its peer's address. */
static long long accept_all(int listener, int connections) {
    long long sum = 0;
    for (int accepted = 0; accepted < connections; accepted++) {
        int connection = accept(listener, NULL, NULL), value = -1;
        if (connection < 0) { atomic_fetch_add(&socket_race_failures, 1); continue; }
        struct sockaddr_un own;
        socklen_t length = sizeof(own);
        if (getsockname(connection, (struct sockaddr *)&own, &length) < 0 || own.sun_family != AF_UNIX) atomic_fetch_add(&socket_race_failures, 1);
        if (recv(connection, &value, sizeof(value), MSG_WAITALL) != sizeof(value)) atomic_fetch_add(&socket_race_failures, 1);
        else sum += value;
        close(connection);
    }
    return sum;
}

/* Socket setup calls, fcntl and ioctl without the kernel lock: AF_UNIX listeners lock their state and accept queue. */
static void test_socket_races(void) {
    struct sockaddr_un address;
    socklen_t length = abstract_address(&address, SOCKET_NAME);
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0 || bind(listener, (struct sockaddr *)&address, length) < 0 || listen(listener, 8) < 0) {
        report("SOCKET-RACES", 0, "cannot listen on an abstract AF_UNIX name");
        return;
    }
    atomic_store(&socket_flapping, 1);
    pthread_t clients[WORKER_COUNT - 1], flapper, flags;
    pthread_create(&flapper, NULL, socket_flapper, NULL);
    pthread_create(&flags, NULL, descriptor_flag_worker, NULL);
    for (int index = 0; index < WORKER_COUNT - 1; index++) pthread_create(&clients[index], NULL, socket_client, (void *)(intptr_t)index);
    int connections = (WORKER_COUNT - 1) * SOCKET_ROUNDS;
    long long sum = accept_all(listener, connections), expected = (long long)connections * (connections - 1) / 2;
    for (int index = 0; index < WORKER_COUNT - 1; index++) pthread_join(clients[index], NULL);
    atomic_store(&socket_flapping, 0);
    pthread_join(flapper, NULL);
    pthread_join(flags, NULL);
    close(listener);
    char detail[200];
    snprintf(detail, sizeof(detail), "%d clients: %d connections accepted once with their values %s, a listener closing under connects, "
             "fcntl and ioctl flags: %d failures", WORKER_COUNT - 1, connections, sum == expected ? "yes" : "no",
             atomic_load(&socket_race_failures));
    report("SOCKET-RACES", sum == expected && !atomic_load(&socket_race_failures), detail);
}

#define VFS_ROUNDS        200
#define VFS_PIECE         512
#define VFS_RECORDS       1024
#define VFS_DIRECTORY     "/tmp/vfs-races"
#define VFS_PATH_LENGTH   96
#define VFS_NAME_LENGTH   48        /* a worker directory, so its file paths fit VFS_PATH_LENGTH */

static atomic_int vfs_failures;
static atomic_int vfs_namespace_done;
static const char *vfs_first_failure = "none";
static int vfs_first_errno;

/* Counts a failure and keeps the first one's step and errno for the report. */
static void vfs_fail(const char *step) {
    if (atomic_fetch_add(&vfs_failures, 1) == 0) { vfs_first_failure = step; vfs_first_errno = errno; }
}

/* Write a piece, read it back through the same descriptor, and check both stat calls see its size. */
static const char *vfs_file_round_trip(const char *path, int seed) {
    uint8_t piece[VFS_PIECE], back[VFS_PIECE];
    for (int index = 0; index < VFS_PIECE; index++) piece[index] = (uint8_t)(seed + index);
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0) return "open";
    struct stat by_descriptor, by_path;
    const char *failed = write(fd, piece, sizeof(piece)) != (ssize_t)sizeof(piece) ? "write"
                       : lseek(fd, 0, SEEK_SET) != 0 ? "lseek"
                       : read(fd, back, sizeof(back)) != (ssize_t)sizeof(back) || memcmp(piece, back, sizeof(piece)) ? "read"
                       : fstat(fd, &by_descriptor) != 0 || by_descriptor.st_size != VFS_PIECE ? "fstat"
                       : stat(path, &by_path) != 0 || by_path.st_ino != by_descriptor.st_ino ? "stat" : NULL;
    close(fd);
    return failed;
}

/* Rename into the shared directory, link to the new name, read the link, then remove both. */
static const char *vfs_rename_and_link(const char *path, const char *moved, const char *link) {
    char target[VFS_PATH_LENGTH];
    struct stat gone;
    if (rename(path, moved) < 0) return "rename";
    if (stat(path, &gone) == 0 || errno != ENOENT) return "stat after rename";
    if (access(moved, R_OK | W_OK) < 0) return "access";
    if (symlink(moved, link) < 0) return "symlink";
    ssize_t length = readlink(link, target, sizeof(target) - 1);
    if (length != (ssize_t)strlen(moved) || memcmp(target, moved, (size_t)length)) return "readlink";
    if (unlink(link) < 0) return "unlink link";
    return unlink(moved) < 0 ? "unlink" : NULL;
}

static void *vfs_namespace_worker(void *argument) {
    int seed = (int)(intptr_t)argument;
    char directory[VFS_NAME_LENGTH], path[VFS_PATH_LENGTH], moved[VFS_PATH_LENGTH], link[VFS_PATH_LENGTH];
    snprintf(directory, sizeof(directory), VFS_DIRECTORY "/worker-%d", seed);
    if (mkdir(directory, 0755) < 0) { vfs_fail("mkdir"); return NULL; }
    for (int round = 0; round < VFS_ROUNDS; round++) {
        snprintf(path, sizeof(path), "%s/file-%d", directory, round);
        snprintf(moved, sizeof(moved), VFS_DIRECTORY "/shared/moved-%d-%d", seed, round);
        snprintf(link, sizeof(link), "%s/link-%d", directory, round);
        const char *failed = vfs_file_round_trip(path, seed + round);
        if (!failed) failed = vfs_rename_and_link(path, moved, link);
        if (failed) vfs_fail(failed);
    }
    if (rmdir(directory) < 0) vfs_fail("rmdir");
    atomic_fetch_add(&vfs_namespace_done, 1);
    return NULL;
}

/* chdir flips between two directories; getcwd in the other threads must always name one of them whole. */
static void *vfs_directory_flipper(void *argument) {
    (void)argument;
    for (int round = 0; atomic_load(&vfs_namespace_done) < WORKER_COUNT; round++)
        if (chdir(round & 1 ? VFS_DIRECTORY "/shared" : VFS_DIRECTORY) < 0) { vfs_fail("chdir"); break; }
    return NULL;
}

static void *vfs_directory_reader(void *argument) {
    (void)argument;
    char name[VFS_PATH_LENGTH];
    while (atomic_load(&vfs_namespace_done) < WORKER_COUNT)
        if (!getcwd(name, sizeof(name)) || (strcmp(name, VFS_DIRECTORY) && strcmp(name, VFS_DIRECTORY "/shared"))) { vfs_fail("getcwd"); break; }
    return NULL;
}

static int vfs_record_fd = -1;
static atomic_int vfs_records_seen[VFS_RECORDS];

/* Two threads read 4-byte records through one descriptor: the shared position hands each record out once. */
static void *vfs_record_reader(void *argument) {
    (void)argument;
    uint32_t record;
    while (read(vfs_record_fd, &record, sizeof(record)) == (ssize_t)sizeof(record))
        if (record >= VFS_RECORDS || atomic_fetch_add(&vfs_records_seen[record], 1)) vfs_fail("shared position");
    return NULL;
}

static int vfs_shared_position_intact(void) {
    const char *path = VFS_DIRECTORY "/records";
    vfs_record_fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (vfs_record_fd < 0) return 0;
    for (uint32_t record = 0; record < VFS_RECORDS; record++)
        if (write(vfs_record_fd, &record, sizeof(record)) != (ssize_t)sizeof(record)) return 0;
    lseek(vfs_record_fd, 0, SEEK_SET);
    pthread_t readers[2];
    for (int index = 0; index < 2; index++) pthread_create(&readers[index], NULL, vfs_record_reader, NULL);
    for (int index = 0; index < 2; index++) pthread_join(readers[index], NULL);
    close(vfs_record_fd);
    unlink(path);
    int every = 1;
    for (int record = 0; record < VFS_RECORDS; record++) every &= atomic_load(&vfs_records_seen[record]) == 1;
    return every;
}

/* Path calls and ramfs files run under the VFS lock instead of the kernel lock: the namespace stays consistent. */
static void test_vfs_races(void) {
    char original[VFS_PATH_LENGTH];
    if (!getcwd(original, sizeof(original)) || (mkdir(VFS_DIRECTORY, 0755) < 0 && errno != EEXIST) ||
        (mkdir(VFS_DIRECTORY "/shared", 0755) < 0 && errno != EEXIST) || chdir(VFS_DIRECTORY) < 0) {
        report("VFS-RACES", 0, "cannot create " VFS_DIRECTORY);
        return;
    }
    pthread_t workers[WORKER_COUNT], flipper, reader;
    for (int index = 0; index < WORKER_COUNT; index++) pthread_create(&workers[index], NULL, vfs_namespace_worker, (void *)(intptr_t)index);
    pthread_create(&flipper, NULL, vfs_directory_flipper, NULL);
    pthread_create(&reader, NULL, vfs_directory_reader, NULL);
    for (int index = 0; index < WORKER_COUNT; index++) pthread_join(workers[index], NULL);
    pthread_join(flipper, NULL);
    pthread_join(reader, NULL);
    int namespace_intact = !atomic_load(&vfs_failures);
    int records = vfs_shared_position_intact();
    if (chdir(original) < 0 || rmdir(VFS_DIRECTORY "/shared") < 0 || rmdir(VFS_DIRECTORY) < 0) namespace_intact = 0;
    char detail[256];
    snprintf(detail, sizeof(detail), "%d threads create, rename, link and remove files intact %s (cwd flips meanwhile), "
             "two readers of one descriptor get each record once %s, first failure %s (errno %d)", WORKER_COUNT,
             namespace_intact ? "yes" : "no", records ? "yes" : "no", vfs_first_failure, vfs_first_errno);
    report("VFS-RACES", namespace_intact && records && !atomic_load(&vfs_failures), detail);
}

/* ── File and filesystem calls without the kernel lock: fd lookups, flock, inotify, epoll_ctl and timerfd have their own locks ── */

#define FILE_CALL_DIRECTORY          "/tmp/file-call-races"
#define FILE_CALL_ROUNDS             150
#define FILE_CALL_LISTED             64        /* entries two threads list through one directory descriptor */
#define FILE_CALL_PATH_LENGTH        96
#define DIRECTORY_BUFFER_BYTES       256       /* a few records per getdents64 call, so one listing takes many calls */
#define FLOCK_ROUNDS                 300
#define FLOCK_EXCLUSIVE_EVERY        3         /* every third lock a thread takes is exclusive */
#define INOTIFY_ROUNDS               200
#define INOTIFY_BUFFER_BYTES         4096
#define INOTIFY_NAMES                8
#define EPOLL_CONTROL_ROUNDS         300
#define EPOLL_WAIT_EVENTS            8
#define FILE_CALL_WAIT_MILLISECONDS  10
#define TIMERFD_ROUNDS               300
#define TIMERFD_INTERVAL_NANOSECONDS 1000000L

static atomic_int file_call_failures;
static atomic_int file_call_workers_done;
static const char *file_call_first_failure = "none";
static int file_call_first_errno;

static void file_call_fail(const char *step) {
    if (atomic_fetch_add(&file_call_failures, 1) == 0) { file_call_first_failure = step; file_call_first_errno = errno; }
}

/* struct linux_dirent64 of the getdents64 ABI. */
typedef struct directory_record {
    uint64_t       inode;
    int64_t        offset;
    unsigned short length;
    unsigned char  type;
    char           name[];
} directory_record_t;

/* One worker round on the shared tree: every change is checked by a second call. */
static const char *tree_file_round(const char *file, int size) {
    int fd = open(file, O_CREAT | O_RDWR, 0644);
    if (fd < 0) return "open";
    struct stat status;
    const char *failed = ftruncate(fd, size) < 0 ? "ftruncate"
                       : fchmod(fd, 0600) < 0 || fchown(fd, getuid(), getgid()) < 0 ? "fchmod"
                       : fstat(fd, &status) < 0 || status.st_size != size || (status.st_mode & 0777) != 0600 ? "fstat after ftruncate"
                       : truncate(file, 0) < 0 || stat(file, &status) < 0 || status.st_size != 0 ? "truncate"
                       : utimensat(AT_FDCWD, file, NULL, 0) < 0 || fsync(fd) < 0 ? "utimensat" : NULL;
    close(fd);
    return failed;
}

static const char *tree_round(int seed, int round) {
    char directory[FILE_CALL_PATH_LENGTH], moved[FILE_CALL_PATH_LENGTH], file[FILE_CALL_PATH_LENGTH + sizeof("/f")];
    snprintf(directory, sizeof(directory), FILE_CALL_DIRECTORY "/tree/d-%d-%d", seed, round);
    snprintf(moved, sizeof(moved), FILE_CALL_DIRECTORY "/tree/m-%d-%d", seed, round);
    snprintf(file, sizeof(file), "%s/f", moved);
    if (mkdir(directory, 0755) < 0) return "mkdir";
    if (rename(directory, moved) < 0) return "rename";
    const char *failed = tree_file_round(file, round + 1);
    if (failed) return failed;
    if (unlink(file) < 0) return "unlink";
    return rmdir(moved) < 0 ? "rmdir" : NULL;
}

static void *tree_worker(void *argument) {
    int seed = (int)(intptr_t)argument;
    for (int round = 0; round < FILE_CALL_ROUNDS; round++) {
        const char *failed = tree_round(seed, round);
        if (failed) { file_call_fail(failed); break; }
    }
    atomic_fetch_add(&file_call_workers_done, 1);
    return NULL;
}

/* Every record of a listing of the changing tree is whole and names an entry the workers make. */
static int records_well_formed(const char *buffer, long length) {
    for (long offset = 0; offset < length; ) {
        const directory_record_t *record = (const directory_record_t *)(buffer + offset);
        if (record->length <= sizeof(directory_record_t) || offset + record->length > length) return 0;
        const char *name = record->name;
        if (strcmp(name, ".") && strcmp(name, "..") && strncmp(name, "d-", 2) && strncmp(name, "m-", 2)) return 0;
        offset += record->length;
    }
    return 1;
}

static void *tree_lister(void *argument) {
    (void)argument;
    char buffer[DIRECTORY_BUFFER_BYTES] __attribute__((aligned(8)));
    while (atomic_load(&file_call_workers_done) < WORKER_COUNT) {
        int fd = open(FILE_CALL_DIRECTORY "/tree", O_RDONLY | O_DIRECTORY);
        if (fd < 0) { file_call_fail("open tree"); return NULL; }
        long length;
        while ((length = syscall(SYS_getdents64, fd, buffer, sizeof(buffer))) > 0 && records_well_formed(buffer, length)) {}
        if (length != 0) file_call_fail("getdents64 record");
        close(fd);
    }
    return NULL;
}

/* fchdir flips between two directories while the tree changes; getcwd names the one just entered. */
static void *directory_flipper(void *argument) {
    (void)argument;
    static const char *const names[2] = { FILE_CALL_DIRECTORY, FILE_CALL_DIRECTORY "/tree" };
    int directories[2] = { open(names[0], O_RDONLY | O_DIRECTORY), open(names[1], O_RDONLY | O_DIRECTORY) };
    char name[FILE_CALL_PATH_LENGTH];
    if (directories[0] < 0 || directories[1] < 0) file_call_fail("open directories");
    for (int round = 0; directories[0] >= 0 && directories[1] >= 0 && atomic_load(&file_call_workers_done) < WORKER_COUNT; round++)
        if (fchdir(directories[round & 1]) < 0 || !getcwd(name, sizeof(name)) || strcmp(name, names[round & 1])) { file_call_fail("fchdir"); break; }
    for (int index = 0; index < 2; index++) if (directories[index] >= 0) close(directories[index]);
    return NULL;
}

static int listed_fd = -1;
static atomic_int listed_seen[FILE_CALL_LISTED];

static void *listing_reader(void *argument) {
    (void)argument;
    char buffer[DIRECTORY_BUFFER_BYTES] __attribute__((aligned(8)));
    long length;
    while ((length = syscall(SYS_getdents64, listed_fd, buffer, sizeof(buffer))) > 0)
        for (long offset = 0; offset < length; ) {
            const directory_record_t *record = (const directory_record_t *)(buffer + offset);
            int index;
            if (sscanf(record->name, "e-%d", &index) == 1 && index >= 0 && index < FILE_CALL_LISTED) atomic_fetch_add(&listed_seen[index], 1);
            offset += record->length;
        }
    return NULL;
}

static void listed_path(char *path, int index) { snprintf(path, FILE_CALL_PATH_LENGTH, FILE_CALL_DIRECTORY "/listed/e-%d", index); }

/* Two threads list one directory through one descriptor: the position lock hands each entry out once. */
static int shared_listing_intact(void) {
    char path[FILE_CALL_PATH_LENGTH];
    if (mkdir(FILE_CALL_DIRECTORY "/listed", 0755) < 0) return 0;
    for (int index = 0; index < FILE_CALL_LISTED; index++) {
        listed_path(path, index);
        int fd = open(path, O_CREAT | O_WRONLY, 0644);
        if (fd < 0) return 0;
        close(fd);
    }
    listed_fd = open(FILE_CALL_DIRECTORY "/listed", O_RDONLY | O_DIRECTORY);
    pthread_t readers[2];
    for (int index = 0; index < 2; index++) pthread_create(&readers[index], NULL, listing_reader, NULL);
    for (int index = 0; index < 2; index++) pthread_join(readers[index], NULL);
    close(listed_fd);
    int every = 1;
    for (int index = 0; index < FILE_CALL_LISTED; index++) {
        every &= atomic_load(&listed_seen[index]) == 1;
        listed_path(path, index);
        unlink(path);
    }
    return rmdir(FILE_CALL_DIRECTORY "/listed") == 0 && every;
}

static int namespace_calls_intact(void) {
    if (mkdir(FILE_CALL_DIRECTORY "/tree", 0755) < 0) return 0;
    pthread_t workers[WORKER_COUNT], lister, flipper;
    for (int index = 0; index < WORKER_COUNT; index++) pthread_create(&workers[index], NULL, tree_worker, (void *)(intptr_t)index);
    pthread_create(&lister, NULL, tree_lister, NULL);
    pthread_create(&flipper, NULL, directory_flipper, NULL);
    for (int index = 0; index < WORKER_COUNT; index++) pthread_join(workers[index], NULL);
    pthread_join(lister, NULL);
    pthread_join(flipper, NULL);
    return rmdir(FILE_CALL_DIRECTORY "/tree") == 0 && !atomic_load(&file_call_failures);
}

static atomic_int flock_exclusive_holders, flock_shared_holders, flock_overlaps;

/* Each thread opens the file itself, so its flock locks conflict with the other threads' (one open file description each). */
static void *flock_worker(void *argument) {
    int seed = (int)(intptr_t)argument;
    int fd = open(FILE_CALL_DIRECTORY "/lock", O_RDWR);
    if (fd < 0) { file_call_fail("open lock file"); return NULL; }
    for (int round = 0; round < FLOCK_ROUNDS; round++) {
        int exclusive = (round + seed) % FLOCK_EXCLUSIVE_EVERY == 0;
        if (flock(fd, exclusive ? LOCK_EX : LOCK_SH) < 0) { file_call_fail("flock"); break; }
        atomic_int *holders = exclusive ? &flock_exclusive_holders : &flock_shared_holders;
        int others = atomic_fetch_add(holders, 1);
        if (exclusive ? others || atomic_load(&flock_shared_holders) : atomic_load(&flock_exclusive_holders) != 0) atomic_fetch_add(&flock_overlaps, 1);
        sched_yield();
        atomic_fetch_sub(holders, 1);
        if (flock(fd, LOCK_UN) < 0) { file_call_fail("flock unlock"); break; }
    }
    close(fd);
    return NULL;
}

static int flock_exclusive(void) {
    int fd = open(FILE_CALL_DIRECTORY "/lock", O_CREAT | O_RDWR, 0644);
    if (fd < 0) return 0;
    close(fd);
    pthread_t workers[WORKER_COUNT];
    for (int index = 0; index < WORKER_COUNT; index++) pthread_create(&workers[index], NULL, flock_worker, (void *)(intptr_t)index);
    for (int index = 0; index < WORKER_COUNT; index++) pthread_join(workers[index], NULL);
    return unlink(FILE_CALL_DIRECTORY "/lock") == 0 && !atomic_load(&flock_overlaps);
}

static int inotify_fd = -1;
static atomic_int inotify_done;

static void *inotify_watcher(void *argument) {
    (void)argument;
    for (int round = 0; round < INOTIFY_ROUNDS; round++) {
        int watch = inotify_add_watch(inotify_fd, FILE_CALL_DIRECTORY "/watched", IN_CREATE | IN_DELETE | IN_MODIFY);
        if (watch < 0) { file_call_fail("inotify_add_watch"); break; }
        if (inotify_rm_watch(inotify_fd, watch) < 0) { file_call_fail("inotify_rm_watch"); break; }
    }
    atomic_store(&inotify_done, 1);
    return NULL;
}

static void *inotify_changer(void *argument) {
    (void)argument;
    char path[FILE_CALL_PATH_LENGTH];
    for (int round = 0; !atomic_load(&inotify_done); round++) {
        snprintf(path, sizeof(path), FILE_CALL_DIRECTORY "/watched/c-%d", round % INOTIFY_NAMES);
        int fd = open(path, O_CREAT | O_WRONLY, 0644);
        int written = fd >= 0 && write(fd, "x", 1) == 1;
        if (fd >= 0) close(fd);
        if (!written || unlink(path) < 0) { file_call_fail("watched file"); break; }
    }
    return NULL;
}

/* Reads events while watches come and go: each one is a whole struct inotify_event with a padded name. */
static void *inotify_reader(void *argument) {
    (void)argument;
    char buffer[INOTIFY_BUFFER_BYTES] __attribute__((aligned(8)));
    struct pollfd ready = { .fd = inotify_fd, .events = POLLIN };
    while (!atomic_load(&inotify_done)) {
        if (poll(&ready, 1, FILE_CALL_WAIT_MILLISECONDS) <= 0) continue;
        ssize_t length = read(inotify_fd, buffer, sizeof(buffer));
        if (length < 0 && errno == EAGAIN) continue;
        if (length <= 0) { file_call_fail("inotify read"); break; }
        for (ssize_t offset = 0; offset < length; ) {
            const struct inotify_event *event = (const struct inotify_event *)(buffer + offset);
            if (event->len % sizeof(struct inotify_event) || offset + (ssize_t)(sizeof(*event) + event->len) > length) { file_call_fail("inotify event"); return NULL; }
            offset += (ssize_t)(sizeof(*event) + event->len);
        }
    }
    return NULL;
}

static int inotify_watches_intact(void) {
    int failures = atomic_load(&file_call_failures);
    inotify_fd = inotify_init1(IN_NONBLOCK);
    if (inotify_fd < 0 || mkdir(FILE_CALL_DIRECTORY "/watched", 0755) < 0) return 0;
    pthread_t threads[3];
    pthread_create(&threads[0], NULL, inotify_watcher, NULL);
    pthread_create(&threads[1], NULL, inotify_changer, NULL);
    pthread_create(&threads[2], NULL, inotify_reader, NULL);
    for (int index = 0; index < 3; index++) pthread_join(threads[index], NULL);
    close(inotify_fd);
    return rmdir(FILE_CALL_DIRECTORY "/watched") == 0 && atomic_load(&file_call_failures) == failures;
}

static int epoll_shared_fd = -1;
static atomic_int epoll_control_done;

/* Adds an eventfd, makes it ready, then removes it by EPOLL_CTL_DEL or by close while other threads wait. */
static void *epoll_control_worker(void *argument) {
    uint32_t seed = (uint32_t)(intptr_t)argument;
    uint64_t one = 1;
    for (int round = 0; round < EPOLL_CONTROL_ROUNDS; round++) {
        int event_fd = eventfd(0, EFD_NONBLOCK);
        struct epoll_event event = { .events = EPOLLIN, .data.u32 = seed };
        const char *failed = event_fd < 0 || epoll_ctl(epoll_shared_fd, EPOLL_CTL_ADD, event_fd, &event) < 0 ? "epoll_ctl add"
                           : write(event_fd, &one, sizeof(one)) != (ssize_t)sizeof(one) ? "eventfd write"
                           : (round & 1) && epoll_ctl(epoll_shared_fd, EPOLL_CTL_DEL, event_fd, NULL) < 0 ? "epoll_ctl del" : NULL;
        if (event_fd >= 0) close(event_fd);
        if (failed) { file_call_fail(failed); break; }
    }
    return NULL;
}

/* An epoll file nested in the shared one: the reverse add would close a loop and must fail with ELOOP. */
static void *epoll_nesting_worker(void *argument) {
    (void)argument;
    for (int round = 0; round < EPOLL_CONTROL_ROUNDS; round++) {
        int inner = epoll_create1(0);
        struct epoll_event event = { .events = EPOLLIN, .data.u32 = 0 };
        const char *failed = inner < 0 || epoll_ctl(epoll_shared_fd, EPOLL_CTL_ADD, inner, &event) < 0 ? "nested epoll_ctl add"
                           : epoll_ctl(inner, EPOLL_CTL_ADD, epoll_shared_fd, &event) == 0 || errno != ELOOP ? "epoll loop"
                           : epoll_ctl(epoll_shared_fd, EPOLL_CTL_DEL, inner, NULL) < 0 ? "nested epoll_ctl del" : NULL;
        if (inner >= 0) close(inner);
        if (failed) { file_call_fail(failed); break; }
    }
    return NULL;
}

static void *epoll_waiter(void *argument) {
    (void)argument;
    struct epoll_event events[EPOLL_WAIT_EVENTS];
    while (!atomic_load(&epoll_control_done)) {
        int ready = epoll_wait(epoll_shared_fd, events, EPOLL_WAIT_EVENTS, FILE_CALL_WAIT_MILLISECONDS);
        if (ready < 0 && errno != EINTR) { file_call_fail("epoll_wait"); break; }
        for (int index = 0; index < ready; index++) if (events[index].data.u32 >= WORKER_COUNT) file_call_fail("epoll data");
    }
    return NULL;
}

static int epoll_control_intact(void) {
    int failures = atomic_load(&file_call_failures);
    epoll_shared_fd = epoll_create1(0);
    if (epoll_shared_fd < 0) return 0;
    pthread_t workers[2], nesting, waiters[2];
    for (int index = 0; index < 2; index++) pthread_create(&workers[index], NULL, epoll_control_worker, (void *)(intptr_t)index);
    pthread_create(&nesting, NULL, epoll_nesting_worker, NULL);
    for (int index = 0; index < 2; index++) pthread_create(&waiters[index], NULL, epoll_waiter, NULL);
    for (int index = 0; index < 2; index++) pthread_join(workers[index], NULL);
    pthread_join(nesting, NULL);
    atomic_store(&epoll_control_done, 1);
    for (int index = 0; index < 2; index++) pthread_join(waiters[index], NULL);
    struct epoll_event event;
    int empty = epoll_wait(epoll_shared_fd, &event, 1, 0) == 0;   /* every interest went with its close or EPOLL_CTL_DEL */
    close(epoll_shared_fd);
    return empty && atomic_load(&file_call_failures) == failures;
}

static int timer_fd = -1;
static atomic_int timer_done;

/* Two threads re-arm one periodic timerfd at once while a third reads its expirations. */
static void *timer_setter(void *argument) {
    (void)argument;
    struct itimerspec value = { .it_interval = { 0, TIMERFD_INTERVAL_NANOSECONDS }, .it_value = { 0, TIMERFD_INTERVAL_NANOSECONDS } };
    struct itimerspec old_value;
    for (int round = 0; round < TIMERFD_ROUNDS; round++)
        if (timerfd_settime(timer_fd, 0, &value, &old_value) < 0) { file_call_fail("timerfd_settime"); break; }
    return NULL;
}

static void *timer_reader(void *argument) {
    (void)argument;
    struct pollfd ready = { .fd = timer_fd, .events = POLLIN };
    uint64_t expirations;
    while (!atomic_load(&timer_done))
        if (poll(&ready, 1, FILE_CALL_WAIT_MILLISECONDS) > 0 && read(timer_fd, &expirations, sizeof(expirations)) < 0 && errno != EAGAIN) {
            file_call_fail("timerfd read");
            break;
        }
    return NULL;
}

static int timer_settings_intact(void) {
    int failures = atomic_load(&file_call_failures);
    timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    if (timer_fd < 0) return 0;
    pthread_t setters[2], reader;
    pthread_create(&reader, NULL, timer_reader, NULL);
    for (int index = 0; index < 2; index++) pthread_create(&setters[index], NULL, timer_setter, NULL);
    for (int index = 0; index < 2; index++) pthread_join(setters[index], NULL);
    atomic_store(&timer_done, 1);
    pthread_join(reader, NULL);
    struct itimerspec disarm = { 0 }, current;
    int disarmed = timerfd_settime(timer_fd, 0, &disarm, NULL) == 0 && timerfd_gettime(timer_fd, &current) == 0 &&
                   !current.it_value.tv_sec && !current.it_value.tv_nsec;
    close(timer_fd);
    return disarmed && atomic_load(&file_call_failures) == failures;
}

/* The descriptor and path calls of KLOCK-1's file stage run without the kernel lock: their own locks keep them consistent. */
static void test_file_call_races(void) {
    char original[FILE_CALL_PATH_LENGTH];
    if (!getcwd(original, sizeof(original)) || (mkdir(FILE_CALL_DIRECTORY, 0755) < 0 && errno != EEXIST)) {
        report("FILE-CALL-RACES", 0, "cannot create " FILE_CALL_DIRECTORY);
        return;
    }
    int names = namespace_calls_intact(), listing = shared_listing_intact(), locks = flock_exclusive();
    int watches = inotify_watches_intact(), epoll = epoll_control_intact(), timers = timer_settings_intact();
    if (chdir(original) < 0 || rmdir(FILE_CALL_DIRECTORY) < 0) names = 0;
    char detail[400];
    snprintf(detail, sizeof(detail), "%d threads mkdir, rename, ftruncate, fchmod, truncate and rmdir while getdents64 lists and fchdir flips %s, "
             "two readers of one directory descriptor get each entry once %s, flock never overlaps %s, inotify watches race changes %s, "
             "epoll_ctl races epoll_wait and close %s, timerfd_settime from 2 threads %s, first failure %s (errno %d)",
             WORKER_COUNT, names ? "ok" : "wrong", listing ? "yes" : "no", locks ? "yes" : "no", watches ? "ok" : "wrong",
             epoll ? "ok" : "wrong", timers ? "ok" : "wrong", file_call_first_failure, file_call_first_errno);
    report("FILE-CALL-RACES", names && listing && locks && watches && epoll && timers, detail);
}

/* ── mmap, mprotect, mremap, madvise and munmap run without the kernel lock: each space has its own lock ── */

#define MEMORY_ROUNDS       200
#define MEMORY_PAGES        16
#define MEMORY_SEAL_ROUNDS  2000
#define MAPS_CAPACITY       16384

static atomic_int memory_failures;
static atomic_int memory_workers_done;
static const char *memory_first_failure = "none";
static int memory_first_errno;

static void memory_fail(const char *step) {
    if (atomic_fetch_add(&memory_failures, 1) == 0) { memory_first_failure = step; memory_first_errno = errno; }
}

static int pages_hold(const uint8_t *pages, size_t length, uint8_t seed) {
    for (size_t index = 0; index < length; index += 64)
        if (pages[index] != (uint8_t)(seed + index / 64)) return 0;
    return 1;
}

static int pages_zero(const uint8_t *pages, size_t length) {
    for (size_t index = 0; index < length; index += 64)
        if (pages[index]) return 0;
    return 1;
}

/* One round: fill, make read-only, grow with mremap (the data moves along), drop with madvise, unmap. */
static const char *memory_round_trip(uint8_t seed) {
    size_t length = MEMORY_PAGES * PAGE_BYTES;
    uint8_t *pages = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED) return "mmap";
    for (size_t index = 0; index < length; index += 64) pages[index] = (uint8_t)(seed + index / 64);
    if (mprotect(pages, length, PROT_READ) < 0) return "mprotect";
    if (!pages_hold(pages, length, seed)) return "data after mprotect";
    uint8_t *grown = mremap(pages, length, 2 * length, MREMAP_MAYMOVE);
    if (grown == MAP_FAILED) return "mremap";
    if (!pages_hold(grown, length, seed)) return "data after mremap";
    if (madvise(grown, 2 * length, MADV_DONTNEED) < 0) return "madvise";
    if (!pages_zero(grown, 2 * length)) return "zeros after madvise";
    return munmap(grown, 2 * length) < 0 ? "munmap" : NULL;
}

static void *memory_worker(void *argument) {
    int seed = (int)(intptr_t)argument;
    for (int round = 0; round < MEMORY_ROUNDS; round++) {
        const char *failed = memory_round_trip((uint8_t)(seed * MEMORY_ROUNDS + round));
        if (failed) { memory_fail(failed); break; }
    }
    atomic_fetch_add(&memory_workers_done, 1);
    return NULL;
}

/* /proc/self/maps walks the regions while the workers change them. */
static void *memory_maps_reader(void *argument) {
    (void)argument;
    static char text[MAPS_CAPACITY];
    while (atomic_load(&memory_workers_done) < WORKER_COUNT) {
        int fd = open("/proc/self/maps", O_RDONLY);
        if (fd < 0) { memory_fail("open maps"); break; }
        ssize_t length = read(fd, text, sizeof(text));
        close(fd);
        if (length <= 0 || !memchr(text, '\n', (size_t)length)) { memory_fail("read maps"); break; }
    }
    return NULL;
}

static int memory_seal_fd = -1;
static atomic_int memory_sealed;

/* A writable shared mapping and F_SEAL_WRITE never exist together (Linux mapping_map_writable). */
static void *memory_seal_mapper(void *argument) {
    (void)argument;
    for (int round = 0; round < MEMORY_SEAL_ROUNDS && !atomic_load(&memory_sealed); round++) {
        void *page = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, memory_seal_fd, 0);
        if (page == MAP_FAILED) {
            if (errno != EPERM) memory_fail("shared mmap");
            continue;
        }
        if (fcntl(memory_seal_fd, F_GET_SEALS) & F_SEAL_WRITE) memory_fail("seal next to a writable mapping");
        munmap(page, PAGE_BYTES);
    }
    return NULL;
}

static void *memory_sealer(void *argument) {
    (void)argument;
    for (int round = 0; round < MEMORY_SEAL_ROUNDS; round++) {
        if (fcntl(memory_seal_fd, F_ADD_SEALS, F_SEAL_WRITE) == 0) { atomic_store(&memory_sealed, 1); break; }
        if (errno != EBUSY) { memory_fail("add seal"); break; }
    }
    return NULL;
}

static int memory_seal_race_intact(void) {
    memory_seal_fd = memfd_create("seal-race", MFD_ALLOW_SEALING);
    if (memory_seal_fd < 0 || ftruncate(memory_seal_fd, PAGE_BYTES) < 0) return 0;
    pthread_t mapper, sealer;
    pthread_create(&mapper, NULL, memory_seal_mapper, NULL);
    pthread_create(&sealer, NULL, memory_sealer, NULL);
    pthread_join(mapper, NULL);
    pthread_join(sealer, NULL);
    int refused = !atomic_load(&memory_sealed) ||
                  mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, memory_seal_fd, 0) == MAP_FAILED;
    close(memory_seal_fd);
    return refused;
}

static void test_memory_races(void) {
    pthread_t workers[WORKER_COUNT], reader;
    for (int index = 0; index < WORKER_COUNT; index++) pthread_create(&workers[index], NULL, memory_worker, (void *)(intptr_t)index);
    pthread_create(&reader, NULL, memory_maps_reader, NULL);
    for (int index = 0; index < WORKER_COUNT; index++) pthread_join(workers[index], NULL);
    pthread_join(reader, NULL);
    int mappings_intact = !atomic_load(&memory_failures);
    int seals = memory_seal_race_intact();
    char detail[256];
    snprintf(detail, sizeof(detail), "%d threads mmap, mprotect, mremap, madvise and munmap with their data intact %s "
             "(/proc/self/maps read meanwhile), F_SEAL_WRITE never next to a writable mapping %s, first failure %s (errno %d)",
             WORKER_COUNT, mappings_intact ? "yes" : "no", seals ? "yes" : "no", memory_first_failure, memory_first_errno);
    report("MEMORY-RACES", mappings_intact && seals && !atomic_load(&memory_failures), detail);
}

/* ── kill, tgkill, sigqueue and sigaction run without the kernel lock: the process lock covers signal state ── */

#define SIGNAL_ROUNDS            2000
#define STOP_CONTINUE_CHILDREN   40
#define STOP_CONTINUE_REPORTS    4    /* stopped, continued, killed, and one spare */
#define AUTOREAP_CHILDREN        32
#define SIGNAL_DRAIN_STEPS       500
#define SIGNAL_DRAIN_NANOSECONDS 2000000L

static atomic_long signals_sent;
static atomic_long signals_handled;
static atomic_long signal_send_failures;
static atomic_int  signal_senders_done;
static atomic_int  signal_receiver_ready;
static pid_t       signal_receiver_tid;

static void count_signal(int signal) { (void)signal; atomic_fetch_add(&signals_handled, 1); }
static void ignore_quietly(int signal) { (void)signal; }

static void signal_set_change(int how) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGRTMIN);
    sigaddset(&set, SIGUSR2);
    pthread_sigmask(how, &set, NULL);
}

/* The only thread that takes the test signals; it runs until every queued one has reached its handler or time is up. */
static void *signal_receiver_run(void *argument) {
    (void)argument;
    signal_receiver_tid = (pid_t)syscall(SYS_gettid);
    signal_set_change(SIG_UNBLOCK);
    atomic_store(&signal_receiver_ready, 1);
    while (atomic_load(&signal_senders_done) < WORKER_COUNT) sleep_nanoseconds(SIGNAL_DRAIN_NANOSECONDS);
    for (int step = 0; step < SIGNAL_DRAIN_STEPS && atomic_load(&signals_handled) < atomic_load(&signals_sent); step++)
        sleep_nanoseconds(SIGNAL_DRAIN_NANOSECONDS);
    signal_set_change(SIG_BLOCK);
    return NULL;
}

/* Real-time signals queue every instance, so each one sent must be handled once; a full queue is retried. */
static int realtime_signal_send(int index, int round) {
    if (index % 2) return (int)syscall(SYS_tgkill, getpid(), signal_receiver_tid, SIGRTMIN);
    union sigval value = { .sival_int = round };
    return sigqueue(getpid(), SIGRTMIN, value);
}

static void *signal_sender_run(void *argument) {
    int index = (int)(intptr_t)argument;
    for (int round = 0; round < SIGNAL_ROUNDS; round++) {
        int result;
        while ((result = realtime_signal_send(index, round)) < 0 && errno == EAGAIN) sched_yield();
        atomic_fetch_add(result < 0 ? &signal_send_failures : &signals_sent, 1);
        kill(getpid(), SIGUSR2);
    }
    atomic_fetch_add(&signal_senders_done, 1);
    return NULL;
}

/* SIGUSR2 flips between ignored and handled, never the default action, which would end the test. */
static void *signal_action_toggler(void *argument) {
    (void)argument;
    struct sigaction handled = { .sa_handler = ignore_quietly }, ignored = { .sa_handler = SIG_IGN };
    for (int round = 0; atomic_load(&signal_senders_done) < WORKER_COUNT; round++)
        sigaction(SIGUSR2, round % 2 ? &handled : &ignored, NULL);
    sigaction(SIGUSR2, &ignored, NULL);
    return NULL;
}

static void *child_signaller(void *argument) {
    pid_t child = (pid_t)(intptr_t)argument;
    kill(child, SIGSTOP);
    kill(child, SIGCONT);
    kill(child, SIGKILL);
    return NULL;
}

/* Another thread stops, continues and kills the child while this one collects each change with waitpid. */
static int stop_continue_child_reaped(void) {
    pid_t child = fork();
    if (child == 0) for (;;) pause();
    if (child < 0) return 0;
    pthread_t signaller;
    pthread_create(&signaller, NULL, child_signaller, (void *)(intptr_t)child);
    int status = 0, reaped = 0;
    for (int report_index = 0; report_index < STOP_CONTINUE_REPORTS && !reaped; report_index++) {
        if (waitpid(child, &status, WUNTRACED | WCONTINUED) != child) break;
        reaped = WIFSIGNALED(status) || WIFEXITED(status);
    }
    pthread_join(signaller, NULL);
    return reaped && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
}

/* With SIGCHLD ignored, exited children are reaped at once and wait fails with ECHILD once none is left (POSIX). */
static int autoreap_intact(void) {
    pid_t parent = fork();
    if (parent == 0) {
        signal(SIGCHLD, SIG_IGN);
        for (int index = 0; index < AUTOREAP_CHILDREN; index++) if (fork() == 0) _exit(0);
        _exit(wait(NULL) == -1 && errno == ECHILD ? 0 : 1);
    }
    int status;
    return parent > 0 && waitpid(parent, &status, 0) == parent && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void test_signal_races(void) {
    struct sigaction counted = { .sa_handler = count_signal }, ignored = { .sa_handler = SIG_IGN };
    sigaction(SIGRTMIN, &counted, NULL);
    sigaction(SIGUSR2, &ignored, NULL);
    signal_set_change(SIG_BLOCK);
    pthread_t receiver, toggler, senders[WORKER_COUNT];
    pthread_create(&receiver, NULL, signal_receiver_run, NULL);
    while (!atomic_load(&signal_receiver_ready)) sched_yield();
    pthread_create(&toggler, NULL, signal_action_toggler, NULL);
    for (int index = 0; index < WORKER_COUNT; index++) pthread_create(&senders[index], NULL, signal_sender_run, (void *)(intptr_t)index);
    for (int index = 0; index < WORKER_COUNT; index++) pthread_join(senders[index], NULL);
    pthread_join(toggler, NULL);
    pthread_join(receiver, NULL);
    int stops_reaped = 0;
    for (int child = 0; child < STOP_CONTINUE_CHILDREN; child++) stops_reaped += stop_continue_child_reaped();
    int autoreaped = autoreap_intact();
    long sent = atomic_load(&signals_sent), handled = atomic_load(&signals_handled);
    char detail[320];
    snprintf(detail, sizeof(detail), "%d threads sent %ld real-time signals with tgkill and sigqueue, %ld handled, while sigaction "
             "flipped SIGUSR2; %d of %d children stopped, continued and killed from another thread were reaped; "
             "SIGCHLD ignored reaps %s", WORKER_COUNT, sent, handled, stops_reaped, STOP_CONTINUE_CHILDREN, autoreaped ? "yes" : "no");
    report("SIGNAL-RACES", sent == handled && stops_reaped == STOP_CONTINUE_CHILDREN && autoreaped && !atomic_load(&signal_send_failures), detail);
}

/* ── uname, sethostname and setns run without the kernel lock: the process lock covers namespace pointers and names ── */

#define UTS_ROUNDS 5000

static atomic_int uts_writer_done;
static atomic_int uts_torn_reads;

/* Every name a reader sees is one of the two the writer sets, never a mix of both. */
static void *uts_reader(void *argument) {
    (void)argument;
    while (!atomic_load(&uts_writer_done)) {
        struct utsname names;
        if (uname(&names) < 0 || (strcmp(names.nodename, "ocarina-first") && strcmp(names.nodename, "ocarina-second-name")))
            atomic_fetch_add(&uts_torn_reads, 1);
    }
    return NULL;
}

static void *uts_writer(void *argument) {
    (void)argument;
    for (int round = 0; round < UTS_ROUNDS; round++) {
        const char *name = round % 2 ? "ocarina-second-name" : "ocarina-first";
        if (sethostname(name, strlen(name)) < 0) atomic_fetch_add(&uts_torn_reads, 1);
    }
    atomic_store(&uts_writer_done, 1);
    return NULL;
}

/* The test process gets its own UTS namespace first, so the system's host name stays as it was. */
static void test_uts_races(void) {
    if (unshare(CLONE_NEWUTS) < 0 || sethostname("ocarina-first", strlen("ocarina-first")) < 0) {
        report("UTS-RACES", errno == EPERM, "no CAP_SYS_ADMIN: skipped");
        return;
    }
    pthread_t readers[WORKER_COUNT - 1], writer;
    for (int index = 0; index < WORKER_COUNT - 1; index++) pthread_create(&readers[index], NULL, uts_reader, NULL);
    pthread_create(&writer, NULL, uts_writer, NULL);
    pthread_join(writer, NULL);
    for (int index = 0; index < WORKER_COUNT - 1; index++) pthread_join(readers[index], NULL);
    char detail[160];
    snprintf(detail, sizeof(detail), "%d threads read uname while one sets the host name %d times in its own UTS namespace, "
             "%d torn or failed", WORKER_COUNT - 1, UTS_ROUNDS, atomic_load(&uts_torn_reads));
    report("UTS-RACES", !atomic_load(&uts_torn_reads), detail);
}

/* ── clone(CLONE_THREAD) and thread exit run without the kernel lock: the cgroup lock covers membership and task counts ── */

#define CGROUP_RACE_ROOT        "/sys/fs/cgroup"
#define CGROUP_RACE_FIRST       CGROUP_RACE_ROOT "/ocarina-race-first"
#define CGROUP_RACE_SECOND      CGROUP_RACE_ROOT "/ocarina-race-second"
#define CGROUP_RACE_SPAWNS      300
#define CGROUP_RACE_MOVES       1000

static atomic_int cgroup_race_done;
static atomic_int cgroup_race_failures;

static void *cgroup_race_idle(void *argument) { return argument; }

/* Threads start and end while the process moves, so every clone and exit charges whichever cgroup holds it then. */
static void *cgroup_race_spawner(void *argument) {
    (void)argument;
    for (int round = 0; round < CGROUP_RACE_SPAWNS; round++) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, cgroup_race_idle, NULL) != 0) { atomic_fetch_add(&cgroup_race_failures, 1); continue; }
        pthread_join(thread, NULL);
    }
    return NULL;
}

static void *cgroup_race_mover(void *argument) {
    char pid[16];
    snprintf(pid, sizeof(pid), "%d", (int)getpid());
    for (int round = 0; round < CGROUP_RACE_MOVES && !atomic_load(&cgroup_race_done); round++)
        if (!write_text(round % 2 ? CGROUP_RACE_SECOND "/cgroup.procs" : CGROUP_RACE_FIRST "/cgroup.procs", pid))
            atomic_fetch_add(&cgroup_race_failures, 1);
    return argument;
}

static void *cgroup_race_reader(void *argument) {
    char text[4096];
    while (!atomic_load(&cgroup_race_done)) {
        read_text(CGROUP_RACE_FIRST "/cgroup.threads", text, sizeof(text));
        read_text(CGROUP_RACE_SECOND "/pids.current", text, sizeof(text));
        read_text("/proc/self/cgroup", text, sizeof(text));
    }
    return argument;
}

/* After the race both cgroups must count no task and hold no process, or the rmdir fails. */
static int cgroup_race_settled(const char *home) {
    char procs[PATH_MAX], pid[16], current[32];
    snprintf(procs, sizeof(procs), "%s%s/cgroup.procs", CGROUP_RACE_ROOT, home);
    snprintf(pid, sizeof(pid), "%d", (int)getpid());
    if (!write_text(procs, pid)) return 0;
    int counted = 0;
    if (read_text(CGROUP_RACE_FIRST "/pids.current", current, sizeof(current))) counted |= atoi(current);
    if (read_text(CGROUP_RACE_SECOND "/pids.current", current, sizeof(current))) counted |= atoi(current);
    int removed = rmdir(CGROUP_RACE_FIRST) == 0;
    removed &= rmdir(CGROUP_RACE_SECOND) == 0;
    return !counted && removed;
}

static void test_cgroup_races(void) {
    char home[PATH_MAX];
    if (!read_text("/proc/self/cgroup", home, sizeof(home)) || strncmp(home, "0::", 3)) {
        report("CGROUP-RACES", 1, "no cgroup2 hierarchy: skipped");
        return;
    }
    home[strcspn(home, "\n")] = '\0';
    memmove(home, home + 3, strlen(home + 3) + 1);
    if (strcmp(home, "/") == 0) home[0] = '\0';
    write_text(CGROUP_RACE_ROOT "/cgroup.subtree_control", "+pids");
    if (mkdir(CGROUP_RACE_FIRST, 0755) < 0 || mkdir(CGROUP_RACE_SECOND, 0755) < 0) {
        int reason = errno;
        rmdir(CGROUP_RACE_FIRST);
        report("CGROUP-RACES", reason == EACCES || reason == EPERM || reason == EROFS, "cgroup directories not writable: skipped");
        return;
    }
    pthread_t spawners[WORKER_COUNT - 2], mover, reader;
    pthread_create(&reader, NULL, cgroup_race_reader, NULL);
    pthread_create(&mover, NULL, cgroup_race_mover, NULL);
    for (int index = 0; index < WORKER_COUNT - 2; index++) pthread_create(&spawners[index], NULL, cgroup_race_spawner, NULL);
    for (int index = 0; index < WORKER_COUNT - 2; index++) pthread_join(spawners[index], NULL);
    atomic_store(&cgroup_race_done, 1);
    pthread_join(mover, NULL);
    pthread_join(reader, NULL);
    int settled = cgroup_race_settled(home);
    char detail[200];
    snprintf(detail, sizeof(detail), "%d threads each start and join %d threads while the process moves between two cgroups "
             "up to %d times; %d failures, counts settled and both removed: %s", WORKER_COUNT - 2, CGROUP_RACE_SPAWNS,
             CGROUP_RACE_MOVES, atomic_load(&cgroup_race_failures), settled ? "yes" : "no");
    report("CGROUP-RACES", !atomic_load(&cgroup_race_failures) && settled, detail);
}

/* ── Priority-inheritance futexes under the PI lock: owners exit holding a robust PI mutex while others lock it ── */

#define PI_RACE_OWNERS 300

static pthread_mutex_t pi_race_mutex;
static atomic_int pi_race_done, pi_race_failures, pi_race_owner_deaths;
static long pi_race_counter;

/* A mutex whose owner died comes back with EOWNERDEAD once; the new owner makes it consistent. */
static int pi_race_lock(void) {
    int result = pthread_mutex_lock(&pi_race_mutex);
    if (result != EOWNERDEAD) return result;
    atomic_fetch_add(&pi_race_owner_deaths, 1);
    return pthread_mutex_consistent(&pi_race_mutex);
}

static void *pi_race_locker(void *argument) {
    long *locked = argument;
    while (!atomic_load(&pi_race_done)) {
        if (pi_race_lock() != 0) { atomic_fetch_add(&pi_race_failures, 1); return NULL; }
        pi_race_counter++;
        (*locked)++;
        pthread_mutex_unlock(&pi_race_mutex);
    }
    return NULL;
}

/* Exits holding the mutex: the exit hand-over passes it to a waiter, with FUTEX_OWNER_DIED from the robust list. */
static void *pi_race_dying_owner(void *argument) {
    if (pi_race_lock() != 0) atomic_fetch_add(&pi_race_failures, 1);
    return argument;
}

static void test_pi_races(void) {
    pthread_mutexattr_t attributes;
    pthread_mutexattr_init(&attributes);
    pthread_mutexattr_setprotocol(&attributes, PTHREAD_PRIO_INHERIT);
    pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST);
    pthread_mutex_init(&pi_race_mutex, &attributes);
    pthread_t lockers[WORKER_COUNT - 1];
    long locked[WORKER_COUNT - 1] = { 0 };
    for (int index = 0; index < WORKER_COUNT - 1; index++) pthread_create(&lockers[index], NULL, pi_race_locker, &locked[index]);
    for (int round = 0; round < PI_RACE_OWNERS; round++) {
        pthread_t owner;
        if (pthread_create(&owner, NULL, pi_race_dying_owner, NULL) != 0) { atomic_fetch_add(&pi_race_failures, 1); continue; }
        pthread_join(owner, NULL);
    }
    atomic_store(&pi_race_done, 1);
    long total = 0;
    for (int index = 0; index < WORKER_COUNT - 1; index++) { pthread_join(lockers[index], NULL); total += locked[index]; }
    if (pi_race_lock() != 0 || pthread_mutex_unlock(&pi_race_mutex) != 0) atomic_fetch_add(&pi_race_failures, 1);
    int deaths = atomic_load(&pi_race_owner_deaths);
    char detail[200];
    snprintf(detail, sizeof(detail), "%d owners exit holding a robust PI mutex while %d threads lock it %ld times; "
             "%d owner deaths seen, %d failures, counter intact: %s", PI_RACE_OWNERS, WORKER_COUNT - 1, total, deaths,
             atomic_load(&pi_race_failures), pi_race_counter == total ? "yes" : "no");
    report("PI-RACES", !atomic_load(&pi_race_failures) && deaths == PI_RACE_OWNERS && pi_race_counter == total, detail);
}

/* ── fork, exec, wait, exit and the small process calls run without the kernel lock ── */

#define PROCESS_RACE_ROUNDS      60
#define PROCESS_RACE_EXEC_EVERY  5
#define PROCESS_RACE_VFORK_EVERY 3
#define PROCESS_RACE_POOL        48
#define PROCESS_RACE_REAPERS     2
#define EXIT_STATUS_MASK         0x7F

static atomic_int process_race_failures;
static atomic_int process_race_forkers_done;
static atomic_int process_race_collected[PROCESS_RACE_POOL];

static int self_path_known(void) {
    return self_path[0] || readlink("/proc/self/exe", self_path, sizeof(self_path) - 1) > 0;
}

/* Every few rounds the child execs this program (status EXEC_CHILD_STATUS), else it exits with its own status. */
static pid_t process_race_child(int status, int use_vfork) {
    pid_t child = use_vfork ? vfork() : fork();
    if (child != 0) return child;
    if (status == EXEC_CHILD_STATUS) {
        char *arguments[] = { self_path, "exec-child", NULL };
        execv(self_path, arguments);
        _exit(1);
    }
    _exit(status);
}

/* Each forker collects exactly its own children by PID while the others fork, exec and wait too. */
static void *process_race_forker(void *argument) {
    int index = (int)(intptr_t)argument;
    for (int round = 0; round < PROCESS_RACE_ROUNDS; round++) {
        int status = round % PROCESS_RACE_EXEC_EVERY == 0 ? EXEC_CHILD_STATUS : (index * PROCESS_RACE_ROUNDS + round + 1) & EXIT_STATUS_MASK;
        pid_t child = process_race_child(status, round % PROCESS_RACE_VFORK_EVERY == 1);
        int collected = 0;
        if (child < 0 || waitpid(child, &collected, 0) != child || !WIFEXITED(collected) || WEXITSTATUS(collected) != status)
            atomic_fetch_add(&process_race_failures, 1);
    }
    atomic_fetch_add(&process_race_forkers_done, 1);
    return NULL;
}

/* Process groups, sessions, limits, names and credentials read and set by the caller while its siblings fork. */
static void *process_race_caller(void *argument) {
    pid_t parent = getppid(), group = getpgid(0), session = getsid(0);
    struct rlimit limit;
    char name[16] = "";
    prctl(PR_GET_NAME, name);
    for (int round = 0; atomic_load(&process_race_forkers_done) < WORKER_COUNT - 1; round++) {
        if (getppid() != parent || getpgid(0) != group || getsid(0) != session || getrlimit(RLIMIT_NOFILE, &limit) < 0)
            atomic_fetch_add(&process_race_failures, 1);
        else if (setrlimit(RLIMIT_NOFILE, &limit) < 0 || prctl(PR_SET_NAME, round % 2 ? "race-odd" : "race-even") < 0)
            atomic_fetch_add(&process_race_failures, 1);
        else if (setresgid(-1, -1, -1) < 0 || setresuid(-1, -1, -1) < 0)
            atomic_fetch_add(&process_race_failures, 1);
    }
    prctl(PR_SET_NAME, name);
    return argument;
}

static void *process_race_reaper(void *argument) {
    int status;
    pid_t child;
    while ((child = waitpid(-1, &status, 0)) > 0) {
        int index = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (index < 0 || index >= PROCESS_RACE_POOL) atomic_fetch_add(&process_race_failures, 1);
        else atomic_fetch_add(&process_race_collected[index], 1);
    }
    if (errno != ECHILD) atomic_fetch_add(&process_race_failures, 1);
    return argument;
}

/* Two threads wait for any child of one pool: each child must be reaped by exactly one of them. */
static int process_pool_reaped_once(void) {
    for (int index = 0; index < PROCESS_RACE_POOL; index++) {
        pid_t child = fork();
        if (child == 0) _exit(index);
        if (child < 0) return 0;
    }
    pthread_t reapers[PROCESS_RACE_REAPERS];
    for (int index = 0; index < PROCESS_RACE_REAPERS; index++) pthread_create(&reapers[index], NULL, process_race_reaper, NULL);
    for (int index = 0; index < PROCESS_RACE_REAPERS; index++) pthread_join(reapers[index], NULL);
    int once = 1;
    for (int index = 0; index < PROCESS_RACE_POOL; index++) once &= atomic_load(&process_race_collected[index]) == 1;
    return once;
}

static void test_process_races(void) {
    if (!self_path_known()) { report("PROCESS-RACES", 0, "readlink /proc/self/exe"); return; }
    pthread_t forkers[WORKER_COUNT - 1], caller;
    for (int index = 0; index < WORKER_COUNT - 1; index++) pthread_create(&forkers[index], NULL, process_race_forker, (void *)(intptr_t)index);
    pthread_create(&caller, NULL, process_race_caller, NULL);
    for (int index = 0; index < WORKER_COUNT - 1; index++) pthread_join(forkers[index], NULL);
    pthread_join(caller, NULL);
    int reaped_once = process_pool_reaped_once();
    char detail[256];
    snprintf(detail, sizeof(detail), "%d threads fork, vfork, exec and wait %d children each while one reads and sets groups, "
             "limits, names and credentials; %d failures; %d children of one pool reaped once by %d waiting threads: %s",
             WORKER_COUNT - 1, PROCESS_RACE_ROUNDS, atomic_load(&process_race_failures), PROCESS_RACE_POOL,
             PROCESS_RACE_REAPERS, reaped_once ? "yes" : "no");
    report("PROCESS-RACES", !atomic_load(&process_race_failures) && reaped_once, detail);
}

/* ── execve without the kernel lock: /proc readers hold the process and its old space while it is replaced ── */

#define EXEC_RACE_ROUNDS   40
#define EXEC_RACE_CHAIN    3     /* execs per child, each from a process with a second thread running */
#define EXEC_RACE_READERS  2

static atomic_int  exec_race_child;
static atomic_int  exec_race_finished;
static atomic_int  exec_race_failures;
static atomic_long exec_race_reads;

static const char *const exec_race_files[] = { "stat", "status", "statm", "cmdline", "environ", "maps", "comm", "limits" };

static void *exec_chain_spinner(void *argument) {
    char text[TEXT_CAPACITY];
    for (;;) read_text("/proc/self/status", text, sizeof(text));
    return argument;
}

/* "exec-chain N": a thread reads /proc/self while the main thread execs the next link, N times. */
static int exec_chain(int remaining) {
    if (remaining <= 0) return EXEC_CHILD_STATUS;
    if (!self_path_known()) return 1;
    pthread_t spinner;
    pthread_create(&spinner, NULL, exec_chain_spinner, NULL);
    char count[16];
    snprintf(count, sizeof(count), "%d", remaining - 1);
    char *arguments[] = { self_path, "exec-chain", count, NULL };
    execv(self_path, arguments);
    return 1;
}

/* A file may vanish with the process; what is read must still belong to it. */
static void exec_race_read_all(pid_t child) {
    char path[64], text[TEXT_CAPACITY];
    for (size_t index = 0; index < sizeof(exec_race_files) / sizeof(exec_race_files[0]); index++) {
        snprintf(path, sizeof(path), "/proc/%d/%s", (int)child, exec_race_files[index]);
        if (read_text(path, text, sizeof(text)) && index == 0 && strtol(text, NULL, 10) != child)
            atomic_fetch_add(&exec_race_failures, 1);
        atomic_fetch_add(&exec_race_reads, 1);
    }
    snprintf(path, sizeof(path), "/proc/%d/comm", (int)child);
    write_text(path, "exec-racer");
    snprintf(path, sizeof(path), "/proc/%d/exe", (int)child);
    ssize_t length = readlink(path, text, sizeof(text) - 1);
    if (length > 0 && text[0] != '/') atomic_fetch_add(&exec_race_failures, 1);
    snprintf(path, sizeof(path), "/proc/%d/task", (int)child);
    DIR *directory = opendir(path);
    if (!directory) return;
    while (readdir(directory)) {}
    closedir(directory);
}

static void *exec_race_reader(void *argument) {
    while (!atomic_load(&exec_race_finished)) {
        pid_t child = atomic_load(&exec_race_child);
        if (child > 0) exec_race_read_all(child);
        else sched_yield();
    }
    return argument;
}

static void test_exec_races(void) {
    if (!self_path_known()) { report("EXEC-RACES", 0, "readlink /proc/self/exe"); return; }
    pthread_t readers[EXEC_RACE_READERS];
    for (int index = 0; index < EXEC_RACE_READERS; index++) pthread_create(&readers[index], NULL, exec_race_reader, NULL);
    int failed_children = 0;
    for (int round = 0; round < EXEC_RACE_ROUNDS; round++) {
        pid_t child = fork();
        if (child == 0) _exit(exec_chain(EXEC_RACE_CHAIN));
        atomic_store(&exec_race_child, child);
        int status = 0;
        if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != EXEC_CHILD_STATUS)
            failed_children++;
        atomic_store(&exec_race_child, 0);
    }
    atomic_store(&exec_race_finished, 1);
    for (int index = 0; index < EXEC_RACE_READERS; index++) pthread_join(readers[index], NULL);
    char detail[256];
    snprintf(detail, sizeof(detail), "%d children exec %d times each with a second thread running while %d threads read, write "
             "and list their /proc files (%ld reads); %d children failed, %d wrong readings", EXEC_RACE_ROUNDS, EXEC_RACE_CHAIN,
             EXEC_RACE_READERS, atomic_load(&exec_race_reads), failed_children, atomic_load(&exec_race_failures));
    report("EXEC-RACES", !failed_children && !atomic_load(&exec_race_failures), detail);
}

/* ── mount, umount2, swapon and swapoff without the kernel lock: one claim per block device ── */

#define MOUNT_RACE_ROUNDS      30
#define MOUNT_RACE_MOUNTERS    2
#define MOUNT_RACE_SWAPPERS    2
#define MOUNT_RACE_POINT       "/tmp/mount-races"
#define EXT4_MAGIC_OFFSET      0x438
#define SWAP_SIGNATURE_OFFSET  4086

static char mount_race_volume[16], mount_race_swap[16];
static atomic_int mount_race_failures, mount_race_mounts, mount_race_swapons;

static int disk_signature(const char *path, off_t offset, const char *signature, size_t length) {
    char found[16];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    int matches = fd >= 0 && pread(fd, found, length, offset) == (ssize_t)length && memcmp(found, signature, length) == 0;
    if (fd >= 0) close(fd);
    return matches;
}

/* The step-10 disks after the test disk sda: a small ext4 volume (mounted at boot) and a mkswap partition. */
static int mount_race_disks_find(void) {
    for (char letter = 'b'; letter <= 'h'; letter++) {
        char path[16];
        snprintf(path, sizeof(path), "/dev/sd%c", letter);
        if (disk_signature(path, EXT4_MAGIC_OFFSET, "\x53\xef", 2)) memcpy(mount_race_volume, path, sizeof(path));
        else if (disk_signature(path, SWAP_SIGNATURE_OFFSET, "SWAPSPACE2", 10)) memcpy(mount_race_swap, path, sizeof(path));
    }
    return mount_race_volume[0] && mount_race_swap[0];
}

static void mount_race_check(int result, int allowed, int other_allowed) {
    if (result < 0 && errno != allowed && errno != other_allowed) atomic_fetch_add(&mount_race_failures, 1);
}

/* The volume mounts at one mount point at a time; the swap partition never mounts while it is swap. */
static void *mount_racer(void *argument) {
    char point[32];
    snprintf(point, sizeof(point), MOUNT_RACE_POINT "-%d", (int)(intptr_t)argument);
    mkdir(point, 0755);
    for (int round = 0; round < MOUNT_RACE_ROUNDS; round++) {
        int result = mount(mount_race_volume, point, "ext4", 0, NULL);
        mount_race_check(result, EBUSY, EBUSY);
        struct stat root;
        if (result == 0 && (atomic_fetch_add(&mount_race_mounts, 1), stat(point, &root) < 0 || umount2(point, 0) < 0))
            atomic_fetch_add(&mount_race_failures, 1);
        result = mount(mount_race_swap, point, "ext4", 0, NULL);
        mount_race_check(result, EBUSY, EINVAL);
        if (result == 0) { atomic_fetch_add(&mount_race_failures, 1); umount2(point, 0); }
    }
    rmdir(point);
    return NULL;
}

static void *swap_racer(void *argument) {
    for (int round = 0; round < MOUNT_RACE_ROUNDS; round++) {
        int result = swapon(mount_race_swap, 0);
        mount_race_check(result, EBUSY, EBUSY);
        if (result == 0 && (atomic_fetch_add(&mount_race_swapons, 1), swapoff(mount_race_swap) < 0)) atomic_fetch_add(&mount_race_failures, 1);
        result = swapon(mount_race_volume, 0);
        mount_race_check(result, EBUSY, EINVAL);
        if (result == 0) { atomic_fetch_add(&mount_race_failures, 1); swapoff(mount_race_volume); }
    }
    return argument;
}

static void test_mount_races(void) {
    if (!mount_race_disks_find()) { report("MOUNT-RACES", 0, "no ext4 volume and swap partition after /dev/sda"); return; }
    char boot_mount[32];
    snprintf(boot_mount, sizeof(boot_mount), "/mnt/%s", mount_race_volume + strlen("/dev/"));
    if (umount2(boot_mount, 0) < 0) { report("MOUNT-RACES", 0, "umount2 of the volume mounted at boot"); return; }
    pthread_t mounters[MOUNT_RACE_MOUNTERS], swappers[MOUNT_RACE_SWAPPERS];
    for (int index = 0; index < MOUNT_RACE_MOUNTERS; index++) pthread_create(&mounters[index], NULL, mount_racer, (void *)(intptr_t)index);
    for (int index = 0; index < MOUNT_RACE_SWAPPERS; index++) pthread_create(&swappers[index], NULL, swap_racer, NULL);
    for (int index = 0; index < MOUNT_RACE_MOUNTERS; index++) pthread_join(mounters[index], NULL);
    for (int index = 0; index < MOUNT_RACE_SWAPPERS; index++) pthread_join(swappers[index], NULL);
    char detail[256];
    snprintf(detail, sizeof(detail), "%d threads mount and unmount %s while %d swap %s on and off, each also trying the other's "
             "device: %d mounts, %d swapons, %d failures", MOUNT_RACE_MOUNTERS, mount_race_volume, MOUNT_RACE_SWAPPERS,
             mount_race_swap, atomic_load(&mount_race_mounts), atomic_load(&mount_race_swapons), atomic_load(&mount_race_failures));
    report("MOUNT-RACES", atomic_load(&mount_race_mounts) && atomic_load(&mount_race_swapons) && !atomic_load(&mount_race_failures), detail);
}

/* ── pseudoterminals: one lock per terminal; job control signals go through the process lock ── */

#define TERMINAL_RACE_WRITERS    2
#define TERMINAL_RACE_ROUNDS     400
#define TERMINAL_RACE_CHUNK      64
#define TERMINAL_RACE_SESSIONS   12
#define TERMINAL_WINDOW_ROWS     24
#define TERMINAL_WINDOW_COLUMNS  80

static int terminal_master = -1;
static char terminal_slave_path[64];
static atomic_int terminal_race_failures;
static atomic_int terminal_sessions_done;

static void *terminal_race_writer(void *argument) {
    char chunk[TERMINAL_RACE_CHUNK];
    memset(chunk, 'a' + (int)(intptr_t)argument, sizeof(chunk));
    for (int round = 0; round < TERMINAL_RACE_ROUNDS; round++)
        for (size_t written = 0; written < sizeof(chunk); ) {
            ssize_t result = write(terminal_master, chunk + written, sizeof(chunk) - written);
            if (result <= 0) { atomic_fetch_add(&terminal_race_failures, 1); return NULL; }
            written += (size_t)result;
        }
    return NULL;
}

/* Raw mode: every byte the writers put into the master arrives once at the slave. */
static void *terminal_race_reader(void *argument) {
    int slave = (int)(intptr_t)argument;
    long expected = (long)TERMINAL_RACE_WRITERS * TERMINAL_RACE_ROUNDS * TERMINAL_RACE_CHUNK, received = 0;
    char buffer[256];
    while (received < expected) {
        ssize_t result = read(slave, buffer, sizeof(buffer));
        if (result <= 0) { atomic_fetch_add(&terminal_race_failures, 1); break; }
        received += result;
    }
    return NULL;
}

/* The window size flips while sessions come and go: SIGWINCH reaches whatever foreground group the terminal has. */
static void *terminal_window_flipper(void *argument) {
    for (int round = 0; atomic_load(&terminal_sessions_done) < TERMINAL_RACE_SESSIONS; round++) {
        struct winsize size = { .ws_row = (unsigned short)(TERMINAL_WINDOW_ROWS + round % 2), .ws_col = TERMINAL_WINDOW_COLUMNS };
        if (ioctl(terminal_master, TIOCSWINSZ, &size) < 0) atomic_fetch_add(&terminal_race_failures, 1);
    }
    return argument;
}

/* In the session leader: a background group's write with TOSTOP gets SIGTTOU and stops; the leader then kills it. */
static int background_write_stopped(void) {
    pid_t background = fork();
    if (background == 0) {
        sigset_t stop;
        sigemptyset(&stop);
        sigaddset(&stop, SIGTTOU);
        sigprocmask(SIG_UNBLOCK, &stop, NULL);
        signal(SIGTTOU, SIG_DFL);
        setpgid(0, 0);
        int slave = open(terminal_slave_path, O_RDWR | O_NOCTTY);
        _exit(write(slave, "x", 1) == 1 ? 1 : 2);
    }
    setpgid(background, background);
    int status = 0;
    int stopped = waitpid(background, &status, WUNTRACED) == background && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTTOU;
    kill(background, SIGKILL);
    waitpid(background, &status, 0);
    return stopped;
}

/* A new session takes the slave as its controlling terminal, checks job control and hangs it up by exiting. */
static int terminal_session_run(void) {
    if (setsid() < 0) return 1;
    int slave = open(terminal_slave_path, O_RDWR);
    pid_t session = 0, foreground = 0;
    if (slave < 0 || ioctl(slave, TIOCGSID, &session) < 0 || ioctl(slave, TIOCGPGRP, &foreground) < 0) return 2;
    if (session != getpid() || foreground != getpid()) return 3;
    return background_write_stopped() ? 0 : 4;
}

static void *terminal_session_starter(void *argument) {
    for (int round = 0; round < TERMINAL_RACE_SESSIONS; round++) {
        pid_t child = fork();
        if (child == 0) _exit(terminal_session_run());
        int status = 0;
        if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
            atomic_fetch_add(&terminal_race_failures, 1);
        atomic_fetch_add(&terminal_sessions_done, 1);
    }
    return argument;
}

static int terminal_open_raw(int *slave) {
    terminal_master = posix_openpt(O_RDWR | O_NOCTTY);
    if (terminal_master < 0 || grantpt(terminal_master) < 0 || unlockpt(terminal_master) < 0) return 0;
    if (ptsname_r(terminal_master, terminal_slave_path, sizeof(terminal_slave_path)) != 0) return 0;
    *slave = open(terminal_slave_path, O_RDWR | O_NOCTTY);
    struct termios attributes;
    if (*slave < 0 || tcgetattr(*slave, &attributes) < 0) return 0;
    cfmakeraw(&attributes);
    attributes.c_lflag |= TOSTOP;
    return tcsetattr(*slave, TCSANOW, &attributes) == 0;
}

static void test_terminal_races(void) {
    int slave = -1;
    if (!terminal_open_raw(&slave)) { report("TERMINAL-RACES", 0, "pseudoterminal setup failed"); return; }
    pthread_t writers[TERMINAL_RACE_WRITERS], reader, flipper, starter;
    pthread_create(&reader, NULL, terminal_race_reader, (void *)(intptr_t)slave);
    for (int index = 0; index < TERMINAL_RACE_WRITERS; index++) pthread_create(&writers[index], NULL, terminal_race_writer, (void *)(intptr_t)index);
    pthread_create(&starter, NULL, terminal_session_starter, NULL);
    pthread_create(&flipper, NULL, terminal_window_flipper, NULL);
    for (int index = 0; index < TERMINAL_RACE_WRITERS; index++) pthread_join(writers[index], NULL);
    pthread_join(reader, NULL);
    pthread_join(starter, NULL);
    pthread_join(flipper, NULL);
    close(slave);
    close(terminal_master);
    char detail[256];
    snprintf(detail, sizeof(detail), "%d threads write %d bytes each into one master while a reader takes them from the slave, "
             "%d sessions take the terminal, stop a background writer with SIGTTOU and hang up while the window size flips; "
             "%d failures", TERMINAL_RACE_WRITERS, TERMINAL_RACE_ROUNDS * TERMINAL_RACE_CHUNK, TERMINAL_RACE_SESSIONS,
             atomic_load(&terminal_race_failures));
    report("TERMINAL-RACES", !atomic_load(&terminal_race_failures), detail);
}

/* ── io_uring requests pending while every thread of the process exits at once ── */

#define IO_URING_RACE_CHILDREN   16
#define IO_URING_RACE_ENTRIES    8
#define IO_URING_RACE_POLLS      4

/* One ring per thread, with polls on a pipe nobody writes: exit_group must cancel them all. */
static int io_uring_polls_pending(int pipe_read_end) {
    struct io_uring_params parameters = { 0 };
    int ring = (int)syscall(__NR_io_uring_setup, IO_URING_RACE_ENTRIES, &parameters);
    if (ring < 0) return 0;
    size_t submission_size = parameters.sq_off.array + parameters.sq_entries * sizeof(uint32_t);
    uint8_t *shared = mmap(NULL, submission_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, ring, IORING_OFF_SQ_RING);
    struct io_uring_sqe *entries = mmap(NULL, parameters.sq_entries * sizeof(struct io_uring_sqe), PROT_READ | PROT_WRITE,
                                        MAP_SHARED | MAP_POPULATE, ring, IORING_OFF_SQES);
    if (shared == MAP_FAILED || entries == MAP_FAILED) return 0;
    uint32_t *tail = (uint32_t *)(shared + parameters.sq_off.tail), *array = (uint32_t *)(shared + parameters.sq_off.array);
    uint32_t mask = *(uint32_t *)(shared + parameters.sq_off.ring_mask);
    for (int index = 0; index < IO_URING_RACE_POLLS; index++) {
        uint32_t slot = (*tail + (uint32_t)index) & mask;
        entries[slot] = (struct io_uring_sqe){ .opcode = IORING_OP_POLL_ADD, .fd = pipe_read_end, .poll32_events = POLLIN,
                                               .user_data = (uint64_t)index };
        array[slot] = slot;
    }
    __atomic_store_n(tail, *tail + IO_URING_RACE_POLLS, __ATOMIC_RELEASE);
    return syscall(__NR_io_uring_enter, ring, IO_URING_RACE_POLLS, 0, 0, NULL, 0) == IO_URING_RACE_POLLS;
}

static int io_uring_race_pipe[2];
static atomic_int io_uring_race_armed, io_uring_race_tried;

static void *io_uring_race_thread(void *argument) {
    if (io_uring_polls_pending(io_uring_race_pipe[0])) atomic_fetch_add(&io_uring_race_armed, 1);
    atomic_fetch_add(&io_uring_race_tried, 1);
    for (;;) pause();
    return argument;
}

/* The child's main thread calls exit_group once every thread has its polls queued. */
static int io_uring_exit_child(void) {
    if (pipe(io_uring_race_pipe) < 0) return 1;
    pthread_t threads[WORKER_COUNT - 1];
    for (int index = 0; index < WORKER_COUNT - 1; index++) pthread_create(&threads[index], NULL, io_uring_race_thread, NULL);
    int armed = io_uring_polls_pending(io_uring_race_pipe[0]);
    while (atomic_load(&io_uring_race_tried) < WORKER_COUNT - 1) sched_yield();
    return armed && atomic_load(&io_uring_race_armed) == WORKER_COUNT - 1 ? 0 : 2;
}

static void test_io_uring_exit_races(void) {
    int clean = 0;
    for (int child_index = 0; child_index < IO_URING_RACE_CHILDREN; child_index++) {
        pid_t child = fork();
        if (child == 0) _exit(io_uring_exit_child());
        int status = 0;
        clean += child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }
    char detail[200];
    snprintf(detail, sizeof(detail), "%d children with %d threads each queue %d polls per thread on their own ring and exit; "
             "%d exited cleanly", IO_URING_RACE_CHILDREN, WORKER_COUNT, IO_URING_RACE_POLLS, clean);
    report("IOURING-EXIT-RACES", clean == IO_URING_RACE_CHILDREN, detail);
}

/* ── Reclaim and file, swap and low-memory faults run without the kernel lock ── */

#define RECLAIM_CGROUP          CGROUP_RACE_ROOT "/ocarina-reclaim-race"
#define RECLAIM_LIMIT           "4M"
#define RECLAIM_ANONYMOUS_PAGES 1024          /* 4 MiB per thread: two threads hold twice memory.max */
#define RECLAIM_PASSES          3
#define RECLAIM_FILE_BYTES      (256 * 1024)
#define RECLAIM_LOCKED_PAGES    16
#define RECLAIM_ANONYMOUS_FAILED 1            /* exit status bits of the child */
#define RECLAIM_FILE_FAILED      2
#define RECLAIM_LOCK_FAILED      4
#define RECLAIM_SETUP_FAILED     8

static atomic_int reclaim_failure_bits;
static atomic_int reclaim_anonymous_done;
static uint8_t   *reclaim_file_copy;
static size_t     reclaim_file_length;

static void reclaim_fail(int bit) { atomic_fetch_or(&reclaim_failure_bits, bit); }

static uint32_t reclaim_word(int seed, int pass, int page) { return (uint32_t)seed << 24 | (uint32_t)pass << 16 | (uint32_t)page; }

/* Writes every page, then reads them all back: past memory.max the early pages went to swap meanwhile. */
static void *reclaim_anonymous_worker(void *argument) {
    int seed = (int)(intptr_t)argument;
    size_t length = (size_t)RECLAIM_ANONYMOUS_PAGES * PAGE_BYTES;
    uint8_t *pages = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED) reclaim_fail(RECLAIM_SETUP_FAILED);
    for (int pass = 0; pages != MAP_FAILED && pass < RECLAIM_PASSES; pass++) {
        for (int page = 0; page < RECLAIM_ANONYMOUS_PAGES; page++) *(uint32_t *)(pages + (size_t)page * PAGE_BYTES) = reclaim_word(seed, pass, page);
        for (int page = 0; page < RECLAIM_ANONYMOUS_PAGES; page++)
            if (*(uint32_t *)(pages + (size_t)page * PAGE_BYTES) != reclaim_word(seed, pass, page)) reclaim_fail(RECLAIM_ANONYMOUS_FAILED);
    }
    if (pages != MAP_FAILED) munmap(pages, length);
    atomic_fetch_add(&reclaim_anonymous_done, 1);
    return NULL;
}

/* The test binary lies on ext4: dropped pages fault back in through the page cache, which reclaim also empties. */
static void *reclaim_file_worker(void *argument) {
    (void)argument;
    int file = open(self_path, O_RDONLY | O_CLOEXEC);
    uint8_t *mapped = file < 0 ? MAP_FAILED : mmap(NULL, reclaim_file_length, PROT_READ, MAP_PRIVATE, file, 0);
    if (mapped == MAP_FAILED) reclaim_fail(RECLAIM_SETUP_FAILED);
    while (mapped != MAP_FAILED && atomic_load(&reclaim_anonymous_done) < 2) {
        if (memcmp(mapped, reclaim_file_copy, reclaim_file_length)) reclaim_fail(RECLAIM_FILE_FAILED);
        madvise(mapped, reclaim_file_length, MADV_DONTNEED);
    }
    if (mapped != MAP_FAILED) munmap(mapped, reclaim_file_length);
    if (file >= 0) close(file);
    return NULL;
}

/* mlock faults its pages in under the exclusive space lock while reclaim runs; msync goes through the same lock. */
static void *reclaim_lock_worker(void *argument) {
    (void)argument;
    size_t length = RECLAIM_LOCKED_PAGES * PAGE_BYTES;
    uint8_t *pages = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED) reclaim_fail(RECLAIM_SETUP_FAILED);
    for (int round = 0; pages != MAP_FAILED && atomic_load(&reclaim_anonymous_done) < 2; round++) {
        if (mlock(pages, length) < 0) { reclaim_fail(RECLAIM_LOCK_FAILED); break; }
        for (int page = 0; page < RECLAIM_LOCKED_PAGES; page++) *(uint32_t *)(pages + (size_t)page * PAGE_BYTES) = reclaim_word(3, round & 0xFF, page);
        if (msync(pages, length, MS_SYNC) < 0 || munlock(pages, length) < 0) reclaim_fail(RECLAIM_LOCK_FAILED);
        for (int page = 0; page < RECLAIM_LOCKED_PAGES; page++)
            if (*(uint32_t *)(pages + (size_t)page * PAGE_BYTES) != reclaim_word(3, round & 0xFF, page)) reclaim_fail(RECLAIM_LOCK_FAILED);
    }
    if (pages != MAP_FAILED) munmap(pages, length);
    return NULL;
}

/* The child joins the limited cgroup, so its own charges make every fault past the limit reclaim inside it. */
static int reclaim_child_run(void) {
    char pid[16];
    snprintf(pid, sizeof(pid), "%d", (int)getpid());
    if (!write_text(RECLAIM_CGROUP "/cgroup.procs", pid)) return RECLAIM_SETUP_FAILED;
    reclaim_file_copy = malloc(RECLAIM_FILE_BYTES);
    int file = open(self_path, O_RDONLY | O_CLOEXEC);
    ssize_t length = file < 0 || !reclaim_file_copy ? -1 : pread(file, reclaim_file_copy, RECLAIM_FILE_BYTES, 0);
    if (file >= 0) close(file);
    if (length < PAGE_BYTES) return RECLAIM_SETUP_FAILED;
    reclaim_file_length = (size_t)length & ~(size_t)(PAGE_BYTES - 1);
    pthread_t anonymous[2], file_worker, lock_worker;
    for (int index = 0; index < 2; index++) pthread_create(&anonymous[index], NULL, reclaim_anonymous_worker, (void *)(intptr_t)(index + 1));
    pthread_create(&file_worker, NULL, reclaim_file_worker, NULL);
    pthread_create(&lock_worker, NULL, reclaim_lock_worker, NULL);
    for (int index = 0; index < 2; index++) pthread_join(anonymous[index], NULL);
    pthread_join(file_worker, NULL);
    pthread_join(lock_worker, NULL);
    return atomic_load(&reclaim_failure_bits);
}

/* The count after "name " in memory.events, or -1. */
static long reclaim_event(const char *events, const char *name) {
    const char *found = strstr(events, name);
    return found ? atol(found + strlen(name)) : -1;
}

static void test_reclaim_races(void) {
    char swaps[TEXT_CAPACITY];
    if (!read_text("/proc/swaps", swaps, sizeof(swaps)) || !strchr(swaps, '\n') || !strchr(strchr(swaps, '\n') + 1, '/')) {
        report("RECLAIM-RACES", 1, "no swap area: skipped");
        return;
    }
    if (!write_text(CGROUP_RACE_ROOT "/cgroup.subtree_control", "+memory") || mkdir(RECLAIM_CGROUP, 0755) < 0) {
        report("RECLAIM-RACES", errno == EACCES || errno == EPERM || errno == EROFS || errno == ENOENT, "no memory cgroup: skipped");
        return;
    }
    int written = self_path_known() && write_text(RECLAIM_CGROUP "/memory.max", RECLAIM_LIMIT);
    pid_t child = written ? fork() : -1;
    if (child == 0) _exit(reclaim_child_run());
    int status = 0;
    int exited = child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status);
    char events[TEXT_CAPACITY];
    read_text(RECLAIM_CGROUP "/memory.events", events, sizeof(events));
    long limit_hits = reclaim_event(events, "max "), kills = reclaim_event(events, "oom_kill ");
    int removed = rmdir(RECLAIM_CGROUP) == 0;
    int bits = exited ? WEXITSTATUS(status) : -1;
    char detail[320];
    snprintf(detail, sizeof(detail), "4 threads fault anonymous pages (2 x 4 MiB), ext4 file pages and mlock'ed pages in a cgroup at "
             "memory.max %s while reclaim swaps them out, msync meanwhile; child status bits %d (1 anonymous, 2 file, 4 mlock/msync, "
             "8 setup, -1 killed), memory.max reached %ld times, OOM kills %ld, cgroup removed %s",
             RECLAIM_LIMIT, bits, limit_hits, kills, removed ? "yes" : "no");
    report("RECLAIM-RACES", bits == 0 && limit_hits > 0 && kills == 0 && removed, detail);
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "exec-child") == 0) return EXEC_CHILD_STATUS;
    if (argc > 2 && strcmp(argv[1], "exec-chain") == 0) return exec_chain(atoi(argv[2]));
    test_cpu_frequency();
    test_thermal();
    test_parallel();
    test_syscall_scaling();
    test_fault_scaling();
    test_vdso();
    test_file_races();
    test_inet_races();
    test_socket_races();
    test_vfs_races();
    test_file_call_races();
    test_memory_races();
    test_signal_races();
    test_uts_races();
    test_cgroup_races();
    test_pi_races();
    test_process_races();
    test_exec_races();
    test_mount_races();
    test_terminal_races();
    test_io_uring_exit_races();
    test_reclaim_races();
    test_affinity();
    test_nice();
    test_sleep();
    test_realtime();
    test_teardown();
    test_shootdown();
    test_futex();
    return 0;
}
