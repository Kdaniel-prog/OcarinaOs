/* Linux ABI smoke test (glibc -static, run inside OcarinaOs by make test step 6); see docs/kernel/linux-abi.md. */
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <elf.h>
#include <dirent.h>
#include <errno.h>
#include <linux/close_range.h>
#include <linux/netlink.h>
#include <fcntl.h>
#include <limits.h>
#include <malloc.h>
#include <linux/sched.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/auxv.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include "common/host_load.h"

#define THREAD_COUNT       4
#define THREAD_ITERATIONS  1000
#define EXEC_CHILD_STATUS  7
#define FORK_CHILD_STATUS  42
#define PAGE_SIZE          4096
#define SLEEP_NANOSECONDS  50000000L
#define SLEEP_MINIMUM      40000000L
#define TIMER_NANOSECONDS  20000000L
#define EVENT_COUNTER_VALUE 3
#define LOCK_CYCLES         200
#define LOCK_HOLD_NANOSECONDS    100000000L
#define LOCK_WAIT_MINIMUM        50000000L
#define SIGNAL_DELAY_NANOSECONDS 100000000L
#define DEADLOCK_CHILD_LOCKED    1
#define DEADLOCK_CHILD_DETECTED  2
#define LOCK_DETAIL_LENGTH       128
#define DURABILITY_PAGES         2
#define ATOMIC_RECORD_SIZE       4096   /* PIPE_BUF */
#define ATOMIC_RECORDS           16
#define CLOSE_DELAY_NANOSECONDS  50000000L
#define CLOSE_RANGE_BAD_FLAG     1
#define RESULT_TIMEOUT_MS        5000
#define EPOLL_WATCHED_FILES      1000
#define EPOLL_WATCH_BATCH        200      /* eventfds per holder process, under the 256-descriptor limit */
#define EPOLL_TIMED_WAITS        2000
#define EPOLL_TIMING_ROUNDS      3
#define EPOLL_SCALING_LIMIT      3        /* 1000 watched files may cost at most 3 times one watched file */
#define KERNEL_ADDRESS           0xFFFFFFFF80000000UL
#define NON_CANONICAL_ADDRESS    0x0000800000000000UL
#define LAST_CANONICAL_PAGE      0x00007FFFFFFFF000UL
#define BAD_POINTER_DETAIL_LENGTH 96
#define MMAP_MINIMUM_ADDRESS     0x10000UL
#define AT_RANDOM_BYTES          16
#define ASLR_BASE_COUNT          5
#define ASLR_LINE_LENGTH         128
#define ASLR_PROBE_PATH          "/mnt/sda/bin/aslr_probe"
#define PERSONALITY_QUERY        0xFFFFFFFFUL
#define CPUID_UMIP               (1U << 2)
#define UMIP_DUMMY_GDT_BASE      0xFFFFFFFFFFFE0000UL
#define UMIP_DUMMY_IDT_BASE      0xFFFFFFFFFFFF0000UL
#define UMIP_DUMMY_MACHINE_STATUS 0x80050033UL
#define RANDOM_SAMPLE_BYTES      65536
#define RANDOM_CHI_SQUARE_LIMIT  400.0
#define UNMAPPED_LOW_ADDRESS     0x1000UL
#define EXIT_DETAIL_LENGTH       96
#define EXIT_THREAD_WAIT_NANOSECONDS 50000000L
#define ROBUST_HOLD_NANOSECONDS  100000000L
#define IOVEC_RACE_ROUNDS        2000
#define IOVEC_DETAIL_LENGTH      96
#define IOV_MAX_COUNT            1024
#define INFINITE_SLEEP_PROBE_NANOSECONDS 200000000L
#define QUEUED_SIGNAL_COUNT      8
#define SIGCHLD_WAIT_SECONDS     5
#define RECURSIVE_FAULT_ALARM_SECONDS 5
#define ERESTARTSYS_VALUE        512
#define WINE_DETAIL_LENGTH       96
#define WINE_SOCKET_PATH         "/tmp/ocarina-abi-wine.sock"
#define WINE_GS_MARKER           0x6F636172696E61UL
#define MAPPING_DETAIL_LENGTH    96
#define FRAMEBUFFER_TEST_PAGES   3
#define FRAMEBUFFER_ATTEMPTS     3
#define FRAMEBUFFER_MARKER       0x4F434152494E4100UL
#define MREMAP_MARKER            42
#define HIGH_HINT_ADDRESS        0xFFFFFFFFFFFFF000UL
#define RESERVATION_BYTES        (1UL << 40)
#define RESERVATION_FORK_LIMIT_NANOSECONDS 1000000L
#define TIMING_RUNS              5
#define REGION_COUNT             10000
#define MAP_TIMING_OPERATIONS    1000
#define MAP_SCALING_LIMIT        4
#define STACK_LIMIT_BYTES        (16UL << 20)
#define STACK_DEEP_BYTES         (12UL << 20)
#define STACK_RUNAWAY_BYTES      (1UL << 30)
#define STACK_OVERFLOW_STATUS    9
#define LIMIT_TOTAL_BYTES        (512UL << 20)
#define LIMIT_DATA_BYTES         (32UL << 20)
#define LIMIT_PROBE_BYTES        (64UL << 20)
#define GUARD_GAP_BYTES          (256UL * PAGE_SIZE)
#define TRIM_BLOCK_BYTES         (16UL << 10)
#define TRIM_BLOCK_COUNT         4096           /* 64 MiB from brk: below glibc's mmap threshold */
#define TRIM_RELEASED_KILOBYTES  (48UL << 10)
#define LOCK_BYTES               (1UL << 20)
#define LOCK_LIMIT_BYTES         (64UL << 10)
#define UNPRIVILEGED_USER        1000
#define EXTEND_FILE_BYTES        (64 * 1024)
#define EXTEND_KEPT_BYTES        10
#define EXTEND_WRITE_AT          40000
#define SIGNALFD_VALUE           77
#define SIGNALFD_WAIT_MILLISECONDS 1000
#define SEAL_FILE_BYTES          16
#ifndef F_SEAL_EXEC
#define F_SEAL_EXEC              0x0020   /* Linux 6.3 uapi, newer than this glibc */
#endif
#ifndef MFD_NOEXEC_SEAL
#define MFD_NOEXEC_SEAL          0x0008U
#define MFD_EXEC                 0x0010U
#endif

static void report(const char *area, int passed, const char *detail) {
    printf("OCARINA-ABI-%s-%s%s%s\n", area, passed ? "OK" : "FAIL", passed ? "" : ": ", passed ? "" : detail);
    fflush(stdout);
}

static void report_skip(const char *area, const char *detail) {
    printf("OCARINA-ABI-%s-SKIP: %s\n", area, detail);
    fflush(stdout);
}

/* ── Threads, TLS, futex-based mutex and join ─────────────────────────── */

static __thread int thread_local_value;
static pthread_mutex_t counter_lock = PTHREAD_MUTEX_INITIALIZER;
static long counter;

static void *thread_body(void *argument) {
    thread_local_value = (int)(long)argument;
    for (int iteration = 0; iteration < THREAD_ITERATIONS; iteration++) {
        pthread_mutex_lock(&counter_lock);
        counter++;
        pthread_mutex_unlock(&counter_lock);
        if (iteration % 100 == 0) sched_yield();
    }
    long tid = syscall(SYS_gettid);
    return (void *)(long)(thread_local_value == (int)(long)argument && tid != getpid());
}

static void test_threads(void) {
    pthread_t threads[THREAD_COUNT];
    int passed = 1;
    thread_local_value = -1;
    for (long index = 0; index < THREAD_COUNT; index++)
        if (pthread_create(&threads[index], NULL, thread_body, (void *)(index + 1)) != 0) passed = 0;
    for (int index = 0; index < THREAD_COUNT; index++) {
        void *result = NULL;
        pthread_join(threads[index], &result);
        if (!result) passed = 0;
    }
    report("THREADS", passed && counter == THREAD_COUNT * THREAD_ITERATIONS && thread_local_value == -1,
           "counter, TLS or join mismatch");
}

/* ── fork, execve, wait4, getppid ─────────────────────────────────────── */

static void test_process(void) {
    char self[PATH_MAX] = {0};
    int resolved = readlink("/proc/self/exe", self, sizeof(self) - 1) > 0;
    pid_t parent = getpid();
    pid_t child = fork();
    if (child == 0) _exit(getppid() == parent ? FORK_CHILD_STATUS : 1);
    int status = 0;
    int forked = child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) &&
                 WEXITSTATUS(status) == FORK_CHILD_STATUS;
    child = fork();
    if (child == 0) {
        char *const arguments[] = { self, "exec-child", NULL };
        execve(self, arguments, environ);
        _exit(1);
    }
    int executed = child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) &&
                   WEXITSTATUS(status) == EXEC_CHILD_STATUS;
    report("PROCESS", resolved && forked && executed,
           !resolved ? "readlink /proc/self/exe" : forked ? "execve child status" : "fork child status");
}

/* ── Signals ──────────────────────────────────────────────────────────── */

static volatile sig_atomic_t user_signal_sender;
static volatile sig_atomic_t child_signals;

static void user_signal_handler(int signal, siginfo_t *information, void *context) {
    (void)context;
    if (signal == SIGUSR1) user_signal_sender = information->si_pid;
}

static void child_signal_handler(int signal) { (void)signal; child_signals++; }

static void test_signals(void) {
    struct sigaction action = {0};
    action.sa_sigaction = user_signal_handler;
    action.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR1, &action, NULL);
    kill(getpid(), SIGUSR1);
    int delivered = user_signal_sender == getpid();

    struct sigaction child_action = {0};
    child_action.sa_handler = child_signal_handler;
    sigaction(SIGCHLD, &child_action, NULL);
    pid_t child = fork();
    if (child == 0) {
        volatile char *guard = mmap(NULL, PAGE_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        *guard = 1;
        _exit(0);
    }
    int status = 0;
    pid_t waited;
    do waited = waitpid(child, &status, 0); while (waited < 0 && errno == EINTR);
    int segfault = waited == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV;

    sigset_t blocked, previous;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR2);
    sigprocmask(SIG_BLOCK, &blocked, &previous);
    kill(getpid(), SIGUSR2);
    sigset_t pending;
    sigpending(&pending);
    int masked = sigismember(&pending, SIGUSR2);
    struct timespec no_wait = {0, 0};
    int taken = sigtimedwait(&blocked, NULL, &no_wait) == SIGUSR2;
    sigprocmask(SIG_SETMASK, &previous, NULL);

    report("SIGNALS", delivered && segfault && child_signals > 0 && masked && taken,
           !delivered ? "SIGUSR1 handler" : !segfault ? "SIGSEGV child" : !child_signals ? "SIGCHLD" : "mask");
}

/* ── Signal and time semantics: saturation, real_blocked, queueing, force_sig, restart marker ── */

/* nanosleep with the largest timespec must sleep (Linux saturates at KTIME_MAX), not wrap and return. */
static int infinite_sleep_sleeps(void) {
    pid_t child = fork();
    if (child == 0) {
        struct timespec forever = { LONG_MAX, 999999999L };
        nanosleep(&forever, NULL);
        _exit(0);
    }
    struct timespec probe = { 0, INFINITE_SLEEP_PROBE_NANOSECONDS };
    nanosleep(&probe, NULL);
    int still_asleep = waitpid(child, NULL, WNOHANG) == 0;
    kill(child, SIGKILL);
    int status = 0;
    waitpid(child, &status, 0);
    return still_asleep && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
}

/* SIGCHLD is ignored by default, but a blocked one must still reach sigtimedwait. */
static int blocked_child_signal_waits(void) {
    signal(SIGCHLD, SIG_DFL);
    sigset_t child_only, previous;
    sigemptyset(&child_only);
    sigaddset(&child_only, SIGCHLD);
    sigprocmask(SIG_BLOCK, &child_only, &previous);
    pid_t child = fork();
    if (child == 0) _exit(0);
    siginfo_t information = {0};
    struct timespec limit = { SIGCHLD_WAIT_SECONDS, 0 };
    int received = sigtimedwait(&child_only, &information, &limit) == SIGCHLD && information.si_pid == child;
    waitpid(child, NULL, 0);
    sigprocmask(SIG_SETMASK, &previous, NULL);
    return received;
}

static int queued_value_arrives(int index) {
    sigset_t real_time_only;
    sigemptyset(&real_time_only);
    sigaddset(&real_time_only, SIGRTMIN);
    siginfo_t information = {0};
    struct timespec no_wait = {0, 0};
    return sigtimedwait(&real_time_only, &information, &no_wait) == SIGRTMIN &&
           information.si_code == SI_QUEUE && information.si_value.sival_int == index;
}

/* Every real-time sigqueue() arrives, in order, with its value; a standard signal pends only once. */
static int queued_signals_keep_values(void) {
    sigset_t set, previous;
    sigemptyset(&set);
    sigaddset(&set, SIGRTMIN);
    sigaddset(&set, SIGUSR2);
    sigprocmask(SIG_BLOCK, &set, &previous);
    for (int index = 0; index < QUEUED_SIGNAL_COUNT; index++) sigqueue(getpid(), SIGRTMIN, (union sigval){ .sival_int = index });
    sigqueue(getpid(), SIGUSR2, (union sigval){ .sival_int = 0 });
    sigqueue(getpid(), SIGUSR2, (union sigval){ .sival_int = 1 });
    int in_order = 1;
    for (int index = 0; index < QUEUED_SIGNAL_COUNT; index++) in_order = in_order && queued_value_arrives(index);
    struct timespec no_wait = {0, 0};
    int standard_once = sigtimedwait(&set, NULL, &no_wait) == SIGUSR2 && sigtimedwait(&set, NULL, &no_wait) < 0 && errno == EAGAIN;
    sigprocmask(SIG_SETMASK, &previous, NULL);
    return in_order && standard_once;
}

static void faulting_handler(int signal) {
    (void)signal;
    *(volatile char *)UNMAPPED_LOW_ADDRESS = 1;
}

/* A fault inside the SIGSEGV handler (SIGSEGV blocked there) kills the process instead of recursing (Linux force_sig). */
static int recursive_fault_kills(void) {
    pid_t child = fork();
    if (child == 0) {
        alarm(RECURSIVE_FAULT_ALARM_SECONDS);
        signal(SIGSEGV, faulting_handler);
        faulting_handler(0);
        _exit(0);
    }
    int status = 0;
    waitpid(child, &status, 0);
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV;
}

static void return_value_handler(int signal, siginfo_t *information, void *context) {
    (void)signal; (void)information;
    ((ucontext_t *)context)->uc_mcontext.gregs[REG_RAX] = -ERESTARTSYS_VALUE;
}

/* rt_sigreturn clears the in-syscall marker: a restored -ERESTARTSYS is returned as it is, never restarted. */
static int sigreturn_does_not_restart(void) {
    struct sigaction action = {0}, previous;
    action.sa_sigaction = return_value_handler;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGUSR1, &action, &previous);
    long result = syscall(SYS_tgkill, getpid(), (pid_t)syscall(SYS_gettid), SIGUSR1);
    int error = errno;
    sigaction(SIGUSR1, &previous, NULL);
    return result == -1 && error == ERESTARTSYS_VALUE;
}

static void test_signals_semantics(void) {
    int sleeps = infinite_sleep_sleeps(), child_signal = blocked_child_signal_waits();
    int queued = queued_signals_keep_values(), recursive = recursive_fault_kills(), marker = sigreturn_does_not_restart();
    report("SIGNALS2", sleeps && child_signal && queued && recursive && marker,
           !sleeps ? "sleep infinity returned" : !child_signal ? "blocked SIGCHLD lost" :
           !queued ? "sigqueue values" : !recursive ? "fault in SIGSEGV handler" : "restart after rt_sigreturn");
}

/* ── pipe/poll, epoll, eventfd, timerfd, socketpair with SCM_RIGHTS ───── */

static int send_descriptor(int socket, int descriptor) {
    char byte = 'F';
    struct iovec vector = { &byte, 1 };
    char control[CMSG_SPACE(sizeof(int))] = {0};
    struct msghdr message = { .msg_iov = &vector, .msg_iovlen = 1, .msg_control = control,
                              .msg_controllen = sizeof(control) };
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(header), &descriptor, sizeof(int));
    return sendmsg(socket, &message, 0) == 1;
}

