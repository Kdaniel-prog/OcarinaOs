/* Gaming kernel ABI test (glibc -static, run inside OcarinaOs by make test step 6): descriptor limits, futex_waitv; see docs/testing.md. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MANY_DESCRIPTORS       100000
#define RAISED_SOFT_LIMIT      131072
#define HIGH_DESCRIPTOR        120000
#define LINUX_NR_OPEN          1048576
#define SMALL_SOFT_LIMIT       64
#define DETAIL_LENGTH          128
#define WAITV_THREADS          64
#define WAITV_WORDS            8
#define WAITV_WOKEN_WORD       5
#define TIMEOUT_SECONDS        5
#define SHORT_TIMEOUT_NANOSECONDS 20000000L
#define SETTLE_NANOSECONDS     100000000L
#define NANOSECONDS_PER_SECOND 1000000000L

static char detail[DETAIL_LENGTH];

static void report(const char *area, int passed) {
    printf("OCARINA-ABI-%s-%s%s%s\n", area, passed ? "OK" : "FAIL", passed ? "" : ": ", passed ? "" : detail);
    fflush(stdout);
}

static int failed(const char *what) {
    snprintf(detail, sizeof(detail), "%s (errno %d)", what, errno);
    return 0;
}

static int child_exit_code(pid_t child) {
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

/* ── Descriptor table: grows past 100,000 descriptors after setrlimit ── */

static int descriptors_open_many(int *descriptors) {
    for (int index = 0; index < MANY_DESCRIPTORS; index++) {
        descriptors[index] = eventfd(0, EFD_CLOEXEC);
        if (descriptors[index] < 0) {
            while (index--) close(descriptors[index]);
            return failed("eventfd number N after raising RLIMIT_NOFILE");
        }
    }
    return 1;
}

static int descriptor_limits_hold(void) {
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit) != 0 || limit.rlim_cur != 1024 || limit.rlim_max < 524288)
        return failed("default RLIMIT_NOFILE is not 1024 soft, 524288 hard");
    struct rlimit too_high = { LINUX_NR_OPEN + 1, LINUX_NR_OPEN + 1 };
    if (setrlimit(RLIMIT_NOFILE, &too_high) == 0 || errno != EPERM) return failed("RLIMIT_NOFILE above nr_open accepted");
    struct rlimit small = { SMALL_SOFT_LIMIT, limit.rlim_max };
    if (setrlimit(RLIMIT_NOFILE, &small) != 0) return failed("lower RLIMIT_NOFILE");
    if (dup2(0, SMALL_SOFT_LIMIT) != -1 || errno != EBADF) return failed("dup2 at the soft limit is not EBADF");
    if (fcntl(0, F_DUPFD, SMALL_SOFT_LIMIT) != -1 || errno != EINVAL) return failed("F_DUPFD at the soft limit is not EINVAL");
    int opened[SMALL_SOFT_LIMIT + 1], count = 0;
    while (count <= SMALL_SOFT_LIMIT && (opened[count] = eventfd(0, EFD_CLOEXEC)) >= 0) count++;
    int exhausted = count <= SMALL_SOFT_LIMIT && errno == EMFILE;
    while (count--) close(opened[count]);
    return exhausted || failed("descriptors past the soft limit, or not EMFILE");
}

static int descriptors_grow(void) {
    int *descriptors = malloc(sizeof(int) * MANY_DESCRIPTORS);
    struct rlimit raised = { RAISED_SOFT_LIMIT, 524288 };
    if (!descriptors || setrlimit(RLIMIT_NOFILE, &raised) != 0) return failed("raise RLIMIT_NOFILE");
    if (!descriptors_open_many(descriptors)) { free(descriptors); return 0; }
    int passed = descriptors[MANY_DESCRIPTORS - 1] < MANY_DESCRIPTORS + SMALL_SOFT_LIMIT || failed("descriptors are not the lowest free");
    if (passed && dup2(descriptors[0], HIGH_DESCRIPTOR) != HIGH_DESCRIPTOR) passed = failed("dup2 to a high descriptor");
    if (passed) {
        pid_t child = fork();
        if (child == 0) _exit(fcntl(HIGH_DESCRIPTOR, F_GETFD) == 0 && close(descriptors[MANY_DESCRIPTORS / 2]) == 0 ? 0 : 1);
        if (child_exit_code(child) != 0) passed = failed("a forked child does not see the grown table");
    }
    close(HIGH_DESCRIPTOR);
    for (int index = 0; index < MANY_DESCRIPTORS; index++) close(descriptors[index]);
    int reused = eventfd(0, EFD_CLOEXEC);
    if (passed && reused != descriptors[0]) passed = failed("the first descriptor is not free again");
    close(reused);
    free(descriptors);
    return passed;
}

static void test_descriptor_limits(void) {
    report("FD-LIMIT", descriptor_limits_hold() && descriptors_grow());
}

/* ── futex_waitv: 64 threads each wait on 8 words, one word wakes them all ── */

static uint32_t waitv_words[WAITV_WORDS];
static int waitv_ready;

