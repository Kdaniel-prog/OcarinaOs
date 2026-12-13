/* Gaming kernel ABI test (glibc -static, run inside OcarinaOs by make test step 6): descriptor limits, futex_waitv, PI futexes; see docs/testing.md. */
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
#define PI_THREADS             4
#define PI_ITERATIONS          2000
#define OWNER_HOLD_NANOSECONDS 100000000L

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

/* ── Priority-inheritance futexes: raw calls, glibc PTHREAD_PRIO_INHERIT mutexes, owner death, requeue ── */

static long futex_call(uint32_t *word, int operation, uint32_t value, const struct timespec *timeout, uint32_t *second, uint32_t third) {
    return syscall(SYS_futex, word, operation, value, timeout, second, third);
}

static uint32_t own_tid(void) { return (uint32_t)syscall(SYS_gettid); }

static uint32_t pi_word, requeue_condition;
static uint32_t pi_thread_tid;
static long pi_thread_result;

static void *pi_locker(void *argument) {
    int operation = (int)(intptr_t)argument;
    __atomic_store_n(&pi_thread_tid, own_tid(), __ATOMIC_SEQ_CST);
    if (operation == FUTEX_WAIT_REQUEUE_PI) pi_thread_result = futex_call(&requeue_condition, operation, 0, NULL, &pi_word, 0);
    else pi_thread_result = futex_call(&pi_word, operation, 0, NULL, NULL, 0);
    if (pi_thread_result == 0 && (__atomic_load_n(&pi_word, __ATOMIC_SEQ_CST) & FUTEX_TID_MASK) != own_tid()) pi_thread_result = -2;
    if (pi_thread_result == 0 && futex_call(&pi_word, FUTEX_UNLOCK_PI, 0, NULL, NULL, 0) != 0) pi_thread_result = -3;
    return NULL;
}

/* Waits until the other thread sleeps in the kernel: /proc is not needed, the word shows FUTEX_WAITERS. */
static int pi_handed_over(pthread_t thread) {
    for (int step = 0; step < 100 && !(__atomic_load_n(&pi_word, __ATOMIC_SEQ_CST) & FUTEX_WAITERS); step++)
        nanosleep(&(struct timespec){ 0, SHORT_TIMEOUT_NANOSECONDS }, NULL);
    long unlocked = futex_call(&pi_word, FUTEX_UNLOCK_PI, 0, NULL, NULL, 0);
    pthread_join(thread, NULL);
    return unlocked == 0 && pi_thread_result == 0 && pi_word == 0;
}

static int pi_raw_calls(void) {
    pi_word = 0;
    if (futex_call(&pi_word, FUTEX_LOCK_PI, 0, NULL, NULL, 0) != 0 || pi_word != own_tid()) return failed("LOCK_PI on a free word");
    if (futex_call(&pi_word, FUTEX_LOCK_PI, 0, NULL, NULL, 0) != -1 || errno != EDEADLK) return failed("relocking is not EDEADLK");
    struct timespec soon = absolute_time(CLOCK_MONOTONIC, SHORT_TIMEOUT_NANOSECONDS);
    pid_t child = fork();
    if (child == 0) {
        int busy = futex_call(&pi_word, FUTEX_TRYLOCK_PI, 0, NULL, NULL, 0) == -1 && errno == EAGAIN;
        int timed_out = futex_call(&pi_word, FUTEX_LOCK_PI2, 0, &soon, NULL, 0) == -1 && errno == ETIMEDOUT;
        int not_owner = futex_call(&pi_word, FUTEX_UNLOCK_PI, 0, NULL, NULL, 0) == -1 && errno == EPERM;
        _exit(busy && timed_out && not_owner ? 0 : 1);
    }
    if (child_exit_code(child) != 0) return failed("TRYLOCK_PI, LOCK_PI2 timeout or foreign UNLOCK_PI");
    if (futex_call(&pi_word, FUTEX_LOCK_PI | FUTEX_CLOCK_REALTIME, 0, NULL, NULL, 0) != -1 || errno != ENOSYS)
        return failed("LOCK_PI with FUTEX_CLOCK_REALTIME is not ENOSYS");
    pthread_t thread;
    pthread_create(&thread, NULL, pi_locker, (void *)(intptr_t)FUTEX_LOCK_PI);
    return pi_handed_over(thread) || failed("UNLOCK_PI did not hand the word to the waiter");
}

