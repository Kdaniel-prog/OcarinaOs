/* Gaming kernel ABI test (glibc -static, run inside OcarinaOs by make test step 6): descriptor limits, futex_waitv, PI futexes, /dev/ntsync, cgroup v2; see docs/testing.md. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <linux/falloc.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "ntsync_uapi.h"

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
#define NTSYNC_MAX_WAIT_COUNT  64
#define NTSYNC_WAIT_MILLISECONDS 5000
#define BLOCKED_MILLISECONDS   100
#define WOKEN_MILLISECONDS     2000
#define NANOSECONDS_PER_MILLISECOND 1000000L
#define DEAD_BEEF              0xdeadbeef
#define CGROUP_ROOT            "/sys/fs/cgroup"
#define CGROUP_TEST            CGROUP_ROOT "/ocarina-test"
#define CGROUP_TEST_LINE       "0::/ocarina-test\n"
#define CGROUP2_SUPER_MAGIC 0x63677270
#define CGROUP_FREEZE CGROUP_TEST "/freeze"
#define CGROUP_DELEGATED CGROUP_TEST "/delegated"
#define CLONE_NEWCGROUP_FLAG 0x02000000
#define DELEGATE_USER 1000
#define EVENT_WAIT_MILLISECONDS 2000
#define FREEZE_OBSERVE_NANOSECONDS 200000000L
#define CGROUP_FAIR_LIGHT      CGROUP_ROOT "/ocarina-fair-light"
#define CGROUP_FAIR_HEAVY      CGROUP_ROOT "/ocarina-fair-heavy"
#define FAIR_HEAVY_SPINNERS    8
#define FAIR_SPIN_NANOSECONDS  800000000L
#define CLONE_INTO_CGROUP      0x200000000ULL
#define CLONE_ARGS_SIZE_VER0   64
#define TEXT_CAPACITY          256
#define SPIN_NANOSECONDS       300000000L
#define THROTTLED_USAGE_LIMIT_MICROSECONDS 180000   /* cpu.max 10 % of 300 ms, plus a 10 ms tick of overrun per period */

static char detail[DETAIL_LENGTH];

static void report(const char *area, int passed) {
    printf("OCARINA-ABI-%s-%s%s%s\n", area, passed ? "OK" : "FAIL", passed ? "" : ": ", passed ? "" : detail);
    fflush(stdout);
}

static void skip(const char *area, const char *reason) {
    printf("OCARINA-ABI-%s-SKIP: %s\n", area, reason);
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

/* ── /dev/ntsync: the cases of Linux tools/testing/selftests/drivers/ntsync ── */


static int ntsync_device, ntsync_alert, checks_passed;

/* Records the first failed check (with its line) and keeps going, like the selftest's EXPECT_*. */
#define EXPECT(condition) expect_line((condition), __LINE__)
static void expect_line(int condition, int line) {
    if (condition || !checks_passed) return;
    checks_passed = 0;
    snprintf(detail, sizeof(detail), "check at gaming_abi_test.c:%d (errno %d)", line, errno);
}

static int fails(int result, int error) { return result == -1 && errno == error; }

static int create_semaphore(uint32_t count, uint32_t maximum) {
    struct ntsync_sem_args arguments = { count, maximum };
    return ioctl(ntsync_device, NTSYNC_IOC_CREATE_SEM, &arguments);
}

static int create_mutex(uint32_t owner, uint32_t count) {
    struct ntsync_mutex_args arguments = { owner, count };
    return ioctl(ntsync_device, NTSYNC_IOC_CREATE_MUTEX, &arguments);
}

static int create_event(uint32_t manual, uint32_t signaled) {
    struct ntsync_event_args arguments = { manual, signaled };
    return ioctl(ntsync_device, NTSYNC_IOC_CREATE_EVENT, &arguments);
}

static int semaphore_is(int semaphore, uint32_t count, uint32_t maximum) {
    struct ntsync_sem_args state = { DEAD_BEEF, DEAD_BEEF };
    return ioctl(semaphore, NTSYNC_IOC_SEM_READ, &state) == 0 && state.count == count && state.max == maximum;
}

static int mutex_is(int mutex, uint32_t count, uint32_t owner) {
    struct ntsync_mutex_args state = { DEAD_BEEF, DEAD_BEEF };
    return ioctl(mutex, NTSYNC_IOC_MUTEX_READ, &state) == 0 && state.count == count && state.owner == owner;
}

static int event_is(int event, uint32_t signaled, uint32_t manual) {
    struct ntsync_event_args state = { DEAD_BEEF, DEAD_BEEF };
    return ioctl(event, NTSYNC_IOC_EVENT_READ, &state) == 0 && state.signaled == signaled && state.manual == manual;
}

static int semaphore_release(int semaphore, uint32_t count, uint32_t *previous) {
    *previous = count;
    return ioctl(semaphore, NTSYNC_IOC_SEM_RELEASE, previous);
}

static int mutex_unlock(int mutex, uint32_t owner, uint32_t *previous) {
    struct ntsync_mutex_args arguments = { owner, DEAD_BEEF };
    int result = ioctl(mutex, NTSYNC_IOC_MUTEX_UNLOCK, &arguments);
    *previous = arguments.count;
    return result;
}

static int event_ioctl(int event, unsigned long request, uint32_t *previous) {
    *previous = DEAD_BEEF;
    return ioctl(event, request, previous);
}

/* A wait that times out at once (the selftest passes the current monotonic time); ntsync_alert is the alert event. */
static int wait_objects(unsigned long request, uint32_t count, const int *objects, uint32_t owner_and_index[2]) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    struct ntsync_wait_args arguments = { .timeout = (uint64_t)now.tv_sec * NANOSECONDS_PER_SECOND + (uint64_t)now.tv_nsec,
        .objs = (uintptr_t)objects, .count = count, .index = DEAD_BEEF, .owner = owner_and_index[0], .alert = (uint32_t)ntsync_alert };
    int result = ioctl(ntsync_device, request, &arguments);
    owner_and_index[1] = arguments.index;
    return result;
}

static int wait_any(uint32_t count, const int *objects, uint32_t owner, uint32_t *index) {
    uint32_t owner_and_index[2] = { owner, 0 };
    int result = wait_objects(NTSYNC_IOC_WAIT_ANY, count, objects, owner_and_index);
    *index = owner_and_index[1];
    return result;
}

static int wait_all(uint32_t count, const int *objects, uint32_t owner, uint32_t *index) {
    uint32_t owner_and_index[2] = { owner, 0 };
    int result = wait_objects(NTSYNC_IOC_WAIT_ALL, count, objects, owner_and_index);
    *index = owner_and_index[1];
    return result;
}

static void ntsync_semaphore_state(void) {
    uint32_t count, index;
    EXPECT(fails(create_semaphore(3, 2), EINVAL));
    int semaphore = create_semaphore(2, 2);
    EXPECT(semaphore >= 0 && semaphore_is(semaphore, 2, 2));
    EXPECT(semaphore_release(semaphore, 0, &count) == 0 && count == 2 && semaphore_is(semaphore, 2, 2));
    EXPECT(fails(semaphore_release(semaphore, 1, &count), EOVERFLOW) && semaphore_is(semaphore, 2, 2));
    EXPECT(wait_any(1, &semaphore, 123, &index) == 0 && index == 0 && semaphore_is(semaphore, 1, 2));
    EXPECT(wait_any(1, &semaphore, 123, &index) == 0 && index == 0 && semaphore_is(semaphore, 0, 2));
    EXPECT(fails(wait_any(1, &semaphore, 123, &index), ETIMEDOUT));
    EXPECT(fails(semaphore_release(semaphore, 3, &count), EOVERFLOW) && semaphore_is(semaphore, 0, 2));
    EXPECT(semaphore_release(semaphore, 2, &count) == 0 && count == 0 && semaphore_is(semaphore, 2, 2));
    EXPECT(wait_any(1, &semaphore, 123, &index) == 0 && wait_any(1, &semaphore, 123, &index) == 0);
    EXPECT(semaphore_release(semaphore, 1, &count) == 0 && count == 0 && semaphore_is(semaphore, 1, 2));
    EXPECT(fails(semaphore_release(semaphore, ~0u, &count), EOVERFLOW) && semaphore_is(semaphore, 1, 2));
    close(semaphore);
}

static int mutex_reads_dead(int mutex) {
    struct ntsync_mutex_args state = { DEAD_BEEF, DEAD_BEEF };
    return fails(ioctl(mutex, NTSYNC_IOC_MUTEX_READ, &state), EOWNERDEAD) && state.count == 0 && state.owner == 0;
}

static void ntsync_mutex_state(void) {
    uint32_t count, index, owner;
    EXPECT(fails(create_mutex(123, 0), EINVAL) && fails(create_mutex(0, 2), EINVAL));
    int mutex = create_mutex(123, 2);
    EXPECT(mutex >= 0 && mutex_is(mutex, 2, 123));
    EXPECT(fails(mutex_unlock(mutex, 0, &count), EINVAL));
    EXPECT(fails(mutex_unlock(mutex, 456, &count), EPERM) && mutex_is(mutex, 2, 123));
    EXPECT(mutex_unlock(mutex, 123, &count) == 0 && count == 2 && mutex_is(mutex, 1, 123));
    EXPECT(mutex_unlock(mutex, 123, &count) == 0 && count == 1 && mutex_is(mutex, 0, 0));
    EXPECT(fails(mutex_unlock(mutex, 123, &count), EPERM));
    EXPECT(wait_any(1, &mutex, 456, &index) == 0 && index == 0 && mutex_is(mutex, 1, 456));
    EXPECT(wait_any(1, &mutex, 456, &index) == 0 && index == 0 && mutex_is(mutex, 2, 456));
    EXPECT(mutex_unlock(mutex, 456, &count) == 0 && count == 2 && mutex_is(mutex, 1, 456));
    EXPECT(fails(wait_any(1, &mutex, 123, &index), ETIMEDOUT));
    owner = 0;
    EXPECT(fails(ioctl(mutex, NTSYNC_IOC_MUTEX_KILL, &owner), EINVAL));
    owner = 123;
    EXPECT(fails(ioctl(mutex, NTSYNC_IOC_MUTEX_KILL, &owner), EPERM) && mutex_is(mutex, 1, 456));
    owner = 456;
    EXPECT(ioctl(mutex, NTSYNC_IOC_MUTEX_KILL, &owner) == 0 && mutex_reads_dead(mutex) && mutex_reads_dead(mutex));
    EXPECT(fails(wait_any(1, &mutex, 123, &index), EOWNERDEAD) && index == 0 && mutex_is(mutex, 1, 123));
    owner = 123;
    EXPECT(ioctl(mutex, NTSYNC_IOC_MUTEX_KILL, &owner) == 0 && mutex_reads_dead(mutex));
    EXPECT(fails(wait_any(1, &mutex, 123, &index), EOWNERDEAD) && index == 0 && mutex_is(mutex, 1, 123));
    close(mutex);
    mutex = create_mutex(0, 0);
    EXPECT(mutex >= 0 && mutex_is(mutex, 0, 0));
    EXPECT(wait_any(1, &mutex, 123, &index) == 0 && index == 0 && mutex_is(mutex, 1, 123));
    close(mutex);
    mutex = create_mutex(123, ~0u);
    EXPECT(mutex >= 0 && mutex_is(mutex, ~0u, 123));
    EXPECT(fails(wait_any(1, &mutex, 123, &index), ETIMEDOUT));
    close(mutex);
}