static int receive_descriptor(int socket) {
    char byte = 0;
    struct iovec vector = { &byte, 1 };
    char control[CMSG_SPACE(sizeof(int))] = {0};
    struct msghdr message = { .msg_iov = &vector, .msg_iovlen = 1, .msg_control = control,
                              .msg_controllen = sizeof(control) };
    if (recvmsg(socket, &message, MSG_CMSG_CLOEXEC) != 1) return -1;
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    if (!header || header->cmsg_type != SCM_RIGHTS) return -1;
    int descriptor;
    memcpy(&descriptor, CMSG_DATA(header), sizeof(int));
    return descriptor;
}

static void test_events(void) {
    int pipe_ends[2];
    int piped = pipe2(pipe_ends, O_CLOEXEC) == 0 && write(pipe_ends[1], "x", 1) == 1;
    struct pollfd poll_entry = { .fd = pipe_ends[0], .events = POLLIN };
    char byte = 0;
    piped = piped && poll(&poll_entry, 1, 1000) == 1 && (poll_entry.revents & POLLIN) &&
            read(pipe_ends[0], &byte, 1) == 1 && byte == 'x';

    int epoll = epoll_create1(EPOLL_CLOEXEC);
    int event = eventfd(0, EFD_NONBLOCK);
    int timer = timerfd_create(CLOCK_MONOTONIC, 0);
    struct epoll_event interest = { .events = EPOLLIN, .data.u32 = 1 };
    epoll_ctl(epoll, EPOLL_CTL_ADD, event, &interest);
    interest.data.u32 = 2;
    epoll_ctl(epoll, EPOLL_CTL_ADD, timer, &interest);
    uint64_t value = EVENT_COUNTER_VALUE;
    int seen = write(event, &value, sizeof(value)) == sizeof(value) ? 0 : -1;
    struct itimerspec expiry = { .it_value = { 0, TIMER_NANOSECONDS } };
    timerfd_settime(timer, 0, &expiry, NULL);
    for (int round = 0; round < 10 && seen >= 0 && seen != 3; round++) {
        struct epoll_event ready[2];
        int count = epoll_wait(epoll, ready, 2, 1000);
        for (int index = 0; index < count; index++) {
            int source = ready[index].data.u32 == 1 ? event : timer;
            if (read(source, &value, sizeof(value)) != sizeof(value)) continue;
            if (source == timer ? value >= 1 : value == EVENT_COUNTER_VALUE) seen |= (int)ready[index].data.u32;
        }
    }

    int pair[2];
    int passed_ok = socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 && send_descriptor(pair[0], pipe_ends[1]);
    int received = passed_ok ? receive_descriptor(pair[1]) : -1;
    passed_ok = received >= 0 && received != pipe_ends[1] && write(received, "y", 1) == 1 &&
                read(pipe_ends[0], &byte, 1) == 1 && byte == 'y';
    report("EVENTS", piped && seen == 3 && passed_ok,
           !piped ? "pipe/poll" : seen != 3 ? "epoll/eventfd/timerfd" : "SCM_RIGHTS");
}

/* ── mmap, mprotect, MAP_FIXED, shared memfd, brk ─────────────────────── */

static void test_memory(void) {
    char *anonymous = mmap(NULL, 4 * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int passed = anonymous != MAP_FAILED && anonymous[PAGE_SIZE] == 0;
    if (passed) {
        anonymous[PAGE_SIZE] = 5;
        char *fixed = mmap(anonymous + 2 * PAGE_SIZE, PAGE_SIZE, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        passed = fixed == anonymous + 2 * PAGE_SIZE && anonymous[PAGE_SIZE] == 5 &&
                 mprotect(anonymous, PAGE_SIZE, PROT_READ) == 0 && munmap(anonymous, 4 * PAGE_SIZE) == 0;
    }
    int memory_file = memfd_create("abi-test", MFD_CLOEXEC);
    int shared = memory_file >= 0 && ftruncate(memory_file, PAGE_SIZE) == 0;
    if (shared) {
        char *view = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, memory_file, 0);
        char text[6] = {0};
        shared = view != MAP_FAILED && (memcpy(view, "shared", 6), pread(memory_file, text, 6, 0) == 6) &&
                 memcmp(text, "shared", 6) == 0;
    }
    char *heap = malloc(1 << 20);
    int heap_ok = heap != NULL && (memset(heap, 1, 1 << 20), heap[(1 << 20) - 1] == 1);
    free(heap);
    void *old_break = sbrk(0);
    int break_ok = sbrk(PAGE_SIZE) == old_break && (((char *)old_break)[PAGE_SIZE - 1] = 1);
    report("MEMORY", passed && shared && heap_ok && break_ok,
           !passed ? "mmap/MAP_FIXED/mprotect" : !shared ? "memfd MAP_SHARED" : "malloc/brk");
}

/* ── Copy-on-write fork and private file mappings (page cache) ────────── */

static void test_copy_on_write(void) {
    volatile char *value = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int forked = value != MAP_FAILED;
    if (forked) {
        *value = 1;
        pid_t child = fork();
        if (child == 0) {
            int saw_parent = *value == 1;
            *value = 2;
            _exit(saw_parent && *value == 2 ? 0 : 1);
        }
        int status = 0;
        forked = child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
                 *value == 1 && (*value = 3, *value == 3);
    }
    char self[PATH_MAX] = {0};
    int file = readlink("/proc/self/exe", self, sizeof(self) - 1) > 0 ? open(self, O_RDONLY) : -1;
    char *first = file >= 0 ? mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, file, 0) : MAP_FAILED;
    char *second = file >= 0 ? mmap(NULL, PAGE_SIZE, PROT_READ, MAP_PRIVATE, file, 0) : MAP_FAILED;
    char on_disk = 0;
    int private_file = first != MAP_FAILED && second != MAP_FAILED && memcmp(first, "\177ELF", 4) == 0 &&
                       (first[0] = 'X', second[0] == 0177) && pread(file, &on_disk, 1, 0) == 1 && on_disk == 0177;
    report("COW", forked && private_file, !forked ? "fork child changed the parent's page" : "private file mapping");
}

/* ── clock_gettime and nanosleep ──────────────────────────────────────── */

static void test_time(void) {
    struct timespec before, after, pause = { 0, SLEEP_NANOSECONDS };
    clock_gettime(CLOCK_MONOTONIC, &before);
    nanosleep(&pause, NULL);
    clock_gettime(CLOCK_MONOTONIC, &after);
    long elapsed = (after.tv_sec - before.tv_sec) * 1000000000L + (after.tv_nsec - before.tv_nsec);
    struct timespec wall;
    clock_gettime(CLOCK_REALTIME, &wall);
    report("TIME", elapsed >= SLEEP_MINIMUM && wall.tv_sec > 1700000000L, "sleep or wall clock");
}

/* ── File locks: POSIX record locks, OFD locks and flock across fork ──── */

static void sleep_nanoseconds(long nanoseconds) {
    struct timespec pause = { 0, nanoseconds };
    while (nanosleep(&pause, &pause) != 0 && errno == EINTR) {}
}

static long nanoseconds_since(const struct timespec *start) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - start->tv_sec) * 1000000000L + (now.tv_nsec - start->tv_nsec);
}

static int set_lock(int fd, int command, short type, off_t start, off_t length) {
    struct flock lock = { .l_type = type, .l_whence = SEEK_SET, .l_start = start, .l_len = length };
    return fcntl(fd, command, &lock);
}

static int child_exit_code(pid_t child) {
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

/* F_GETLK from a forked child, so the caller's own POSIX locks count as another process's. */
static struct flock probe_from_child(const char *path, int command, short type, off_t start, off_t length) {
    struct flock result = { .l_type = -1 };
    int channel[2];
    if (pipe(channel) != 0) return result;
    pid_t child = fork();
    if (child == 0) {
        int own = open(path, O_RDWR);
        struct flock lock = { .l_type = type, .l_whence = SEEK_SET, .l_start = start, .l_len = length };
        if (own < 0 || fcntl(own, command, &lock) != 0) lock.l_type = -1;
        _exit(write(channel[1], &lock, sizeof(lock)) == sizeof(lock) ? 0 : 1);
    }
    close(channel[1]);
    if (child < 0 || read(channel[0], &result, sizeof(result)) != sizeof(result)) result.l_type = -1;
    close(channel[0]);
    child_exit_code(child);
    return result;
}

static int flock_from_child(const char *path) {
    pid_t child = fork();
    if (child == 0) {
        int own = open(path, O_RDWR);
        _exit(own >= 0 && flock(own, LOCK_EX | LOCK_NB) == 0 ? 0 : 1);
    }
    return child_exit_code(child);
}

static const char *check_lock_visibility(const char *path, int fd) {
    if (set_lock(fd, F_SETLK, F_WRLCK, 0, 100) != 0 || set_lock(fd, F_SETLK, F_UNLCK, 40, 20) != 0) return "F_SETLK";
    int description = open(path, O_RDWR);
    if (description < 0 || set_lock(description, F_OFD_SETLK, F_RDLCK, 1000, 0) != 0) return "F_OFD_SETLK";
    struct flock head = probe_from_child(path, F_GETLK, F_WRLCK, 0, 1);
    struct flock hole = probe_from_child(path, F_GETLK, F_WRLCK, 50, 1);
    struct flock tail = probe_from_child(path, F_OFD_GETLK, F_RDLCK, 70, 1);
    struct flock shared = probe_from_child(path, F_GETLK, F_WRLCK, 5000, 1);
    close(description);
    struct flock after_close = probe_from_child(path, F_GETLK, F_WRLCK, 0, 0);
    if (head.l_type != F_WRLCK || head.l_pid != getpid() || head.l_start != 0 || head.l_len != 40)
        return "F_GETLK in the child did not report the parent's lock and pid";
    if (hole.l_type != F_UNLCK || tail.l_type != F_WRLCK || tail.l_start != 60 || tail.l_len != 40)
        return "unlocking the middle of a range did not split it";
    if (shared.l_type != F_RDLCK || shared.l_pid != -1 || shared.l_start != 1000 || shared.l_len != 0)
        return "OFD lock not reported with l_pid -1";
    return after_close.l_type == F_UNLCK ? NULL : "close of another descriptor did not drop the POSIX locks";
}

static const char *check_wait_for_exit(const char *path) {
    int ready[2];
    if (pipe(ready) != 0) return "pipe";
    pid_t child = fork();
    if (child == 0) {
        int own = open(path, O_RDWR);
        char locked = own >= 0 && set_lock(own, F_SETLK, F_WRLCK, 0, 0) == 0;
        if (write(ready[1], &locked, 1) != 1) _exit(1);
        sleep_nanoseconds(LOCK_HOLD_NANOSECONDS);
        _exit(0);
    }
    close(ready[1]);
    char locked = 0;
    int synchronized = read(ready[0], &locked, 1) == 1 && locked;
    close(ready[0]);
    int fd = open(path, O_RDWR);
    int refused = set_lock(fd, F_SETLK, F_WRLCK, 0, 1) == -1 && errno == EAGAIN;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    int waited = set_lock(fd, F_SETLKW, F_WRLCK, 0, 1) == 0 && nanoseconds_since(&start) >= LOCK_WAIT_MINIMUM;
    child_exit_code(child);
    close(fd);
    return !synchronized ? "child could not lock" : !refused ? "F_SETLK did not return EAGAIN"
         : !waited ? "F_SETLKW did not wait for the holder to exit" : NULL;
}

static const char *check_flock(const char *path, int fd) {
    if (flock(fd, LOCK_SH) != 0 || flock(fd, LOCK_EX) != 0) return "flock shared to exclusive";
    pid_t child = fork();
    if (child == 0) {
        int own = open(path, O_RDWR);
        int exclusive_refused = flock(own, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK;
        int shared_refused = flock(own, LOCK_SH | LOCK_NB) == -1 && errno == EWOULDBLOCK;
        int independent = set_lock(own, F_SETLK, F_WRLCK, 0, 0) == 0;
        int inherited = flock(fd, LOCK_EX | LOCK_NB) == 0;
        _exit(!exclusive_refused ? 1 : !shared_refused ? 2 : !independent ? 3 : !inherited ? 4 : 0);
    }
    int code = child_exit_code(child);
    int unlocked = flock(fd, LOCK_UN) == 0;
    switch (code) {
    case 0:  return unlocked ? NULL : "LOCK_UN";
    case 1:  return "flock(LOCK_EX | LOCK_NB) did not return EWOULDBLOCK";
    case 2:  return "flock(LOCK_SH | LOCK_NB) did not return EWOULDBLOCK";
    case 3:  return "a flock lock blocked a POSIX lock";
    case 4:  return "an inherited descriptor did not share the flock lock";
    default: return "flock child";
    }
}

/* Both processes hold one byte and wait for the other's: exactly one of them must get EDEADLK. */
static const char *check_deadlock(const char *path, int fd) {
    int ready[2], go[2];
    if (pipe(ready) != 0) return "pipe";
    if (pipe(go) != 0) { close(ready[0]); close(ready[1]); return "pipe"; }
    if (set_lock(fd, F_SETLK, F_WRLCK, 0, 1) != 0) return "lock A";
    pid_t child = fork();
    if (child == 0) {
        int own = open(path, O_RDWR);
        char byte = own >= 0 && set_lock(own, F_SETLK, F_WRLCK, 1, 1) == 0 ? 'B' : '!';
        if (write(ready[1], &byte, 1) != 1 || read(go[0], &byte, 1) != 1) _exit(3);
        if (set_lock(own, F_SETLKW, F_WRLCK, 0, 1) == 0) _exit(DEADLOCK_CHILD_LOCKED);
        _exit(errno == EDEADLK ? DEADLOCK_CHILD_DETECTED : 3);
    }
    char byte = 0;
    int synchronized = read(ready[0], &byte, 1) == 1 && byte == 'B' && write(go[1], &byte, 1) == 1;
    close(ready[0]); close(ready[1]); close(go[0]); close(go[1]);
    int parent_locked = 0, parent_detected = 0;
    if (synchronized) {
        parent_locked = set_lock(fd, F_SETLKW, F_WRLCK, 1, 1) == 0;
        parent_detected = !parent_locked && errno == EDEADLK;
        if (parent_detected) set_lock(fd, F_SETLK, F_UNLCK, 0, 1);
    }
    int code = child_exit_code(child);
    set_lock(fd, F_SETLK, F_UNLCK, 0, 0);
    if (!synchronized) return "child could not lock B";
    return (parent_detected && code == DEADLOCK_CHILD_LOCKED) || (parent_locked && code == DEADLOCK_CHILD_DETECTED)
         ? NULL : "AB/BA lock order did not return EDEADLK";
}

static void interrupt_handler(int signal) { (void)signal; }

static const char *check_interrupt(const char *path, int fd) {
    int ready[2];
    if (pipe(ready) != 0) return "pipe";
    if (set_lock(fd, F_SETLK, F_WRLCK, 0, 1) != 0) return "lock";
    pid_t child = fork();
    if (child == 0) {
        struct sigaction action = { .sa_handler = interrupt_handler };
        sigaction(SIGUSR2, &action, NULL);
        int own = open(path, O_RDWR);
        char byte = 'R';
        if (own < 0 || write(ready[1], &byte, 1) != 1) _exit(3);
        if (set_lock(own, F_SETLKW, F_WRLCK, 0, 1) == 0) _exit(1);
        _exit(errno == EINTR ? 0 : 2);
    }
    char byte = 0;
    int synchronized = read(ready[0], &byte, 1) == 1;
    close(ready[0]); close(ready[1]);
    sleep_nanoseconds(SIGNAL_DELAY_NANOSECONDS);
    kill(child, SIGUSR2);
    sleep_nanoseconds(SIGNAL_DELAY_NANOSECONDS);
    set_lock(fd, F_SETLK, F_UNLCK, 0, 1);
    int code = child_exit_code(child);
    return !synchronized ? "child" : code == 0 ? NULL : "a signal did not interrupt F_SETLKW with EINTR";
}

static const char *check_lock_cycles(const char *path, int fd) {
    for (int cycle = 0; cycle < LOCK_CYCLES; cycle++) {
        int description = open(path, O_RDWR);
        int cycled = description >= 0 && set_lock(fd, F_SETLK, F_WRLCK, cycle, 10) == 0 &&
                     set_lock(fd, F_SETLK, F_RDLCK, cycle + 2, 3) == 0 &&
                     set_lock(description, F_OFD_SETLK, F_RDLCK, 1000 + cycle, 1) == 0 &&
                     flock(description, LOCK_EX) == 0 && set_lock(fd, F_SETLK, F_UNLCK, 0, 0) == 0;
        if (description >= 0) close(description);
        if (!cycled) return "lock/unlock cycle";
    }
    struct flock left = probe_from_child(path, F_GETLK, F_WRLCK, 0, 0);
    if (left.l_type != F_UNLCK) return "a record lock survived unlock and close";
    return flock_from_child(path) == 0 ? NULL : "a flock lock survived the last close";
}

static void test_locks(void) {
    static const struct { const char *name; const char *path; } files[] = {
        { "ext4", "/mnt/sda/lock-test" }, { "FAT32", "/mnt/sdb/lock-test" }, { "ramfs", "/tmp/lock-test" },
    };
    static char detail[LOCK_DETAIL_LENGTH];
    signal(SIGCHLD, SIG_DFL);
    mkdir("/tmp", 0777);
    const char *failure = NULL;
    for (unsigned index = 0; index < sizeof(files) / sizeof(files[0]) && !failure; index++) {
        const char *path = files[index].path;
        int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
        failure = fd < 0 ? "open" : NULL;
        if (!failure) failure = check_lock_visibility(path, fd);
        if (!failure) failure = check_wait_for_exit(path);
        if (!failure) failure = check_flock(path, fd);
        if (!failure) failure = check_deadlock(path, fd);
        if (!failure) failure = check_interrupt(path, fd);
        if (!failure) failure = check_lock_cycles(path, fd);
        if (fd >= 0) close(fd);
        unlink(path);
        if (failure) snprintf(detail, sizeof(detail), "%s: %s", files[index].name, failure);
    }
    report("LOCKS", !failure, detail);
}

/* ── Durability: fsync, msync of shared file mappings, open files across unlink and rename ── */

static int read_matches(int fd, off_t offset, const char *expected, size_t length) {
    char buffer[64];
    return length <= sizeof(buffer) && pread(fd, buffer, length, offset) == (ssize_t)length &&
           memcmp(buffer, expected, length) == 0;
}

static const char *check_fsync(const char *path) {
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return "open";
    int synced = write(fd, "durable", 7) == 7 && fsync(fd) == 0 && fdatasync(fd) == 0;
    close(fd);
    sync();
    fd = open(path, O_RDONLY);
    int read_back = fd >= 0 && read_matches(fd, 0, "durable", 7);
    if (fd >= 0) close(fd);
    return !synced ? "fsync or fdatasync" : read_back ? NULL : "data lost after fsync and reopen";
}

static const char *check_shared_mapping(const char *path) {
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || ftruncate(fd, DURABILITY_PAGES * PAGE_SIZE) != 0) return "create";
    char *map = mmap(NULL, DURABILITY_PAGES * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) { close(fd); return "mmap MAP_SHARED"; }
    memcpy(map + PAGE_SIZE + 8, "mapped", 6);
    const char *failure = read_matches(fd, PAGE_SIZE + 8, "mapped", 6) ? NULL : "read does not see a mapped write";
    if (!failure && (pwrite(fd, "written", 7, 16) != 7 || memcmp(map + 16, "written", 7) != 0))
        failure = "the mapping does not see write()";
    if (!failure && msync(map, DURABILITY_PAGES * PAGE_SIZE, MS_SYNC) != 0) failure = "msync MS_SYNC";
    if (!failure && (msync(map + 1, PAGE_SIZE, MS_SYNC) != -1 || errno != EINVAL)) failure = "unaligned msync";
    if (!failure && (msync(map, PAGE_SIZE, MS_SYNC | MS_ASYNC) != -1 || errno != EINVAL)) failure = "msync flags";
    memcpy(map + 32, "unmapped", 8);
    munmap(map, DURABILITY_PAGES * PAGE_SIZE);
    if (!failure && (msync(map, PAGE_SIZE, MS_ASYNC) != -1 || errno != ENOMEM)) failure = "msync of an unmapped range";
    if (!failure && fsync(fd) != 0) failure = "fsync after munmap";
    close(fd);
    fd = open(path, O_RDONLY);
    if (!failure && (fd < 0 || !read_matches(fd, PAGE_SIZE + 8, "mapped", 6) || !read_matches(fd, 16, "written", 7) ||
                     !read_matches(fd, 32, "unmapped", 8)))
        failure = "mapped data lost after reopen";
    if (fd >= 0) close(fd);
    return failure;
}

static int fd_path_is(int fd, const char *expected) {
    char link[64], target[PATH_MAX];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t length = readlink(link, target, sizeof(target) - 1);
    if (length < 0) return 0;
    target[length] = 0;
    return strcmp(target, expected) == 0;
}

static const char *check_open_file_lifetime(const char *path, const char *renamed) {
    char deleted[PATH_MAX];
    snprintf(deleted, sizeof(deleted), "%s (deleted)", renamed);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_APPEND, 0644);
    if (fd < 0) return "open";
    int duplicate = dup(fd);
    struct stat status;
    const char *failure = write(fd, "first", 5) == 5 && write(duplicate, "second", 6) == 6 &&
                          lseek(duplicate, 0, SEEK_CUR) == 11 ? NULL : "O_APPEND or the offset shared by dup";
    if (!failure && (rename(path, renamed) != 0 || !fd_path_is(fd, renamed))) failure = "rename keeps the open file";
    if (!failure && (unlink(renamed) != 0 || !read_matches(fd, 0, "firstsecond", 11))) failure = "unlink while open";
    if (!failure && (fstat(fd, &status) != 0 || status.st_nlink != 0)) failure = "link count of an unlinked file";
    if (!failure && !fd_path_is(duplicate, deleted)) failure = "/proc/self/fd name of an unlinked file";
    if (!failure && (access(renamed, F_OK) == 0 || errno != ENOENT)) failure = "unlinked name still found";
    close(duplicate);
    close(fd);
    return failure;
}

