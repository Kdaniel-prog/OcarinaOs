/* Process management ABI test (glibc -static, run by the step-6 autostart as root): accounting, /proc, job control, ptys, namespaces. See docs/linux-abi.md. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DETAIL_LENGTH            160
#define BURN_NANOSECONDS         200000000L
#define BURN_CHECK_INTERVAL      200000
#define NANOSECONDS_PER_SECOND   1000000000L
#define MICROSECONDS_PER_SECOND  1000000L
#define SYSTEM_CALL_ROUNDS       300000
#define TOUCHED_PAGES            256
#define PAGE_SIZE                4096
#define RESIDENT_MEGABYTES       8
#define KILOBYTES_PER_MEGABYTE   1024
#define CHILD_BURN_NANOSECONDS   100000000L
#define MINIMUM_SHARE_PERCENT    60

static char detail[DETAIL_LENGTH];

static void report(const char *area, int passed) {
    printf("OCARINA-ABI-%s-%s%s%s\n", area, passed ? "OK" : "FAIL", passed ? "" : ": ", passed ? "" : detail);
    fflush(stdout);
}

static int fail(const char *format, long first, long second) {
    snprintf(detail, sizeof(detail), format, first, second);
    return 0;
}

static long now_nanoseconds(clockid_t clock) {
    struct timespec time;
    clock_gettime(clock, &time);
    return time.tv_sec * NANOSECONDS_PER_SECOND + time.tv_nsec;
}

/* Computes until the process used that much CPU; the clock is read rarely, so almost all of it is user mode. */
static void burn(long nanoseconds) {
    long end = now_nanoseconds(CLOCK_PROCESS_CPUTIME_ID) + nanoseconds;
    volatile unsigned long sink = 0;
    do {
        for (int round = 0; round < BURN_CHECK_INTERVAL; round++) sink += (unsigned long)round * 3;
    } while (now_nanoseconds(CLOCK_PROCESS_CPUTIME_ID) < end);
}

static long microseconds(struct timeval time) { return time.tv_sec * MICROSECONDS_PER_SECOND + time.tv_usec; }

/* ── getrusage, times and wait4 rusage ───────────────────────────────── */

static int own_time_checks(void) {
    struct rusage before, after;
    getrusage(RUSAGE_SELF, &before);
    burn(BURN_NANOSECONDS);
    getrusage(RUSAGE_SELF, &after);
    long user = microseconds(after.ru_utime) - microseconds(before.ru_utime);
    if (user < BURN_NANOSECONDS / 1000 * MINIMUM_SHARE_PERCENT / 100) return fail("computing 200 ms added only %ld us of user time (%ld)", user, 0);
    for (int round = 0; round < SYSTEM_CALL_ROUNDS; round++) getppid();
    struct rusage after_calls;
    getrusage(RUSAGE_SELF, &after_calls);
    if (microseconds(after_calls.ru_stime) <= microseconds(after.ru_stime)) return fail("%ld system calls added no system time (%ld)", SYSTEM_CALL_ROUNDS, 0);
    long cpu = now_nanoseconds(CLOCK_PROCESS_CPUTIME_ID) / 1000;
    long total = microseconds(after_calls.ru_utime) + microseconds(after_calls.ru_stime);
    long difference = cpu > total ? cpu - total : total - cpu;
    if (difference > cpu / 10 + 20000) return fail("user + system %ld us differs from the CPU clock %ld us", total, cpu);
    struct tms ticks;
    clock_t elapsed = times(&ticks);
    if (elapsed == (clock_t)-1 || ticks.tms_utime < BURN_NANOSECONDS / 10000000L / 2) return fail("times: utime %ld ticks, return %ld", (long)ticks.tms_utime, (long)elapsed);
    return 1;
}

static int child_checks(void) {
    pid_t child = fork();
    if (child == 0) { burn(CHILD_BURN_NANOSECONDS); _exit(0); }
    int status;
    struct rusage usage;
    if (wait4(child, &status, 0, &usage) != child) return fail("wait4 failed (%ld)", errno, 0);
    if (microseconds(usage.ru_utime) < CHILD_BURN_NANOSECONDS / 1000 * MINIMUM_SHARE_PERCENT / 100) return fail("wait4 rusage: child user time %ld us (%ld)", microseconds(usage.ru_utime), 0);
    struct rusage children;
    getrusage(RUSAGE_CHILDREN, &children);
    if (microseconds(children.ru_utime) < microseconds(usage.ru_utime)) return fail("RUSAGE_CHILDREN %ld us below the reaped child's %ld us", microseconds(children.ru_utime), microseconds(usage.ru_utime));
    struct tms ticks;
    times(&ticks);
    if (ticks.tms_cutime < CHILD_BURN_NANOSECONDS / 10000000L / 2) return fail("times: cutime %ld ticks (%ld)", (long)ticks.tms_cutime, 0);
    return 1;
}

static int memory_checks(void) {
    struct rusage before, after;
    getrusage(RUSAGE_SELF, &before);
    char *pages = mmap(NULL, TOUCHED_PAGES * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED) return fail("mmap failed (%ld)", errno, 0);
    for (int page = 0; page < TOUCHED_PAGES; page++) pages[page * PAGE_SIZE] = 1;
    getrusage(RUSAGE_SELF, &after);
    if (after.ru_minflt - before.ru_minflt < TOUCHED_PAGES) return fail("touching %ld fresh pages added %ld minor faults", TOUCHED_PAGES, after.ru_minflt - before.ru_minflt);
    long megabytes = RESIDENT_MEGABYTES * 256L;
    char *large = mmap(NULL, megabytes * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (large == MAP_FAILED) return fail("mmap of %ld MiB failed (%ld)", RESIDENT_MEGABYTES, errno);
    for (long page = 0; page < megabytes; page++) large[page * PAGE_SIZE] = 1;
    getrusage(RUSAGE_SELF, &after);
    if (after.ru_maxrss < RESIDENT_MEGABYTES * KILOBYTES_PER_MEGABYTE) return fail("ru_maxrss %ld kB after touching %ld MiB", after.ru_maxrss, RESIDENT_MEGABYTES);
    munmap(large, megabytes * PAGE_SIZE);
    struct rusage released;
    getrusage(RUSAGE_SELF, &released);
    if (released.ru_maxrss < after.ru_maxrss) return fail("ru_maxrss fell from %ld to %ld kB after munmap", after.ru_maxrss, released.ru_maxrss);
    return 1;
}

static int switch_checks(void) {
    struct rusage before, after;
    getrusage(RUSAGE_THREAD, &before);
    for (int round = 0; round < 5; round++) usleep(2000);
    getrusage(RUSAGE_THREAD, &after);
    if (after.ru_nvcsw - before.ru_nvcsw < 5) return fail("five sleeps added %ld voluntary switches (%ld)", after.ru_nvcsw - before.ru_nvcsw, 0);
    return 1;
}

static int accounting_checks(void) {
    return own_time_checks() && child_checks() && memory_checks() && switch_checks();
}

int main(void) {
    report("ACCOUNTING", accounting_checks());
    return 0;
}