static void ntsync_event_state(uint32_t manual) {
    uint32_t signaled, index;
    int event = create_event(manual, !manual);
    EXPECT(event >= 0 && event_is(event, !manual, manual));
    if (manual) {
        EXPECT(event_ioctl(event, NTSYNC_IOC_EVENT_SET, &signaled) == 0 && signaled == 0 && event_is(event, 1, 1));
    }
    EXPECT(event_ioctl(event, NTSYNC_IOC_EVENT_SET, &signaled) == 0 && signaled == 1 && event_is(event, 1, manual));
    EXPECT(wait_any(1, &event, 123, &index) == 0 && index == 0 && event_is(event, manual, manual));
    EXPECT(event_ioctl(event, NTSYNC_IOC_EVENT_RESET, &signaled) == 0 && signaled == manual && event_is(event, 0, manual));
    EXPECT(event_ioctl(event, NTSYNC_IOC_EVENT_RESET, &signaled) == 0 && signaled == 0 && event_is(event, 0, manual));
    EXPECT(fails(wait_any(1, &event, 123, &index), ETIMEDOUT));
    EXPECT(event_ioctl(event, NTSYNC_IOC_EVENT_SET, &signaled) == 0 && signaled == 0);
    EXPECT(event_ioctl(event, NTSYNC_IOC_EVENT_PULSE, &signaled) == 0 && signaled == 1 && event_is(event, 0, manual));
    EXPECT(event_ioctl(event, NTSYNC_IOC_EVENT_PULSE, &signaled) == 0 && signaled == 0 && event_is(event, 0, manual));
    close(event);
}

static void ntsync_wait_any_cases(void) {
    int objects[NTSYNC_MAX_WAIT_COUNT + 1];
    uint32_t index, count, owner;
    objects[0] = create_semaphore(2, 3);
    objects[1] = create_mutex(0, 0);
    EXPECT(wait_any(2, objects, 123, &index) == 0 && index == 0 && semaphore_is(objects[0], 1, 3) && mutex_is(objects[1], 0, 0));
    EXPECT(wait_any(2, objects, 123, &index) == 0 && index == 0 && semaphore_is(objects[0], 0, 3) && mutex_is(objects[1], 0, 0));
    EXPECT(wait_any(2, objects, 123, &index) == 0 && index == 1 && semaphore_is(objects[0], 0, 3) && mutex_is(objects[1], 1, 123));
    EXPECT(semaphore_release(objects[0], 1, &count) == 0 && count == 0);
    EXPECT(wait_any(2, objects, 123, &index) == 0 && index == 0 && semaphore_is(objects[0], 0, 3) && mutex_is(objects[1], 1, 123));
    EXPECT(wait_any(2, objects, 123, &index) == 0 && index == 1 && mutex_is(objects[1], 2, 123));
    EXPECT(fails(wait_any(2, objects, 456, &index), ETIMEDOUT));
    owner = 123;
    EXPECT(ioctl(objects[1], NTSYNC_IOC_MUTEX_KILL, &owner) == 0);
    EXPECT(fails(wait_any(2, objects, 456, &index), EOWNERDEAD) && index == 1);
    EXPECT(wait_any(2, objects, 456, &index) == 0 && index == 1);
    close(objects[1]);
    EXPECT(semaphore_release(objects[0], 2, &count) == 0 && count == 0);
    objects[1] = objects[0];
    EXPECT(wait_any(2, objects, 456, &index) == 0 && index == 0 && semaphore_is(objects[0], 1, 3));
    EXPECT(fails(wait_any(0, NULL, 456, &index), ETIMEDOUT));
    for (int slot = 1; slot < NTSYNC_MAX_WAIT_COUNT + 1; slot++) objects[slot] = objects[0];
    EXPECT(wait_any(NTSYNC_MAX_WAIT_COUNT, objects, 123, &index) == 0 && index == 0);
    EXPECT(fails(wait_any(NTSYNC_MAX_WAIT_COUNT + 1, objects, 123, &index), EINVAL));
    EXPECT(fails(wait_any((uint32_t)-1, objects, 123, &index), EINVAL));
    close(objects[0]);
}

static void ntsync_wait_all_cases(void) {
    int objects[2];
    uint32_t index, count, owner;
    objects[0] = create_semaphore(2, 3);
    objects[1] = create_mutex(0, 0);
    EXPECT(wait_all(2, objects, 123, &index) == 0 && index == 0 && semaphore_is(objects[0], 1, 3) && mutex_is(objects[1], 1, 123));
    EXPECT(fails(wait_all(2, objects, 456, &index), ETIMEDOUT) && semaphore_is(objects[0], 1, 3) && mutex_is(objects[1], 1, 123));
    EXPECT(wait_all(2, objects, 123, &index) == 0 && index == 0 && semaphore_is(objects[0], 0, 3) && mutex_is(objects[1], 2, 123));
    EXPECT(fails(wait_all(2, objects, 123, &index), ETIMEDOUT) && semaphore_is(objects[0], 0, 3) && mutex_is(objects[1], 2, 123));
    EXPECT(semaphore_release(objects[0], 3, &count) == 0 && count == 0);
    EXPECT(wait_all(2, objects, 123, &index) == 0 && index == 0 && semaphore_is(objects[0], 2, 3) && mutex_is(objects[1], 3, 123));
    owner = 123;
    EXPECT(ioctl(objects[1], NTSYNC_IOC_MUTEX_KILL, &owner) == 0);
    EXPECT(fails(wait_all(2, objects, 123, &index), EOWNERDEAD) && semaphore_is(objects[0], 1, 3) && mutex_is(objects[1], 1, 123));
    close(objects[1]);
    objects[1] = create_event(1, 1);
    EXPECT(wait_all(2, objects, 123, &index) == 0 && index == 0 && semaphore_is(objects[0], 0, 3) && event_is(objects[1], 1, 1));
    close(objects[1]);
    objects[1] = objects[0];
    EXPECT(fails(wait_all(2, objects, 123, &index), EINVAL));
    close(objects[0]);
}

typedef struct {
    unsigned long           request;
    struct ntsync_wait_args arguments;
    int                     result;
    int                     error;
} blocked_wait_t;

static void *blocked_wait_thread(void *argument) {
    blocked_wait_t *wait = argument;
    wait->result = ioctl(ntsync_device, wait->request, &wait->arguments);
    wait->error = errno;
    return NULL;
}

/* Starts a waiter with a timeout milliseconds away; 1 when it is still blocked after BLOCKED_MILLISECONDS. */
static int blocked_wait_start(blocked_wait_t *wait, pthread_t *thread, uint32_t milliseconds) {
    struct timespec now, join_deadline;
    clock_gettime(CLOCK_MONOTONIC, &now);
    wait->arguments.timeout = (uint64_t)now.tv_sec * NANOSECONDS_PER_SECOND + (uint64_t)now.tv_nsec +
                              (uint64_t)milliseconds * NANOSECONDS_PER_MILLISECOND;
    wait->arguments.index = DEAD_BEEF;
    pthread_create(thread, NULL, blocked_wait_thread, wait);
    join_deadline = absolute_time(CLOCK_REALTIME, BLOCKED_MILLISECONDS * NANOSECONDS_PER_MILLISECOND);
    return pthread_timedjoin_np(*thread, NULL, &join_deadline) == ETIMEDOUT;
}

/* 1 when the waiter finished in time with result and index. */
static int blocked_wait_ended(blocked_wait_t *wait, pthread_t thread, int result, uint32_t index) {
    struct timespec join_deadline = absolute_time(CLOCK_REALTIME, WOKEN_MILLISECONDS * NANOSECONDS_PER_MILLISECOND);
    if (pthread_timedjoin_np(thread, NULL, &join_deadline) != 0) return 0;
    if (result == -1) return wait->result == -1 && wait->error == ETIMEDOUT;
    return wait->result == result && wait->arguments.index == index;
}

static void ntsync_wake_any(void) {
    int objects[2];
    uint32_t count, index, signaled;
    pthread_t thread;
    objects[0] = create_semaphore(0, 3);
    objects[1] = create_mutex(123, 1);
    blocked_wait_t wait = { .request = NTSYNC_IOC_WAIT_ANY, .arguments = { .objs = (uintptr_t)objects, .count = 2, .owner = 456 } };
    EXPECT(blocked_wait_start(&wait, &thread, NTSYNC_WAIT_MILLISECONDS));
    EXPECT(semaphore_release(objects[0], 1, &count) == 0 && count == 0 && semaphore_is(objects[0], 0, 3));
    EXPECT(blocked_wait_ended(&wait, thread, 0, 0));
    EXPECT(wait_any(1, &objects[1], 123, &index) == 0 && index == 0);
    EXPECT(blocked_wait_start(&wait, &thread, NTSYNC_WAIT_MILLISECONDS));
    EXPECT(mutex_unlock(objects[1], 123, &count) == 0 && count == 2 && pthread_tryjoin_np(thread, NULL) == EBUSY);
    EXPECT(mutex_unlock(objects[1], 123, &count) == 0 && count == 1);
    EXPECT(blocked_wait_ended(&wait, thread, 0, 1) && mutex_is(objects[1], 1, 456));
    close(objects[1]);
    for (uint32_t manual = 0; manual <= 1; manual++) {
        objects[1] = create_event(manual, 0);
        EXPECT(blocked_wait_start(&wait, &thread, NTSYNC_WAIT_MILLISECONDS));
        EXPECT(event_ioctl(objects[1], NTSYNC_IOC_EVENT_SET, &signaled) == 0 && signaled == 0 && event_is(objects[1], manual, manual));
        EXPECT(blocked_wait_ended(&wait, thread, 0, 1));
        EXPECT(event_ioctl(objects[1], NTSYNC_IOC_EVENT_RESET, &signaled) == 0 && signaled == manual);
        EXPECT(blocked_wait_start(&wait, &thread, NTSYNC_WAIT_MILLISECONDS));
        EXPECT(event_ioctl(objects[1], NTSYNC_IOC_EVENT_PULSE, &signaled) == 0 && signaled == 0 && event_is(objects[1], 0, manual));
        EXPECT(blocked_wait_ended(&wait, thread, 0, 1));
        if (!manual) close(objects[1]);
    }
    wait.arguments.owner = 123;
    EXPECT(blocked_wait_start(&wait, &thread, 2 * BLOCKED_MILLISECONDS + WOKEN_MILLISECONDS / 2));
    close(objects[0]);
    close(objects[1]);
    EXPECT(blocked_wait_ended(&wait, thread, -1, 0));   /* closing the objects does not end the wait */
}

static void ntsync_wake_all(void) {
    int objects[4];
    uint32_t count, index, signaled;
    pthread_t thread;
    objects[0] = create_semaphore(0, 3);
    objects[1] = create_mutex(123, 1);
    objects[2] = create_event(1, 1);
    objects[3] = create_event(0, 1);
    blocked_wait_t wait = { .request = NTSYNC_IOC_WAIT_ALL, .arguments = { .objs = (uintptr_t)objects, .count = 4, .owner = 456 } };
    EXPECT(blocked_wait_start(&wait, &thread, NTSYNC_WAIT_MILLISECONDS));
    EXPECT(semaphore_release(objects[0], 1, &count) == 0 && count == 0 && pthread_tryjoin_np(thread, NULL) == EBUSY);
    EXPECT(semaphore_is(objects[0], 1, 3) && wait_any(1, &objects[0], 123, &index) == 0 && index == 0);
    EXPECT(mutex_unlock(objects[1], 123, &count) == 0 && count == 1 && pthread_tryjoin_np(thread, NULL) == EBUSY);
    EXPECT(mutex_is(objects[1], 0, 0));
    EXPECT(event_ioctl(objects[2], NTSYNC_IOC_EVENT_RESET, &signaled) == 0 && signaled == 1);
    EXPECT(semaphore_release(objects[0], 2, &count) == 0 && count == 0 && semaphore_is(objects[0], 2, 3));
    EXPECT(event_ioctl(objects[3], NTSYNC_IOC_EVENT_RESET, &signaled) == 0 && signaled == 1);
    EXPECT(event_ioctl(objects[2], NTSYNC_IOC_EVENT_SET, &signaled) == 0 && signaled == 0);
    EXPECT(event_ioctl(objects[3], NTSYNC_IOC_EVENT_SET, &signaled) == 0 && signaled == 0);
    EXPECT(semaphore_is(objects[0], 1, 3) && mutex_is(objects[1], 1, 456) && event_is(objects[2], 1, 1) && event_is(objects[3], 0, 0));
    EXPECT(blocked_wait_ended(&wait, thread, 0, 0));
    for (int slot = 0; slot < 4; slot++) close(objects[slot]);
}