static void test_durability(void) {
    static const struct { const char *name; const char *path; const char *renamed; } files[] = {
        { "ext4", "/mnt/sda/durable", "/mnt/sda/durable-renamed" },
        { "FAT32", "/mnt/sdb/durable", "/mnt/sdb/renamed" },
        { "ramfs", "/tmp/durable", "/tmp/durable-renamed" },
    };
    static char detail[LOCK_DETAIL_LENGTH];
    const char *failure = NULL;
    for (unsigned index = 0; index < sizeof(files) / sizeof(files[0]) && !failure; index++) {
        failure = check_fsync(files[index].path);
        if (!failure) failure = check_shared_mapping(files[index].path);
        unlink(files[index].path);
        if (!failure) failure = check_open_file_lifetime(files[index].path, files[index].renamed);
        if (failure) snprintf(detail, sizeof(detail), "%s: %s", files[index].name, failure);
    }
    report("DURABILITY", !failure, detail);
}

/* ── Descriptors: references across blocking calls, positional I/O, close_range, atomic pipe writes ── */

static int blocked_pipe;

static void *blocked_reader(void *argument) {
    char byte = 0;
    (void)argument;
    return (void *)(long)(read(blocked_pipe, &byte, 1) == 1 && byte == 'z');
}

static const char *check_close_while_reading(void) {
    int ends[2];
    pthread_t reader;
    void *result = NULL;
    if (pipe(ends) != 0) return "pipe";
    blocked_pipe = ends[0];
    if (pthread_create(&reader, NULL, blocked_reader, NULL) != 0) return "pthread_create";
    struct timespec delay = { 0, CLOSE_DELAY_NANOSECONDS };
    nanosleep(&delay, NULL);
    close(ends[0]);   /* Linux: the blocked read keeps its file and still gets the data */
    int written = write(ends[1], "z", 1) == 1;
    pthread_join(reader, &result);
    close(ends[1]);
    return written && result ? NULL : "close during a blocking read";
}

static const char *check_positional_io(void) {
    int fd = open("/tmp/positional", O_RDWR | O_CREAT | O_TRUNC, 0644);
    int ends[2];
    char buffer[4] = { 0 };
    if (fd < 0 || pipe(ends) != 0) return "open";
    int moved = write(fd, "abcdef", 6) != 6 || pwrite(fd, "XY", 2, 1) != 2 || lseek(fd, 0, SEEK_CUR) != 6 ||
                pread(fd, buffer, 3, 0) != 3 || memcmp(buffer, "aXY", 3) != 0 || lseek(fd, 0, SEEK_CUR) != 6;
    int seek_error = pread(ends[0], buffer, 1, 0) == -1 && errno == ESPIPE;
    close(fd);
    close(ends[0]);
    close(ends[1]);
    unlink("/tmp/positional");
    return moved ? "pread/pwrite moved the file offset" : seek_error ? NULL : "pread on a pipe";
}

static const char *check_close_range(void) {
    int fd = dup(1);
    if (fd < 0) return "dup";
    int flagged = syscall(SYS_close_range, fd, fd, CLOSE_RANGE_CLOEXEC) == 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC);
    int rejected = syscall(SYS_close_range, fd, fd, CLOSE_RANGE_BAD_FLAG) == -1 && errno == EINVAL;
    int closed = syscall(SYS_close_range, fd, fd, 0) == 0 && fcntl(fd, F_GETFD) == -1;
    return !flagged ? "CLOSE_RANGE_CLOEXEC" : !rejected ? "close_range with a bad flag" : closed ? NULL : "close_range";
}

static void write_records(int fd, char fill) {
    char record[ATOMIC_RECORD_SIZE];
    memset(record, fill, sizeof(record));
    for (int index = 0; index < ATOMIC_RECORDS; index++)
        if (write(fd, record, sizeof(record)) != (ssize_t)sizeof(record)) _exit(1);
    _exit(0);
}

static const char *check_atomic_pipe_writes(void) {
    int ends[2];
    if (pipe(ends) != 0) return "pipe";
    pid_t writers[2];
    for (int index = 0; index < 2; index++)
        if ((writers[index] = fork()) == 0) { close(ends[0]); write_records(ends[1], (char)('a' + index)); }
    close(ends[1]);
    static char record[ATOMIC_RECORD_SIZE];
    int records = 0, mixed = 0;
    for (;;) {
        size_t filled = 0;
        ssize_t got = 1;
        while (filled < sizeof(record) && (got = read(ends[0], record + filled, sizeof(record) - filled)) > 0) filled += (size_t)got;
        if (filled < sizeof(record)) break;
        for (size_t offset = 1; offset < sizeof(record); offset++) mixed |= record[offset] != record[0];
        records++;
    }
    close(ends[0]);
    for (int index = 0; index < 2; index++) waitpid(writers[index], NULL, 0);
    return mixed ? "two writers' PIPE_BUF records interleaved" : records == 2 * ATOMIC_RECORDS ? NULL : "records lost";
}

static void test_descriptors(void) {
    signal(SIGCHLD, SIG_DFL);
    mkdir("/tmp", 0777);
    const char *failure = check_close_while_reading();
    if (!failure) failure = check_positional_io();
    if (!failure) failure = check_close_range();
    if (!failure) failure = check_atomic_pipe_writes();
    report("DESCRIPTORS", !failure, failure);
}

/* ── epoll: nesting loops, edge-triggered wake-ups, an instance outliving its creator ── */

static const char *check_epoll_loop(void) {
    int first = epoll_create1(0), second = epoll_create1(0);
    struct epoll_event interest = { .events = EPOLLIN };
    int added = epoll_ctl(first, EPOLL_CTL_ADD, second, &interest) == 0;
    int looped = epoll_ctl(second, EPOLL_CTL_ADD, first, &interest) == -1 && errno == ELOOP;
    close(first);
    close(second);
    return added && looped ? NULL : "an epoll loop was not refused with ELOOP";
}

static const char *check_epoll_edge(void) {
    int ends[2], epoll = epoll_create1(0);
    struct epoll_event interest = { .events = EPOLLIN | EPOLLET }, ready;
    char buffer[8];
    if (pipe2(ends, O_NONBLOCK) != 0 || epoll_ctl(epoll, EPOLL_CTL_ADD, ends[0], &interest) != 0) return "setup";
    int first = write(ends[1], "1", 1) == 1 && epoll_wait(epoll, &ready, 1, 1000) == 1;
    int drained = read(ends[0], buffer, sizeof(buffer)) == 1 && read(ends[0], buffer, sizeof(buffer)) == -1;
    int quiet = epoll_wait(epoll, &ready, 1, 0) == 0;
    int second = write(ends[1], "2", 1) == 1 && epoll_wait(epoll, &ready, 1, 1000) == 1;
    close(ends[0]);
    close(ends[1]);
    close(epoll);
    return !first || !drained ? "first edge" : !quiet ? "edge reported twice" : second ? NULL : "edge after a drain lost";
}

/* Every write is a new edge, even before the reader drained the pipe (Linux pipe_write with epoll users). */
static const char *check_epoll_edge_without_drain(void) {
    int ends[2], epoll = epoll_create1(0);
    struct epoll_event interest = { .events = EPOLLIN | EPOLLET }, ready;
    if (pipe2(ends, O_NONBLOCK) != 0 || epoll_ctl(epoll, EPOLL_CTL_ADD, ends[0], &interest) != 0) return "setup";
    int first = write(ends[1], "1", 1) == 1 && epoll_wait(epoll, &ready, 1, 1000) == 1;
    int quiet = epoll_wait(epoll, &ready, 1, 0) == 0;
    int again = write(ends[1], "2", 1) == 1 && epoll_wait(epoll, &ready, 1, 1000) == 1;
    close(ends[0]);
    close(ends[1]);
    close(epoll);
    return first && quiet && again ? NULL : "edge-triggered pipe: a write before the drain gave no new edge";
}

static const char *check_epoll_oneshot(void) {
    int epoll = epoll_create1(0), event = eventfd(0, EFD_NONBLOCK);
    struct epoll_event interest = { .events = EPOLLIN | EPOLLONESHOT }, ready;
    uint64_t one = 1;
    if (epoll_ctl(epoll, EPOLL_CTL_ADD, event, &interest) != 0) return "setup";
    int first = write(event, &one, sizeof(one)) == sizeof(one) && epoll_wait(epoll, &ready, 1, 1000) == 1;
    int silent = write(event, &one, sizeof(one)) == sizeof(one) && epoll_wait(epoll, &ready, 1, 0) == 0;
    int rearmed = epoll_ctl(epoll, EPOLL_CTL_MOD, event, &interest) == 0 && epoll_wait(epoll, &ready, 1, 0) == 1;
    close(event);
    close(epoll);
    return first && silent && rearmed ? NULL : "EPOLLONESHOT did not fire once and re-arm with EPOLL_CTL_MOD";
}

/* Two instances watch one eventfd with EPOLLEXCLUSIVE: a write wakes exactly one of them. */
static const char *check_epoll_exclusive(void) {
    int first = epoll_create1(0), second = epoll_create1(0), event = eventfd(0, EFD_NONBLOCK);
    struct epoll_event interest = { .events = EPOLLIN | EPOLLEXCLUSIVE }, ready;
    uint64_t one = 1;
    int added = epoll_ctl(first, EPOLL_CTL_ADD, event, &interest) == 0 && epoll_ctl(second, EPOLL_CTL_ADD, event, &interest) == 0;
    int modify_refused = epoll_ctl(first, EPOLL_CTL_MOD, event, &interest) == -1 && errno == EINVAL;
    int woken = write(event, &one, sizeof(one)) == sizeof(one) ? epoll_wait(first, &ready, 1, 0) + epoll_wait(second, &ready, 1, 0) : -1;
    close(event);
    close(first);
    close(second);
    return !added ? "EPOLLEXCLUSIVE add" : !modify_refused ? "EPOLL_CTL_MOD of an exclusive interest" :
           woken == 1 ? NULL : "EPOLLEXCLUSIVE woke both instances";
}