static struct timespec absolute_time(clockid_t clock, long nanoseconds) {
    struct timespec now;
    clock_gettime(clock, &now);
    now.tv_nsec += nanoseconds % NANOSECONDS_PER_SECOND;
    now.tv_sec += nanoseconds / NANOSECONDS_PER_SECOND + now.tv_nsec / NANOSECONDS_PER_SECOND;
    now.tv_nsec %= NANOSECONDS_PER_SECOND;
    return now;
}

static long futex_waitv_call(struct futex_waitv *waiters, unsigned count, const struct timespec *timeout, clockid_t clock) {
    return syscall(SYS_futex_waitv, waiters, count, 0, timeout, clock);
}

static void waitv_vector(struct futex_waitv *waiters, uint32_t *words, unsigned count) {
    for (unsigned index = 0; index < count; index++)
        waiters[index] = (struct futex_waitv){ .val = 0, .uaddr = (uintptr_t)&words[index], .flags = FUTEX_32 | FUTEX_PRIVATE_FLAG };
}

/* Returns the woken index, or the index of the changed word when the wake came before the wait (EAGAIN). */
static void *waitv_thread(void *argument) {
    (void)argument;
    struct futex_waitv waiters[WAITV_WORDS];
    waitv_vector(waiters, waitv_words, WAITV_WORDS);
    struct timespec timeout = absolute_time(CLOCK_MONOTONIC, TIMEOUT_SECONDS * NANOSECONDS_PER_SECOND);
    __atomic_add_fetch(&waitv_ready, 1, __ATOMIC_SEQ_CST);
    long result = futex_waitv_call(waiters, WAITV_WORDS, &timeout, CLOCK_MONOTONIC);
    if (result < 0 && errno == EAGAIN) result = __atomic_load_n(&waitv_words[WAITV_WOKEN_WORD], __ATOMIC_SEQ_CST) ? WAITV_WOKEN_WORD : -1;
    return (void *)result;
}

static int waitv_errors_match(void) {
    uint32_t words[2] = { 0, 1 };
    struct futex_waitv waiters[FUTEX_WAITV_MAX + 1];
    waitv_vector(waiters, words, 2);
    struct timespec expired = absolute_time(CLOCK_MONOTONIC, SHORT_TIMEOUT_NANOSECONDS);
    if (futex_waitv_call(waiters, 2, &expired, CLOCK_MONOTONIC) != -1 || errno != EAGAIN) return failed("a changed word is not EAGAIN");
    words[1] = 0;
    if (futex_waitv_call(waiters, 2, &expired, CLOCK_MONOTONIC) != -1 || errno != ETIMEDOUT) return failed("no ETIMEDOUT (monotonic)");
    struct timespec wall = absolute_time(CLOCK_REALTIME, SHORT_TIMEOUT_NANOSECONDS);
    if (futex_waitv_call(waiters, 2, &wall, CLOCK_REALTIME) != -1 || errno != ETIMEDOUT) return failed("no ETIMEDOUT (realtime)");
    if (futex_waitv_call(waiters, 2, &wall, CLOCK_BOOTTIME) != -1 || errno != EINVAL) return failed("CLOCK_BOOTTIME accepted");
    if (futex_waitv_call(waiters, 0, &wall, CLOCK_MONOTONIC) != -1 || errno != EINVAL) return failed("zero waiters accepted");
    if (futex_waitv_call(waiters, FUTEX_WAITV_MAX + 1, &wall, CLOCK_MONOTONIC) != -1 || errno != EINVAL) return failed("129 waiters accepted");
    waiters[1].flags = FUTEX_PRIVATE_FLAG;
    if (futex_waitv_call(waiters, 2, &wall, CLOCK_MONOTONIC) != -1 || errno != EINVAL) return failed("an 8-bit futex accepted");
    waiters[1].flags = FUTEX_32;
    waiters[1].uaddr += 1;
    if (futex_waitv_call(waiters, 2, &wall, CLOCK_MONOTONIC) != -1 || errno != EINVAL) return failed("a misaligned word accepted");
    return 1;
}

static int waitv_wakes_threads(void) {
    pthread_t threads[WAITV_THREADS];
    for (int index = 0; index < WAITV_THREADS; index++)
        if (pthread_create(&threads[index], NULL, waitv_thread, NULL) != 0) return failed("pthread_create");
    while (__atomic_load_n(&waitv_ready, __ATOMIC_SEQ_CST) < WAITV_THREADS) sched_yield();
    nanosleep(&(struct timespec){ 0, SETTLE_NANOSECONDS }, NULL);
    __atomic_store_n(&waitv_words[WAITV_WOKEN_WORD], 1, __ATOMIC_SEQ_CST);
    long woken = syscall(SYS_futex, &waitv_words[WAITV_WOKEN_WORD], FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
    int passed = woken > 0 || failed("FUTEX_WAKE woke no futex_waitv waiter");
    for (int index = 0; index < WAITV_THREADS; index++) {
        void *result;
        pthread_join(threads[index], &result);
        if (passed && (long)result != WAITV_WOKEN_WORD) passed = failed("a thread did not return the woken index");
    }
    return passed;
}

static void test_futex_waitv(void) {
    report("FUTEX-WAITV", waitv_errors_match() && waitv_wakes_threads());
}

int main(void) {
    test_descriptor_limits();
    test_futex_waitv();
    return 0;
}
