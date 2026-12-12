/* Linux ABI smoke test (glibc -static, run inside OcarinaOs by make test step 6); see docs/linux-abi.md. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define THREAD_COUNT       4
#define THREAD_ITERATIONS  1000
#define EXEC_CHILD_STATUS  7
#define FORK_CHILD_STATUS  42
#define PAGE_SIZE          4096
#define SLEEP_NANOSECONDS  50000000L
#define SLEEP_MINIMUM      40000000L
#define TIMER_NANOSECONDS  20000000L
#define EVENT_COUNTER_VALUE 3

static void report(const char *area, int passed, const char *detail) {
    printf("OCARINA-ABI-%s-%s%s%s\n", area, passed ? "OK" : "FAIL", passed ? "" : ": ", passed ? "" : detail);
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

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "exec-child") == 0) return EXEC_CHILD_STATUS;
    test_threads();
    test_process();
    test_signals();
    test_events();
    test_memory();
    test_copy_on_write();
    test_time();
    return 0;
}