static double monotonic_seconds(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

/* Fastest of a few rounds of level-triggered epoll_wait calls that each find the one ready file. */
static double epoll_wait_seconds(int epoll) {
    double best = -1;
    struct epoll_event ready;
    for (int round = 0; round < EPOLL_TIMING_ROUNDS; round++) {
        double start = monotonic_seconds();
        for (int index = 0; index < EPOLL_TIMED_WAITS; index++)
            if (epoll_wait(epoll, &ready, 1, 0) != 1) return -1;
        double elapsed = monotonic_seconds() - start;
        if (best < 0 || elapsed < best) best = elapsed;
    }
    return best;
}

/* Adds a batch of eventfds to epoll and forks a process that keeps them open until hold_read reports EOF. */
static pid_t watch_batch(int epoll, int hold_read, int hold_write) {
    int files[EPOLL_WATCH_BATCH];
    struct epoll_event interest = { .events = EPOLLIN };
    for (int index = 0; index < EPOLL_WATCH_BATCH; index++)
        if ((files[index] = eventfd(0, 0)) < 0 || epoll_ctl(epoll, EPOLL_CTL_ADD, files[index], &interest) != 0) return -1;
    pid_t holder = fork();
    if (holder == 0) {
        char byte;
        close(hold_write);
        while (read(hold_read, &byte, 1) > 0) {}
        _exit(0);
    }
    for (int index = 0; index < EPOLL_WATCH_BATCH; index++) close(files[index]);
    return holder;
}

static const char epoll_scaling_missed[] = "epoll_wait scans every watched file";   /* a timing failure */

/* 1000 watched files with one ready: epoll_wait must cost about what it costs with one watched file. */
static const char *check_epoll_scaling(void) {
    int hold[2], many = epoll_create1(0), one = epoll_create1(0), ready_file = eventfd(1, 0);
    struct epoll_event interest = { .events = EPOLLIN };
    if (pipe(hold) != 0 || epoll_ctl(many, EPOLL_CTL_ADD, ready_file, &interest) != 0 ||
        epoll_ctl(one, EPOLL_CTL_ADD, ready_file, &interest) != 0) return "setup";
    pid_t holders[EPOLL_WATCHED_FILES / EPOLL_WATCH_BATCH];
    int batches = 0;
    while (batches < EPOLL_WATCHED_FILES / EPOLL_WATCH_BATCH && (holders[batches] = watch_batch(many, hold[0], hold[1])) > 0) batches++;
    double many_seconds = epoll_wait_seconds(many), one_seconds = epoll_wait_seconds(one);
    close(hold[1]);
    for (int index = 0; index < batches; index++) waitpid(holders[index], NULL, 0);
    close(hold[0]);
    close(ready_file);
    close(many);
    close(one);
    if (batches < EPOLL_WATCHED_FILES / EPOLL_WATCH_BATCH) return "watching 1000 files";
    if (many_seconds < 0 || one_seconds < 0) return "epoll_wait missed the ready file";
    return many_seconds <= EPOLL_SCALING_LIMIT * one_seconds ? NULL : epoll_scaling_missed;
}

/* The grandchild uses an epoll set whose creator (its parent) has exited and freed its descriptor table. */
static void epoll_orphan_grandchild(int epoll, int data_write, int sync_read, int result_write) {
    char byte;
    while (read(sync_read, &byte, 1) > 0) {}
    struct epoll_event ready;
    int ok = write(data_write, "d", 1) == 1 && epoll_wait(epoll, &ready, 1, 1000) == 1;
    if (write(result_write, ok ? "y" : "n", 1) != 1) _exit(1);
    _exit(0);
}

static const char *check_epoll_after_creator_exit(void) {
    int result[2];
    if (pipe(result) != 0) return "pipe";
    pid_t child = fork();
    if (child == 0) {
        int data[2], sync_pipe[2], epoll = epoll_create1(0);
        struct epoll_event interest = { .events = EPOLLIN };
        if (pipe(data) != 0 || pipe(sync_pipe) != 0 || epoll_ctl(epoll, EPOLL_CTL_ADD, data[0], &interest) != 0) _exit(1);
        if (fork() == 0) { close(sync_pipe[1]); epoll_orphan_grandchild(epoll, data[1], sync_pipe[0], result[1]); }
        _exit(0);
    }
    close(result[1]);
    waitpid(child, NULL, 0);
    struct pollfd entry = { .fd = result[0], .events = POLLIN };
    char answer = 0;
    int got = poll(&entry, 1, RESULT_TIMEOUT_MS) == 1 && read(result[0], &answer, 1) == 1;
    close(result[0]);
    return got && answer == 'y' ? NULL : "epoll set used after its creator exited";
}

static void test_epoll(void) {
    signal(SIGCHLD, SIG_DFL);
    const char *failure = check_epoll_loop();
    if (!failure) failure = check_epoll_edge();
    if (!failure) failure = check_epoll_after_creator_exit();
    if (!failure) failure = check_epoll_edge_without_drain();
    if (!failure) failure = check_epoll_oneshot();
    if (!failure) failure = check_epoll_exclusive();
    if (!failure) failure = check_epoll_scaling();
    if (failure == epoll_scaling_missed) failure = check_epoll_scaling();   /* a timing check: a miss is measured again */
    long slowdown = failure == epoll_scaling_missed ? host_slowdown_percent() : 0;
    if (slowdown >= HOST_BUSY_PERCENT) {
        char detail[128];
        snprintf(detail, sizeof(detail), "%s while the host slowed the vCPU to %ld%% (a CPU probe)", failure, slowdown);
        report_skip("EPOLL", detail);
        return;
    }
    report("EPOLL", !failure, failure);
}

/* ── Paths: ".", ".." and symlinks resolved like Linux namei, rename rules, removed directories ── */

static int fails_with(int result, int error) { return result == -1 && errno == error; }

static const char *check_dot_names(const char *root) {
    char directory[PATH_MAX], path[PATH_MAX], file[PATH_MAX];
    struct stat status;
    snprintf(directory, sizeof(directory), "%s/dots", root);
    snprintf(file, sizeof(file), "%s/dots-file", root);
    if (mkdir(directory, 0755) != 0 || close(open(file, O_CREAT | O_WRONLY, 0644)) != 0) return "setup of dots";
    snprintf(path, sizeof(path), "%s/.", directory);
    const char *failure = fails_with(rmdir(path), EINVAL) && fails_with(unlink(path), EISDIR) ? NULL : "rmdir or unlink of \"d/.\"";
    snprintf(path, sizeof(path), "%s/..", directory);
    if (!failure && !fails_with(rmdir(path), ENOTEMPTY)) failure = "rmdir of \"d/..\"";
    snprintf(path, sizeof(path), "%s/..", file);
    if (!failure && !fails_with(stat(path, &status), ENOTDIR)) failure = "\"file/..\" is not ENOTDIR";
    if (!failure && stat(directory, &status) != 0) failure = "a dot name removed the directory";
    unlink(file);
    rmdir(directory);
    return failure;
}

static const char *check_rename_rules(const char *root) {
    char directory[PATH_MAX], inner[PATH_MAX], file[PATH_MAX];
    snprintf(directory, sizeof(directory), "%s/outer", root);
    snprintf(inner, sizeof(inner), "%s/outer/inner", root);
    snprintf(file, sizeof(file), "%s/plain", root);
    if (mkdir(directory, 0755) != 0 || mkdir(inner, 0755) != 0 || close(open(file, O_CREAT | O_WRONLY, 0644)) != 0)
        return "setup of outer/inner and plain";
    const char *failure = fails_with(rename(directory, inner), EINVAL) ? NULL : "rename into its own subtree";
    if (!failure && !fails_with(rename(inner, file), ENOTDIR)) failure = "rename of a directory over a file";
    if (!failure && !fails_with(rename(file, inner), EISDIR)) failure = "rename of a file over a directory";
    unlink(file);
    rmdir(inner);
    rmdir(directory);
    return failure;
}

static const char *check_removed_directory(const char *root) {
    char directory[PATH_MAX], buffer[256];
    snprintf(directory, sizeof(directory), "%s/removed", root);
    if (mkdir(directory, 0755) != 0) return "setup of removed";
    int fd = open(directory, O_RDONLY | O_DIRECTORY);
    struct stat status;
    int removed = fd >= 0 && rmdir(directory) == 0;
    int usable = removed && fstat(fd, &status) == 0 && S_ISDIR(status.st_mode) &&
                 syscall(SYS_getdents64, fd, buffer, sizeof(buffer)) >= 0;
    if (fd >= 0) close(fd);
    return usable ? NULL : "an open directory removed by rmdir";
}

static const char *check_symlink_dot_dot(const char *root) {
    char path[PATH_MAX], cwd[PATH_MAX], expected[PATH_MAX];
    snprintf(path, sizeof(path), "%s/real", root);
    mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/real/sub", root);
    mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/real/target", root);
    close(open(path, O_CREAT | O_WRONLY, 0644));
    snprintf(path, sizeof(path), "%s/link", root);
    if (symlink("real/sub", path) != 0) return "symlink";
    snprintf(path, sizeof(path), "%s/link/../target", root);
    const char *failure = access(path, F_OK) == 0 ? NULL : "\"..\" after a symlink resolved textually";
    snprintf(path, sizeof(path), "%s/link", root);
    snprintf(expected, sizeof(expected), "%s/real/sub", root);
    if (!failure && (chdir(path) != 0 || !getcwd(cwd, sizeof(cwd)) || strcmp(cwd, expected) != 0))
        failure = "getcwd after chdir through a symlink";
    if (chdir("/") != 0 && !failure) failure = "chdir /";
    unlink(path);
    snprintf(path, sizeof(path), "%s/real/target", root);
    unlink(path);
    snprintf(path, sizeof(path), "%s/real/sub", root);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/real", root);
    rmdir(path);
    return failure;
}

static void test_paths(void) {
    static const struct { const char *name; const char *root; int symlinks; } roots[] = {
        { "ext4", "/mnt/sda", 1 }, { "FAT32", "/mnt/sdb", 0 }, { "ramfs", "/tmp", 1 },
    };
    static char detail[LOCK_DETAIL_LENGTH];
    const char *failure = NULL;
    for (unsigned index = 0; index < sizeof(roots) / sizeof(roots[0]) && !failure; index++) {
        failure = check_dot_names(roots[index].root);
        if (!failure) failure = check_rename_rules(roots[index].root);
        if (!failure) failure = check_removed_directory(roots[index].root);
        if (!failure && roots[index].symlinks) failure = check_symlink_dot_dot(roots[index].root);
        if (failure) snprintf(detail, sizeof(detail), "%s: %s", roots[index].name, failure);
    }
    report("PATHS", !failure, detail);
}

/* ── Extending a file: the gap reads as zeros, never as old disk contents (FAT B31) ── */

static int all_zero(const unsigned char *bytes, size_t length) {
    for (size_t index = 0; index < length; index++) if (bytes[index]) return 0;
    return 1;
}

/* Fills a file, shrinks it, then grows it by ftruncate and by pwrite past the end. */
static int check_extend_zeros(const char *path) {
    static unsigned char buffer[EXTEND_FILE_BYTES];
    memset(buffer, 0xA5, sizeof(buffer));
    int descriptor = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    int passed = descriptor >= 0 && write(descriptor, buffer, sizeof(buffer)) == (ssize_t)sizeof(buffer);
    passed &= ftruncate(descriptor, EXTEND_KEPT_BYTES) == 0 && ftruncate(descriptor, EXTEND_FILE_BYTES) == 0;
    passed &= pread(descriptor, buffer, sizeof(buffer), 0) == (ssize_t)sizeof(buffer) &&
              buffer[0] == 0xA5 && all_zero(buffer + EXTEND_KEPT_BYTES, sizeof(buffer) - EXTEND_KEPT_BYTES);
    memset(buffer, 0xA5, sizeof(buffer));
    passed &= ftruncate(descriptor, 0) == 0 && write(descriptor, buffer, sizeof(buffer)) == (ssize_t)sizeof(buffer);
    passed &= ftruncate(descriptor, EXTEND_KEPT_BYTES) == 0 && pwrite(descriptor, "x", 1, EXTEND_WRITE_AT) == 1;
    passed &= pread(descriptor, buffer, EXTEND_WRITE_AT + 1, 0) == EXTEND_WRITE_AT + 1 && buffer[EXTEND_WRITE_AT] == 'x' &&
              all_zero(buffer + EXTEND_KEPT_BYTES, EXTEND_WRITE_AT - EXTEND_KEPT_BYTES);
    if (descriptor >= 0) close(descriptor);
    return passed && unlink(path) == 0;
}

static void test_extend_zeros(void) {
    static const struct { const char *name; const char *path; } files[] = {
        { "ext4", "/mnt/sda/extend-test" }, { "FAT32", "/mnt/sdb/extend-test" }, { "ramfs", "/tmp/extend-test" },
    };
    const char *failed = NULL;
    for (unsigned index = 0; index < sizeof(files) / sizeof(files[0]) && !failed; index++)
        if (!check_extend_zeros(files[index].path)) failed = files[index].name;
    report("EXTEND-ZEROS", !failed, failed ? failed : "");
}

/* ── Bad user pointers: every call returns EFAULT, nothing crashes (SEC-2) ── */

static char bad_pointer_detail[BAD_POINTER_DETAIL_LENGTH];

static int expect_fault(const char *call, long result) {
    if (result == -1 && errno == EFAULT) return 1;
    snprintf(bad_pointer_detail, sizeof(bad_pointer_detail), "%s returned %ld errno %d", call, result, errno);
    return 0;
}

static void *map_page(int protection) {
    void *page = mmap(NULL, PAGE_SIZE, protection, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return page == MAP_FAILED ? NULL : page;
}

/* execve with an unreadable argv string must fail in the caller, which then exits normally. */
static int execve_bad_argument_returns(const char *self, void *unmapped) {
    pid_t child = fork();
    if (child == 0) {
        char *arguments[] = { (char *)self, unmapped, NULL };
        long result = syscall(SYS_execve, self, arguments, environ);
        _exit(result == -1 && errno == EFAULT ? 0 : 1);
    }
    int status = 0;
    return child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static int bad_pointer_checks(const char *self, char *unmapped, char *read_only, char *no_access, int file, int pipe_ends[2],
                              int sockets[2]) {
    char *const targets[] = { unmapped, read_only, no_access, (char *)KERNEL_ADDRESS, (char *)NON_CANONICAL_ADDRESS,
                              (char *)LAST_CANONICAL_PAGE };
    for (unsigned index = 0; index < sizeof(targets) / sizeof(targets[0]); index++) {
        char *target = targets[index];
        if (!expect_fault("read", syscall(SYS_read, file, target, 16))) return 0;
        if (!expect_fault("uname", syscall(SYS_uname, target))) return 0;
        if (!expect_fault("sigprocmask old", syscall(SYS_rt_sigprocmask, SIG_BLOCK, NULL, target, 8))) return 0;
        if (!expect_fault("clock_gettime", syscall(SYS_clock_gettime, CLOCK_MONOTONIC, target))) return 0;
        if (target == read_only) continue;
        if (!expect_fault("write", syscall(SYS_write, pipe_ends[1], target, 16))) return 0;
        if (!expect_fault("sigprocmask new", syscall(SYS_rt_sigprocmask, SIG_BLOCK, target, NULL, 8))) return 0;
        if (!expect_fault("sendmsg header", syscall(SYS_sendmsg, sockets[0], target, 0))) return 0;
        struct iovec vector = { .iov_base = target, .iov_len = 16 };
        struct msghdr message = { .msg_iov = &vector, .msg_iovlen = 1 };
        if (!expect_fault("sendmsg data", syscall(SYS_sendmsg, sockets[0], &message, 0))) return 0;
        if (!expect_fault("execve path", syscall(SYS_execve, target, NULL, NULL))) return 0;
    }
    if (syscall(SYS_write, pipe_ends[1], read_only, 16) != 16) {
        snprintf(bad_pointer_detail, sizeof(bad_pointer_detail), "write from a read-only page failed");
        return 0;
    }
    if (!execve_bad_argument_returns(self, unmapped)) {
        snprintf(bad_pointer_detail, sizeof(bad_pointer_detail), "execve with a bad argv string did not return EFAULT");
        return 0;
    }
    return 1;
}

static void test_bad_pointers(void) {
    char *unmapped = map_page(PROT_READ | PROT_WRITE);
    char *read_only = map_page(PROT_READ);
    char *no_access = map_page(PROT_NONE);
    char self[PATH_MAX] = {0};
    int file = open("/tmp/user-memory-test", O_RDWR | O_CREAT | O_TRUNC, 0644);
    int pipe_ends[2] = { -1, -1 }, sockets[2] = { -1, -1 };
    const char *failure = !unmapped || !read_only || !no_access ? "mmap"
                        : readlink("/proc/self/exe", self, sizeof(self) - 1) <= 0 ? "readlink /proc/self/exe"
                        : file < 0 || write(file, self, sizeof(self)) != sizeof(self) || lseek(file, 0, SEEK_SET) != 0 ? "test file"
                        : pipe(pipe_ends) != 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0 ? "pipe or socketpair"
                        : munmap(unmapped, PAGE_SIZE) != 0 ? "munmap" : NULL;
    if (failure) snprintf(bad_pointer_detail, sizeof(bad_pointer_detail), "setup: %s", failure);
    int passed = !failure && bad_pointer_checks(self, unmapped, read_only, no_access, file, pipe_ends, sockets);
    int descriptors[] = { file, pipe_ends[0], pipe_ends[1], sockets[0], sockets[1] };
    for (unsigned index = 0; index < sizeof(descriptors) / sizeof(descriptors[0]); index++)
        if (descriptors[index] >= 0) close(descriptors[index]);
    if (read_only) munmap(read_only, PAGE_SIZE);
    if (no_access) munmap(no_access, PAGE_SIZE);
    unlink("/tmp/user-memory-test");
    report("USER-MEMORY", passed, bad_pointer_detail);
}

/* ── Hostile register state and arguments: SIGSEGV or Linux's errno, never a kernel halt (SEC-1) ── */

static char hardening_detail[BAD_POINTER_DETAIL_LENGTH];

static int hardening_failed(const char *what) {
    snprintf(hardening_detail, sizeof(hardening_detail), "%s", what);
    return 0;
}

/* Runs attack in a forked child; the child must die from SIGSEGV. */
static int child_gets_sigsegv(void (*attack)(void)) {
    pid_t child = fork();
    if (child == 0) { attack(); _exit(0); }
    int status = 0;
    return child > 0 && waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV;
}

static void attack_sigreturn(void) {
    static ucontext_t context;
    static char stack[PAGE_SIZE];
    context.uc_mcontext.gregs[REG_RIP] = (greg_t)NON_CANONICAL_ADDRESS;
    context.uc_mcontext.gregs[REG_RSP] = (greg_t)(stack + sizeof(stack));
    __asm__ volatile ("mov %0, %%rsp\n\tmov %1, %%eax\n\tsyscall" :: "r"(&context), "i"(SYS_rt_sigreturn) : "memory");
}

static void attack_signal_handler(void) {
    struct sigaction action = { .sa_handler = (void (*)(int))NON_CANONICAL_ADDRESS };
    sigaction(SIGUSR2, &action, NULL);
    raise(SIGUSR2);
}

static void attack_store_task_register(void) {
    unsigned short selector;
    __asm__ volatile ("str %0" : "=m"(selector));
}

/* With UMIP, Linux emulates SGDT/SIDT/SMSW with dummy values (Wine games use them) and STR raises SIGSEGV. */
static int umip_behaves_like_linux(void) {
    unsigned int eax = 7, ebx, ecx = 0, edx;
    __asm__ volatile ("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    if (!(ecx & CPUID_UMIP)) return 1;
    struct __attribute__((packed)) { unsigned short limit; unsigned long base; } global = { 1, 0 }, interrupt = { 1, 0 };
    unsigned long machine_status = 0;
    __asm__ volatile ("sgdt %0\n\tsidt %1\n\tsmsw %2" : "=m"(global), "=m"(interrupt), "=r"(machine_status));
    return global.base == UMIP_DUMMY_GDT_BASE && global.limit == 0 && interrupt.base == UMIP_DUMMY_IDT_BASE &&
           interrupt.limit == 0 && machine_status == UMIP_DUMMY_MACHINE_STATUS && child_gets_sigsegv(attack_store_task_register);
}

/* syscall() result that may be a child of a successful clone: that child leaves at once. */
static long clone_result(long result) {
    if (result == 0) syscall(SYS_exit, 0);
    if (result > 0) waitpid((pid_t)result, NULL, __WALL);
    return result;
}

static int expect_errno(long result, int expected) { return result == -1 && errno == expected; }

/* Minimal static ELF whose entry point is not a user address; Linux fails the exec with EINVAL (BAD_ADDR). */
static int exec_bad_entry_rejected(void) {
    static const char path[] = "/tmp/bad-entry";
    struct { Elf64_Ehdr header; Elf64_Phdr segment; } image = {
        .header = { .e_ident = { ELFMAG0, ELFMAG1, ELFMAG2, ELFMAG3, ELFCLASS64, ELFDATA2LSB, EV_CURRENT },
                    .e_type = ET_EXEC, .e_machine = EM_X86_64, .e_version = EV_CURRENT,
                    .e_entry = NON_CANONICAL_ADDRESS, .e_phoff = sizeof(Elf64_Ehdr), .e_ehsize = sizeof(Elf64_Ehdr),
                    .e_phentsize = sizeof(Elf64_Phdr), .e_phnum = 1 },
        .segment = { .p_type = PT_LOAD, .p_flags = PF_R | PF_X, .p_vaddr = 0x400000, .p_filesz = sizeof(image),
                     .p_memsz = PAGE_SIZE, .p_align = PAGE_SIZE },
    };
    int file = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    int written = file >= 0 && write(file, &image, sizeof(image)) == sizeof(image);
    if (file >= 0) close(file);
    pid_t child = written ? fork() : -1;
    if (child == 0) {
        char *const arguments[] = { (char *)path, NULL };
        execve(path, arguments, environ);
        _exit(errno == EINVAL ? 0 : 1);
    }
    int status = 0;
    int rejected = child > 0 && waitpid(child, &status, 0) == child &&
                   ((WIFEXITED(status) && WEXITSTATUS(status) == 0) || (WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV));
    unlink(path);
    return rejected;
}

static int hardening_checks(void) {
    if (!child_gets_sigsegv(attack_sigreturn)) return hardening_failed("rt_sigreturn to a non-canonical RIP");
    if (!child_gets_sigsegv(attack_signal_handler)) return hardening_failed("non-canonical signal handler");
    if (!umip_behaves_like_linux()) return hardening_failed("UMIP: sgdt/sidt/smsw emulation or str SIGSEGV");
    if (!expect_errno(clone_result(syscall(SYS_clone, CLONE_SETTLS | SIGCHLD, 0, 0, 0, NON_CANONICAL_ADDRESS)), EPERM))
        return hardening_failed("clone CLONE_SETTLS with a non-canonical TLS");
    if (!expect_errno(syscall(SYS_arch_prctl, ARCH_SET_FS, NON_CANONICAL_ADDRESS), EPERM))
        return hardening_failed("arch_prctl ARCH_SET_FS non-canonical");
    if (!expect_errno(clone_result(syscall(SYS_clone, CLONE_NEWUSER | SIGCHLD, 0, 0, 0, 0)), EINVAL))
        return hardening_failed("clone CLONE_NEWUSER");
    struct clone_args namespace_arguments = { .flags = CLONE_NEWNS, .exit_signal = SIGCHLD };
    if (!expect_errno(clone_result(syscall(SYS_clone3, &namespace_arguments, sizeof(namespace_arguments))), EINVAL))
        return hardening_failed("clone3 CLONE_NEWNS");
    struct clone_args signal_in_flags = { .flags = SIGCHLD };
    if (!expect_errno(clone_result(syscall(SYS_clone3, &signal_in_flags, sizeof(signal_in_flags))), EINVAL))
        return hardening_failed("clone3 with a signal in flags");
    int anonymous = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED;
    if (mmap(NULL, PAGE_SIZE, PROT_READ, anonymous, -1, 0) != MAP_FAILED || errno != EPERM)
        return hardening_failed("MAP_FIXED at address 0");
    if (mmap((void *)LAST_CANONICAL_PAGE, PAGE_SIZE, PROT_READ, anonymous, -1, 0) != MAP_FAILED || errno != ENOMEM)
        return hardening_failed("MAP_FIXED on the last canonical page");
    void *lowest = mmap((void *)MMAP_MINIMUM_ADDRESS, PAGE_SIZE, PROT_READ, anonymous | MAP_FIXED_NOREPLACE, -1, 0);
    if (lowest != (void *)MMAP_MINIMUM_ADDRESS) return hardening_failed("MAP_FIXED at mmap_min_addr");
    munmap(lowest, PAGE_SIZE);
    if (!exec_bad_entry_rejected()) return hardening_failed("execve of an ELF with a non-canonical entry");
    return 1;
}

static void test_hardening(void) {
    report("HARDENING", hardening_checks(), hardening_detail);
}

/* ── Kernel random generator: /dev/urandom, getrandom, AT_RANDOM (SEC-5) ── */

static char random_detail[BAD_POINTER_DETAIL_LENGTH];

static int random_failed(const char *what) {
    snprintf(random_detail, sizeof(random_detail), "%s", what);
    return 0;
}

/* Chi-square of byte counts over 255 degrees of freedom: mean 255; a uniform source exceeds 400 with p < 1e-7. */
static int bytes_look_uniform(const unsigned char *bytes, size_t length) {
    double counts[256] = { 0 }, expected = (double)length / 256, chi_square = 0;
    for (size_t index = 0; index < length; index++) counts[bytes[index]]++;
    for (int value = 0; value < 256; value++) chi_square += (counts[value] - expected) * (counts[value] - expected) / expected;
    return chi_square < RANDOM_CHI_SQUARE_LIMIT;
}

/* The exec'd child writes its own AT_RANDOM bytes to the pipe; they must differ from the parent's. */
static int at_random_differs_after_exec(const char *self) {
    int ends[2];
    if (pipe(ends) != 0) return 0;
    pid_t child = fork();
    if (child == 0) {
        dup2(ends[1], STDOUT_FILENO);
        char *const arguments[] = { (char *)self, "at-random-child", NULL };
        execve(self, arguments, environ);
        _exit(1);
    }
    close(ends[1]);
    unsigned char child_bytes[AT_RANDOM_BYTES];
    ssize_t received = read(ends[0], child_bytes, sizeof(child_bytes));
    close(ends[0]);
    waitpid(child, NULL, 0);
    return received == AT_RANDOM_BYTES && memcmp(child_bytes, (const void *)getauxval(AT_RANDOM), AT_RANDOM_BYTES) != 0;
}

static int random_checks(void) {
    static unsigned char bytes[RANDOM_SAMPLE_BYTES];
    int device = open("/dev/urandom", O_RDONLY);
    ssize_t received = device >= 0 ? read(device, bytes, sizeof(bytes)) : -1;
    if (device >= 0) close(device);
    if (received != (ssize_t)sizeof(bytes)) return random_failed("read /dev/urandom");
    if (!bytes_look_uniform(bytes, sizeof(bytes))) return random_failed("/dev/urandom bytes fail the chi-square test");
    device = open("/dev/random", O_RDONLY);
    received = device >= 0 ? read(device, bytes, AT_RANDOM_BYTES) : -1;
    if (device >= 0) close(device);
    if (received != AT_RANDOM_BYTES) return random_failed("read /dev/random");
    if (syscall(SYS_getrandom, bytes, AT_RANDOM_BYTES, 0) != AT_RANDOM_BYTES) return random_failed("blocking getrandom");
    if (syscall(SYS_getrandom, bytes, AT_RANDOM_BYTES, GRND_NONBLOCK) != AT_RANDOM_BYTES)
        return random_failed("getrandom GRND_NONBLOCK after seeding");
    if (!expect_errno(syscall(SYS_getrandom, bytes, AT_RANDOM_BYTES, GRND_RANDOM | GRND_INSECURE), EINVAL))
        return random_failed("getrandom GRND_RANDOM | GRND_INSECURE");
    char self[PATH_MAX] = {0};
    if (readlink("/proc/self/exe", self, sizeof(self) - 1) <= 0) return random_failed("readlink /proc/self/exe");
    if (!at_random_differs_after_exec(self)) return random_failed("AT_RANDOM equal in parent and exec'd child");
    return 1;
}

static void test_random(void) {
    report("RANDOM", random_checks(), random_detail);
}

/* ── User-space ASLR: two execs differ in all five bases, ADDR_NO_RANDOMIZE makes them equal (SEC-6) ── */

static char aslr_detail[BAD_POINTER_DETAIL_LENGTH];

/* Runs the dynamic probe and reads its executable, loader, stack, heap and mmap addresses. */
static int probe_layout(unsigned long addresses[ASLR_BASE_COUNT], int no_randomize) {
    int ends[2];
    if (pipe(ends) != 0) return 0;
    pid_t child = fork();
    if (child == 0) {
        dup2(ends[1], STDOUT_FILENO);
        if (no_randomize) personality(ADDR_NO_RANDOMIZE);
        char *const arguments[] = { ASLR_PROBE_PATH, NULL };
        execve(ASLR_PROBE_PATH, arguments, environ);
        _exit(1);
    }
    close(ends[1]);
    char text[ASLR_LINE_LENGTH] = {0};
    ssize_t received = read(ends[0], text, sizeof(text) - 1);
    close(ends[0]);
    waitpid(child, NULL, 0);
    return received > 0 && sscanf(text, "%lx %lx %lx %lx %lx", &addresses[0], &addresses[1], &addresses[2], &addresses[3],
                                  &addresses[4]) == ASLR_BASE_COUNT;
}

static int aslr_checks(void) {
    static const char *const names[ASLR_BASE_COUNT] = { "executable", "dynamic loader", "stack", "brk", "mmap" };
    unsigned long first[ASLR_BASE_COUNT], second[ASLR_BASE_COUNT];
    if (!probe_layout(first, 0) || !probe_layout(second, 0)) {
        snprintf(aslr_detail, sizeof(aslr_detail), "running %s failed", ASLR_PROBE_PATH);
        return 0;
    }
    for (int base = 0; base < ASLR_BASE_COUNT; base++) {
        if (first[base] != second[base]) continue;
        snprintf(aslr_detail, sizeof(aslr_detail), "%s base %lx did not change", names[base], first[base]);
        return 0;
    }
    if (!probe_layout(first, 1) || !probe_layout(second, 1)) {
        snprintf(aslr_detail, sizeof(aslr_detail), "probe with ADDR_NO_RANDOMIZE failed");
        return 0;
    }
    for (int base = 0; base < ASLR_BASE_COUNT; base++) {
        if (first[base] == second[base]) continue;
        snprintf(aslr_detail, sizeof(aslr_detail), "%s base changed under ADDR_NO_RANDOMIZE", names[base]);
        return 0;
    }
    if (personality(PERSONALITY_QUERY) != 0) {
        snprintf(aslr_detail, sizeof(aslr_detail), "personality query is not 0");
        return 0;
    }
    return 1;
}

static void test_aslr(void) {
    report("ASLR", aslr_checks(), aslr_detail);
}

/* ── Exit and exec forget the thread's user-memory hooks (REV-1) ──────── */

static char exit_detail[EXIT_DETAIL_LENGTH];

static int child_exit_status(pid_t child) {
    int status = 0;
    return child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void *exit_with_bad_tid(void *read_only_page) {
    syscall(SYS_set_tid_address, read_only_page);
    syscall(SYS_exit, 0);
    return NULL;
}

/* A thread exiting with a read-only clear_child_tid makes the kernel's write fault; the process carries on. */
static int bad_tid_child(void) {
    void *read_only = mmap(NULL, PAGE_SIZE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    pthread_t thread;
    if (read_only == MAP_FAILED || pthread_create(&thread, NULL, exit_with_bad_tid, read_only) != 0) return 1;
    struct timespec wait = { 0, EXIT_THREAD_WAIT_NANOSECONDS };
    nanosleep(&wait, NULL);
    return 0;
}

/* The child dies holding a robust mutex while the parent sleeps in pthread_mutex_lock. */
static int robust_mutex_check(void) {
    pthread_mutex_t *mutex = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pthread_mutexattr_t attributes;
    int ends[2];
    if (mutex == MAP_FAILED || pipe(ends) < 0) return 0;
    pthread_mutexattr_init(&attributes);
    pthread_mutexattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED);
    pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST);
    pthread_mutex_init(mutex, &attributes);
    pid_t child = fork();
    if (child == 0) {
        pthread_mutex_lock(mutex);
        if (write(ends[1], "L", 1) != 1) _exit(1);
        struct timespec hold = { 0, ROBUST_HOLD_NANOSECONDS };
        nanosleep(&hold, NULL);
        _exit(0);
    }
    char byte;
    int locked = read(ends[0], &byte, 1) == 1;
    int result = locked ? pthread_mutex_lock(mutex) : -1;
    if (result == EOWNERDEAD) {
        pthread_mutex_consistent(mutex);
        pthread_mutex_unlock(mutex);
    }
    close(ends[0]);
    close(ends[1]);
    child_exit_status(child);
    munmap(mutex, PAGE_SIZE);
    return result == EOWNERDEAD;
}

static int exit_checks(void) {
    pid_t child = fork();
    if (child == 0) {
        syscall(SYS_set_tid_address, UNMAPPED_LOW_ADDRESS);
        _exit(0);
    }
    if (child_exit_status(child) != 0) return snprintf(exit_detail, sizeof(exit_detail), "unmapped tid address"), 0;
    child = fork();
    if (child == 0) _exit(bad_tid_child());
    if (child_exit_status(child) != 0) return snprintf(exit_detail, sizeof(exit_detail), "read-only tid address"), 0;
    if (!robust_mutex_check()) return snprintf(exit_detail, sizeof(exit_detail), "robust mutex owner death"), 0;
    return 1;
}

static void test_exit(void) {
    report("EXIT", exit_checks(), exit_detail);
}

/* ── iovec, msghdr and cmsg are read from user memory once (REV-2) ──── */

static char iovec_detail[IOVEC_DETAIL_LENGTH];
static struct iovec racing_vector;
static volatile int racing;

static void *flip_vector_base(void *buffer) {
    while (racing) {
        racing_vector.iov_base = (void *)KERNEL_ADDRESS;
        racing_vector.iov_base = buffer;
    }
    return NULL;
}

/* Each readv sees either the good or the kernel base: a full read or EFAULT, nothing else. */
static int iovec_race_check(int file) {
    static char buffer[PAGE_SIZE];
    racing_vector = (struct iovec){ .iov_base = buffer, .iov_len = sizeof(buffer) };
    racing = 1;
    pthread_t thread;
    if (pthread_create(&thread, NULL, flip_vector_base, buffer) != 0) return 0;
    int passed = 1;
    for (int round = 0; passed && round < IOVEC_RACE_ROUNDS; round++) {
        ssize_t result = preadv(file, &racing_vector, 1, 0);
        passed = result == (ssize_t)sizeof(buffer) || (result < 0 && errno == EFAULT);
    }
    racing = 0;
    pthread_join(thread, NULL);
    return passed;
}

static int iovec_checks(void) {
    char self[PATH_MAX] = {0};
    int file = readlink("/proc/self/exe", self, sizeof(self) - 1) > 0 ? open(self, O_RDONLY) : -1;
    if (file < 0) return snprintf(iovec_detail, sizeof(iovec_detail), "setup"), 0;
    int raced = iovec_race_check(file);
    struct iovec vector = { .iov_base = iovec_detail, .iov_len = 1 };
    errno = 0;
    int too_many = syscall(SYS_readv, file, &vector, IOV_MAX_COUNT + 1) < 0 && errno == EINVAL;   /* checked before the array is read */
    close(file);
    if (!raced) return snprintf(iovec_detail, sizeof(iovec_detail), "racing iov_base gave a short read"), 0;
    if (!too_many) return snprintf(iovec_detail, sizeof(iovec_detail), "readv above IOV_MAX"), 0;
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) < 0) return snprintf(iovec_detail, sizeof(iovec_detail), "socketpair"), 0;
    struct msghdr message = { .msg_iov = &vector, .msg_iovlen = 1UL << 60 };
    errno = 0;
    int message_size = sendmsg(sockets[0], &message, 0) < 0 && errno == EMSGSIZE;
    union { struct cmsghdr header; char space[CMSG_SPACE(sizeof(int))]; } control = { 0 };
    control.header = (struct cmsghdr){ .cmsg_len = sizeof(control.space) * 2, .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS };
    message = (struct msghdr){ .msg_iov = &vector, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = sizeof(control.space) };
    errno = 0;
    int control_length = sendmsg(sockets[0], &message, 0) < 0 && errno == EINVAL;
    close(sockets[0]);
    close(sockets[1]);
    if (!message_size) return snprintf(iovec_detail, sizeof(iovec_detail), "msg_iovlen 2^60 is not EMSGSIZE"), 0;
    if (!control_length) return snprintf(iovec_detail, sizeof(iovec_detail), "oversized cmsg_len is not EINVAL"), 0;
    return 1;
}

static void test_iovec(void) {
    report("IOVEC", iovec_checks(), iovec_detail);
}

/* ── What unmodified Wine needs: GS base, socket files, SCM_RIGHTS per message, CLONE_CLEAR_SIGHAND ── */

static char wine_detail[WINE_DETAIL_LENGTH];

static int wine_failed(const char *what) {
    snprintf(wine_detail, sizeof(wine_detail), "%s (errno %d)", what, errno);
    return 0;
}

static unsigned long gs_word(void) {
    unsigned long value;
    __asm__ volatile ("mov %%gs:0, %0" : "=r"(value));
    return value;
}

/* Wine keeps the TEB in GS: the base must stick across a switch, reach a fork child and read back. */
static int gs_base_checks(void) {
    static unsigned long marker = WINE_GS_MARKER;
    unsigned long base = 0;
    if (syscall(SYS_arch_prctl, ARCH_SET_GS, &marker) != 0) return wine_failed("ARCH_SET_GS");
    sched_yield();
    if (syscall(SYS_arch_prctl, ARCH_GET_GS, &base) != 0 || base != (unsigned long)&marker) return wine_failed("ARCH_GET_GS");
    if (gs_word() != WINE_GS_MARKER) return wine_failed("%gs:0 after ARCH_SET_GS");
    pid_t child = fork();
    if (child == 0) _exit(gs_word() == WINE_GS_MARKER ? 0 : 1);
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        return wine_failed("GS base in a fork child");
    if (!expect_errno(syscall(SYS_arch_prctl, ARCH_SET_GS, NON_CANONICAL_ADDRESS), EPERM))
        return wine_failed("ARCH_SET_GS non-canonical");
    return syscall(SYS_arch_prctl, ARCH_SET_GS, 0) == 0 ? 1 : wine_failed("ARCH_SET_GS 0");
}

/* wineserver binds its socket in the prefix's server directory and clients connect by path. */
static int socket_file_checks(void) {
    struct sockaddr_un address = { .sun_family = AF_UNIX, .sun_path = WINE_SOCKET_PATH };
    unlink(WINE_SOCKET_PATH);
    int server = socket(AF_UNIX, SOCK_STREAM, 0), second = socket(AF_UNIX, SOCK_STREAM, 0);
    if (bind(server, (struct sockaddr *)&address, sizeof(address)) != 0 || listen(server, 1) != 0) return wine_failed("bind");
    struct stat status;
    if (stat(WINE_SOCKET_PATH, &status) != 0 || !S_ISSOCK(status.st_mode)) return wine_failed("bind left no S_IFSOCK file");
    if (!expect_errno(bind(second, (struct sockaddr *)&address, sizeof(address)), EADDRINUSE)) return wine_failed("second bind");
    if (connect(second, (struct sockaddr *)&address, sizeof(address)) != 0) return wine_failed("connect by path");
    int accepted = accept(server, NULL, NULL);
    close(second);
    close(server);
    if (accepted < 0) return wine_failed("accept");
    close(accepted);
    int late = socket(AF_UNIX, SOCK_STREAM, 0);
    int refused = expect_errno(connect(late, (struct sockaddr *)&address, sizeof(address)), ECONNREFUSED);
    close(late);
    if (!refused) return wine_failed("connect to a closed listener's file");
    return unlink(WINE_SOCKET_PATH) == 0 ? 1 : wine_failed("unlink the socket file");
}

/* A receive stops after the message that carries files and gets them; the next message comes without any. */
static int rights_boundary_checks(void) {
    int sockets[2], pipe_ends[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0 || pipe(pipe_ends) != 0) return wine_failed("socketpair or pipe");
    int sent = send_descriptor(sockets[0], pipe_ends[0]) && write(sockets[0], "GH", 2) == 2;
    char bytes[4] = {0};
    char control[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec vector = { bytes, sizeof(bytes) };
    struct msghdr message = { .msg_iov = &vector, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    ssize_t first = sent ? recvmsg(sockets[1], &message, MSG_CMSG_CLOEXEC) : -1;
    struct cmsghdr *header = first == 1 ? CMSG_FIRSTHDR(&message) : NULL;
    int ok = header && header->cmsg_type == SCM_RIGHTS && bytes[0] == 'F';
    if (ok) {
        int received;
        memcpy(&received, CMSG_DATA(header), sizeof(int));
        close(received);
        message.msg_controllen = sizeof(control);
        ok = recvmsg(sockets[1], &message, 0) == 2 && bytes[0] == 'G' && message.msg_controllen == 0;
    }
    close(sockets[0]);
    close(sockets[1]);
    close(pipe_ends[0]);
    close(pipe_ends[1]);
    return ok ? 1 : wine_failed("SCM_RIGHTS message boundary");
}

static void ignore_signal(int signal) { (void)signal; }

/* Wine starts wineserver through posix_spawn, which glibc runs as clone3 with CLONE_CLEAR_SIGHAND. */
static int clear_signal_handlers_checks(void) {
    struct sigaction action = { .sa_handler = ignore_signal }, previous;
    sigaction(SIGUSR1, &action, &previous);
    struct clone_args arguments = { .flags = CLONE_CLEAR_SIGHAND, .exit_signal = SIGCHLD };
    long child = syscall(SYS_clone3, &arguments, sizeof(arguments));
    if (child == 0) {
        struct sigaction current;
        sigaction(SIGUSR1, NULL, &current);
        _exit(current.sa_handler == SIG_DFL ? 0 : 1);
    }
    int status = 0;
    int ok = child > 0 && waitpid((pid_t)child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    struct clone_args shared = { .flags = CLONE_CLEAR_SIGHAND | CLONE_SIGHAND | CLONE_VM, .exit_signal = SIGCHLD };
    int rejected = expect_errno(clone_result(syscall(SYS_clone3, &shared, sizeof(shared))), EINVAL);
    sigaction(SIGUSR1, &previous, NULL);
    if (!ok) return wine_failed("clone3 CLONE_CLEAR_SIGHAND child kept a handler");
    return rejected ? 1 : wine_failed("CLONE_CLEAR_SIGHAND with CLONE_SIGHAND");
}

static void test_wine(void) {
    report("WINE", gs_base_checks() && socket_file_checks() && rights_boundary_checks() && clear_signal_handlers_checks(),
           wine_detail);
}

/* ── madvise across regions, split device mappings, mremap, hint wrap, kernel writes, VM_MAYWRITE ── */

static char mapping_detail[MAPPING_DETAIL_LENGTH];

static int mapping_failed(const char *what) {
    snprintf(mapping_detail, sizeof(mapping_detail), "%s", what);
    return 0;
}

static int open_self(void) {
    char self[PATH_MAX] = {0};
    return readlink("/proc/self/exe", self, sizeof(self) - 1) > 0 ? open(self, O_RDONLY | O_CLOEXEC) : -1;
}

/* jemalloc's calloc trusts MADV_DONTNEED to zero private pages, even across a region boundary. */
static int dontneed_crosses_regions(void) {
    char *area = mmap(NULL, 4 * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (area == MAP_FAILED) return mapping_failed("mmap");
    memset(area, 1, 4 * PAGE_SIZE);
    int zeroed = mprotect(area + 2 * PAGE_SIZE, 2 * PAGE_SIZE, PROT_READ) == 0 &&
                 madvise(area, 4 * PAGE_SIZE, MADV_DONTNEED) == 0;
    for (int index = 0; zeroed && index < 4 * PAGE_SIZE; index++) zeroed = area[index] == 0;
    munmap(area, 4 * PAGE_SIZE);
    if (!zeroed) return mapping_failed("MADV_DONTNEED across two regions left data");
    int file = open_self();
    char *image = file >= 0 ? mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, file, 0) : MAP_FAILED;
    int restored = image != MAP_FAILED && (image[0] = 'X', madvise(image, PAGE_SIZE, MADV_DONTNEED) == 0) &&
                   image[0] == 0177;
    if (image != MAP_FAILED) munmap(image, PAGE_SIZE);
    if (file >= 0) close(file);
    return restored ? 1 : mapping_failed("MADV_DONTNEED on a private file mapping kept the private copy");
}

/* A marker written through view shows up through reference when both map the same device page. */
static int same_device_page(volatile uint64_t *view, volatile uint64_t *reference, uint64_t marker) {
    for (int attempt = 0; attempt < FRAMEBUFFER_ATTEMPTS; attempt++) {   /* the compositor may draw over the marker */
        uint64_t saved = *reference;
        *view = marker + (uint64_t)attempt;
        int same = *reference == marker + (uint64_t)attempt;
        *reference = saved;
        if (same) return 1;
    }
    return 0;
}

static int framebuffer_pages_match(char *view, char *reference, int first_page, int page_count) {
    int passed = 1;
    for (int page = 0; passed && page < page_count; page++)
        passed = same_device_page((volatile uint64_t *)(view + page * PAGE_SIZE),
                                  (volatile uint64_t *)(reference + (first_page + page) * PAGE_SIZE),
                                  FRAMEBUFFER_MARKER + (uint64_t)(first_page + page) * FRAMEBUFFER_ATTEMPTS);
    return passed;
}

/* After a partial munmap and an mremap, the rest of a /dev/fb0 mapping still shows its own pixels. */
static int framebuffer_split_keeps_pages(void) {
    int framebuffer = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (framebuffer < 0) return mapping_failed("open /dev/fb0");
    size_t length = FRAMEBUFFER_TEST_PAGES * PAGE_SIZE;
    char *reference = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, framebuffer, 0);
    char *view = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, framebuffer, 0);
    char *target = mmap(NULL, 2 * PAGE_SIZE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int split = reference != MAP_FAILED && view != MAP_FAILED && target != MAP_FAILED && munmap(view, PAGE_SIZE) == 0 &&
                framebuffer_pages_match(view + PAGE_SIZE, reference, 1, FRAMEBUFFER_TEST_PAGES - 1);
    int moved = split && mremap(view + PAGE_SIZE, 2 * PAGE_SIZE, 2 * PAGE_SIZE, MREMAP_MAYMOVE | MREMAP_FIXED, target) == target &&
                framebuffer_pages_match(target, reference, 1, 2);
    if (reference != MAP_FAILED) munmap(reference, length);
    if (view != MAP_FAILED) munmap(view, length);
    if (target != MAP_FAILED) munmap(target, 2 * PAGE_SIZE);
    close(framebuffer);
    if (!split) return mapping_failed("a partly unmapped /dev/fb0 mapping shows the wrong pages");
    return moved ? 1 : mapping_failed("mremap of a /dev/fb0 mapping lost its pages");
}

/* Growing past a neighbour moves the mapping; a memfd mapping stays shared with the file. */
static int mremap_keeps_shared_mapping(void) {
    int memory_file = memfd_create("abi-mremap", MFD_CLOEXEC);
    char *view = memory_file >= 0 && ftruncate(memory_file, 2 * PAGE_SIZE) == 0
        ? mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, memory_file, 0) : MAP_FAILED;
    if (view == MAP_FAILED) return mapping_failed("memfd mmap");
    char *blocker = mmap(view + PAGE_SIZE, PAGE_SIZE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    char *moved = mremap(view, PAGE_SIZE, 2 * PAGE_SIZE, MREMAP_MAYMOVE);
    char text = 0;
    int passed = moved != MAP_FAILED && moved != view && (moved[PAGE_SIZE] = 's', pread(memory_file, &text, 1, PAGE_SIZE) == 1) &&
                 text == 's';
    munmap(moved != MAP_FAILED ? moved : view, moved != MAP_FAILED ? 2 * PAGE_SIZE : PAGE_SIZE);
    if (blocker != MAP_FAILED) munmap(blocker, PAGE_SIZE);
    close(memory_file);
    return passed ? 1 : mapping_failed("mremap turned a shared memfd mapping into a private copy");
}

/* A PROT_NONE mapping moves with its pages (no copy through user access), and MREMAP_FIXED lands where asked. */
static int mremap_moves_pages(void) {
    char *area = mmap(NULL, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (area == MAP_FAILED) return mapping_failed("mmap");
    area[PAGE_SIZE] = MREMAP_MARKER;
    char *blocker = mmap(area + 2 * PAGE_SIZE, PAGE_SIZE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    char *moved = mprotect(area, 2 * PAGE_SIZE, PROT_NONE) == 0
        ? mremap(area, 2 * PAGE_SIZE, 4 * PAGE_SIZE, MREMAP_MAYMOVE) : MAP_FAILED;
    int passed = moved != MAP_FAILED && mprotect(moved, 2 * PAGE_SIZE, PROT_READ) == 0 && moved[PAGE_SIZE] == MREMAP_MARKER;
    char *target = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int fixed = passed && target != MAP_FAILED &&
                mremap(moved + PAGE_SIZE, PAGE_SIZE, PAGE_SIZE, MREMAP_MAYMOVE | MREMAP_FIXED, target) == target &&
                target[0] == MREMAP_MARKER && msync(moved + PAGE_SIZE, PAGE_SIZE, MS_ASYNC) == -1 && errno == ENOMEM;
    if (moved != MAP_FAILED) munmap(moved, 4 * PAGE_SIZE);
    if (target != MAP_FAILED) munmap(target, PAGE_SIZE);
    if (blocker != MAP_FAILED) munmap(blocker, PAGE_SIZE);
    if (!passed) return mapping_failed("mremap of a PROT_NONE mapping lost its pages");
    return fixed ? 1 : mapping_failed("MREMAP_FIXED");
}

static int high_hint_stays_in_user_space(void) {
    char *mapped = mmap((void *)HIGH_HINT_ADDRESS, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int passed = mapped != MAP_FAILED && (uintptr_t)mapped < NON_CANONICAL_ADDRESS;
    if (mapped != MAP_FAILED) munmap(mapped, 2 * PAGE_SIZE);
    return passed ? 1 : mapping_failed("an mmap hint near 2^64 left user space");
}

/* The kernel's CLONE_CHILD_SETTID store obeys the page protection like a user store would. */
static int child_tid_obeys_protection(void) {
    int memory_file = memfd_create("abi-settid", MFD_CLOEXEC);
    volatile int *word = memory_file >= 0 && ftruncate(memory_file, PAGE_SIZE) == 0
        ? mmap(NULL, PAGE_SIZE, PROT_READ, MAP_SHARED, memory_file, 0) : MAP_FAILED;
    if (word == MAP_FAILED) return mapping_failed("memfd mmap");
    long child = syscall(SYS_clone, CLONE_CHILD_SETTID | SIGCHLD, 0, NULL, word, 0);
    if (child == 0) _exit(0);
    int status = 0;
    int passed = child > 0 && waitpid((pid_t)child, &status, 0) == child && *word == 0;
    munmap((void *)word, PAGE_SIZE);
    close(memory_file);
    return passed ? 1 : mapping_failed("CLONE_CHILD_SETTID wrote into a read-only shared page");
}

static int read_only_file_stays_read_only(void) {
    int file = open_self();
    char *view = file >= 0 ? mmap(NULL, PAGE_SIZE, PROT_READ, MAP_SHARED, file, 0) : MAP_FAILED;
    int denied = view != MAP_FAILED && mprotect(view, PAGE_SIZE, PROT_READ | PROT_WRITE) == -1 && errno == EACCES;
    if (view != MAP_FAILED) munmap(view, PAGE_SIZE);
    if (file >= 0) close(file);
    return denied ? 1 : mapping_failed("mprotect(PROT_WRITE) on a shared mapping of an O_RDONLY file");
}

static void test_mapping(void) {
    report("MAPPING", dontneed_crosses_regions() && framebuffer_split_keeps_pages() && mremap_keeps_shared_mapping() &&
                      mremap_moves_pages() && high_hint_stays_in_user_space() && child_tid_obeys_protection() &&
                      read_only_file_stays_read_only(), mapping_detail);
}

/* ── Address-space scaling: fork with a 1 TiB reservation, mmap among 10000 regions ── */

static char address_space_detail[MAPPING_DETAIL_LENGTH];

static long fork_exit_nanoseconds(void) {
    long best = LONG_MAX;
    for (int run = 0; run < TIMING_RUNS; run++) {
        struct timespec start;
        clock_gettime(CLOCK_MONOTONIC, &start);
        pid_t child = fork();
        if (child == 0) _exit(0);
        if (child < 0 || waitpid(child, NULL, 0) != child) return LONG_MAX;
        long elapsed = nanoseconds_since(&start);
        if (elapsed < best) best = elapsed;
    }
    return best;
}

/* Fastest of a few runs: the cost of one mmap + munmap of a page. */
static long map_unmap_nanoseconds(void) {
    long best = LONG_MAX;
    for (int run = 0; run < TIMING_RUNS; run++) {
        struct timespec start;
        clock_gettime(CLOCK_MONOTONIC, &start);
        for (int operation = 0; operation < MAP_TIMING_OPERATIONS; operation++) {
            void *page = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (page == MAP_FAILED || munmap(page, PAGE_SIZE) != 0) return LONG_MAX;
        }
        long elapsed = nanoseconds_since(&start) / MAP_TIMING_OPERATIONS;
        if (elapsed < best) best = elapsed;
    }
    return best;
}

/* Extra fork + exit time caused by a Wine-style 1 TiB PROT_NONE reservation with one committed page. */
static long reservation_fork_cost(void) {
    long plain = fork_exit_nanoseconds();
    char *reservation = mmap(NULL, RESERVATION_BYTES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (reservation == MAP_FAILED) return LONG_MAX;
    char *committed = reservation + RESERVATION_BYTES / 2;
    long reserved = mprotect(committed, PAGE_SIZE, PROT_READ | PROT_WRITE) == 0 && (committed[0] = 1)
        ? fork_exit_nanoseconds() : LONG_MAX;
    munmap(reservation, RESERVATION_BYTES);
    printf("[abi-test] fork + exit: %ld us, with a 1 TiB reservation: %ld us\n", plain / 1000, reserved / 1000);
    return reserved == LONG_MAX || plain == LONG_MAX ? LONG_MAX : reserved - plain;
}

/* mmap + munmap among 10000 regions costs about the same as among a few (O(log n), not O(n)); -1 when mapping failed. */
static int mapping_scales(void) {
    long few = map_unmap_nanoseconds();
    void **regions = malloc(REGION_COUNT * sizeof(void *));
    int count = 0;
    while (regions && count < REGION_COUNT &&   /* alternate protections keep neighbours from merging */
           (regions[count] = mmap(NULL, PAGE_SIZE, count % 2 ? PROT_READ : PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)) != MAP_FAILED)
        count++;
    long many = count == REGION_COUNT ? map_unmap_nanoseconds() : LONG_MAX;
    for (int index = 0; index < count; index++) munmap(regions[index], PAGE_SIZE);
    free(regions);
    printf("[abi-test] mmap + munmap: %ld ns among few regions, %ld ns among %d\n", few, many, REGION_COUNT);
    return few == LONG_MAX || many == LONG_MAX ? -1 : many <= few * MAP_SCALING_LIMIT;
}

/* A missed limit is measured twice; it is FAIL on a free vCPU and SKIP when a CPU probe shows the host took its time. */
static void test_address_space(void) {
    long reservation_cost = reservation_fork_cost();
    int scales = mapping_scales();
    if ((reservation_cost >= RESERVATION_FORK_LIMIT_NANOSECONDS && reservation_cost != LONG_MAX) || scales == 0) {
        reservation_cost = reservation_fork_cost();
        scales = mapping_scales();
    }
    int passed = reservation_cost < RESERVATION_FORK_LIMIT_NANOSECONDS && scales == 1;
    if (reservation_cost >= RESERVATION_FORK_LIMIT_NANOSECONDS)
        snprintf(address_space_detail, sizeof(address_space_detail), "a 1 TiB reservation adds %ld us to fork + exit",
                 reservation_cost == LONG_MAX ? -1L : reservation_cost / 1000);
    else if (scales != 1)
        snprintf(address_space_detail, sizeof(address_space_detail), "mmap among 10000 regions is more than %dx slower",
                 MAP_SCALING_LIMIT);
    long slowdown = !passed && reservation_cost != LONG_MAX && scales != -1 ? host_slowdown_percent() : 0;
    if (slowdown >= HOST_BUSY_PERCENT) {
        char detail[160];
        snprintf(detail, sizeof(detail), "%s while the host slowed the vCPU to %ld%% (a CPU probe)", address_space_detail, slowdown);
        report_skip("ADDRESS-SPACE", detail);
        return;
    }
    report("ADDRESS-SPACE", passed, address_space_detail);
}

/* ── Stack limit, guard gap, RLIMIT_AS and RLIMIT_DATA (MEM-1) ── */

static char stack_detail[MAPPING_DETAIL_LENGTH];

static int stack_failed(const char *what) {
    snprintf(stack_detail, sizeof(stack_detail), "%s", what);
    return 0;
}

/* Uses depth bytes of stack, one 4 KiB frame per call. */
static __attribute__((noinline)) int stack_touch(unsigned long depth) {
    volatile char frame[PAGE_SIZE];
    frame[0] = (char)depth;
    return depth <= sizeof(frame) ? frame[0] : stack_touch(depth - sizeof(frame)) + frame[0];
}

static void overflow_handler(int signal) {
    (void)signal;
    _exit(STACK_OVERFLOW_STATUS);
}

/* Runs body in a child: its exit status, or -1 when it was killed. */
static int child_status(int (*body)(void)) {
    pid_t child = fork();
    if (child == 0) _exit(body());
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int stack_grows_to_limit(void) {
    struct rlimit limit = { STACK_LIMIT_BYTES, RLIM_INFINITY };
    if (setrlimit(RLIMIT_STACK, &limit) != 0) return 1;
    return stack_touch(STACK_DEEP_BYTES) == 0x7F ? 2 : 0;   /* the sum keeps the calls from becoming a loop */
}

/* Deep recursion past the 8 MiB default: SIGSEGV, handled on the alternate signal stack. */
static int stack_overflow_signals(void) {
    static char alternate[4 * PAGE_SIZE];
    stack_t stack = { .ss_sp = alternate, .ss_size = sizeof(alternate) };
    struct sigaction action = { .sa_handler = overflow_handler, .sa_flags = SA_ONSTACK };
    if (sigaltstack(&stack, NULL) != 0 || sigaction(SIGSEGV, &action, NULL) != 0) return 1;
    stack_touch(STACK_RUNAWAY_BYTES);
    return 2;
}

static int memory_limits_enforced(void) {
    struct rlimit total = { LIMIT_TOTAL_BYTES, LIMIT_TOTAL_BYTES };
    if (setrlimit(RLIMIT_AS, &total) != 0) return 1;
    void *large = mmap(NULL, 2 * LIMIT_TOTAL_BYTES, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (large != MAP_FAILED || errno != ENOMEM) return 2;
    struct rlimit data = { LIMIT_DATA_BYTES, LIMIT_DATA_BYTES };
    if (setrlimit(RLIMIT_DATA, &data) != 0) return 3;
    if (sbrk(LIMIT_PROBE_BYTES) != (void *)-1) return 4;
    void *writable = mmap(NULL, LIMIT_PROBE_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (writable != MAP_FAILED || errno != ENOMEM) return 5;
    void *readable = mmap(NULL, LIMIT_PROBE_BYTES, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return readable == MAP_FAILED ? 6 : 0;
}

/* A hint inside the guard gap below a MAP_GROWSDOWN mapping is not used; MAP_FIXED there still works. */
static int guard_gap_kept(void) {
    char *probe = mmap(NULL, LIMIT_PROBE_BYTES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (probe == MAP_FAILED) return stack_failed("probe mmap");
    munmap(probe, LIMIT_PROBE_BYTES);
    char *stack = probe + LIMIT_PROBE_BYTES / 2;
    char *mapped = mmap(stack, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_GROWSDOWN, -1, 0);
    char *hint = stack - 2 * PAGE_SIZE;
    char *placed = mmap(hint, PAGE_SIZE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int kept = mapped == stack && placed != MAP_FAILED && (placed + PAGE_SIZE <= stack - GUARD_GAP_BYTES || placed > stack);
    char *fixed = mmap(hint, PAGE_SIZE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    kept &= fixed == hint;
    if (placed != MAP_FAILED) munmap(placed, PAGE_SIZE);
    if (fixed != MAP_FAILED) munmap(fixed, PAGE_SIZE);
    munmap(stack, PAGE_SIZE);
    return kept ? 1 : stack_failed("an mmap hint landed in the stack guard gap");
}

static void test_stack(void) {
    int grown = child_status(stack_grows_to_limit), overflow = child_status(stack_overflow_signals);
    int limits = child_status(memory_limits_enforced);
    int passed = guard_gap_kept();
    if (grown != 0) passed = stack_failed("ulimit -s 16384 did not give a 12 MiB stack");
    else if (overflow != STACK_OVERFLOW_STATUS) passed = stack_failed("stack overflow did not raise SIGSEGV on the alternate stack");
    else if (limits != 0) {
        snprintf(stack_detail, sizeof(stack_detail), "RLIMIT_AS or RLIMIT_DATA not enforced (step %d)", limits);
        passed = 0;
    }
    report("STACK", passed, stack_detail);
}

/* ── Heap give-back: malloc_trim, MADV_FREE, mlock (MEM-2) ── */

static char madvise_detail[MAPPING_DETAIL_LENGTH];

static int madvise_failed(const char *what) {
    snprintf(madvise_detail, sizeof(madvise_detail), "%s", what);
    return 0;
}

/* A "Key:   value kB" line of /proc/self/status, or -1. */
static long status_kilobytes(const char *key) {
    char text[2048], *line;
    int file = open("/proc/self/status", O_RDONLY);
    ssize_t length = file >= 0 ? read(file, text, sizeof(text) - 1) : -1;
    if (file >= 0) close(file);
    if (length <= 0) return -1;
    text[length] = '\0';
    line = strstr(text, key);
    return line ? strtol(line + strlen(key), NULL, 10) : -1;
}

/* glibc malloc_trim gives freed brk memory back (brk shrink and MADV_DONTNEED), so VmRSS falls. */
static int trim_lowers_resident_set(void) {
    char **blocks = calloc(TRIM_BLOCK_COUNT, sizeof(char *));
    if (!blocks) return madvise_failed("calloc");
    for (int index = 0; index < TRIM_BLOCK_COUNT; index++)
        if ((blocks[index] = malloc(TRIM_BLOCK_BYTES))) memset(blocks[index], index, TRIM_BLOCK_BYTES);
    long peak = status_kilobytes("VmRSS:");
    for (int index = 0; index < TRIM_BLOCK_COUNT; index++) free(blocks[index]);
    free(blocks);
    malloc_trim(0);
    long trimmed = status_kilobytes("VmRSS:");
    if (peak < 0 || trimmed < 0 || peak - trimmed < (long)TRIM_RELEASED_KILOBYTES) {
        snprintf(madvise_detail, sizeof(madvise_detail), "malloc_trim: VmRSS %ld kB -> %ld kB", peak, trimmed);
        return 0;
    }
    return 1;
}

/* Without memory pressure MADV_FREE pages keep their data; a file mapping gets EINVAL. */
static int lazy_free_keeps_data_without_pressure(void) {
    unsigned char *memory = mmap(NULL, LOCK_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) return madvise_failed("mmap");
    memset(memory, 0x5A, LOCK_BYTES);
    int kept = madvise(memory, LOCK_BYTES, MADV_FREE) == 0;
    for (unsigned long offset = 0; kept && offset < LOCK_BYTES; offset += PAGE_SIZE) kept = memory[offset] == 0x5A;
    memory[0] = 1;
    kept &= memory[0] == 1;
    munmap(memory, LOCK_BYTES);
    int file = open_self();
    void *view = file >= 0 ? mmap(NULL, PAGE_SIZE, PROT_READ, MAP_PRIVATE, file, 0) : MAP_FAILED;
    int refused = view != MAP_FAILED && madvise(view, PAGE_SIZE, MADV_FREE) == -1 && errno == EINVAL;
    if (view != MAP_FAILED) munmap(view, PAGE_SIZE);
    if (file >= 0) close(file);
    if (!kept) return madvise_failed("MADV_FREE lost data without memory pressure");
    return refused ? 1 : madvise_failed("MADV_FREE on a file mapping was not EINVAL");
}

/* An unprivileged child is held to RLIMIT_MEMLOCK. */
static int lock_limit_child(void) {
    struct rlimit limit = { LOCK_LIMIT_BYTES, LOCK_LIMIT_BYTES };
    if (setrlimit(RLIMIT_MEMLOCK, &limit) != 0 || setuid(UNPRIVILEGED_USER) != 0) return 1;
    void *memory = mmap(NULL, LOCK_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) return 2;
    if (mlock(memory, LOCK_BYTES) != -1 || errno != ENOMEM) return 3;
    return mlock(memory, LOCK_LIMIT_BYTES) == 0 ? 0 : 4;
}

static int lock_counts_and_limits(void) {
    void *memory = mmap(NULL, LOCK_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) return madvise_failed("mmap");
    long before = status_kilobytes("VmLck:");
    int locked = mlock(memory, LOCK_BYTES) == 0 && status_kilobytes("VmLck:") == before + (long)(LOCK_BYTES >> 10);
    locked &= munlock(memory, LOCK_BYTES) == 0 && status_kilobytes("VmLck:") == before;
    locked &= mlockall(MCL_CURRENT | MCL_FUTURE) == 0 && munlockall() == 0 && status_kilobytes("VmLck:") == before;
    munmap(memory, LOCK_BYTES);
    if (!locked) return madvise_failed("mlock, munlock or mlockall did not show in VmLck");
    return child_status(lock_limit_child) == 0 ? 1 : madvise_failed("RLIMIT_MEMLOCK not enforced for an unprivileged user");
}

static void test_madvise(void) {
    report("MADVISE", trim_lowers_resident_set() && lazy_free_keeps_data_without_pressure() && lock_counts_and_limits(),
           madvise_detail);
}

/* ── Device discovery: device numbers, /sys, uevents (COMPAT-2) ────────── */

#define UEVENT_BUFFER_SIZE   2048
#define SYSFS_TEXT_SIZE      256
static char sysfs_detail[128];

static int sysfs_read(const char *path, char *buffer, size_t size) {
    int file = open(path, O_RDONLY);
    if (file < 0) return 0;
    ssize_t length = read(file, buffer, size - 1);
    close(file);
    buffer[length > 0 ? length : 0] = '\0';
    return length > 0;
}

static int character_device_is(const char *path, unsigned major_number, unsigned minor_number) {
    struct stat status;
    return stat(path, &status) == 0 && S_ISCHR(status.st_mode) && major(status.st_rdev) == major_number &&
           minor(status.st_rdev) == minor_number;
}

/* Every /sys/bus/pci/devices entry is a link to a directory with a vendor file in 0xVVVV form. */
static int pci_devices_valid(void) {
    DIR *directory = opendir("/sys/bus/pci/devices");
    if (!directory) return 0;
    int count = 0, valid = 1;
    for (struct dirent *entry; (entry = readdir(directory));) {
        if (entry->d_name[0] == '.') continue;
        char path[PATH_MAX], text[SYSFS_TEXT_SIZE];
        snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/vendor", entry->d_name);
        valid = valid && sysfs_read(path, text, sizeof(text)) && strncmp(text, "0x", 2) == 0 && strlen(text) == 7;
        count++;
    }
    closedir(directory);
    return valid && count > 0;
}

/* A write of "change" to a uevent file comes back on a NETLINK_KOBJECT_UEVENT socket, laid out like Linux's. */
static int uevent_round_trip(void) {
    int socket_file = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    struct sockaddr_nl address = { .nl_family = AF_NETLINK, .nl_groups = 1 };
    if (socket_file < 0 || bind(socket_file, (struct sockaddr *)&address, sizeof(address)) < 0) return 0;
    int trigger = open("/sys/class/net/eth0/uevent", O_WRONLY);
    int written = trigger >= 0 && write(trigger, "change", 6) == 6;
    if (trigger >= 0) close(trigger);
    static char message[UEVENT_BUFFER_SIZE];
    struct pollfd wait = { socket_file, POLLIN, 0 };
    ssize_t length = written && poll(&wait, 1, RESULT_TIMEOUT_MS) == 1 ? recv(socket_file, message, sizeof(message) - 1, 0) : -1;
    close(socket_file);
    if (length <= 0) return 0;
    message[length] = '\0';
    int header = strncmp(message, "change@/devices/", 16) == 0, subsystem = 0, interface = 0, sequence = 0;
    for (char *variable = message + strlen(message) + 1; variable < message + length; variable += strlen(variable) + 1) {
        subsystem = subsystem || strcmp(variable, "SUBSYSTEM=net") == 0;
        interface = interface || strcmp(variable, "INTERFACE=eth0") == 0;
        sequence = sequence || strncmp(variable, "SEQNUM=", 7) == 0;
    }
    return header && subsystem && interface && sequence;
}

static int sysfs_checks(void) {
    char text[SYSFS_TEXT_SIZE], target[PATH_MAX];
    if (!character_device_is("/dev/null", 1, 3) || !character_device_is("/dev/urandom", 1, 9))
        return snprintf(sysfs_detail, sizeof(sysfs_detail), "st_rdev of /dev/null or /dev/urandom"), 0;
    if (!character_device_is("/dev/dri/card0", 226, 0))
        return snprintf(sysfs_detail, sizeof(sysfs_detail), "st_rdev of /dev/dri/card0"), 0;
    if (!sysfs_read("/sys/dev/char/226:0/device/vendor", text, sizeof(text)) || strcmp(text, "0x1af4\n") != 0)
        return snprintf(sysfs_detail, sizeof(sysfs_detail), "/sys/dev/char/226:0/device/vendor"), 0;
    if (!sysfs_read("/sys/dev/char/1:3/uevent", text, sizeof(text)) || !strstr(text, "DEVNAME=null\n"))
        return snprintf(sysfs_detail, sizeof(sysfs_detail), "/sys/dev/char/1:3/uevent"), 0;
    if (!realpath("/sys/class/net/eth0/device", target) || strncmp(target, "/sys/devices/pci0000:00/", 24) != 0)
        return snprintf(sysfs_detail, sizeof(sysfs_detail), "/sys/class/net/eth0/device resolves to %s", target), 0;
    if (!sysfs_read("/sys/class/net/eth0/address", text, sizeof(text)) || strlen(text) != 18)
        return snprintf(sysfs_detail, sizeof(sysfs_detail), "/sys/class/net/eth0/address"), 0;
    if (!pci_devices_valid()) return snprintf(sysfs_detail, sizeof(sysfs_detail), "/sys/bus/pci/devices/*/vendor"), 0;
    if (!sysfs_read("/sys/devices/system/cpu/online", text, sizeof(text)) || text[0] != '0' ||
        !sysfs_read("/sys/devices/system/cpu/cpu0/topology/core_id", text, sizeof(text)))
        return snprintf(sysfs_detail, sizeof(sysfs_detail), "/sys/devices/system/cpu"), 0;
    if (!sysfs_read("/sys/block/sda/size", text, sizeof(text)) || atoll(text) <= 0)
        return snprintf(sysfs_detail, sizeof(sysfs_detail), "/sys/block/sda/size"), 0;
    if (!sysfs_read("/sys/block/sda/model", text, sizeof(text)) || strcmp(text, "QEMU HARDDISK\n") != 0)
        return snprintf(sysfs_detail, sizeof(sysfs_detail), "/sys/block/sda/model is %s", text), 0;
    if (!sysfs_read("/sys/block/sda/removable", text, sizeof(text)) || strcmp(text, "0\n") != 0)
        return snprintf(sysfs_detail, sizeof(sysfs_detail), "/sys/block/sda/removable"), 0;
    if (!uevent_round_trip()) return snprintf(sysfs_detail, sizeof(sysfs_detail), "uevent after writing change"), 0;
    return 1;
}

static void test_sysfs(void) {
    report("SYSFS", sysfs_checks(), sysfs_detail);
}

/* ── signalfd: read, poll and epoll readiness, blocking read, mask update ─ */

static int signalfd_mask(int fd, int first, int second, int flags) {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, first);
    if (second) sigaddset(&mask, second);
    return signalfd(fd, &mask, flags);
}

static const char *check_signalfd_nonblocking(int fd) {
    struct signalfd_siginfo record[2];
    if (read(fd, record, sizeof(record)) != -1 || errno != EAGAIN) return "empty non-blocking read is not EAGAIN";
    if (read(fd, record, sizeof(record[0]) / 2) != -1 || errno != EINVAL) return "short read is not EINVAL";
    int poller = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = { .events = EPOLLIN };
    if (poller < 0 || epoll_ctl(poller, EPOLL_CTL_ADD, fd, &event) != 0) return "epoll_ctl";
    if (epoll_wait(poller, &event, 1, 0) != 0) return "epoll reports a signalfd with no signal";
    if (sigqueue(getpid(), SIGUSR1, (union sigval){ .sival_int = SIGNALFD_VALUE }) != 0) return "sigqueue";
    int woken = epoll_wait(poller, &event, 1, SIGNALFD_WAIT_MILLISECONDS);
    struct pollfd single = { .fd = fd, .events = POLLIN };
    int polled = poll(&single, 1, 0);
    close(poller);
    if (woken != 1 || polled != 1) return "epoll or poll misses a pending signal";
    ssize_t length = read(fd, record, sizeof(record));
    if (length != sizeof(record[0])) return "read does not return exactly one record";
    if (record[0].ssi_signo != SIGUSR1 || record[0].ssi_int != SIGNALFD_VALUE || record[0].ssi_pid != (uint32_t)getpid() ||
        record[0].ssi_code != SI_QUEUE)
        return "record fields";
    return NULL;
}

static const char *check_signalfd_blocking(int fd) {
    if (signalfd_mask(fd, SIGUSR1, SIGUSR2, 0) != fd) return "mask update";
    if (fcntl(fd, F_SETFL, 0) != 0) return "fcntl";
    pid_t child = fork();
    if (child == 0) {
        sleep_nanoseconds(SIGNAL_DELAY_NANOSECONDS);
        kill(getppid(), SIGUSR2);
        _exit(0);
    }
    struct signalfd_siginfo record;
    ssize_t length = read(fd, &record, sizeof(record));
    if (child_exit_code(child) != 0) return "child";
    if (length != sizeof(record) || record.ssi_signo != SIGUSR2 || record.ssi_pid != (uint32_t)child)
        return "blocking read does not wake for a signal from another process";
    return NULL;
}

static const char *check_signalfd_errors(void) {
    int killer = signalfd_mask(-1, SIGKILL, SIGUSR1, SFD_CLOEXEC);
    if (killer < 0) return "SIGKILL in the mask is not ignored";
    close(killer);
    if (syscall(SYS_signalfd4, -1, &(sigset_t){ 0 }, 4, 0) != -1 || errno != EINVAL) return "mask size 4 is not EINVAL";
    if (syscall(SYS_signalfd4, -1, &(sigset_t){ 0 }, 8, 0x1) != -1 || errno != EINVAL) return "bad flags are not EINVAL";
    int pipe_ends[2];
    if (pipe(pipe_ends) != 0) return "pipe";
    int result = signalfd(pipe_ends[0], &(sigset_t){ 0 }, 0);
    close(pipe_ends[0]);
    close(pipe_ends[1]);
    return result == -1 && errno == EINVAL ? NULL : "a pipe is updated as a signalfd";
}

static void test_signalfd(void) {
    sigset_t blocked, previous;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    sigaddset(&blocked, SIGUSR2);
    sigprocmask(SIG_BLOCK, &blocked, &previous);
    int fd = signalfd_mask(-1, SIGUSR1, 0, SFD_NONBLOCK | SFD_CLOEXEC);
    const char *failure = fd < 0 ? "signalfd" : check_signalfd_nonblocking(fd);
    if (!failure) failure = check_signalfd_blocking(fd);
    if (!failure) failure = check_signalfd_errors();
    if (fd >= 0) close(fd);
    sigprocmask(SIG_SETMASK, &previous, NULL);
    report("SIGNALFD", failure == NULL, failure);
}

/* ── memfd seals: F_ADD_SEALS, F_GET_SEALS and what each seal refuses ──── */

static int add_seals_fails(int fd, int seals, int error) {
    return fcntl(fd, F_ADD_SEALS, seals) == -1 && errno == error;
}

static const char *check_seal_defaults(void) {
    int unsealable = memfd_create("seals", MFD_CLOEXEC);
    int defaults = fcntl(unsealable, F_GET_SEALS);
    int refused = add_seals_fails(unsealable, F_SEAL_GROW, EPERM);
    close(unsealable);
    if (defaults != F_SEAL_SEAL || !refused) return "a memfd without MFD_ALLOW_SEALING is not sealed with F_SEAL_SEAL";
    int pipe_ends[2];
    if (pipe(pipe_ends) != 0) return "pipe";
    int pipe_seals = fcntl(pipe_ends[0], F_GET_SEALS);
    close(pipe_ends[0]);
    close(pipe_ends[1]);
    if (pipe_seals != -1 || errno != EINVAL) return "F_GET_SEALS on a pipe is not EINVAL";
    if (memfd_create("seals", MFD_NOEXEC_SEAL | MFD_EXEC) != -1 || errno != EINVAL) return "MFD_NOEXEC_SEAL with MFD_EXEC";
    return NULL;
}

static const char *check_write_seal(int fd) {
    char *view = mmap(NULL, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (view == MAP_FAILED) return "mmap";
    munmap(view, PAGE_SIZE);
    if (!add_seals_fails(fd, F_SEAL_WRITE, EBUSY)) return "F_SEAL_WRITE with a writable shared mapping is not EBUSY";
    munmap(view + PAGE_SIZE, PAGE_SIZE);
    if (fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) != 0) return "F_SEAL_WRITE after munmap";
    if (pwrite(fd, "x", 1, 0) != -1 || errno != EPERM) return "write under F_SEAL_WRITE is not EPERM";
    if (mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) != MAP_FAILED || errno != EPERM)
        return "writable shared mmap under F_SEAL_WRITE is not EPERM";
    char *reader = mmap(NULL, PAGE_SIZE, PROT_READ, MAP_SHARED, fd, 0);   /* allowed since Linux 6.7 */
    if (reader == MAP_FAILED) return "read-only shared mmap";
    int protect_refused = mprotect(reader, PAGE_SIZE, PROT_READ | PROT_WRITE) == -1 && errno == EACCES;
    munmap(reader, PAGE_SIZE);
    if (!protect_refused) return "mprotect(PROT_WRITE) under F_SEAL_WRITE is not EACCES";
    char *private_view = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (private_view == MAP_FAILED) return "private mapping under F_SEAL_WRITE";
    private_view[0] = 1;
    munmap(private_view, PAGE_SIZE);
    return NULL;
}

static const char *check_size_seals(int fd) {
    if (fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) != 0) return "F_SEAL_SHRINK | F_SEAL_GROW";
    if (ftruncate(fd, PAGE_SIZE) != -1 || errno != EPERM) return "shrinking under F_SEAL_SHRINK is not EPERM";
    if (ftruncate(fd, 3 * PAGE_SIZE) != -1 || errno != EPERM) return "growing under F_SEAL_GROW is not EPERM";
    if (fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL) != 0 || !add_seals_fails(fd, F_SEAL_EXEC, EPERM)) return "F_SEAL_SEAL";
    if (fcntl(fd, F_GET_SEALS) != (F_SEAL_SEAL | F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW)) return "F_GET_SEALS";
    return NULL;
}

static const char *check_grow_seal(void) {
    int fd = memfd_create("grow", MFD_ALLOW_SEALING);
    int inside = ftruncate(fd, SEAL_FILE_BYTES) == 0 && fcntl(fd, F_ADD_SEALS, F_SEAL_GROW) == 0 &&
                 pwrite(fd, "abc", 3, SEAL_FILE_BYTES - 3) == 3;
    int past_end = pwrite(fd, "abc", 3, SEAL_FILE_BYTES - 2) == -1 && errno == EPERM;
    close(fd);
    return inside && past_end ? NULL : "F_SEAL_GROW refuses only writes past the end";
}

static const char *check_exec_seal(void) {
    int fd = memfd_create("noexec", MFD_NOEXEC_SEAL);
    struct stat status;
    int sealed = fd >= 0 && fstat(fd, &status) == 0 && (status.st_mode & 07777) == 0666 &&
                 fcntl(fd, F_GET_SEALS) == F_SEAL_EXEC && fchmod(fd, 0755) == -1 && errno == EPERM &&
                 fchmod(fd, 0600) == 0;
    close(fd);
    if (!sealed) return "MFD_NOEXEC_SEAL: mode 0666, F_SEAL_EXEC, chmod +x is EPERM";
    fd = memfd_create("exec", MFD_ALLOW_SEALING);
    int implied = fstat(fd, &status) == 0 && (status.st_mode & 0777) == 0777 && fcntl(fd, F_ADD_SEALS, F_SEAL_EXEC) == 0 &&
                  fcntl(fd, F_GET_SEALS) == (F_SEAL_EXEC | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_FUTURE_WRITE);
    close(fd);
    return implied ? NULL : "F_SEAL_EXEC on an executable memfd does not imply the write and size seals";
}

static void test_memfd_seals(void) {
    const char *failure = check_seal_defaults();
    int fd = memfd_create("seals", MFD_ALLOW_SEALING | MFD_CLOEXEC);
    if (!failure && (fd < 0 || fcntl(fd, F_GET_SEALS) != 0 || ftruncate(fd, 2 * PAGE_SIZE) != 0)) failure = "MFD_ALLOW_SEALING";
    if (!failure) failure = check_write_seal(fd);
    if (!failure) failure = check_size_seals(fd);
    if (!failure) failure = check_grow_seal();
    if (!failure) failure = check_exec_seal();
    if (fd >= 0) close(fd);
    report("MEMFD-SEALS", failure == NULL, failure);
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "exec-child") == 0) return EXEC_CHILD_STATUS;
    if (argc > 1 && strcmp(argv[1], "at-random-child") == 0)
        return write(STDOUT_FILENO, (const void *)getauxval(AT_RANDOM), AT_RANDOM_BYTES) == AT_RANDOM_BYTES ? 0 : 1;
    test_threads();
    test_process();
    test_signals();
    test_signals_semantics();
    test_events();
    test_signalfd();
    test_memory();
    test_memfd_seals();
    test_copy_on_write();
    test_time();
    test_locks();
    test_durability();
    test_descriptors();
    test_epoll();
    test_paths();
    test_extend_zeros();
    test_bad_pointers();
    test_hardening();
    test_random();
    test_aslr();
    test_exit();
    test_iovec();
    test_wine();
    test_mapping();
    test_address_space();
    test_stack();
    test_madvise();
    test_sysfs();
    return 0;
}