static void ntsync_alerts(void) {
    int objects[2];
    uint32_t index, count, signaled;
    pthread_t thread;
    objects[0] = create_semaphore(0, 2);
    objects[1] = create_semaphore(1, 2);
    ntsync_alert = create_event(1, 1);
    EXPECT(wait_any(0, NULL, 123, &index) == 0 && index == 0);
    EXPECT(event_ioctl(ntsync_alert, NTSYNC_IOC_EVENT_RESET, &signaled) == 0 && fails(wait_any(0, NULL, 123, &index), ETIMEDOUT));
    EXPECT(event_ioctl(ntsync_alert, NTSYNC_IOC_EVENT_SET, &signaled) == 0);
    EXPECT(wait_any(2, objects, 123, &index) == 0 && index == 1);
    EXPECT(wait_any(2, objects, 123, &index) == 0 && index == 2);
    EXPECT(event_ioctl(ntsync_alert, NTSYNC_IOC_EVENT_RESET, &signaled) == 0);
    blocked_wait_t wait = { .request = NTSYNC_IOC_WAIT_ANY,
                            .arguments = { .objs = (uintptr_t)objects, .count = 2, .owner = 123, .alert = (uint32_t)ntsync_alert } };
    EXPECT(blocked_wait_start(&wait, &thread, NTSYNC_WAIT_MILLISECONDS));
    EXPECT(event_ioctl(ntsync_alert, NTSYNC_IOC_EVENT_SET, &signaled) == 0 && blocked_wait_ended(&wait, thread, 0, 2));
    close(ntsync_alert);
    ntsync_alert = create_event(0, 1);
    EXPECT(semaphore_release(objects[0], 1, &count) == 0);
    EXPECT(wait_any(2, objects, 123, &index) == 0 && index == 0);
    EXPECT(wait_any(2, objects, 123, &index) == 0 && index == 2);
    EXPECT(fails(wait_any(2, objects, 123, &index), ETIMEDOUT));
    close(ntsync_alert);
    EXPECT(semaphore_release(objects[0], 2, &count) == 0 && semaphore_release(objects[1], 1, &count) == 0);
    ntsync_alert = create_event(1, 1);
    EXPECT(wait_all(2, objects, 123, &index) == 0 && index == 0);
    EXPECT(wait_all(2, objects, 123, &index) == 0 && index == 2);
    EXPECT(event_ioctl(ntsync_alert, NTSYNC_IOC_EVENT_RESET, &signaled) == 0);
    wait.request = NTSYNC_IOC_WAIT_ALL;
    EXPECT(blocked_wait_start(&wait, &thread, NTSYNC_WAIT_MILLISECONDS));
    EXPECT(event_ioctl(ntsync_alert, NTSYNC_IOC_EVENT_SET, &signaled) == 0 && blocked_wait_ended(&wait, thread, 0, 2));
    close(ntsync_alert);
    ntsync_alert = 0;
    close(objects[0]);
    close(objects[1]);
}

static void test_ntsync(void) {
    checks_passed = 1;
    ntsync_device = open("/dev/ntsync", O_CLOEXEC | O_RDONLY);
    if (ntsync_device < 0) { report("NTSYNC", failed("open /dev/ntsync")); return; }
    ntsync_semaphore_state();
    ntsync_mutex_state();
    ntsync_event_state(1);
    ntsync_event_state(0);
    ntsync_wait_any_cases();
    ntsync_wait_all_cases();
    ntsync_wake_any();
    ntsync_wake_all();
    ntsync_alerts();
    close(ntsync_device);
    report("NTSYNC", checks_passed);
}

/* ── cgroup v2: the unified hierarchy at /sys/fs/cgroup (cgroup-v2.rst, systemd's and the runtimes' reads) ── */

struct clone_args_version_2 { uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls, set_tid, set_tid_size, cgroup; };

static int text_is(const char *path, const char *expected) {
    char text[TEXT_CAPACITY];
    int descriptor = open(path, O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) return 0;
    ssize_t length = read(descriptor, text, sizeof(text) - 1);
    close(descriptor);
    if (length < 0) return 0;
    text[length] = '\0';
    return strcmp(text, expected) == 0;
}

/* 0, or -errno of the open or the write. */
static int text_write(const char *path, const char *text) {
    int descriptor = open(path, O_WRONLY | O_CLOEXEC);
    if (descriptor < 0) return -errno;
    ssize_t written = write(descriptor, text, strlen(text));
    int error = errno;
    close(descriptor);
    return written < 0 ? -error : 0;
}

/* The value after "key " in a flat-keyed file, or -1. */
static long long keyed_value(const char *path, const char *key) {
    char text[TEXT_CAPACITY * 2];
    int descriptor = open(path, O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) return -1;
    ssize_t length = read(descriptor, text, sizeof(text) - 1);
    close(descriptor);
    if (length < 0) return -1;
    text[length] = '\0';
    size_t key_length = strlen(key);
    for (char *line = text; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL)
        if (strncmp(line, key, key_length) == 0 && line[key_length] == ' ') return atoll(line + key_length + 1);
    return -1;
}

/* The "some" total of a pressure file when both lines have the Linux format, or -1. */
static long long pressure_some_total(const char *path) {
    char text[TEXT_CAPACITY];
    int descriptor = open(path, O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) return -1;
    ssize_t length = read(descriptor, text, sizeof(text) - 1);
    close(descriptor);
    if (length < 0) return -1;
    text[length] = '\0';
    char *total = strstr(text, " total=");
    if (strncmp(text, "some avg10=", 11) != 0 || !strstr(text, " avg60=") || !strstr(text, "\nfull avg10=") || !total) return -1;
    return atoll(total + 7);
}

static int directory_lists(const char *path, const char *name) {
    DIR *directory = opendir(path);
    if (!directory) return 0;
    int found = 0;
    for (struct dirent *entry; !found && (entry = readdir(directory)); ) found = strcmp(entry->d_name, name) == 0;
    closedir(directory);
    return found;
}

static void cgroup_hierarchy_cases(void) {
    EXPECT(text_is("/proc/self/cgroup", "0::/\n"));
    EXPECT(text_is(CGROUP_ROOT "/cgroup.controllers", "cpu io pids\n"));
    EXPECT(access(CGROUP_ROOT "/cgroup.type", F_OK) == -1 && errno == ENOENT);
    EXPECT(text_write(CGROUP_ROOT "/cgroup.subtree_control", "+cpu +io +pids") == 0);
    EXPECT(text_is(CGROUP_ROOT "/cgroup.subtree_control", "cpu io pids\n"));
    EXPECT(text_write(CGROUP_ROOT "/cgroup.subtree_control", "+nonexistent") == -EINVAL);
    EXPECT(mkdir(CGROUP_TEST, 0755) == 0);
    EXPECT(mkdir(CGROUP_TEST, 0755) == -1 && errno == EEXIST);
    EXPECT(mkdir(CGROUP_TEST "/cgroup.procs", 0755) == -1 && errno == EEXIST);
    EXPECT(text_is(CGROUP_TEST "/cgroup.controllers", "cpu io pids\n") && text_is(CGROUP_TEST "/cgroup.type", "domain\n"));
    EXPECT(text_is(CGROUP_TEST "/cgroup.events", "populated 0\nfrozen 0\n") && text_is(CGROUP_TEST "/cgroup.procs", ""));
    EXPECT(directory_lists(CGROUP_TEST, "cpu.weight") && directory_lists(CGROUP_TEST, "pids.max") && directory_lists(CGROUP_ROOT, "ocarina-test"));
    EXPECT(text_write(CGROUP_TEST "/cgroup.threads", "0") == -EOPNOTSUPP);
    EXPECT(text_write(CGROUP_TEST "/cgroup.controllers", "cpu") == -EACCES);
    EXPECT(mkdir(CGROUP_TEST "/nested", 0755) == 0 && text_is(CGROUP_TEST "/nested/cgroup.controllers", "\n"));
    EXPECT(keyed_value(CGROUP_TEST "/cgroup.stat", "nr_descendants") == 1);
    EXPECT(rmdir(CGROUP_TEST) == -1 && errno == EBUSY);
    EXPECT(rmdir(CGROUP_TEST "/nested") == 0 && keyed_value(CGROUP_TEST "/cgroup.stat", "nr_descendants") == 0);
}

static void cgroup_cpu_cases(void) {
    EXPECT(text_is(CGROUP_TEST "/cpu.weight", "100\n") && text_is(CGROUP_TEST "/cpu.max", "max 100000\n"));
    EXPECT(text_write(CGROUP_TEST "/cpu.weight", "50") == 0 && text_is(CGROUP_TEST "/cpu.weight", "50\n"));
    EXPECT(text_write(CGROUP_TEST "/cpu.weight", "0") == -ERANGE && text_write(CGROUP_TEST "/cpu.weight", "10001") == -ERANGE);
    EXPECT(text_write(CGROUP_TEST "/cpu.weight.nice", "-5") == 0 && text_is(CGROUP_TEST "/cpu.weight", "305\n"));
    EXPECT(text_is(CGROUP_TEST "/cpu.weight.nice", "-5\n") && text_write(CGROUP_TEST "/cpu.weight", "100") == 0);
    EXPECT(text_write(CGROUP_TEST "/cpu.max", "50000 200000") == 0 && text_is(CGROUP_TEST "/cpu.max", "50000 200000\n"));
    EXPECT(text_write(CGROUP_TEST "/cpu.max", "500") == -EINVAL && text_write(CGROUP_TEST "/cpu.max", "max") == 0);
    EXPECT(text_is(CGROUP_TEST "/cpu.max", "max 200000\n") && text_write(CGROUP_TEST "/cpu.max", "10000 100000") == 0);
}

static void spin_for(long nanoseconds) {
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    do clock_gettime(CLOCK_MONOTONIC, &now);
    while ((now.tv_sec - start.tv_sec) * NANOSECONDS_PER_SECOND + (now.tv_nsec - start.tv_nsec) < nanoseconds);
}

/* A child spinning in a cgroup limited to 10 % of a CPU gets throttled. */
static void cgroup_throttle_case(void) {
    pid_t child = fork();
    if (child == 0) {
        if (text_write(CGROUP_TEST "/cgroup.procs", "0") < 0) _exit(1);
        spin_for(SPIN_NANOSECONDS);
        _exit(0);
    }
    EXPECT(child_exit_code(child) == 0);
    long long usage = keyed_value(CGROUP_TEST "/cpu.stat", "usage_usec");
    EXPECT(usage > 0 && usage < THROTTLED_USAGE_LIMIT_MICROSECONDS && keyed_value(CGROUP_TEST "/cpu.stat", "nr_throttled") >= 1);
    EXPECT(text_write(CGROUP_TEST "/cpu.max", "max 100000") == 0);
}

static long nanoseconds_now(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * NANOSECONDS_PER_SECOND + now.tv_nsec;
}

/* A spinner pinned to CPU 0 in group until the shared end time. */
static pid_t fair_spinner_start(const char *group, long end) {
    pid_t child = fork();
    if (child != 0) return child;
    cpu_set_t first_cpu;
    CPU_ZERO(&first_cpu);
    CPU_SET(0, &first_cpu);
    char procs[TEXT_CAPACITY];
    snprintf(procs, sizeof(procs), "%s/cgroup.procs", group);
    if (sched_setaffinity(0, sizeof(first_cpu), &first_cpu) < 0 || text_write(procs, "0") < 0) _exit(1);
    spin_for(end - nanoseconds_now());
    _exit(0);
}