static int pi_requeue(void) {
    pthread_t thread;
    requeue_condition = 0;
    pi_word = 0;
    pi_thread_tid = 0;
    pthread_create(&thread, NULL, pi_locker, (void *)(intptr_t)FUTEX_WAIT_REQUEUE_PI);
    while (!__atomic_load_n(&pi_thread_tid, __ATOMIC_SEQ_CST)) sched_yield();
    nanosleep(&(struct timespec){ 0, SETTLE_NANOSECONDS }, NULL);
    long moved = futex_call(&requeue_condition, FUTEX_CMP_REQUEUE_PI, 1, (void *)(intptr_t)INT_MAX, &pi_word, 0);
    pthread_join(thread, NULL);
    if (moved != 1 || pi_thread_result != 0) return failed("CMP_REQUEUE_PI to a free word");
    if (futex_call(&pi_word, FUTEX_LOCK_PI, 0, NULL, NULL, 0) != 0) return failed("LOCK_PI before the second requeue");
    pi_thread_tid = 0;
    pthread_create(&thread, NULL, pi_locker, (void *)(intptr_t)FUTEX_WAIT_REQUEUE_PI);
    while (!__atomic_load_n(&pi_thread_tid, __ATOMIC_SEQ_CST)) sched_yield();
    nanosleep(&(struct timespec){ 0, SETTLE_NANOSECONDS }, NULL);
    moved = futex_call(&requeue_condition, FUTEX_CMP_REQUEUE_PI, 1, (void *)(intptr_t)INT_MAX, &pi_word, 0);
    if (moved != 1) return failed("CMP_REQUEUE_PI onto an owned word");
    return pi_handed_over(thread) || failed("a requeued waiter did not get the word");
}

static pthread_mutex_t pi_mutex, robust_mutex;
static long pi_counter;

static void *pi_mutex_worker(void *argument) {
    (void)argument;
    for (int iteration = 0; iteration < PI_ITERATIONS; iteration++) {
        pthread_mutex_lock(&pi_mutex);
        pi_counter++;
        pthread_mutex_unlock(&pi_mutex);
    }
    return NULL;
}

static void *robust_owner(void *argument) {
    (void)argument;
    pthread_mutex_lock(&robust_mutex);
    nanosleep(&(struct timespec){ 0, OWNER_HOLD_NANOSECONDS }, NULL);
    return NULL;   /* exits holding the mutex */
}

static int pi_mutexes(void) {
    pthread_mutexattr_t attributes;
    pthread_mutexattr_init(&attributes);
    pthread_mutexattr_setprotocol(&attributes, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&pi_mutex, &attributes);
    pthread_t threads[PI_THREADS];
    for (int index = 0; index < PI_THREADS; index++) pthread_create(&threads[index], NULL, pi_mutex_worker, NULL);
    for (int index = 0; index < PI_THREADS; index++) pthread_join(threads[index], NULL);
    if (pi_counter != PI_THREADS * PI_ITERATIONS) return failed("PTHREAD_PRIO_INHERIT mutex lost an increment");
    pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST);
    pthread_mutex_init(&robust_mutex, &attributes);
    pthread_t owner;
    pthread_create(&owner, NULL, robust_owner, NULL);
    nanosleep(&(struct timespec){ 0, OWNER_HOLD_NANOSECONDS / 2 }, NULL);
    int locked = pthread_mutex_lock(&robust_mutex);
    pthread_join(owner, NULL);
    if (locked != EOWNERDEAD) return failed("a waiter on a robust PI mutex whose owner died did not get EOWNERDEAD");
    pthread_mutex_consistent(&robust_mutex);
    pthread_mutex_unlock(&robust_mutex);
    return 1;
}

static void test_priority_inheritance(void) {
    report("PI-FUTEX", pi_raw_calls() && pi_requeue() && pi_mutexes());
}

int main(void) {
    test_descriptor_limits();
    test_futex_waitv();
    test_priority_inheritance();
    return 0;
}
