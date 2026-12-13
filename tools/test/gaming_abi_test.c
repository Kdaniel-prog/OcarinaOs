/* Gaming kernel ABI test (glibc -static, run inside OcarinaOs by make test step 6): descriptor limits, futex_waitv, PI futexes, /dev/ntsync; see docs/testing.md. */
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
#include <sys/ioctl.h>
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
#define NTSYNC_MAX_WAIT_COUNT  64
#define NTSYNC_WAIT_MILLISECONDS 5000
#define BLOCKED_MILLISECONDS   100
#define WOKEN_MILLISECONDS     2000
#define NANOSECONDS_PER_MILLISECOND 1000000L
#define DEAD_BEEF              0xdeadbeef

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

/* ── /dev/ntsync: the cases of Linux tools/testing/selftests/drivers/ntsync ── */

/* UAPI (include/uapi/linux/ntsync.h); the host headers may predate Linux 6.14. */
struct ntsync_sem_args { uint32_t count, max; };
struct ntsync_mutex_args { uint32_t owner, count; };
struct ntsync_event_args { uint32_t manual, signaled; };
struct ntsync_wait_args { uint64_t timeout, objs; uint32_t count, index, flags, owner, alert, pad; };
#define NTSYNC_IOC_CREATE_SEM   _IOW('N', 0x80, struct ntsync_sem_args)
#define NTSYNC_IOC_SEM_RELEASE  _IOWR('N', 0x81, uint32_t)
#define NTSYNC_IOC_WAIT_ANY     _IOWR('N', 0x82, struct ntsync_wait_args)
#define NTSYNC_IOC_WAIT_ALL     _IOWR('N', 0x83, struct ntsync_wait_args)
#define NTSYNC_IOC_CREATE_MUTEX _IOW('N', 0x84, struct ntsync_mutex_args)
#define NTSYNC_IOC_MUTEX_UNLOCK _IOWR('N', 0x85, struct ntsync_mutex_args)
#define NTSYNC_IOC_MUTEX_KILL   _IOW('N', 0x86, uint32_t)
#define NTSYNC_IOC_CREATE_EVENT _IOW('N', 0x87, struct ntsync_event_args)
#define NTSYNC_IOC_EVENT_SET    _IOR('N', 0x88, uint32_t)
#define NTSYNC_IOC_EVENT_RESET  _IOR('N', 0x89, uint32_t)
#define NTSYNC_IOC_EVENT_PULSE  _IOR('N', 0x8a, uint32_t)
#define NTSYNC_IOC_SEM_READ     _IOR('N', 0x8b, struct ntsync_sem_args)
#define NTSYNC_IOC_MUTEX_READ   _IOR('N', 0x8c, struct ntsync_mutex_args)
#define NTSYNC_IOC_EVENT_READ   _IOR('N', 0x8d, struct ntsync_event_args)

static int ntsync_device, ntsync_alert, ntsync_ok;

/* Records the first failed check (with its line) and keeps going, like the selftest's EXPECT_*. */
#define EXPECT(condition) expect_line((condition), __LINE__)
static void expect_line(int condition, int line) {
    if (condition || !ntsync_ok) return;
    ntsync_ok = 0;
    snprintf(detail, sizeof(detail), "ntsync check at gaming_abi_test.c:%d (errno %d)", line, errno);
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
    ntsync_ok = 1;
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
    report("NTSYNC", ntsync_ok);
}

int main(void) {
    test_descriptor_limits();
    test_futex_waitv();
    test_priority_inheritance();
    test_ntsync();
    return 0;
}