/* Group scheduling: a group with one spinner and a group with eight get about the same CPU time on one CPU. */
static void cgroup_fairness_case(void) {
    EXPECT(mkdir(CGROUP_FAIR_LIGHT, 0755) == 0 && mkdir(CGROUP_FAIR_HEAVY, 0755) == 0);
    long end = nanoseconds_now() + FAIR_SPIN_NANOSECONDS;
    pid_t children[FAIR_HEAVY_SPINNERS + 1];
    children[0] = fair_spinner_start(CGROUP_FAIR_LIGHT, end);
    for (int index = 1; index <= FAIR_HEAVY_SPINNERS; index++) children[index] = fair_spinner_start(CGROUP_FAIR_HEAVY, end);
    for (int index = 0; index <= FAIR_HEAVY_SPINNERS; index++) EXPECT(child_exit_code(children[index]) == 0);
    long long light = keyed_value(CGROUP_FAIR_LIGHT "/cpu.stat", "usage_usec");
    long long heavy = keyed_value(CGROUP_FAIR_HEAVY "/cpu.stat", "usage_usec");
    EXPECT(pressure_some_total(CGROUP_FAIR_HEAVY "/cpu.pressure") > 0 && pressure_some_total(CGROUP_ROOT "/cpu.pressure") > 0);
    EXPECT(pressure_some_total(CGROUP_FAIR_LIGHT "/io.pressure") == 0 && pressure_some_total(CGROUP_FAIR_LIGHT "/memory.pressure") == 0);
    int fair = light > 0 && heavy > 0 && light * 2 > heavy && heavy * 2 > light;
    if (!fair && checks_passed) {
        checks_passed = 0;
        snprintf(detail, sizeof(detail), "group fairness: one spinner %lld us, eight spinners %lld us", light, heavy);
    }
    EXPECT(rmdir(CGROUP_FAIR_LIGHT) == 0 && rmdir(CGROUP_FAIR_HEAVY) == 0);
}

/* The child joins, hits pids.max and reports over the pipe; the parent checks membership, then cgroup.kill ends it. */
static void cgroup_member_child(int report_pipe, int hold_pipe) {
    int joined = text_write(CGROUP_TEST "/cgroup.procs", "0") == 0 && text_is("/proc/self/cgroup", CGROUP_TEST_LINE);
    int limited = text_write(CGROUP_TEST "/pids.max", "1") == 0 && text_is(CGROUP_TEST "/pids.current", "1\n");
    pid_t refused = fork();
    if (refused == 0) _exit(0);
    char verdict = joined && limited && refused == -1 && errno == EAGAIN ? 'Y' : 'N';
    if (write(report_pipe, &verdict, 1) != 1) _exit(1);
    char ignored;
    if (read(hold_pipe, &ignored, 1) < 0) _exit(1);
    _exit(0);
}

static void cgroup_member_cases(void) {
    int report_pipe[2], hold_pipe[2];
    if (pipe2(report_pipe, O_CLOEXEC) < 0 || pipe2(hold_pipe, O_CLOEXEC) < 0) { EXPECT(0); return; }
    pid_t child = fork();
    if (child == 0) cgroup_member_child(report_pipe[1], hold_pipe[0]);
    char verdict = 0, expected_procs[32];
    EXPECT(read(report_pipe[0], &verdict, 1) == 1 && verdict == 'Y');
    snprintf(expected_procs, sizeof(expected_procs), "%d\n", (int)child);
    EXPECT(text_is(CGROUP_TEST "/cgroup.procs", expected_procs) && text_is(CGROUP_TEST "/cgroup.events", "populated 1\nfrozen 0\n"));
    EXPECT(keyed_value(CGROUP_TEST "/pids.events", "max") == 1 && text_is(CGROUP_TEST "/pids.peak", "1\n"));
    EXPECT(text_write(CGROUP_TEST "/cgroup.subtree_control", "+pids") == -EBUSY);   /* no internal processes */
    EXPECT(rmdir(CGROUP_TEST) == -1 && errno == EBUSY);
    EXPECT(text_write(CGROUP_TEST "/pids.max", "max") == 0 && text_write(CGROUP_TEST "/cgroup.kill", "2") == -ERANGE);
    EXPECT(text_write(CGROUP_TEST "/cgroup.kill", "1") == 0);
    int status = 0;
    EXPECT(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    EXPECT(text_is(CGROUP_TEST "/cgroup.events", "populated 0\nfrozen 0\n") && text_is(CGROUP_TEST "/pids.current", "0\n"));
    close(report_pipe[0]); close(report_pipe[1]); close(hold_pipe[0]); close(hold_pipe[1]);
}

/* â”€â”€ cgroup v2 for systemd: statfs, mountinfo, change notification, freeze, io, delegation, rename, namespaces â”€â”€ */

static int mountinfo_lists_cgroup2(void) {
    char text[4096];
    int descriptor = open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) return 0;
    ssize_t length = read(descriptor, text, sizeof(text) - 1);
    close(descriptor);
    if (length < 0) return 0;
    text[length] = '\0';
    return strstr(text, " /sys/fs/cgroup ") && strstr(text, " - cgroup2 cgroup2 ");
}

static void cgroup_filesystem_cases(void) {
    struct statfs information, root_information;
    EXPECT(statfs(CGROUP_ROOT, &information) == 0 && information.f_type == CGROUP2_SUPER_MAGIC);
    int descriptor = open(CGROUP_TEST "/cgroup.procs", O_RDONLY | O_CLOEXEC);
    EXPECT(descriptor >= 0 && fstatfs(descriptor, &information) == 0 && information.f_type == CGROUP2_SUPER_MAGIC);
    close(descriptor);
    EXPECT(statfs("/", &root_information) == 0 && root_information.f_type != CGROUP2_SUPER_MAGIC);
    EXPECT(mountinfo_lists_cgroup2());
}

/* The revents of one POLLPRI poll on a cgroup.events descriptor (0 = nothing within the wait). */
static int events_poll(int descriptor, int milliseconds) {
    struct pollfd request = { .fd = descriptor, .events = POLLPRI };
    return poll(&request, 1, milliseconds) == 1 ? request.revents : 0;
}

/* Reads cgroup.events from offset 0, which marks the change as seen. */
static int events_read(int descriptor, char *text, size_t capacity) {
    ssize_t length = lseek(descriptor, 0, SEEK_SET) == 0 ? read(descriptor, text, capacity - 1) : -1;
    if (length < 0) return 0;
    text[length] = '\0';
    return 1;
}

/* Waits for POLLPRI wake-ups until cgroup.events shows expected (both lines); 0 when it never does. */
static int events_wait_for(int descriptor, const char *expected) {
    char text[TEXT_CAPACITY];
    for (int attempt = 0; attempt < 8; attempt++) {
        if (events_read(descriptor, text, sizeof(text)) && strcmp(text, expected) == 0) return 1;
        if (!(events_poll(descriptor, EVENT_WAIT_MILLISECONDS) & POLLPRI)) return 0;
    }
    return 0;
}

static void pause_nanoseconds(long nanoseconds) {
    struct timespec duration = { 0, nanoseconds };
    nanosleep(&duration, NULL);
}

/* Counts in shared memory inside CGROUP_FREEZE until killed. */
static pid_t counter_child_start(volatile uint64_t *counter) {
    pid_t child = fork();
    if (child != 0) return child;
    if (text_write(CGROUP_FREEZE "/cgroup.procs", "0") < 0) _exit(1);
    for (;;) (*counter)++;
}

/* cgroup.events change notification by poll POLLPRI, and cgroup.freeze: the counting child stops, then runs again. */
static void cgroup_events_freeze_cases(void) {
    volatile uint64_t *counter = mmap(NULL, sizeof(*counter), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    EXPECT(counter != MAP_FAILED && mkdir(CGROUP_FREEZE, 0755) == 0);
    if (counter == MAP_FAILED) return;
    int events = open(CGROUP_FREEZE "/cgroup.events", O_RDONLY | O_CLOEXEC);
    EXPECT(events >= 0 && events_poll(events, 0) == 0 && text_is(CGROUP_FREEZE "/cgroup.freeze", "0\n"));
    pid_t child = counter_child_start(counter);
    EXPECT(events_wait_for(events, "populated 1\nfrozen 0\n"));
    EXPECT(events_poll(events, 0) == 0);
    EXPECT(text_write(CGROUP_FREEZE "/cgroup.freeze", "2") == -ERANGE && text_write(CGROUP_FREEZE "/cgroup.freeze", "x") == -EINVAL);
    EXPECT(text_write(CGROUP_FREEZE "/cgroup.freeze", "1") == 0 && text_is(CGROUP_FREEZE "/cgroup.freeze", "1\n"));
    EXPECT(events_wait_for(events, "populated 1\nfrozen 1\n"));
    uint64_t frozen_count = *counter;
    pause_nanoseconds(FREEZE_OBSERVE_NANOSECONDS);
    EXPECT(*counter == frozen_count);
    EXPECT(text_write(CGROUP_FREEZE "/cgroup.freeze", "0") == 0 && events_wait_for(events, "populated 1\nfrozen 0\n"));
    pause_nanoseconds(FREEZE_OBSERVE_NANOSECONDS);
    EXPECT(*counter > frozen_count);
    EXPECT(text_write(CGROUP_FREEZE "/cgroup.freeze", "1") == 0 && events_wait_for(events, "populated 1\nfrozen 1\n"));
    EXPECT(text_write(CGROUP_FREEZE "/cgroup.kill", "1") == 0);   /* a frozen group is still killed */
    int status = 0;
    EXPECT(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    EXPECT(events_wait_for(events, "populated 0\nfrozen 1\n"));
    EXPECT(text_write(CGROUP_FREEZE "/cgroup.freeze", "0") == 0 && events_wait_for(events, "populated 0\nfrozen 0\n"));
    close(events);
    EXPECT(rmdir(CGROUP_FREEZE) == 0);
    munmap((void *)counter, sizeof(*counter));
}

/* io.weight and io.max keep what is written for real devices only; io.stat counts the I/O that reached the disk. */
static void cgroup_io_cases(void) {
    EXPECT(text_is(CGROUP_TEST "/io.weight", "default 100\n") && text_is(CGROUP_TEST "/io.max", "") && text_is(CGROUP_TEST "/io.stat", ""));
    EXPECT(text_write(CGROUP_TEST "/io.weight", "default 200") == 0 && text_is(CGROUP_TEST "/io.weight", "default 200\n"));
    EXPECT(text_write(CGROUP_TEST "/io.weight", "50") == 0 && text_is(CGROUP_TEST "/io.weight", "default 50\n"));
    EXPECT(text_write(CGROUP_TEST "/io.weight", "0") == -EINVAL && text_write(CGROUP_TEST "/io.weight", "10001") == -EINVAL);
    EXPECT(text_write(CGROUP_TEST "/io.weight", "default") == 0 && text_is(CGROUP_TEST "/io.weight", "default 100\n"));
    EXPECT(text_write(CGROUP_TEST "/io.weight", "7:999 100") == -ENODEV && text_write(CGROUP_TEST "/io.max", "7:999 rbps=100") == -ENODEV);
    EXPECT(text_write(CGROUP_TEST "/io.max", "nonsense") == -EINVAL && text_write(CGROUP_TEST "/io.stat", "x") == -EACCES);
    DIR *mounts = opendir("/mnt");
    int has_disk = 0;
    for (struct dirent *entry; mounts && (entry = readdir(mounts));) has_disk |= entry->d_name[0] != '.';
    if (mounts) closedir(mounts);
    char text[TEXT_CAPACITY * 2];
    int descriptor = open(CGROUP_ROOT "/io.stat", O_RDONLY | O_CLOEXEC);
    ssize_t length = descriptor >= 0 ? read(descriptor, text, sizeof(text) - 1) : -1;
    if (descriptor >= 0) close(descriptor);
    if (length >= 0) text[length] = '\0';
    EXPECT(length >= 0 && (!has_disk || (length > 0 && strstr(text, " rbytes="))));   /* the mount probe read the disk as root */
}

/* A delegatee owns its cgroup: it makes children and moves itself, but nobody else, and it cannot reach the parent. */
static void cgroup_delegatee_child(int report_pipe, int go_pipe) {
    char ready = setgid(DELEGATE_USER) == 0 && setuid(DELEGATE_USER) == 0 ? 'Y' : 'N', go;
    if (write(report_pipe, &ready, 1) != 1 || read(go_pipe, &go, 1) != 1) _exit(1);
    char parent_text[16];
    snprintf(parent_text, sizeof(parent_text), "%d", (int)getppid());
    int made = mkdir(CGROUP_DELEGATED "/unit", 0755) == 0;
    int joined = text_write(CGROUP_DELEGATED "/unit/cgroup.procs", "0") == 0 && text_is("/proc/self/cgroup", "0::/ocarina-test/delegated/unit\n");
    int others_refused = text_write(CGROUP_DELEGATED "/unit/cgroup.procs", parent_text) == -EACCES;   /* another user's process */
    int parent_closed = text_write(CGROUP_ROOT "/cgroup.procs", "0") == -EACCES && text_write(CGROUP_DELEGATED "/cgroup.freeze", "1") == -EACCES;
    int escaped = text_write(CGROUP_TEST "/cgroup.procs", "0") == -EACCES;   /* needs write access to the common ancestor */
    int reads_stat = access(CGROUP_DELEGATED "/unit/cgroup.stat", R_OK) == 0;
    _exit(made && joined && others_refused && parent_closed && escaped && reads_stat ? 0 : 1);
}

static void cgroup_delegation_cases(void) {
    EXPECT(mkdir(CGROUP_DELEGATED, 0755) == 0);
    EXPECT(chown(CGROUP_DELEGATED, DELEGATE_USER, DELEGATE_USER) == 0);
    EXPECT(chown(CGROUP_DELEGATED "/cgroup.procs", DELEGATE_USER, DELEGATE_USER) == 0);
    EXPECT(chown(CGROUP_DELEGATED "/cgroup.threads", DELEGATE_USER, DELEGATE_USER) == 0);
    EXPECT(chown(CGROUP_DELEGATED "/cgroup.subtree_control", DELEGATE_USER, DELEGATE_USER) == 0);
    EXPECT(chown(CGROUP_DELEGATED "/cgroup.freeze", DELEGATE_USER, DELEGATE_USER) == -1 && errno == EPERM);
    struct stat status;
    EXPECT(stat(CGROUP_DELEGATED "/cgroup.procs", &status) == 0 && status.st_uid == DELEGATE_USER);
    int report_pipe[2], go_pipe[2];
    if (pipe2(report_pipe, O_CLOEXEC) < 0 || pipe2(go_pipe, O_CLOEXEC) < 0) { EXPECT(0); return; }
    pid_t child = fork();
    if (child == 0) cgroup_delegatee_child(report_pipe[1], go_pipe[0]);
    char ready = 0, go = 'g', text[16];
    snprintf(text, sizeof(text), "%d", (int)child);
    EXPECT(read(report_pipe[0], &ready, 1) == 1 && ready == 'Y');
    EXPECT(text_write(CGROUP_DELEGATED "/cgroup.procs", text) == 0);   /* root hands the delegatee its cgroup */
    EXPECT(write(go_pipe[1], &go, 1) == 1 && child_exit_code(child) == 0);
    EXPECT(rmdir(CGROUP_DELEGATED "/unit") == 0 && rmdir(CGROUP_DELEGATED) == 0);
    close(report_pipe[0]); close(report_pipe[1]); close(go_pipe[0]); close(go_pipe[1]);
}

static void cgroup_rename_cases(void) {
    EXPECT(mkdir(CGROUP_TEST "/before", 0755) == 0 && mkdir(CGROUP_TEST "/other", 0755) == 0);
    EXPECT(rename(CGROUP_TEST "/before", CGROUP_TEST "/after") == 0);
    EXPECT(directory_lists(CGROUP_TEST, "after") && !directory_lists(CGROUP_TEST, "before"));
    EXPECT(text_is(CGROUP_TEST "/after/cgroup.controllers", "\n"));
    EXPECT(rename(CGROUP_TEST "/after", CGROUP_TEST "/other/after") == -1 && errno == EIO);   /* a cgroup keeps its parent */
    EXPECT(rename(CGROUP_TEST "/after", CGROUP_TEST "/other") == -1);
    EXPECT(rename(CGROUP_TEST "/cgroup.procs", CGROUP_TEST "/renamed") == -1);
    EXPECT(rmdir(CGROUP_TEST "/after") == 0 && rmdir(CGROUP_TEST "/other") == 0);
}

/* The device node of the disk that io.stat of the root names first: "MAJOR:MINOR" in text, its /dev path in path. */
static int io_disk_find(char *path, char *numbers) {
    char text[TEXT_CAPACITY * 2];
    int descriptor = open(CGROUP_ROOT "/io.stat", O_RDONLY | O_CLOEXEC);
    ssize_t length = descriptor >= 0 ? read(descriptor, text, sizeof(text) - 1) : -1;
    if (descriptor >= 0) close(descriptor);
    unsigned int major, minor;
    if (length <= 0 || (text[length] = '\0', sscanf(text, "%u:%u", &major, &minor) != 2)) return 0;
    snprintf(numbers, 32, "%u:%u", major, minor);
    DIR *devices = opendir("/dev");
    for (struct dirent *entry; devices && (entry = readdir(devices));) {
        struct stat information;
        snprintf(path, 300, "/dev/%s", entry->d_name);
        if (stat(path, &information) == 0 && S_ISBLK(information.st_mode) && information.st_rdev == makedev(major, minor)) { closedir(devices); return 1; }
    }
    if (devices) closedir(devices);
    return 0;
}

/* io.max riops=2 spaces four uncached reads of the disk at least 1.5 s apart in total, by sleeping. */
static void cgroup_io_throttle_child(const char *path, const char *numbers) {
    char limit[64];
    snprintf(limit, sizeof(limit), "%s riops=2", numbers);
    int ready = text_write(CGROUP_TEST "/io.max", limit) == 0 && text_write(CGROUP_TEST "/cgroup.procs", "0") == 0;
    int descriptor = open(path, O_RDONLY | O_CLOEXEC);
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    char sector[512];
    for (int round = 0; descriptor >= 0 && round < 4; round++) ready &= pread(descriptor, sector, sizeof(sector), (off_t)round * 4096) == (ssize_t)sizeof(sector);
    clock_gettime(CLOCK_MONOTONIC, &end);
    long elapsed_milliseconds = (end.tv_sec - start.tv_sec) * 1000 + (end.tv_nsec - start.tv_nsec) / 1000000;
    _exit(ready && descriptor >= 0 && elapsed_milliseconds >= 1400 && elapsed_milliseconds < 5000 ? 0 : 1);
}

/* ── io.max and io.weight measured as throughput of real sector reads from the disk ── */

#define IO_MEASURE_NANOSECONDS    1500000000L
#define IO_SECTOR_BYTES           512
#define IO_REGION_BYTES           (4 << 20)
#define IO_LIMIT_BYTES_PER_SECOND 40960
#define IO_GROUP_MAXIMUM          2
#define CGROUP_IO_LIMITED         CGROUP_ROOT "/ocarina-io-limited"
#define CGROUP_IO_LIGHT           CGROUP_ROOT "/ocarina-io-light"
#define CGROUP_IO_HEAVY           CGROUP_ROOT "/ocarina-io-heavy"

/* Joins group, then reads sectors of disk_path one by one (never cached) for the measuring time and reports the bytes. */
static void io_reader_child(const char *group, const char *disk_path, int report_pipe, int start_pipe) {
    char path[300], go;
    snprintf(path, sizeof(path), "%s/cgroup.procs", group);
    int descriptor = open(disk_path, O_RDONLY | O_CLOEXEC);
    int ready = descriptor >= 0 && text_write(path, "0") == 0 && read(start_pipe, &go, 1) == 1;
    uint64_t bytes = 0, offset = (uint64_t)getpid() % 64 * IO_REGION_BYTES / 64;
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    char sector[IO_SECTOR_BYTES];
    do {
        offset = (offset + IO_SECTOR_BYTES) % IO_REGION_BYTES;
        if (ready && pread(descriptor, sector, sizeof(sector), (off_t)offset) == (ssize_t)sizeof(sector)) bytes += sizeof(sector);
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (ready && (now.tv_sec - start.tv_sec) * NANOSECONDS_PER_SECOND + (now.tv_nsec - start.tv_nsec) < IO_MEASURE_NANOSECONDS);
    _exit(write(report_pipe, &bytes, sizeof(bytes)) == (ssize_t)sizeof(bytes) ? 0 : 1);
}

/* One reader per group, started together; bytes[index] is what the reader of groups[index] read. */
static int io_measure(const char *const *groups, int group_count, const char *disk_path, uint64_t *bytes) {
    int reports[IO_GROUP_MAXIMUM][2], starts[IO_GROUP_MAXIMUM][2];
    pid_t readers[IO_GROUP_MAXIMUM];
    int measured = 1;
    for (int index = 0; index < group_count; index++) {
        measured &= pipe2(reports[index], O_CLOEXEC) == 0 && pipe2(starts[index], O_CLOEXEC) == 0;
        readers[index] = measured ? fork() : -1;
        if (readers[index] == 0) io_reader_child(groups[index], disk_path, reports[index][1], starts[index][0]);
    }
    for (int index = 0; index < group_count; index++) measured &= readers[index] > 0 && write(starts[index][1], "g", 1) == 1;
    for (int index = 0; index < group_count; index++) {
        measured &= read(reports[index][0], &bytes[index], sizeof(bytes[index])) == (ssize_t)sizeof(bytes[index]);
        measured &= child_exit_code(readers[index]) == 0;
    }
    return measured;
}

static int io_limit_throughput_cases(const char *disk_path, const char *numbers) {
    const char *groups[] = { CGROUP_IO_LIMITED };
    char limit[96];
    uint64_t unlimited, limited, restored;
    int passed = mkdir(CGROUP_IO_LIMITED, 0755) == 0 && io_measure(groups, 1, disk_path, &unlimited);
    snprintf(limit, sizeof(limit), "%s rbps=%d", numbers, IO_LIMIT_BYTES_PER_SECOND);
    passed &= text_write(CGROUP_IO_LIMITED "/io.max", limit) == 0 && io_measure(groups, 1, disk_path, &limited);
    snprintf(limit, sizeof(limit), "%s rbps=max", numbers);
    passed &= text_write(CGROUP_IO_LIMITED "/io.max", limit) == 0 && io_measure(groups, 1, disk_path, &restored);
    const uint64_t expected = (uint64_t)IO_LIMIT_BYTES_PER_SECOND * IO_MEASURE_NANOSECONDS / NANOSECONDS_PER_SECOND;
    printf("io.max throughput: unlimited %llu, limited %llu (limit allows %llu), after removal %llu bytes\n",
           (unsigned long long)unlimited, (unsigned long long)limited, (unsigned long long)expected, (unsigned long long)restored);
    passed &= limited >= expected / 2 && limited <= expected * 3 / 2 && unlimited >= limited * 4 && restored >= limited * 4;
    if (!passed) failed("io.max: read throughput without a limit, with rbps and after removing it");
    return rmdir(CGROUP_IO_LIMITED) == 0 && passed;
}

static int io_weight_set(const char *group, const char *weight) {
    char path[300];
    snprintf(path, sizeof(path), "%s/io.weight", group);
    return text_write(path, weight) == 0;
}

/* Two readers share the disk in proportion to io.weight; with equal weights again they share it equally. */
static int io_weight_throughput_cases(const char *disk_path) {
    const char *groups[] = { CGROUP_IO_LIGHT, CGROUP_IO_HEAVY };
    uint64_t equal[2], weighted[2], reset[2];
    int passed = mkdir(CGROUP_IO_LIGHT, 0755) == 0 && mkdir(CGROUP_IO_HEAVY, 0755) == 0;
    passed &= io_measure(groups, 2, disk_path, equal);
    passed &= io_weight_set(CGROUP_IO_LIGHT, "100") && io_weight_set(CGROUP_IO_HEAVY, "300") && io_measure(groups, 2, disk_path, weighted);
    passed &= io_weight_set(CGROUP_IO_LIGHT, "default") && io_weight_set(CGROUP_IO_HEAVY, "default") && io_measure(groups, 2, disk_path, reset);
    printf("io.weight throughput (light, heavy): equal %llu %llu, 100:300 %llu %llu, default again %llu %llu bytes\n",
           (unsigned long long)equal[0], (unsigned long long)equal[1], (unsigned long long)weighted[0], (unsigned long long)weighted[1],
           (unsigned long long)reset[0], (unsigned long long)reset[1]);
    passed &= weighted[0] > 0 && weighted[1] >= weighted[0] * 2 && weighted[1] <= weighted[0] * 9 / 2;
    passed &= equal[0] > 0 && equal[1] >= equal[0] * 2 / 3 && equal[1] <= equal[0] * 3 / 2;
    passed &= reset[0] > 0 && reset[1] >= reset[0] * 2 / 3 && reset[1] <= reset[0] * 3 / 2;
    if (!passed) failed("io.weight: heavy to light read ratio 3:1 for weights 300:100, 1:1 for equal ones");
    return rmdir(CGROUP_IO_LIGHT) == 0 && rmdir(CGROUP_IO_HEAVY) == 0 && passed;
}

/* io.weight needs a disk whose driver sleeps on interrupts, so requests overlap: the test boot adds a virtio-blk disk, /dev/vda. */
static int io_queueing_disk_find(char *path, char *numbers) {
    struct stat information;
    snprintf(path, 300, "/dev/vda");
    if (stat(path, &information) != 0 || !S_ISBLK(information.st_mode)) return 0;
    snprintf(numbers, 32, "%u:%u", major(information.st_rdev), minor(information.st_rdev));
    return 1;
}

static void cgroup_io_throttle_cases(void) {
    char path[300], numbers[32], queueing_path[300], queueing_numbers[32];
    if (!io_queueing_disk_find(queueing_path, queueing_numbers)) skip("CGROUP-IO-WEIGHT", "no virtio-blk disk /dev/vda");
    if (!io_disk_find(path, numbers)) {
        skip("CGROUP-IO-THROTTLE", "no disk in the root io.stat");
        return;
    }
    pid_t child = fork();
    if (child == 0) cgroup_io_throttle_child(path, numbers);
    int passed = child_exit_code(child) == 0 || failed("io.max riops=2 did not space the reads");
    passed = passed && io_limit_throughput_cases(path, numbers);
    EXPECT(passed);
    report("CGROUP-IO-THROTTLE", passed);
    if (!io_queueing_disk_find(queueing_path, queueing_numbers)) return;
    int weight_passed = io_weight_throughput_cases(queueing_path);
    EXPECT(weight_passed);
    report("CGROUP-IO-WEIGHT", weight_passed);
}

/* A cgroup namespace shows paths from its own root and "/.." for cgroups above it. */
static void cgroup_namespace_child(void) {
    int joined = text_write(CGROUP_TEST "/cgroup.procs", "0") == 0 && text_is("/proc/self/cgroup", CGROUP_TEST_LINE);
    pid_t cloned = syscall(SYS_clone, SIGCHLD | CLONE_NEWCGROUP_FLAG, 0, 0, 0, 0);   /* the child's cgroup is its namespace root */
    if (cloned == 0) _exit(text_is("/proc/self/cgroup", "0::/\n") ? 0 : 1);
    joined &= cloned > 0 && child_exit_code(cloned) == 0;
    int unshared = syscall(SYS_unshare, CLONE_NEWCGROUP_FLAG) == 0 && text_is("/proc/self/cgroup", "0::/\n");
    int above = text_write(CGROUP_ROOT "/cgroup.procs", "0") == 0 && text_is("/proc/self/cgroup", "0::/..\n");
    int invalid = syscall(SYS_unshare, CLONE_NEWCGROUP_FLAG | CLONE_VM) == -1 && errno == EINVAL;
    _exit(joined && unshared && above && invalid ? 0 : 1);
}

static void cgroup_namespace_cases(void) {
    pid_t child = fork();
    if (child == 0) cgroup_namespace_child();
    EXPECT(child_exit_code(child) == 0);
}

/* The files systemd opens for one service: controllers, the unit cgroup with limits, membership, events, stop and remove. */
static void cgroup_systemd_sequence(void) {
    struct statfs information;
    EXPECT(statfs(CGROUP_ROOT, &information) == 0 && information.f_type == CGROUP2_SUPER_MAGIC && mountinfo_lists_cgroup2());
    EXPECT(text_is("/proc/self/cgroup", "0::/\n") && text_is(CGROUP_ROOT "/cgroup.controllers", "cpu io pids\n"));
    EXPECT(text_write(CGROUP_TEST "/cgroup.subtree_control", "+cpu +io +pids") == 0);
    EXPECT(mkdir(CGROUP_TEST "/unit.service", 0755) == 0);
    EXPECT(text_write(CGROUP_TEST "/unit.service/cpu.weight", "200") == 0 && text_write(CGROUP_TEST "/unit.service/io.weight", "default 300") == 0);
    EXPECT(text_write(CGROUP_TEST "/unit.service/pids.max", "100") == 0 && text_write(CGROUP_TEST "/unit.service/cgroup.freeze", "0") == 0);
    int events = open(CGROUP_TEST "/unit.service/cgroup.events", O_RDONLY | O_CLOEXEC);
    EXPECT(events >= 0 && text_write(CGROUP_TEST "/unit.service/cgroup.procs", "0") == 0);
    EXPECT(events_wait_for(events, "populated 1\nfrozen 0\n"));
    EXPECT(text_write(CGROUP_ROOT "/cgroup.procs", "0") == 0 && events_wait_for(events, "populated 0\nfrozen 0\n"));
    EXPECT(rmdir(CGROUP_TEST "/unit.service") == 0);
    EXPECT(text_write(CGROUP_TEST "/cgroup.subtree_control", "-cpu -io -pids") == 0);
    close(events);
}

/* clone3 CLONE_INTO_CGROUP starts the child in the cgroup the descriptor names. */
static void cgroup_clone_into_cases(void) {
    int directory = open(CGROUP_TEST, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int not_cgroup = open("/proc/self/cgroup", O_RDONLY | O_CLOEXEC);
    struct clone_args_version_2 arguments = { .flags = CLONE_INTO_CGROUP, .exit_signal = SIGCHLD, .cgroup = (uint64_t)directory };
    EXPECT(syscall(SYS_clone3, &arguments, CLONE_ARGS_SIZE_VER0) == -1 && errno == EINVAL);
    arguments.cgroup = (uint64_t)not_cgroup;
    EXPECT(syscall(SYS_clone3, &arguments, sizeof(arguments)) == -1 && errno == EBADF);
    arguments.cgroup = (uint64_t)directory;
    long child = syscall(SYS_clone3, &arguments, sizeof(arguments));
    if (child == 0) _exit(text_is("/proc/self/cgroup", CGROUP_TEST_LINE) ? 0 : 1);
    EXPECT(child > 0 && child_exit_code((pid_t)child) == 0);
    close(directory);
    close(not_cgroup);
}

static void test_cgroup(void) {
    checks_passed = 1;
    cgroup_hierarchy_cases();
    cgroup_cpu_cases();
    cgroup_throttle_case();
    cgroup_fairness_case();
    cgroup_member_cases();
    cgroup_clone_into_cases();
    cgroup_filesystem_cases();
    cgroup_events_freeze_cases();
    cgroup_io_cases();
    cgroup_io_throttle_cases();
    cgroup_delegation_cases();
    cgroup_rename_cases();
    cgroup_namespace_cases();
    cgroup_systemd_sequence();
    EXPECT(rmdir(CGROUP_TEST) == 0 && !directory_lists(CGROUP_ROOT, "ocarina-test"));
    EXPECT(text_write(CGROUP_ROOT "/cgroup.subtree_control", "-cpu -io -pids") == 0 && text_is(CGROUP_ROOT "/cgroup.subtree_control", "\n"));
    report("CGROUP", checks_passed);
}

/* â”€â”€ Volume numbers and file transfers: statfs, sendfile, copy_file_range, fallocate â”€â”€ */

#define VOLUME_TEST_BYTES      (1 << 20)
#define TRANSFER_BYTES         100000
#define COPY_SKIP_BYTES        1000
#define COPY_BYTES             50000
#define COPY_OUTPUT_OFFSET     7
#define ANONYMOUS_FILESYSTEM_MAGIC 0x09041934
#define FALLOCATE_BYTES        (64 * 1024)
#define PATH_CAPACITY          96
#define PATTERN_CHUNK_BYTES    4096

static const struct { const char *directory; long magic; } volumes[] = {
    { "/mnt/sda", 0xEF53 }, { "/mnt/sdb", 0x4D44 }, { "/tmp", 0x858458F6L },
};

static int file_create(const char *path, size_t length, int pattern_seed) {
    int descriptor = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (descriptor < 0) return -1;
    char chunk[PATTERN_CHUNK_BYTES];
    for (size_t written = 0; written < length; written += sizeof(chunk)) {
        size_t count = length - written < sizeof(chunk) ? length - written : sizeof(chunk);
        for (size_t index = 0; index < count; index++) chunk[index] = (char)((written + index) * 7 + (size_t)pattern_seed);
        if (write(descriptor, chunk, count) != (ssize_t)count) { close(descriptor); return -1; }
    }
    return descriptor;
}

/* The bytes at [offset, offset + length) of descriptor equal the pattern file_create wrote at source_offset. */
static int pattern_matches(int descriptor, off_t offset, size_t length, size_t source_offset) {
    char buffer[DETAIL_LENGTH];
    for (size_t done = 0; done < length; done += sizeof(buffer)) {
        size_t count = length - done < sizeof(buffer) ? length - done : sizeof(buffer);
        if (pread(descriptor, buffer, count, offset + (off_t)done) != (ssize_t)count) return 0;
        for (size_t index = 0; index < count; index++)
            if (buffer[index] != (char)((source_offset + done + index) * 7)) return 0;
    }
    return 1;
}

static int volume_numbers_valid(const struct statfs *volume, long magic) {
    return volume->f_type == magic && volume->f_bsize > 0 && volume->f_blocks > 0 && volume->f_bfree <= volume->f_blocks &&
           volume->f_bavail <= volume->f_bfree && volume->f_namelen >= 255;
}

/* statfs and fstatfs agree, and the free count of a writable volume drops by what a new file holds. */
static void statfs_cases(const char *directory, long magic) {
    char path[PATH_CAPACITY];
    snprintf(path, sizeof(path), "%s/statfs-probe", directory);
    struct statfs before, after, by_descriptor;
    EXPECT(statfs(directory, &before) == 0 && volume_numbers_valid(&before, magic));
    int descriptor = file_create(path, VOLUME_TEST_BYTES, 0);
    EXPECT(descriptor >= 0 && fsync(descriptor) == 0);
    EXPECT(descriptor >= 0 && fstatfs(descriptor, &by_descriptor) == 0 && by_descriptor.f_type == magic);
    EXPECT(statfs(directory, &after) == 0 && after.f_bfree + (uint64_t)VOLUME_TEST_BYTES / (uint64_t)after.f_bsize / 2 <= before.f_bfree);
    if (descriptor >= 0) close(descriptor);
    unlink(path);
    errno = 0;
    EXPECT(statfs("/nonexistent-volume", &after) == -1 && errno == ENOENT);
}

static void anonymous_statfs_cases(void) {
    int pipe_ends[2];
    struct statfs volume;
    EXPECT(pipe(pipe_ends) == 0 && fstatfs(pipe_ends[0], &volume) == 0 && volume.f_type == ANONYMOUS_FILESYSTEM_MAGIC);
    EXPECT(fstatfs(-1, &volume) == -1 && errno == EBADF);
    EXPECT(statfs((const char *)1, &volume) == -1 && errno == EFAULT);
    close(pipe_ends[0]);
    close(pipe_ends[1]);
}

static void sendfile_cases(const char *directory) {
    char source_path[PATH_CAPACITY], target_path[PATH_CAPACITY];
    snprintf(source_path, sizeof(source_path), "%s/sendfile-source", directory);
    snprintf(target_path, sizeof(target_path), "%s/sendfile-target", directory);
    int source = file_create(source_path, TRANSFER_BYTES, 0);
    int target = open(target_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    off_t offset = COPY_SKIP_BYTES;
    EXPECT(source >= 0 && target >= 0 && lseek(source, 0, SEEK_SET) == 0);
    EXPECT(sendfile(target, source, &offset, COPY_BYTES) == COPY_BYTES && offset == COPY_SKIP_BYTES + COPY_BYTES);
    EXPECT(lseek(source, 0, SEEK_CUR) == 0 && pattern_matches(target, 0, COPY_BYTES, COPY_SKIP_BYTES));
    EXPECT(sendfile(target, source, NULL, TRANSFER_BYTES) == TRANSFER_BYTES && lseek(source, 0, SEEK_CUR) == TRANSFER_BYTES);
    EXPECT(sendfile(target, source, NULL, 10) == 0);
    off_t negative = -1;
    EXPECT(sendfile(target, source, &negative, 10) == -1 && errno == EINVAL);
    int read_only = open(target_path, O_RDONLY);
    EXPECT(sendfile(read_only, source, NULL, 10) == -1 && errno == EBADF);
    int pipe_ends[2];
    EXPECT(pipe(pipe_ends) == 0 && sendfile(target, pipe_ends[0], NULL, 10) == -1 && errno == EINVAL);
    offset = 0;
    EXPECT(sendfile(pipe_ends[1], source, &offset, 4096) == 4096 && offset == 4096);
    close(pipe_ends[0]);
    close(pipe_ends[1]);
    close(read_only);
    close(source);
    close(target);
    unlink(source_path);
    unlink(target_path);
}

static void copy_range_cases(const char *directory) {
    char source_path[PATH_CAPACITY], target_path[PATH_CAPACITY];
    snprintf(source_path, sizeof(source_path), "%s/copy-source", directory);
    snprintf(target_path, sizeof(target_path), "%s/copy-target", directory);
    int source = file_create(source_path, TRANSFER_BYTES, 0);
    int target = open(target_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    loff_t input_offset = COPY_SKIP_BYTES, output_offset = COPY_OUTPUT_OFFSET;
    EXPECT(source >= 0 && target >= 0);
    EXPECT(copy_file_range(source, &input_offset, target, &output_offset, COPY_BYTES, 0) == COPY_BYTES);
    EXPECT(input_offset == COPY_SKIP_BYTES + COPY_BYTES && output_offset == COPY_OUTPUT_OFFSET + COPY_BYTES);
    EXPECT(pattern_matches(target, COPY_OUTPUT_OFFSET, COPY_BYTES, COPY_SKIP_BYTES));
    EXPECT(lseek(source, 0, SEEK_CUR) == TRANSFER_BYTES && lseek(target, 0, SEEK_CUR) == 0);
    EXPECT(copy_file_range(source, NULL, target, NULL, 10, 1) == -1 && errno == EINVAL);
    loff_t overlapping_input = 0, overlapping_output = 10;
    EXPECT(copy_file_range(source, &overlapping_input, source, &overlapping_output, 100, 0) == -1 && errno == EINVAL);
    int appending = open(target_path, O_WRONLY | O_APPEND);
    EXPECT(copy_file_range(source, NULL, appending, NULL, 10, 0) == -1 && errno == EBADF);
    int pipe_ends[2];
    EXPECT(pipe(pipe_ends) == 0 && copy_file_range(source, NULL, pipe_ends[1], NULL, 10, 0) == -1 && errno == EINVAL);
    close(pipe_ends[0]);
    close(pipe_ends[1]);
    close(appending);
    close(source);
    close(target);
    unlink(source_path);
    unlink(target_path);
}

static int file_size(int descriptor) {
    struct stat status;
    return fstat(descriptor, &status) == 0 ? (int)status.st_size : -1;
}

static void fallocate_cases(const char *directory) {
    char path[PATH_CAPACITY];
    snprintf(path, sizeof(path), "%s/fallocate-probe", directory);
    int descriptor = file_create(path, FALLOCATE_BYTES, 0);
    EXPECT(descriptor >= 0 && fallocate(descriptor, 0, FALLOCATE_BYTES, FALLOCATE_BYTES) == 0 && file_size(descriptor) == 2 * FALLOCATE_BYTES);
    EXPECT(fallocate(descriptor, FALLOC_FL_KEEP_SIZE, 0, 4 * FALLOCATE_BYTES) == 0 && file_size(descriptor) == 2 * FALLOCATE_BYTES);
    EXPECT(fallocate(descriptor, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 4096, 8192) == 0 && file_size(descriptor) == 2 * FALLOCATE_BYTES);
    char hole[8192], zeros[8192] = { 0 };
    EXPECT(pread(descriptor, hole, sizeof(hole), 4096) == (ssize_t)sizeof(hole) && memcmp(hole, zeros, sizeof(hole)) == 0);
    EXPECT(pattern_matches(descriptor, 0, 4096, 0) && pattern_matches(descriptor, 12288, 4096, 12288));
    EXPECT(fallocate(descriptor, FALLOC_FL_PUNCH_HOLE, 0, 4096) == -1 && errno == EOPNOTSUPP);
    EXPECT(fallocate(descriptor, 0, 0, 0) == -1 && errno == EINVAL);
    EXPECT(fallocate(descriptor, 0, -1, 10) == -1 && errno == EINVAL);
    int read_only = open(path, O_RDONLY);
    EXPECT(fallocate(read_only, 0, 0, 10) == -1 && errno == EBADF);
    int pipe_ends[2];
    EXPECT(pipe(pipe_ends) == 0 && fallocate(pipe_ends[1], 0, 0, 10) == -1 && errno == ESPIPE);
    EXPECT(posix_fadvise(descriptor, 0, 0, POSIX_FADV_SEQUENTIAL) == 0 && posix_fadvise(descriptor, 0, 0, 99) == EINVAL);
    EXPECT(posix_fadvise(pipe_ends[0], 0, 0, POSIX_FADV_NORMAL) == ESPIPE && readahead(descriptor, 0, 4096) == 0);
    EXPECT(sync_file_range(descriptor, 0, 0, SYNC_FILE_RANGE_WRITE) == 0 && sync_file_range(descriptor, 0, 0, 8) == -1 && errno == EINVAL);
    close(pipe_ends[0]);
    close(pipe_ends[1]);
    close(read_only);
    close(descriptor);
    unlink(path);
}

static void test_filesystem_calls(void) {
    checks_passed = 1;
    for (unsigned index = 0; index < sizeof(volumes) / sizeof(volumes[0]); index++) {
        statfs_cases(volumes[index].directory, volumes[index].magic);
        sendfile_cases(volumes[index].directory);
        copy_range_cases(volumes[index].directory);
        fallocate_cases(volumes[index].directory);
    }
    anonymous_statfs_cases();
    report("FILESYSTEM", checks_passed);
}

/* ── inotify: events of a directory and of files, flags, limits, overflow ── */

#define INOTIFY_ALL_EVENTS     0xFFF
#define INOTIFY_BUFFER_BYTES   65536
#define INOTIFY_EVENT_CAPACITY 64
#define INOTIFY_NAME_CAPACITY  32
#define INOTIFY_QUEUE_LIMIT    16384
#define INOTIFY_FLOOD_ROUNDS   9000
#define INOTIFY_PATH_CAPACITY  (PATH_MAX + 64)

typedef struct { int wd; uint32_t mask, cookie; char name[INOTIFY_NAME_CAPACITY]; } seen_event_t;

/* Reads every queued event without blocking; returns how many. */
static int inotify_drain(int inotify, seen_event_t *events, int capacity) {
    static char buffer[INOTIFY_BUFFER_BYTES];
    int count = 0;
    for (ssize_t length; count < capacity && (length = read(inotify, buffer, sizeof(buffer))) > 0;) {
        for (ssize_t offset = 0; offset < length && count < capacity; count++) {
            const struct inotify_event *event = (const struct inotify_event *)(buffer + offset);
            events[count] = (seen_event_t){ .wd = event->wd, .mask = event->mask, .cookie = event->cookie };
            snprintf(events[count].name, sizeof(events[count].name), "%s", event->len ? event->name : "");
            offset += (ssize_t)(sizeof(*event) + event->len);
        }
    }
    return count;
}

static int event_matches(const seen_event_t *event, int wd, uint32_t mask, const char *name) {
    return event->wd == wd && event->mask == mask && strcmp(event->name, name) == 0;
}

typedef struct { uint32_t mask; const char *name; } expected_event_t;

/* The events since the last call are exactly the given (mask, name) pairs in order. */
static int events_are(int inotify, int wd, const expected_event_t *expected, int expected_count) {
    seen_event_t events[INOTIFY_EVENT_CAPACITY];
    int count = inotify_drain(inotify, events, INOTIFY_EVENT_CAPACITY);
    if (count != expected_count) return 0;
    for (int index = 0; index < count; index++) if (!event_matches(&events[index], wd, expected[index].mask, expected[index].name)) return 0;
    return 1;
}

#define EVENTS_ARE(inotify, wd, ...) \
    ({ const expected_event_t expected[] = { __VA_ARGS__ }; \
       events_are((inotify), (wd), expected, (int)(sizeof(expected) / sizeof(expected[0]))); })

static int inotify_arguments_rejected(void) {
    int inotify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC), plain = open("/proc/self/cgroup", O_RDONLY | O_CLOEXEC);
    char byte;
    int rejected = inotify >= 0 && read(inotify, &byte, 1) == -1 && errno == EAGAIN;
    rejected &= inotify_init1(0x40000000) == -1 && errno == EINVAL;
    rejected &= inotify_add_watch(-1, "/tmp", IN_MODIFY) == -1 && errno == EBADF;
    rejected &= inotify_add_watch(plain, "/tmp", IN_MODIFY) == -1 && errno == EINVAL;
    rejected &= inotify_add_watch(inotify, "/tmp", 0) == -1 && errno == EINVAL;
    rejected &= inotify_add_watch(inotify, "/tmp", IN_MODIFY | IN_MASK_ADD | IN_MASK_CREATE) == -1 && errno == EINVAL;
    rejected &= inotify_add_watch(inotify, "/tmp/ocarina-missing", IN_MODIFY) == -1 && errno == ENOENT;
    rejected &= inotify_add_watch(inotify, "/proc/self/cgroup", IN_MODIFY | IN_ONLYDIR) == -1 && errno == ENOTDIR;
    rejected &= inotify_rm_watch(inotify, 12345) == -1 && errno == EINVAL;
    close(plain);
    close(inotify);
    return rejected;
}

/* One directory watch sees every kind of change to a file and a subdirectory in it. */
static int inotify_directory_events(const char *directory) {
    char file[INOTIFY_PATH_CAPACITY], renamed[INOTIFY_PATH_CAPACITY], subdirectory[INOTIFY_PATH_CAPACITY];
    snprintf(file, sizeof(file), "%s/watched.txt", directory);
    snprintf(renamed, sizeof(renamed), "%s/renamed.txt", directory);
    snprintf(subdirectory, sizeof(subdirectory), "%s/subdirectory", directory);
    int inotify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int wd = inotify >= 0 ? inotify_add_watch(inotify, directory, INOTIFY_ALL_EVENTS) : -1;
    int passed = wd > 0;
    int descriptor = open(file, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    passed &= descriptor >= 0 && EVENTS_ARE(inotify, wd, { IN_CREATE, "watched.txt" }, { IN_OPEN, "watched.txt" });
    passed &= write(descriptor, "x", 1) == 1 && EVENTS_ARE(inotify, wd, { IN_MODIFY, "watched.txt" });
    passed &= close(descriptor) == 0 && EVENTS_ARE(inotify, wd, { IN_CLOSE_WRITE, "watched.txt" });
    descriptor = open(file, O_RDONLY);
    char byte;
    passed &= descriptor >= 0 && read(descriptor, &byte, 1) == 1 && close(descriptor) == 0;
    passed &= EVENTS_ARE(inotify, wd, { IN_OPEN, "watched.txt" }, { IN_ACCESS, "watched.txt" }, { IN_CLOSE_NOWRITE, "watched.txt" });
    passed &= truncate(file, 0) == 0 && EVENTS_ARE(inotify, wd, { IN_MODIFY, "watched.txt" });
    passed &= rename(file, renamed) == 0;
    seen_event_t moves[INOTIFY_EVENT_CAPACITY];
    int move_count = inotify_drain(inotify, moves, INOTIFY_EVENT_CAPACITY);
    passed &= move_count == 2 && event_matches(&moves[0], wd, IN_MOVED_FROM, "watched.txt") && event_matches(&moves[1], wd, IN_MOVED_TO, "renamed.txt");
    passed &= move_count == 2 && moves[0].cookie != 0 && moves[0].cookie == moves[1].cookie;
    passed &= unlink(renamed) == 0 && EVENTS_ARE(inotify, wd, { IN_DELETE, "renamed.txt" });
    passed &= mkdir(subdirectory, 0755) == 0 && EVENTS_ARE(inotify, wd, { IN_CREATE | IN_ISDIR, "subdirectory" });
    passed &= rmdir(subdirectory) == 0 && EVENTS_ARE(inotify, wd, { IN_DELETE | IN_ISDIR, "subdirectory" });
    close(inotify);
    return passed;
}

/* A watch on one file: attribute change, repeated events merge, rename, then deletion ends the watch. */
static int inotify_file_events(const char *directory) {
    char file[INOTIFY_PATH_CAPACITY], renamed[INOTIFY_PATH_CAPACITY];
    snprintf(file, sizeof(file), "%s/single.txt", directory);
    snprintf(renamed, sizeof(renamed), "%s/moved.txt", directory);
    int descriptor = open(file, O_CREAT | O_RDWR | O_TRUNC, 0644);
    int inotify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int wd = inotify_add_watch(inotify, file, IN_MODIFY | IN_ATTRIB | IN_MOVE_SELF | IN_DELETE_SELF);
    int passed = descriptor >= 0 && wd > 0;
    passed &= write(descriptor, "a", 1) == 1 && write(descriptor, "b", 1) == 1 && EVENTS_ARE(inotify, wd, { IN_MODIFY, "" });   /* merged */
    if (chmod(file, 0600) == 0) passed &= EVENTS_ARE(inotify, wd, { IN_ATTRIB, "" });
    passed &= rename(file, renamed) == 0 && EVENTS_ARE(inotify, wd, { IN_MOVE_SELF, "" });
    passed &= unlink(renamed) == 0 && EVENTS_ARE(inotify, wd, { IN_DELETE_SELF, "" }, { IN_IGNORED, "" });
    passed &= inotify_rm_watch(inotify, wd) == -1 && errno == EINVAL;
    close(descriptor);
    close(inotify);
    return passed;
}

/* IN_ONESHOT, IN_MASK_ADD, IN_MASK_CREATE, rm_watch, a short buffer, FIONREAD and poll. */
static int inotify_flag_cases(const char *directory) {
    char file[INOTIFY_PATH_CAPACITY];
    snprintf(file, sizeof(file), "%s/flags.txt", directory);
    int descriptor = open(file, O_CREAT | O_RDWR | O_TRUNC, 0644);
    int inotify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int once = inotify_add_watch(inotify, file, IN_MODIFY | IN_ONESHOT);
    int passed = descriptor >= 0 && once > 0;
    passed &= write(descriptor, "a", 1) == 1 && pwrite(descriptor, "b", 1, 1) == 1;
    passed &= EVENTS_ARE(inotify, once, { IN_MODIFY, "" }, { IN_IGNORED, "" });
    int watch = inotify_add_watch(inotify, file, IN_ACCESS);
    passed &= watch > 0 && inotify_add_watch(inotify, file, IN_MODIFY | IN_MASK_CREATE) == -1 && errno == EEXIST;
    passed &= inotify_add_watch(inotify, file, IN_MODIFY | IN_MASK_ADD) == watch;
    char byte;
    passed &= pwrite(descriptor, "c", 1, 0) == 1 && pread(descriptor, &byte, 1, 0) == 1;
    passed &= EVENTS_ARE(inotify, watch, { IN_MODIFY, "" }, { IN_ACCESS, "" });
    passed &= inotify_add_watch(inotify, file, IN_MODIFY) == watch && pread(descriptor, &byte, 1, 0) == 1;   /* replaced mask: no IN_ACCESS */
    passed &= pwrite(descriptor, "d", 1, 0) == 1;
    struct pollfd poller = { .fd = inotify, .events = POLLIN };
    int queued_bytes = 0;
    passed &= poll(&poller, 1, 0) == 1 && ioctl(inotify, FIONREAD, &queued_bytes) == 0 && queued_bytes == (int)sizeof(struct inotify_event);
    char small[sizeof(struct inotify_event) - 1];
    passed &= read(inotify, small, sizeof(small)) == -1 && errno == EINVAL;
    passed &= EVENTS_ARE(inotify, watch, { IN_MODIFY, "" });
    passed &= inotify_rm_watch(inotify, watch) == 0 && EVENTS_ARE(inotify, watch, { IN_IGNORED, "" });
    close(descriptor);
    close(inotify);
    unlink(file);
    return passed;
}

/* More events than the queue holds end in one IN_Q_OVERFLOW with watch descriptor -1. */
static int inotify_overflow(const char *directory) {
    char file[INOTIFY_PATH_CAPACITY];
    snprintf(file, sizeof(file), "%s/flood.txt", directory);
    int descriptor = open(file, O_CREAT | O_RDWR | O_TRUNC, 0644);
    int inotify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int wd = inotify_add_watch(inotify, file, IN_MODIFY | IN_ACCESS);
    int passed = descriptor >= 0 && wd > 0;
    char byte = 'f';
    for (int round = 0; passed && round < INOTIFY_FLOOD_ROUNDS; round++) passed = pwrite(descriptor, &byte, 1, 0) == 1 && pread(descriptor, &byte, 1, 0) == 1;
    static seen_event_t flood[INOTIFY_QUEUE_LIMIT + 8];
    int count = inotify_drain(inotify, flood, INOTIFY_QUEUE_LIMIT + 8);
    passed &= count == INOTIFY_QUEUE_LIMIT + 1 && flood[count - 1].mask == IN_Q_OVERFLOW && flood[count - 1].wd == -1;
    close(descriptor);
    close(inotify);
    unlink(file);
    return passed;
}

static int inotify_volume_cases(const char *volume) {
    char directory[INOTIFY_PATH_CAPACITY];
    snprintf(directory, sizeof(directory), "%s/ocarina-inotify", volume);
    if (mkdir(directory, 0755) != 0 && errno != EEXIST) return failed("mkdir of the inotify test directory");
    int passed = inotify_directory_events(directory) && inotify_file_events(directory) && inotify_flag_cases(directory);
    if (!passed) failed(volume);
    rmdir(directory);
    return passed;
}

static void test_inotify(void) {
    int passed = inotify_arguments_rejected();
    if (!passed) failed("argument errors");
    for (unsigned index = 0; passed && index < sizeof(volumes) / sizeof(volumes[0]); index++) passed = inotify_volume_cases(volumes[index].directory);
    if (passed && !(passed = inotify_overflow("/tmp"))) failed("queue overflow");
    report("INOTIFY", passed);
}

/* ── inotify on cgroup.events: IN_MODIFY when it changes, DELETE_SELF with the cgroup ── */

#define CGROUP_WATCHED CGROUP_ROOT "/ocarina-inotify"

static int event_present(const seen_event_t *events, int count, int wd, uint32_t mask, const char *name) {
    for (int index = 0; index < count; index++) if (event_matches(&events[index], wd, mask, name)) return 1;
    return 0;
}

static int inotify_wait_readable(int inotify) {
    struct pollfd poller = { .fd = inotify, .events = POLLIN };
    return poll(&poller, 1, EVENT_WAIT_MILLISECONDS) == 1;
}

static int cgroup_events_inotify(void) {
    int inotify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (mkdir(CGROUP_WATCHED, 0755) != 0 || inotify < 0) return failed("mkdir of the watched cgroup");
    int file_wd = inotify_add_watch(inotify, CGROUP_WATCHED "/cgroup.events", IN_MODIFY | IN_DELETE_SELF);
    int directory_wd = inotify_add_watch(inotify, CGROUP_WATCHED, IN_MODIFY);
    if (file_wd <= 0 || directory_wd <= 0) return failed("watches on cgroup.events and its cgroup");
    pid_t child = fork();
    if (child == 0) { pause(); _exit(0); }
    char text[16];
    snprintf(text, sizeof(text), "%d", (int)child);
    seen_event_t events[INOTIFY_EVENT_CAPACITY];
    if (child < 0 || text_write(CGROUP_WATCHED "/cgroup.procs", text) != 0) return failed("moving a process into the watched cgroup");
    int count = inotify_wait_readable(inotify) ? inotify_drain(inotify, events, INOTIFY_EVENT_CAPACITY) : 0;
    if (!event_present(events, count, file_wd, IN_MODIFY, "")) return failed("IN_MODIFY of cgroup.events after populated 1");
    if (!event_present(events, count, directory_wd, IN_MODIFY, "cgroup.events")) return failed("IN_MODIFY named cgroup.events on the cgroup directory");
    if (!event_present(events, count, directory_wd, IN_MODIFY, "cgroup.procs")) return failed("IN_MODIFY named cgroup.procs after the write");
    int status = 0;
    if (kill(child, SIGKILL) != 0 || waitpid(child, &status, 0) != child || !WIFSIGNALED(status)) return failed("ending the member process");
    count = inotify_wait_readable(inotify) ? inotify_drain(inotify, events, INOTIFY_EVENT_CAPACITY) : 0;
    if (!event_present(events, count, file_wd, IN_MODIFY, "")) return failed("IN_MODIFY of cgroup.events after populated 0");
    if (rmdir(CGROUP_WATCHED) != 0) return failed("rmdir of the watched cgroup");
    count = inotify_drain(inotify, events, INOTIFY_EVENT_CAPACITY);
    if (!event_present(events, count, file_wd, IN_DELETE_SELF, "") || !event_present(events, count, file_wd, IN_IGNORED, "")) return failed("DELETE_SELF and IGNORED of cgroup.events with its cgroup");
    close(inotify);
    return 1;
}

static void test_cgroup_inotify(void) {
    report("CGROUP-INOTIFY", cgroup_events_inotify());
}

int main(void) {
    test_descriptor_limits();
    test_futex_waitv();
    test_priority_inheritance();
    test_ntsync();
    test_cgroup();
    test_filesystem_calls();
    test_inotify();
    test_cgroup_inotify();
    return 0;
}
