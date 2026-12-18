/* io_uring smoke test over raw syscalls (glibc -static, run inside OcarinaOs by make test step 6); see docs/kernel/linux-abi.md. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/io_uring.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define RING_ENTRIES          8
#define WRITER_DELAY_NS       50000000L
#define TIMEOUT_NS            30000000L
#define TIMEOUT_MINIMUM_NS    20000000L
#define LONG_TIMEOUT_SECONDS  10
#define OVERFLOW_ROUNDS       3
#define PROBE_OPERATIONS      64
#define INVALID_OPCODE        255
#define LOOPBACK_PORT         47011
#define DETAIL_LENGTH         240
#define UNIX_SOCKET_PATH      "/tmp/io-uring-test.sock"
#define DATA_FILE_PATH        "/tmp/io-uring-test.dat"
#define MULTISHOT_SOCKET_PATH "/tmp/io-uring-multishot.sock"
#define BUFFER_GROUP          7
#define FIRST_BUFFER_ID       10
#define CHILD_WAIT_NS         100000000L
#define PAGE_BYTES            4096
#define PINNED_BYTES          5000
#define FIXED_BUFFER_USER_DATA 250
#define EVENTFD_WAIT_MS       2000
#define OVERFLOW_CLIENTS      6
#define OVERFLOW_RING_ENTRIES 2
#define LEAK_ROUNDS           100
#define LEAK_SETTLE_NS        500000000L
#define LEAK_BUFFER_BYTES     (512 * 1024)
#define LEAK_TOLERANCE_BYTES  (24L * 1024 * 1024)
#define RELEASE_ATTEMPTS      1000
#define RELEASE_STEP_NS       2000000L
#define FEATURE_TIMEOUT_SECONDS 60
#define UNKNOWN_SETUP_FLAG    (1U << 30)
#define UNKNOWN_REGISTER_OPCODE 200
#define UNKNOWN_ENTRY_FLAG    (1U << 7)
#define EXEC_CHILD_ARGUMENT   "exec-child"

typedef struct ring {
    int                  fd;
    struct io_uring_params parameters;
    uint8_t             *shared;
    size_t               shared_size;
    struct io_uring_sqe *entries;
    size_t               entries_size;
    uint32_t             submission_tail;
} ring_t;

static char detail[DETAIL_LENGTH] = "";
static char self_path[PATH_MAX];

/* The first failure names the cause, the callers that give up add their step ("cause < step"). */
static int fail(const char *what, long value) {
    size_t used = strlen(detail);
    if (!used) snprintf(detail, sizeof(detail), "%s (%ld, errno %d)", what, value, errno);
    else snprintf(detail + used, sizeof(detail) - used, " < %s", what);
    return 0;
}

static long ring_setup(uint32_t entries, struct io_uring_params *parameters) { return syscall(__NR_io_uring_setup, entries, parameters); }
static long ring_enter(const ring_t *ring, uint32_t submit, uint32_t minimum, uint32_t flags) {
    return syscall(__NR_io_uring_enter, ring->fd, submit, minimum, flags, NULL, 0);
}

static uint32_t *shared_word(const ring_t *ring, uint32_t offset) { return (uint32_t *)(ring->shared + offset); }

/* IORING_FEAT_SINGLE_MMAP: one mapping holds both rings, a second one the SQE array. */
static int ring_open(ring_t *ring, uint32_t entries, uint32_t flags) {
    memset(ring, 0, sizeof(*ring));
    ring->parameters.flags = flags;
    ring->fd = (int)ring_setup(entries, &ring->parameters);
    if (ring->fd < 0) return fail("io_uring_setup", ring->fd);
    const struct io_uring_params *parameters = &ring->parameters;
    if (!(parameters->features & IORING_FEAT_SINGLE_MMAP) || !(parameters->features & IORING_FEAT_NODROP)) return fail("features", parameters->features);
    size_t submission_size = parameters->sq_off.array + parameters->sq_entries * sizeof(uint32_t);
    size_t completion_size = parameters->cq_off.cqes + parameters->cq_entries * sizeof(struct io_uring_cqe);
    ring->shared_size  = submission_size > completion_size ? submission_size : completion_size;
    ring->entries_size = parameters->sq_entries * sizeof(struct io_uring_sqe);
    ring->shared  = mmap(NULL, ring->shared_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, ring->fd, IORING_OFF_SQ_RING);
    ring->entries = mmap(NULL, ring->entries_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, ring->fd, IORING_OFF_SQES);
    if (ring->shared == MAP_FAILED || ring->entries == MAP_FAILED) return fail("mmap rings", 0);
    ring->submission_tail = *shared_word(ring, parameters->sq_off.tail);
    return 1;
}

static void ring_close(ring_t *ring) {
    munmap(ring->shared, ring->shared_size);
    munmap(ring->entries, ring->entries_size);
    close(ring->fd);
}

/* Fills the next SQE and publishes it in the index array and the tail. */
static struct io_uring_sqe *entry_get(ring_t *ring, uint8_t opcode, int fd, uint64_t user_data) {
    uint32_t index = ring->submission_tail & *shared_word(ring, ring->parameters.sq_off.ring_mask);
    struct io_uring_sqe *entry = &ring->entries[index];
    memset(entry, 0, sizeof(*entry));
    entry->opcode    = opcode;
    entry->fd        = fd;
    entry->user_data = user_data;
    shared_word(ring, ring->parameters.sq_off.array)[index] = index;
    ring->submission_tail++;
    __atomic_store_n(shared_word(ring, ring->parameters.sq_off.tail), ring->submission_tail, __ATOMIC_RELEASE);
    return entry;
}

/* Takes the oldest CQE, or returns 0 when the ring is empty. */
static int completion_take(ring_t *ring, struct io_uring_cqe *completion) {
    uint32_t *head = shared_word(ring, ring->parameters.cq_off.head);
    uint32_t tail = __atomic_load_n(shared_word(ring, ring->parameters.cq_off.tail), __ATOMIC_ACQUIRE);
    if (*head == tail) return 0;
    const struct io_uring_cqe *completions = (const struct io_uring_cqe *)(ring->shared + ring->parameters.cq_off.cqes);
    *completion = completions[*head & *shared_word(ring, ring->parameters.cq_off.ring_mask)];
    __atomic_store_n(head, *head + 1, __ATOMIC_RELEASE);
    return 1;
}

static int completion_wait(ring_t *ring, struct io_uring_cqe *completion) {
    while (!completion_take(ring, completion)) {
        long entered = ring_enter(ring, 0, 1, IORING_ENTER_GETEVENTS);
        if (entered < 0) return fail("io_uring_enter wait", entered);
    }
    return 1;
}

/* Waits for one CQE and checks its user_data and result. */
static int completion_expect(ring_t *ring, uint64_t user_data, int result) {
    struct io_uring_cqe completion;
    if (!completion_wait(ring, &completion)) return 0;
    if (completion.user_data != user_data) return fail("cqe user_data", (long)completion.user_data);
    if (completion.res != result) return fail("cqe result", completion.res);
    return 1;
}

/* Two CQEs in either order; results[n] gets the result of the one with user_data[n]. */
static int completion_pair_collect(ring_t *ring, const uint64_t user_data[2], int results[2]) {
    int seen[2] = { 0, 0 };
    for (int count = 0; count < 2; count++) {
        struct io_uring_cqe completion;
        if (!completion_wait(ring, &completion)) return 0;
        int which = completion.user_data == user_data[1];
        if (completion.user_data != user_data[which] || seen[which]) return fail("cqe pair user_data", (long)completion.user_data);
        seen[which]    = 1;
        results[which] = completion.res;
    }
    return 1;
}

static int submit_all(ring_t *ring, uint32_t count) {
    long submitted = ring_enter(ring, count, 0, 0);
    return submitted == (long)count ? 1 : fail("io_uring_enter submit", submitted);
}

static int check_setup_and_probe(void) {
    struct io_uring_params parameters = { .resv = { 1 } };
    if (ring_setup(RING_ENTRIES, &parameters) != -1 || errno != EINVAL) return fail("reserved field is refused", errno);
    memset(&parameters, 0, sizeof(parameters));
    int fd = (int)ring_setup(5, &parameters);
    if (fd < 0 || parameters.sq_entries != RING_ENTRIES || parameters.cq_entries != 2 * RING_ENTRIES) return fail("ring sizes", parameters.sq_entries);
    struct { struct io_uring_probe header; struct io_uring_probe_op operations[PROBE_OPERATIONS]; } probe;
    memset(&probe, 0, sizeof(probe));
    long registered = syscall(__NR_io_uring_register, fd, IORING_REGISTER_PROBE, &probe, PROBE_OPERATIONS);
    close(fd);
    if (registered < 0) return fail("IORING_REGISTER_PROBE", registered);
    if (!(probe.operations[IORING_OP_RECV].flags & IO_URING_OP_SUPPORTED)) return fail("probe: recv", 0);
    if (!(probe.operations[IORING_OP_LINK_TIMEOUT].flags & IO_URING_OP_SUPPORTED)) return fail("probe: link timeout", 0);
    if (probe.header.last_op < IORING_OP_RECV || probe.header.ops_len <= IORING_OP_RECV) return fail("probe: last_op", probe.header.last_op);
    if (syscall(__NR_io_uring_enter, STDOUT_FILENO, 0, 0, 0, NULL, 0) != -1 || errno != EOPNOTSUPP) return fail("enter on a non-ring fd", errno);
    return 1;
}

/* NOP, IOSQE_CQE_SKIP_SUCCESS, an unsupported opcode (ends the batch), close and the ring's own fd. */
static int check_basic_operations(ring_t *ring) {
    entry_get(ring, IORING_OP_NOP, -1, 1);
    entry_get(ring, IORING_OP_NOP, -1, 2)->flags = IOSQE_CQE_SKIP_SUCCESS;
    entry_get(ring, IORING_OP_NOP, -1, 3);
    if (!submit_all(ring, 3) || !completion_expect(ring, 1, 0) || !completion_expect(ring, 3, 0)) return 0;
    entry_get(ring, INVALID_OPCODE, 0, 4);
    entry_get(ring, IORING_OP_NOP, -1, 5);
    long submitted = ring_enter(ring, 2, 0, 0);
    if (submitted != 1 || !completion_expect(ring, 4, -EINVAL)) return fail("invalid opcode ends the batch", submitted);
    if (!submit_all(ring, 1) || !completion_expect(ring, 5, 0)) return 0;
    int victim = dup(STDOUT_FILENO);
    entry_get(ring, IORING_OP_CLOSE, victim, 6);
    entry_get(ring, IORING_OP_CLOSE, ring->fd, 7);
    if (!submit_all(ring, 2) || !completion_expect(ring, 6, 0) || !completion_expect(ring, 7, -EBADF)) return 0;
    return fcntl(victim, F_GETFD) == -1 && errno == EBADF ? 1 : fail("close op closed the fd", victim);
}

/* write, read at offsets, writev/readv at the file position (IORING_FEAT_RW_CUR_POS), fsync. */
static int check_file_operations(ring_t *ring) {
    int fd = open(DATA_FILE_PATH, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return fail("open data file", fd);
    char first[] = "ocarina", second[] = "-uring", buffer[16] = "";
    struct io_uring_sqe *entry = entry_get(ring, IORING_OP_WRITE, fd, 10);
    entry->addr = (uint64_t)first; entry->len = 7; entry->off = 0;
    entry = entry_get(ring, IORING_OP_FSYNC, fd, 11);
    entry->fsync_flags = IORING_FSYNC_DATASYNC;
    if (!submit_all(ring, 2) || !completion_expect(ring, 10, 7) || !completion_expect(ring, 11, 0)) return 0;
    lseek(fd, 7, SEEK_SET);
    struct iovec vector = { second, 6 };
    entry = entry_get(ring, IORING_OP_WRITEV, fd, 12);
    entry->addr = (uint64_t)&vector; entry->len = 1; entry->off = (uint64_t)-1;
    if (!submit_all(ring, 1) || !completion_expect(ring, 12, 6)) return 0;
    if (lseek(fd, 0, SEEK_CUR) != 13) return fail("writev advanced the position", lseek(fd, 0, SEEK_CUR));
    entry = entry_get(ring, IORING_OP_READ, fd, 13);
    entry->addr = (uint64_t)buffer; entry->len = 13; entry->off = 0;
    if (!submit_all(ring, 1) || !completion_expect(ring, 13, 13)) return 0;
    close(fd);
    unlink(DATA_FILE_PATH);
    return memcmp(buffer, "ocarina-uring", 13) == 0 ? 1 : fail("read data", buffer[0]);
}

static void *delayed_write(void *argument) {
    nanosleep(&(struct timespec){ 0, WRITER_DELAY_NS }, NULL);
    if (write(*(int *)argument, "wake", 4) != 4) return argument;
    return NULL;
}

/* A read on an empty pipe waits on the pipe's queue; another thread's write completes it while io_uring_enter sleeps. */
static int check_blocking_read(ring_t *ring) {
    int pipe_ends[2];
    char buffer[8] = "";
    if (pipe(pipe_ends) < 0) return fail("pipe", -1);
    struct io_uring_sqe *entry = entry_get(ring, IORING_OP_READ, pipe_ends[0], 20);
    entry->addr = (uint64_t)buffer; entry->len = sizeof(buffer); entry->off = (uint64_t)-1;
    if (!submit_all(ring, 1)) return 0;
    struct io_uring_cqe completion;
    if (completion_take(ring, &completion)) return fail("read on an empty pipe completed early", completion.res);
    pthread_t writer;
    pthread_create(&writer, NULL, delayed_write, &pipe_ends[1]);
    int passed = completion_expect(ring, 20, 4) && memcmp(buffer, "wake", 4) == 0;
    pthread_join(writer, NULL);
    close(pipe_ends[0]);
    close(pipe_ends[1]);
    return passed ? 1 : fail("pipe read data", buffer[0]);
}

/* poll_add completes when the pipe becomes readable; poll_remove cancels a pending poll and reports a missing one. */
static int check_poll(ring_t *ring) {
    int pipe_ends[2];
    if (pipe(pipe_ends) < 0) return fail("pipe", -1);
    entry_get(ring, IORING_OP_POLL_ADD, pipe_ends[0], 30)->poll32_events = POLLIN;
    if (!submit_all(ring, 1) || write(pipe_ends[1], "x", 1) != 1) return fail("poll setup", 0);
    if (!completion_expect(ring, 30, POLLIN)) return 0;
    char drained;
    if (read(pipe_ends[0], &drained, 1) != 1) return fail("drain", 0);
    entry_get(ring, IORING_OP_POLL_ADD, pipe_ends[0], 31)->poll32_events = POLLIN;
    entry_get(ring, IORING_OP_POLL_REMOVE, -1, 32)->addr = 31;
    int results[2];
    int passed = submit_all(ring, 2) && completion_pair_collect(ring, (const uint64_t[2]){ 31, 32 }, results) &&
                 results[0] == -ECANCELED && results[1] == 0;
    entry_get(ring, IORING_OP_POLL_REMOVE, -1, 33)->addr = 999;
    passed = passed && submit_all(ring, 1) && completion_expect(ring, 33, -ENOENT);
    close(pipe_ends[0]);
    close(pipe_ends[1]);
    return passed;
}

static long elapsed_nanoseconds(const struct timespec *start) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - start->tv_sec) * 1000000000L + (now.tv_nsec - start->tv_nsec);
}

/* A pure timeout ends with -ETIME; a counted one with 0 after one other completion; EXT_ARG waits time out with -ETIME. */
static int check_timeouts(ring_t *ring) {
    struct __kernel_timespec short_time = { 0, TIMEOUT_NS }, long_time = { LONG_TIMEOUT_SECONDS, 0 };
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    struct io_uring_sqe *entry = entry_get(ring, IORING_OP_TIMEOUT, -1, 40);
    entry->addr = (uint64_t)&short_time; entry->len = 1;
    if (!submit_all(ring, 1) || !completion_expect(ring, 40, -ETIME)) return 0;
    if (elapsed_nanoseconds(&start) < TIMEOUT_MINIMUM_NS) return fail("timeout too early", elapsed_nanoseconds(&start));
    entry = entry_get(ring, IORING_OP_TIMEOUT, -1, 41);
    entry->addr = (uint64_t)&long_time; entry->len = 1; entry->off = 1;
    entry_get(ring, IORING_OP_NOP, -1, 42);
    if (!submit_all(ring, 2) || !completion_expect(ring, 42, 0) || !completion_expect(ring, 41, 0)) return 0;
    struct io_uring_getevents_arg argument = { .ts = (uint64_t)&short_time };
    long waited = syscall(__NR_io_uring_enter, ring->fd, 0, 1, IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG, &argument, sizeof(argument));
    return waited == -1 && errno == ETIME ? 1 : fail("EXT_ARG wait timeout", waited);
}

/* Completions beyond the CQ size wait on the overflow list (IORING_FEAT_NODROP), later ones queue behind them, none is lost. */
static int check_overflow(ring_t *ring) {
    uint32_t total = OVERFLOW_ROUNDS * RING_ENTRIES;
    for (uint32_t round = 0; round < OVERFLOW_ROUNDS; round++) {
        for (uint32_t index = 0; index < RING_ENTRIES; index++) entry_get(ring, IORING_OP_NOP, -1, 100 + round * RING_ENTRIES + index);
        if (!submit_all(ring, RING_ENTRIES)) return 0;
    }
    if (!(*shared_word(ring, ring->parameters.sq_off.flags) & IORING_SQ_CQ_OVERFLOW)) return fail("IORING_SQ_CQ_OVERFLOW", 0);
    entry_get(ring, IORING_OP_NOP, -1, 100 + total);
    if (!submit_all(ring, 1)) return 0;
    for (uint32_t index = 0; index <= total; index++) if (!completion_expect(ring, 100 + index, 0)) return 0;
    return *shared_word(ring, ring->parameters.cq_off.overflow) == 0 ? 1 : fail("dropped completions", 0);
}

/* accept and connect on a listening socket, then send and recv over the accepted connection. */
static int check_stream(ring_t *ring, int listener, const struct sockaddr *address, socklen_t address_length) {
    int client = socket(address->sa_family, SOCK_STREAM, 0);
    char buffer[8] = "";
    entry_get(ring, IORING_OP_ACCEPT, listener, 50)->accept_flags = SOCK_CLOEXEC;
    struct io_uring_sqe *entry = entry_get(ring, IORING_OP_CONNECT, client, 51);
    entry->addr = (uint64_t)address; entry->off = address_length;
    if (!submit_all(ring, 2)) return 0;
    int results[2];
    if (!completion_pair_collect(ring, (const uint64_t[2]){ 50, 51 }, results)) return 0;
    if (results[0] < 0 || results[1] != 0) return fail(results[0] < 0 ? "accept" : "connect", results[0] < 0 ? results[0] : results[1]);
    int server = results[0];
    entry = entry_get(ring, IORING_OP_RECV, server, 52);
    entry->addr = (uint64_t)buffer; entry->len = sizeof(buffer);
    entry = entry_get(ring, IORING_OP_SEND, client, 53);
    entry->addr = (uint64_t)"hello"; entry->len = 5;
    int passed = submit_all(ring, 2) && completion_pair_collect(ring, (const uint64_t[2]){ 52, 53 }, results) &&
                 results[0] == 5 && results[1] == 5;
    close(server);
    close(client);
    return passed && memcmp(buffer, "hello", 5) == 0 ? 1 : fail("send/recv", buffer[0]);
}

static int check_unix_stream(ring_t *ring) {
    struct sockaddr_un address = { .sun_family = AF_UNIX, .sun_path = UNIX_SOCKET_PATH };
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    unlink(UNIX_SOCKET_PATH);
    if (bind(listener, (struct sockaddr *)&address, sizeof(address)) < 0 || listen(listener, 4) < 0) return fail("unix listen", errno);
    int passed = check_stream(ring, listener, (struct sockaddr *)&address, sizeof(address));
    close(listener);
    unlink(UNIX_SOCKET_PATH);
    return passed;
}

/* TCP loopback: the connect is in progress first and finishes through the socket's wait queue. */
static int check_tcp_stream(ring_t *ring) {
    struct sockaddr_in address = { .sin_family = AF_INET, .sin_port = htons(LOOPBACK_PORT), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    int reuse = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    if (bind(listener, (struct sockaddr *)&address, sizeof(address)) < 0 || listen(listener, 4) < 0) return fail("tcp listen", errno);
    int passed = check_stream(ring, listener, (struct sockaddr *)&address, sizeof(address));
    close(listener);
    return passed;
}

static int listener_open(const char *path, int backlog) {
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    strcpy(address.sun_path, path);
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    unlink(path);
    if (bind(listener, (struct sockaddr *)&address, sizeof(address)) < 0 || listen(listener, backlog) < 0) { close(listener); return -1; }
    return listener;
}

static int client_connect(const char *path) {
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    strcpy(address.sun_path, path);
    int client = socket(AF_UNIX, SOCK_STREAM, 0);
    if (connect(client, (struct sockaddr *)&address, sizeof(address)) < 0) { close(client); return -1; }
    return client;
}

/* The next CQE must have this user_data, result and flags. */
static int completion_expect_flags(ring_t *ring, uint64_t user_data, int result, uint32_t flags) {
    struct io_uring_cqe completion;
    if (!completion_wait(ring, &completion)) return 0;
    if (completion.user_data != user_data) return fail("cqe user_data", (long)completion.user_data);
    if (completion.res != result) return fail("cqe result", completion.res);
    return completion.flags == flags ? 1 : fail("cqe flags", completion.flags);
}

/* No CQE is ready now and none arrives within CHILD_WAIT_NS. */
static int completion_none_expected(ring_t *ring) {
    struct io_uring_cqe completion;
    if (completion_take(ring, &completion)) return fail("an unexpected cqe", (long)completion.user_data);
    struct __kernel_timespec wait_time = { 0, CHILD_WAIT_NS };
    struct io_uring_getevents_arg argument = { .ts = (uint64_t)&wait_time };
    long waited = syscall(__NR_io_uring_enter, ring->fd, 0, 1, IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG, &argument, sizeof(argument));
    return waited == -1 && errno == ETIME ? 1 : fail("no cqe expected", waited);
}

static long register_call(const ring_t *ring, uint32_t opcode, const void *argument, uint32_t count) {
    long result = syscall(__NR_io_uring_register, ring->fd, opcode, argument, count);
    return result < 0 ? -errno : result;
}

static struct io_uring_sqe *entry_fixed(ring_t *ring, uint8_t opcode, int slot, uint64_t user_data) {
    struct io_uring_sqe *entry = entry_get(ring, opcode, slot, user_data);
    entry->flags |= IOSQE_FIXED_FILE;
    return entry;
}

static struct io_uring_sqe *entry_poll(ring_t *ring, int fd, uint32_t events, uint64_t user_data) {
    struct io_uring_sqe *entry = entry_get(ring, IORING_OP_POLL_ADD, fd, user_data);
    entry->poll32_events = events;
    return entry;
}

static void entry_buffer(struct io_uring_sqe *entry, void *buffer, uint32_t length) {
    entry->addr = (uint64_t)buffer;
    entry->len  = length;
}

/* A read at the file position that waits on a pipe or socket. */
static struct io_uring_sqe *entry_read(ring_t *ring, int fd, void *buffer, uint32_t length, uint64_t user_data) {
    struct io_uring_sqe *entry = entry_get(ring, IORING_OP_READ, fd, user_data);
    entry_buffer(entry, buffer, length);
    entry->off = (uint64_t)-1;
    return entry;
}

static void ring_tail_refresh(ring_t *ring) { ring->submission_tail = *shared_word(ring, ring->parameters.sq_off.tail); }

/* ── IOSQE_IO_LINK, IOSQE_IO_HARDLINK ─────────────────────────────────── */

/* Chains run in order and break at the first failure, a hard link survives it, a short read breaks the link. */
static int check_links(ring_t *ring) {
    char buffer[8], data[] = "abcd";
    int pipe_ends[2];
    if (pipe(pipe_ends) < 0) return fail("pipe", -1);
    for (uint64_t id = 200; id < 203; id++) entry_get(ring, IORING_OP_NOP, -1, id)->flags = id < 202 ? IOSQE_IO_LINK : 0;
    if (!submit_all(ring, 3) || !completion_expect(ring, 200, 0) || !completion_expect(ring, 201, 0) || !completion_expect(ring, 202, 0)) return 0;
    entry_get(ring, IORING_OP_READ, -1, 210)->flags = IOSQE_IO_LINK;
    entry_get(ring, IORING_OP_NOP, -1, 211)->flags = IOSQE_IO_LINK;
    entry_get(ring, IORING_OP_NOP, -1, 216);
    if (!submit_all(ring, 3) || !completion_expect(ring, 210, -EBADF) || !completion_expect(ring, 211, -ECANCELED) || !completion_expect(ring, 216, -ECANCELED)) return fail("a failure cancels the rest of the chain", 0);
    entry_get(ring, IORING_OP_READ, -1, 212)->flags = IOSQE_IO_HARDLINK;
    entry_get(ring, IORING_OP_NOP, -1, 213);
    if (!submit_all(ring, 2) || !completion_expect(ring, 212, -EBADF) || !completion_expect(ring, 213, 0)) return fail("a hard link survives a failure", 0);
    if (write(pipe_ends[1], data, 4) != 4) return fail("pipe write", 0);
    entry_read(ring, pipe_ends[0], buffer, sizeof(buffer), 214)->flags = IOSQE_IO_LINK;
    entry_get(ring, IORING_OP_NOP, -1, 215);
    int passed = submit_all(ring, 2) && completion_expect(ring, 214, 4) && completion_expect(ring, 215, -ECANCELED);
    close(pipe_ends[0]);
    close(pipe_ends[1]);
    return passed ? 1 : fail("a short read breaks the link", 0);
}

/* ── IOSQE_IO_DRAIN ───────────────────────────────────────────────────── */

/* A drained request and the one after it start only when everything before has completed. */
static int check_drain(ring_t *ring) {
    char buffer[4];
    int pipe_ends[2];
    if (pipe(pipe_ends) < 0) return fail("pipe", -1);
    entry_read(ring, pipe_ends[0], buffer, sizeof(buffer), 400);
    entry_get(ring, IORING_OP_NOP, -1, 401)->flags = IOSQE_IO_DRAIN;
    entry_get(ring, IORING_OP_NOP, -1, 402);
    if (!submit_all(ring, 3) || !completion_none_expected(ring)) return fail("the drain waits for the read", 0);
    if (write(pipe_ends[1], "x", 1) != 1) return fail("pipe write", 0);
    int results[2];
    int passed = completion_expect(ring, 400, 1) && completion_pair_collect(ring, (const uint64_t[2]){ 401, 402 }, results) && !results[0] && !results[1];
    close(pipe_ends[0]);
    close(pipe_ends[1]);
    return passed ? 1 : fail("nothing completes before the read", 0);
}

/* ── IORING_OP_LINK_TIMEOUT ───────────────────────────────────────────── */

/* A link timeout cancels a request that waits too long; when the request ended or was canceled first it is canceled too. */
static int check_link_timeout(ring_t *ring) {
    struct __kernel_timespec limit = { 0, TIMEOUT_NS }, long_limit = { LONG_TIMEOUT_SECONDS, 0 };
    int pipe_ends[2], results[2];
    if (pipe(pipe_ends) < 0) return fail("pipe", -1);
    entry_poll(ring, pipe_ends[0], POLLIN, 220)->flags = IOSQE_IO_LINK;
    entry_buffer(entry_get(ring, IORING_OP_LINK_TIMEOUT, -1, 221), &limit, 1);
    if (!submit_all(ring, 2) || !completion_pair_collect(ring, (const uint64_t[2]){ 220, 221 }, results)) return 0;
    if (results[0] != -ECANCELED || results[1] != -ETIME) return fail("link timeout cancels the request", results[0]);
    entry_get(ring, IORING_OP_NOP, -1, 222)->flags = IOSQE_IO_LINK;
    entry_buffer(entry_get(ring, IORING_OP_LINK_TIMEOUT, -1, 223), &long_limit, 1);
    if (!submit_all(ring, 2) || !completion_pair_collect(ring, (const uint64_t[2]){ 222, 223 }, results)) return 0;
    if (results[0] != 0 || results[1] != -ECANCELED) return fail("link timeout of a finished request", results[1]);
    entry_poll(ring, pipe_ends[0], POLLIN, 224)->flags = IOSQE_IO_LINK;
    entry_buffer(entry_get(ring, IORING_OP_LINK_TIMEOUT, -1, 225), &long_limit, 1);
    entry_get(ring, IORING_OP_ASYNC_CANCEL, -1, 226)->addr = 224;
    if (!submit_all(ring, 3)) return 0;
    uint64_t seen = 0;
    for (int index = 0; index < 3; index++) {
        struct io_uring_cqe completion;
        if (!completion_wait(ring, &completion)) return 0;
        if (completion.user_data < 224 || completion.user_data > 226) return fail("cqe user_data", (long)completion.user_data);
        seen |= 1ULL << (completion.user_data - 224);
        if (completion.user_data != 226 && completion.res != -ECANCELED) return fail("a canceled guarded request", completion.res);
    }
    close(pipe_ends[0]);
    close(pipe_ends[1]);
    return seen == 7 ? 1 : fail("cancel of a guarded request", (long)seen);
}

/* ── Registered files, direct descriptors ─────────────────────────────── */

/* IORING_REGISTER_FILES, FILES_UPDATE and IOSQE_FIXED_FILE: the table keeps its own file references. */
static int check_fixed_files(ring_t *ring) {
    int pipe_ends[2];
    char buffer[8] = "";
    if (pipe(pipe_ends) < 0) return fail("pipe", -1);
    int32_t files[2] = { pipe_ends[0], -1 }, replacement[1] = { pipe_ends[1] };
    struct io_uring_files_update update = { .offset = 1, .fds = (uint64_t)replacement };
    if (register_call(ring, IORING_REGISTER_FILES, files, 2) != 0) return fail("IORING_REGISTER_FILES", errno);
    if (register_call(ring, IORING_REGISTER_FILES, files, 2) != -EBUSY) return fail("a second table is refused", 0);
    if (register_call(ring, IORING_REGISTER_FILES_UPDATE, &update, 1) != 1) return fail("IORING_REGISTER_FILES_UPDATE", 0);
    close(pipe_ends[0]);
    close(pipe_ends[1]);
    entry_buffer(entry_fixed(ring, IORING_OP_WRITE, 1, 230), "fixed", 5);
    entry_buffer(entry_fixed(ring, IORING_OP_READ, 0, 231), buffer, sizeof(buffer));
    if (!submit_all(ring, 2) || !completion_expect(ring, 230, 5) || !completion_expect(ring, 231, 5) || memcmp(buffer, "fixed", 5)) return fail("fixed file transfer", buffer[0]);
    replacement[0] = -1;
    if (register_call(ring, IORING_REGISTER_FILES_UPDATE, &update, 1) != 1) return fail("clearing a slot", 0);
    entry_buffer(entry_fixed(ring, IORING_OP_WRITE, 1, 232), "x", 1);
    entry_fixed(ring, IORING_OP_READ, 7, 233);
    if (!submit_all(ring, 2) || !completion_expect(ring, 232, -EBADF) || !completion_expect(ring, 233, -EBADF)) return fail("an empty or missing slot", 0);
    if (register_call(ring, IORING_UNREGISTER_FILES, NULL, 0) != 0 || register_call(ring, IORING_UNREGISTER_FILES, NULL, 0) != -ENXIO) return fail("IORING_UNREGISTER_FILES", 0);
    entry_fixed(ring, IORING_OP_READ, 0, 234);
    return submit_all(ring, 1) && completion_expect(ring, 234, -EBADF) ? 1 : fail("fixed file after unregister", 0);
}

/* A sparse table receives accepted connections (direct descriptors), which then work with IOSQE_FIXED_FILE. */
static int check_direct_accept(ring_t *ring) {
    struct io_uring_rsrc_register sparse = { .nr = 4, .flags = IORING_RSRC_REGISTER_SPARSE };
    char buffer[4] = "";
    int listener = listener_open(UNIX_SOCKET_PATH, 2);
    if (listener < 0) return fail("listen", -1);
    if (register_call(ring, IORING_REGISTER_FILES2, &sparse, sizeof(sparse)) != 0) return fail("sparse IORING_REGISTER_FILES2", errno);
    int client = client_connect(UNIX_SOCKET_PATH);
    if (client < 0) return fail("connect", -1);
    entry_get(ring, IORING_OP_ACCEPT, listener, 240)->file_index = IORING_FILE_INDEX_ALLOC;
    if (!submit_all(ring, 1)) return 0;
    struct io_uring_cqe completion;
    if (!completion_wait(ring, &completion) || completion.res < 0 || completion.res >= 4) return fail("direct accept slot", completion.res);
    int slot = completion.res;
    if (write(client, "ping", 4) != 4) return fail("client write", 0);
    entry_buffer(entry_fixed(ring, IORING_OP_RECV, slot, 241), buffer, sizeof(buffer));
    if (!submit_all(ring, 1) || !completion_expect(ring, 241, 4) || memcmp(buffer, "ping", 4)) return fail("receive on a direct descriptor", buffer[0]);
    entry_get(ring, IORING_OP_CLOSE, 0, 242)->file_index = slot + 1;
    if (!submit_all(ring, 1) || !completion_expect(ring, 242, 0)) return fail("close of a direct descriptor", 0);
    unlink(UNIX_SOCKET_PATH);
    close(client);
    close(listener);
    return register_call(ring, IORING_UNREGISTER_FILES, NULL, 0) == 0 ? 1 : fail("unregister", 0);
}

static int check_registered_files(ring_t *ring) { return check_fixed_files(ring) && check_direct_accept(ring); }

/* ── Registered buffers, pinned pages ─────────────────────────────────── */

static struct io_uring_sqe *entry_fixed_buffer(ring_t *ring, uint8_t opcode, int fd, void *buffer, uint32_t length) {
    struct io_uring_sqe *entry = entry_get(ring, opcode, fd, FIXED_BUFFER_USER_DATA);
    entry_buffer(entry, buffer, length);
    return entry;
}

/* READ_FIXED and WRITE_FIXED check their range against the registered buffer. */
static int check_fixed_buffer_ranges(ring_t *ring, const int pipe_ends[2]) {
    static char registered[64];
    struct iovec vector = { registered, sizeof(registered) };
    if (register_call(ring, IORING_REGISTER_BUFFERS, &vector, 1) != 0) return fail("IORING_REGISTER_BUFFERS", errno);
    if (register_call(ring, IORING_REGISTER_BUFFERS, &vector, 1) != -EBUSY) return fail("a second buffer table is refused", 0);
    memcpy(registered + 8, "buffers", 7);
    entry_fixed_buffer(ring, IORING_OP_WRITE_FIXED, pipe_ends[1], registered + 8, 7);
    entry_fixed_buffer(ring, IORING_OP_READ_FIXED, pipe_ends[0], registered + 32, 7)->user_data = 251;
    entry_fixed_buffer(ring, IORING_OP_READ_FIXED, pipe_ends[0], registered + 60, 16)->user_data = 252;
    if (!submit_all(ring, 3) || !completion_expect(ring, FIXED_BUFFER_USER_DATA, 7) || !completion_expect(ring, 251, 7) || memcmp(registered + 32, "buffers", 7)) return fail("fixed buffer transfer", 0);
    if (!completion_expect(ring, 252, -EFAULT)) return fail("a range outside the registered buffer", 0);
    entry_fixed_buffer(ring, IORING_OP_READ_FIXED, pipe_ends[0], registered, 1)->buf_index = 3;
    if (!submit_all(ring, 1) || !completion_expect(ring, FIXED_BUFFER_USER_DATA, -EFAULT)) return fail("a missing buffer index", 0);
    if (register_call(ring, IORING_UNREGISTER_BUFFERS, NULL, 0) != 0 || register_call(ring, IORING_UNREGISTER_BUFFERS, NULL, 0) != -ENXIO) return fail("IORING_UNREGISTER_BUFFERS", 0);
    return 1;
}

/* The registered pages stay pinned: a transfer across a page boundary works, also after the mapping is gone. */
static int check_pinned_pages(ring_t *ring, const int pipe_ends[2]) {
    char pattern[PINNED_BYTES], after[] = "after";
    for (size_t index = 0; index < sizeof(pattern); index++) pattern[index] = (char)('a' + index % 23);
    char *mapping = mmap(NULL, 2 * PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) return fail("mmap", 0);
    struct iovec vector = { mapping + 100, PINNED_BYTES };
    if (register_call(ring, IORING_REGISTER_BUFFERS, &vector, 1) != 0) return fail("registering an anonymous mapping", errno);
    if (write(pipe_ends[1], pattern, sizeof(pattern)) != (ssize_t)sizeof(pattern)) return fail("pipe write", 0);
    entry_fixed_buffer(ring, IORING_OP_READ_FIXED, pipe_ends[0], mapping + 100, PINNED_BYTES);
    if (!submit_all(ring, 1) || !completion_expect(ring, FIXED_BUFFER_USER_DATA, PINNED_BYTES) || memcmp(mapping + 100, pattern, sizeof(pattern))) return fail("read across a page boundary", 0);
    char *inside = mapping + PAGE_BYTES;
    munmap(mapping, 2 * PAGE_BYTES);
    if (write(pipe_ends[1], after, sizeof(after)) != (ssize_t)sizeof(after)) return fail("pipe write", 0);
    entry_fixed_buffer(ring, IORING_OP_READ_FIXED, pipe_ends[0], inside, sizeof(after));
    if (!submit_all(ring, 1) || !completion_expect(ring, FIXED_BUFFER_USER_DATA, sizeof(after))) return fail("a pinned buffer after munmap", 0);
    return register_call(ring, IORING_UNREGISTER_BUFFERS, NULL, 0) == 0 ? 1 : fail("unregister", 0);
}

/* After fork the parent's page stays the pinned one: its later writes reach the ring, the child's do not. */
static int check_pinned_fork(ring_t *ring, const int pipe_ends[2]) {
    static char registered[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
    char received[8] = "";
    struct iovec vector = { registered, sizeof(registered) };
    registered[0] = 'p';
    if (register_call(ring, IORING_REGISTER_BUFFERS, &vector, 1) != 0) return fail("IORING_REGISTER_BUFFERS", errno);
    pid_t child = fork();
    if (child == 0) { registered[1] = 'c'; _exit(0); }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child || status != 0) return fail("fork", status);
    registered[1] = 'q';
    entry_fixed_buffer(ring, IORING_OP_WRITE_FIXED, pipe_ends[1], registered, 2);
    if (!submit_all(ring, 1) || !completion_expect(ring, FIXED_BUFFER_USER_DATA, 2) || read(pipe_ends[0], received, 2) != 2 || memcmp(received, "pq", 2)) return fail("the parent's write after fork", received[1]);
    return register_call(ring, IORING_UNREGISTER_BUFFERS, NULL, 0) == 0 ? 1 : fail("unregister", 0);
}

static int check_registered_buffers(ring_t *ring) {
    int pipe_ends[2];
    if (pipe(pipe_ends) < 0) return fail("pipe", -1);
    int passed = check_fixed_buffer_ranges(ring, pipe_ends) && check_pinned_pages(ring, pipe_ends) && check_pinned_fork(ring, pipe_ends);
    close(pipe_ends[0]);
    close(pipe_ends[1]);
    return passed;
}

/* ── Provided buffer groups ───────────────────────────────────────────── */

static struct io_uring_sqe *entry_selected_read(ring_t *ring, int fd, uint64_t user_data) {
    struct io_uring_sqe *entry = entry_get(ring, IORING_OP_READ, fd, user_data);
    entry->flags = IOSQE_BUFFER_SELECT;
    entry->buf_group = BUFFER_GROUP;
    entry->off = (uint64_t)-1;
    return entry;
}

static int check_provided_buffers(ring_t *ring) {
    static char pool[32];
    int pipe_ends[2];
    if (pipe(pipe_ends) < 0) return fail("pipe", -1);
    struct io_uring_sqe *entry = entry_get(ring, IORING_OP_PROVIDE_BUFFERS, 2, 253);
    entry->addr = (uint64_t)pool; entry->len = 8; entry->off = FIRST_BUFFER_ID; entry->buf_group = BUFFER_GROUP;
    if (!submit_all(ring, 1) || !completion_expect(ring, 253, 0)) return fail("PROVIDE_BUFFERS", 0);
    if (write(pipe_ends[1], "abcdefgh", 8) != 8) return fail("pipe write", 0);
    entry_selected_read(ring, pipe_ends[0], 254);
    if (!submit_all(ring, 1) || !completion_expect_flags(ring, 254, 8, IORING_CQE_F_BUFFER | (FIRST_BUFFER_ID << IORING_CQE_BUFFER_SHIFT)) || memcmp(pool, "abcdefgh", 8)) return fail("read into a provided buffer", pool[0]);
    if (write(pipe_ends[1], "ij", 2) != 2) return fail("pipe write", 0);
    entry_selected_read(ring, pipe_ends[0], 255);
    if (!submit_all(ring, 1) || !completion_expect_flags(ring, 255, 2, IORING_CQE_F_BUFFER | ((FIRST_BUFFER_ID + 1) << IORING_CQE_BUFFER_SHIFT))) return fail("second provided buffer", 0);
    if (write(pipe_ends[1], "z", 1) != 1) return fail("pipe write", 0);
    entry_selected_read(ring, pipe_ends[0], 256);
    if (!submit_all(ring, 1) || !completion_expect(ring, 256, -ENOBUFS)) return fail("an empty group gives ENOBUFS", 0);
    entry = entry_get(ring, IORING_OP_REMOVE_BUFFERS, 4, 257);
    entry->buf_group = 99;
    if (!submit_all(ring, 1) || !completion_expect(ring, 257, -ENOENT)) return fail("REMOVE_BUFFERS of a missing group", 0);
    close(pipe_ends[0]);
    close(pipe_ends[1]);
    return 1;
}

/* ── Eventfd ──────────────────────────────────────────────────────────── */

static int eventfd_count_take(int event, uint64_t *count) {
    struct pollfd wait = { .fd = event, .events = POLLIN };
    return poll(&wait, 1, EVENTFD_WAIT_MS) == 1 && read(event, count, sizeof(*count)) == sizeof(*count);
}

/* IORING_REGISTER_EVENTFD: posting CQEs adds to the eventfd counter. */
static int check_eventfd_plain(ring_t *ring, int event) {
    uint64_t count = 0;
    int plain[2];
    if (pipe(plain) < 0) return fail("pipe", -1);
    if (register_call(ring, IORING_REGISTER_EVENTFD, &plain[0], 1) != -EINVAL) return fail("a pipe is not an eventfd", 0);
    if (register_call(ring, IORING_REGISTER_EVENTFD, &event, 1) != 0) return fail("IORING_REGISTER_EVENTFD", errno);
    if (register_call(ring, IORING_REGISTER_EVENTFD, &event, 1) != -EBUSY) return fail("a second eventfd is refused", 0);
    entry_get(ring, IORING_OP_NOP, -1, 270);
    entry_get(ring, IORING_OP_NOP, -1, 271);
    if (!submit_all(ring, 2) || !completion_expect(ring, 270, 0) || !completion_expect(ring, 271, 0)) return 0;
    if (!eventfd_count_take(event, &count) || !count) return fail("eventfd count", (long)count);
    if (register_call(ring, IORING_UNREGISTER_EVENTFD, NULL, 0) != 0 || register_call(ring, IORING_UNREGISTER_EVENTFD, NULL, 0) != -ENXIO) return fail("IORING_UNREGISTER_EVENTFD", 0);
    entry_get(ring, IORING_OP_NOP, -1, 272);
    if (!submit_all(ring, 1) || !completion_expect(ring, 272, 0) || read(event, &count, sizeof(count)) != -1 || errno != EAGAIN) return fail("no signal after unregister", 0);
    close(plain[0]);
    close(plain[1]);
    return 1;
}

/* IORING_REGISTER_EVENTFD_ASYNC signals only for requests a worker completes (Linux io-wq): IOSQE_ASYNC, not an inline NOP. */
static int check_eventfd_async(ring_t *ring, int event) {
    uint64_t count = 0;
    if (register_call(ring, IORING_REGISTER_EVENTFD_ASYNC, &event, 1) != 0) return fail("IORING_REGISTER_EVENTFD_ASYNC", errno);
    entry_get(ring, IORING_OP_NOP, -1, 273);
    if (!submit_all(ring, 1) || !completion_expect(ring, 273, 0) || read(event, &count, sizeof(count)) != -1 || errno != EAGAIN) return fail("an inline completion signals the async eventfd", (long)count);
    entry_get(ring, IORING_OP_NOP, -1, 274)->flags = IOSQE_ASYNC;
    if (!submit_all(ring, 1) || !completion_expect(ring, 274, 0) || !eventfd_count_take(event, &count) || !count) return fail("a worker completion signals the async eventfd", (long)count);
    return register_call(ring, IORING_UNREGISTER_EVENTFD, NULL, 0) == 0 ? 1 : fail("unregister", 0);
}

static int check_eventfd(ring_t *ring) {
    int event = eventfd(0, EFD_NONBLOCK);
    if (event < 0) return fail("eventfd", -1);
    int passed = check_eventfd_plain(ring, event) && check_eventfd_async(ring, event);
    close(event);
    return passed;
}

/* ── Multishot accept, poll and recv ──────────────────────────────────── */

/* One CQE per connection with IORING_CQE_F_MORE; the request ends at its cancel. */
static int check_multishot_accept(ring_t *ring) {
    int listener = listener_open(MULTISHOT_SOCKET_PATH, 4), clients[2], results[2];
    if (listener < 0) return fail("listen", -1);
    entry_get(ring, IORING_OP_ACCEPT, listener, 280)->ioprio = IORING_ACCEPT_MULTISHOT;
    if (!submit_all(ring, 1)) return 0;
    for (int index = 0; index < 2; index++) {
        struct io_uring_cqe completion;
        clients[index] = client_connect(MULTISHOT_SOCKET_PATH);
        if (clients[index] < 0) return fail("connect", -1);
        if (!completion_wait(ring, &completion) || completion.user_data != 280 || completion.res < 0 || !(completion.flags & IORING_CQE_F_MORE)) return fail("multishot accept CQE", completion.res);
        close(completion.res);
    }
    entry_get(ring, IORING_OP_ASYNC_CANCEL, -1, 281)->addr = 280;
    if (!submit_all(ring, 1) || !completion_pair_collect(ring, (const uint64_t[2]){ 280, 281 }, results)) return 0;
    close(clients[0]); close(clients[1]); close(listener);
    unlink(MULTISHOT_SOCKET_PATH);
    return results[0] == -ECANCELED && results[1] == 0 ? 1 : fail("cancel of the multishot accept", results[0]);
}

/* More connections than the CQ holds: the extra CQEs wait on the overflow list and none is lost. */
static int multishot_overflow_run(ring_t *ring) {
    int listener = listener_open(MULTISHOT_SOCKET_PATH, OVERFLOW_CLIENTS), clients[OVERFLOW_CLIENTS], results[2];
    if (listener < 0) return fail("listen", -1);
    for (int index = 0; index < OVERFLOW_CLIENTS; index++) if ((clients[index] = client_connect(MULTISHOT_SOCKET_PATH)) < 0) return fail("connect", index);
    entry_get(ring, IORING_OP_ACCEPT, listener, 282)->ioprio = IORING_ACCEPT_MULTISHOT;
    if (!submit_all(ring, 1)) return 0;
    for (int index = 0; index < OVERFLOW_CLIENTS; index++) {
        struct io_uring_cqe completion;
        if (!completion_wait(ring, &completion) || completion.user_data != 282 || completion.res < 0 || !(completion.flags & IORING_CQE_F_MORE)) return fail("overflowed multishot accept CQE", completion.res);
        close(completion.res);
    }
    entry_get(ring, IORING_OP_ASYNC_CANCEL, -1, 283)->addr = 282;
    if (!submit_all(ring, 1) || !completion_pair_collect(ring, (const uint64_t[2]){ 282, 283 }, results)) return 0;
    for (int index = 0; index < OVERFLOW_CLIENTS; index++) close(clients[index]);
    close(listener);
    unlink(MULTISHOT_SOCKET_PATH);
    if (results[0] != -ECANCELED || results[1] != 0) return fail("cancel after the overflow", results[0]);
    return *shared_word(ring, ring->parameters.cq_off.overflow) == 0 ? 1 : fail("dropped completions", 0);
}

/* The listener queue of OcarinaOs holds 7 connections, so the ring is small: 2 entries make a CQ of 4. */
static int check_multishot_overflow(void) {
    ring_t small;
    if (!ring_open(&small, OVERFLOW_RING_ENTRIES, 0)) return 0;
    int passed = multishot_overflow_run(&small);
    ring_close(&small);
    return passed;
}

/* Multishot poll: one CQE per readiness change with IORING_CQE_F_MORE, ended by POLL_REMOVE. */
static int check_multishot_poll(ring_t *ring) {
    char buffer[4];
    int pipe_ends[2], results[2];
    if (pipe(pipe_ends) < 0) return fail("pipe", -1);
    entry_poll(ring, pipe_ends[0], POLLIN, 290)->len = IORING_POLL_ADD_MULTI;
    if (!submit_all(ring, 1) || write(pipe_ends[1], "x", 1) != 1) return fail("multishot poll setup", 0);
    if (!completion_expect_flags(ring, 290, POLLIN, IORING_CQE_F_MORE)) return fail("multishot poll, first", 0);
    if (read(pipe_ends[0], buffer, 1) != 1 || write(pipe_ends[1], "y", 1) != 1) return fail("pipe", 0);
    if (!completion_expect_flags(ring, 290, POLLIN, IORING_CQE_F_MORE)) return fail("multishot poll, second", 0);
    entry_get(ring, IORING_OP_POLL_REMOVE, -1, 291)->addr = 290;
    int passed = submit_all(ring, 1) && completion_pair_collect(ring, (const uint64_t[2]){ 290, 291 }, results) && results[0] == -ECANCELED && results[1] == 0;
    close(pipe_ends[0]);
    close(pipe_ends[1]);
    return passed ? 1 : fail("poll remove of the multishot poll", results[0]);
}

/* Multishot recv takes a provided buffer per message and ends at end of file without IORING_CQE_F_MORE. */
static int check_multishot_receive(ring_t *ring) {
    static char pool[12];
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0) return fail("socketpair", -1);
    struct io_uring_sqe *entry = entry_get(ring, IORING_OP_PROVIDE_BUFFERS, 3, 258);
    entry->addr = (uint64_t)pool; entry->len = 4; entry->off = 0; entry->buf_group = BUFFER_GROUP;
    if (!submit_all(ring, 1) || !completion_expect(ring, 258, 0)) return fail("PROVIDE_BUFFERS", 0);
    entry = entry_get(ring, IORING_OP_RECV, pair[0], 259);
    entry->ioprio = IORING_RECV_MULTISHOT; entry->flags = IOSQE_BUFFER_SELECT; entry->buf_group = BUFFER_GROUP;
    if (!submit_all(ring, 1)) return 0;
    if (write(pair[1], "ab", 2) != 2 || !completion_expect_flags(ring, 259, 2, IORING_CQE_F_BUFFER | IORING_CQE_F_MORE)) return fail("multishot recv, first", 0);
    if (write(pair[1], "cd", 2) != 2 || !completion_expect_flags(ring, 259, 2, IORING_CQE_F_BUFFER | IORING_CQE_F_MORE | (1 << IORING_CQE_BUFFER_SHIFT))) return fail("multishot recv, second", 0);
    close(pair[1]);
    struct io_uring_cqe completion;
    int ended = completion_wait(ring, &completion) && completion.user_data == 259 && completion.res == 0 && !(completion.flags & IORING_CQE_F_MORE);
    close(pair[0]);
    return ended ? 1 : fail("multishot recv ends at end of file", completion.res);
}

static int check_multishot(ring_t *ring) {
    return check_multishot_accept(ring) && check_multishot_overflow() && check_multishot_poll(ring) && check_multishot_receive(ring);
}

/* ── Cancellation ─────────────────────────────────────────────────────── */

/* The cancel request (user_data cancel_id) reports count; count other requests end with -ECANCELED. */
static int cancel_results_expect(ring_t *ring, uint64_t cancel_id, int count, const char *what) {
    int canceled = 0;
    for (int index = 0; index < count + 1; index++) {
        struct io_uring_cqe completion;
        if (!completion_wait(ring, &completion)) return 0;
        if (completion.user_data == cancel_id) { if (completion.res != count) return fail(what, completion.res); }
        else if (completion.res == -ECANCELED) canceled++;
    }
    return canceled == count ? 1 : fail(what, canceled);
}

/* By user_data, of a request that does not exist, by descriptor with ALL, by opcode with ALL, ANY with ALL. */
static int check_cancel_matching(ring_t *ring) {
    char buffer[4];
    int pipe_ends[2], results[2] = { 0, 0 };
    if (pipe(pipe_ends) < 0) return fail("pipe", -1);
    entry_read(ring, pipe_ends[0], buffer, sizeof(buffer), 292);
    entry_get(ring, IORING_OP_ASYNC_CANCEL, -1, 293)->addr = 292;
    if (!submit_all(ring, 2) || !completion_pair_collect(ring, (const uint64_t[2]){ 292, 293 }, results) || results[0] != -ECANCELED || results[1] != 0) return fail("cancel by user_data", results[0]);
    entry_get(ring, IORING_OP_ASYNC_CANCEL, -1, 294)->addr = 12345;
    if (!submit_all(ring, 1) || !completion_expect(ring, 294, -ENOENT)) return fail("cancel of nothing", 0);
    for (uint64_t id = 295; id < 297; id++) entry_read(ring, pipe_ends[0], buffer, sizeof(buffer), id);
    struct io_uring_sqe *entry = entry_get(ring, IORING_OP_ASYNC_CANCEL, pipe_ends[0], 297);
    entry->cancel_flags = IORING_ASYNC_CANCEL_FD | IORING_ASYNC_CANCEL_ALL;
    if (!submit_all(ring, 3) || !cancel_results_expect(ring, 297, 2, "cancel by descriptor")) return 0;
    for (uint64_t id = 298; id < 300; id++) entry_read(ring, pipe_ends[0], buffer, sizeof(buffer), id);
    entry_poll(ring, pipe_ends[0], POLLIN, 301);
    entry = entry_get(ring, IORING_OP_ASYNC_CANCEL, -1, 302);
    entry->cancel_flags = IORING_ASYNC_CANCEL_OP | IORING_ASYNC_CANCEL_ALL;
    entry->len = IORING_OP_READ;
    if (!submit_all(ring, 4) || !cancel_results_expect(ring, 302, 2, "cancel by opcode")) return 0;
    entry = entry_get(ring, IORING_OP_ASYNC_CANCEL, -1, 303);
    entry->cancel_flags = IORING_ASYNC_CANCEL_ANY | IORING_ASYNC_CANCEL_ALL;
    int passed = submit_all(ring, 1) && completion_pair_collect(ring, (const uint64_t[2]){ 301, 303 }, results) && results[0] == -ECANCELED && results[1] == 1;
    close(pipe_ends[0]);
    close(pipe_ends[1]);
    return passed ? 1 : fail("cancel any", results[1]);
}

/* A ring that is closed drops its requests and the references they hold: the pipe's read end is gone afterwards. */
static int check_cancel_on_close(void) {
    char buffer[4];
    int pipe_ends[2];
    ring_t ring;
    if (pipe(pipe_ends) < 0 || !ring_open(&ring, RING_ENTRIES, 0)) return fail("setup", -1);
    entry_read(&ring, pipe_ends[0], buffer, sizeof(buffer), 310);
    entry_poll(&ring, pipe_ends[0], POLLIN, 311);
    if (!submit_all(&ring, 2)) return 0;
    close(pipe_ends[0]);
    ring_close(&ring);
    int released = 0;
    for (int attempt = 0; attempt < RELEASE_ATTEMPTS && !released; attempt++) {
        released = write(pipe_ends[1], "y", 1) == -1 && errno == EPIPE;
        if (!released) nanosleep(&(struct timespec){ 0, RELEASE_STEP_NS }, NULL);
    }
    close(pipe_ends[1]);
    return released ? 1 : fail("a closed ring still holds its requests' files", 0);
}

static int check_cancel(ring_t *ring) { return check_cancel_matching(ring) && check_cancel_on_close(); }

/* ── Fork and exec ────────────────────────────────────────────────────── */

/* A fork child shares the ring and its memory, but not the requests: the parent's keep waiting when it exits. */
static int check_fork(ring_t *ring) {
    int pipe_ends[2], idle[2], status = 0;
    if (pipe(pipe_ends) < 0 || pipe(idle) < 0) return fail("pipe", -1);
    entry_poll(ring, pipe_ends[0], POLLIN, 300);
    if (!submit_all(ring, 1)) return 0;
    pid_t child = fork();
    if (child == 0) {
        entry_get(ring, IORING_OP_NOP, -1, 302);
        entry_poll(ring, idle[0], POLLIN, 301);
        _exit(ring_enter(ring, 2, 0, 0) == 2 ? 0 : 1);
    }
    if (child < 0 || waitpid(child, &status, 0) != child || status != 0) return fail("the child submits on the shared ring", status);
    ring_tail_refresh(ring);
    if (!completion_expect(ring, 302, 0)) return fail("the child's completion reaches the shared CQ", 0);
    struct io_uring_cqe completion;
    if (completion_take(ring, &completion) && (completion.user_data != 301 || completion.res != -ECANCELED)) return fail("the child's request ends canceled", completion.res);
    if (!completion_none_expected(ring)) return 0;
    if (write(pipe_ends[1], "x", 1) != 1 || !completion_expect(ring, 300, POLLIN)) return fail("the parent's request completes", 0);
    close(pipe_ends[0]); close(pipe_ends[1]); close(idle[0]); close(idle[1]);
    return 1;
}

/* exec closes the ring (its descriptor is close-on-exec) and cancels the process's requests. */
static int check_exec(ring_t *ring) {
    int idle[2], status = 0;
    char descriptor[16];
    if (pipe(idle) < 0) return fail("pipe", -1);
    snprintf(descriptor, sizeof(descriptor), "%d", ring->fd);
    if (!(fcntl(ring->fd, F_GETFD) & FD_CLOEXEC)) return fail("the ring descriptor is close-on-exec", 0);
    pid_t child = fork();
    if (child == 0) {
        entry_poll(ring, idle[0], POLLIN, 320);
        if (ring_enter(ring, 1, 0, 0) != 1) _exit(1);
        char *const arguments[] = { self_path, EXEC_CHILD_ARGUMENT, descriptor, NULL };
        execv(self_path, arguments);
        _exit(1);
    }
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) return fail("the exec'd image sees the ring closed", status);
    ring_tail_refresh(ring);
    int canceled = completion_expect(ring, 320, -ECANCELED);
    close(idle[0]); close(idle[1]);
    return canceled ? 1 : fail("exec cancels the process's requests", 0);
}

static int exec_child(const char *descriptor) {
    return fcntl(atoi(descriptor), F_GETFD) == -1 && errno == EBADF ? 0 : 1;
}

/* ── Nothing is left behind ───────────────────────────────────────────── */

static long free_bytes(void) {
    struct sysinfo information;
    return sysinfo(&information) == 0 ? (long)information.freeram * (long)information.mem_unit : -1;
}

/* A ring with an armed read, poll and timeout, an eventfd, registered files and pinned buffers, closed with all of it live. */
static int leak_round(void) {
    struct __kernel_timespec limit = { LONG_TIMEOUT_SECONDS, 0 };
    char buffer[4];
    int pipe_ends[2], event = eventfd(0, EFD_NONBLOCK);
    int32_t files[1];
    ring_t ring;
    if (event < 0 || pipe(pipe_ends) < 0 || !ring_open(&ring, RING_ENTRIES, 0)) return fail("leak round setup", -1);
    char *mapping = mmap(NULL, LEAK_BUFFER_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    struct iovec vector = { mapping, LEAK_BUFFER_BYTES };
    files[0] = pipe_ends[0];
    int registered = mapping != MAP_FAILED && register_call(&ring, IORING_REGISTER_EVENTFD, &event, 1) == 0 &&
                     register_call(&ring, IORING_REGISTER_FILES, files, 1) == 0 && register_call(&ring, IORING_REGISTER_BUFFERS, &vector, 1) == 0;
    entry_read(&ring, pipe_ends[0], buffer, sizeof(buffer), 350);
    entry_poll(&ring, pipe_ends[0], POLLIN, 351);
    entry_buffer(entry_get(&ring, IORING_OP_TIMEOUT, -1, 352), &limit, 1);
    int passed = registered && submit_all(&ring, 3);
    ring_close(&ring);
    munmap(mapping, LEAK_BUFFER_BYTES);
    close(pipe_ends[0]); close(pipe_ends[1]); close(event);
    return passed ? 1 : fail("leak round", registered);
}

/* Rings closed with live requests and registered resources give every page back. */
static int check_leaks(ring_t *ring) {
    (void)ring;
    if (!leak_round()) return 0;
    long before = free_bytes();
    for (int round = 0; round < LEAK_ROUNDS; round++) if (!leak_round()) return 0;
    nanosleep(&(struct timespec){ 0, LEAK_SETTLE_NS }, NULL);   /* Linux tears a ring down in a work item */
    long lost = before - free_bytes();
    return before >= 0 && lost < LEAK_TOLERANCE_BYTES ? 1 : fail("free memory lost", lost);
}

/* ── What is not supported is refused the way an older kernel refuses it ── */

static int running_on_ocarina(void) {
    struct utsname names;
    return uname(&names) == 0 && strstr(names.release, "ocarina") != NULL;
}

/* Unknown opcodes, SQE flags, setup flags and register opcodes give EINVAL on every kernel. */
static int check_rejection_common(ring_t *ring) {
    struct io_uring_params parameters = { .flags = UNKNOWN_SETUP_FLAG };
    if (ring_setup(RING_ENTRIES, &parameters) != -1 || errno != EINVAL) return fail("an unknown setup flag", errno);
    if (register_call(ring, UNKNOWN_REGISTER_OPCODE, NULL, 0) != -EINVAL) return fail("an unknown register opcode", 0);
    entry_get(ring, INVALID_OPCODE, -1, 330);
    if (!submit_all(ring, 1) || !completion_expect(ring, 330, -EINVAL)) return fail("an unknown opcode", 0);
    entry_get(ring, IORING_OP_NOP, -1, 331)->flags = UNKNOWN_ENTRY_FLAG;
    if (!submit_all(ring, 1) || !completion_expect(ring, 331, -EINVAL)) return fail("an unknown SQE flag", 0);
    entry_get(ring, IORING_OP_NOP, -1, 332)->personality = 1;
    return submit_all(ring, 1) && completion_expect(ring, 332, -EINVAL) ? 1 : fail("an unregistered personality", 0);
}

static int probe_unsupported(ring_t *ring, const uint8_t *opcodes, size_t count) {
    struct { struct io_uring_probe header; struct io_uring_probe_op operations[PROBE_OPERATIONS]; } probe;
    memset(&probe, 0, sizeof(probe));
    if (register_call(ring, IORING_REGISTER_PROBE, &probe, PROBE_OPERATIONS) < 0) return fail("IORING_REGISTER_PROBE", errno);
    for (size_t index = 0; index < count; index++)
        if (opcodes[index] < probe.header.ops_len && (probe.operations[opcodes[index]].flags & IO_URING_OP_SUPPORTED)) return fail("probe lists an unsupported opcode", opcodes[index]);
    return 1;
}

/* What OcarinaOs leaves out (docs/kernel/linux-abi.md, "Not done"): opcodes, setup flags and register opcodes an older kernel does not know. */
static int check_rejection_ocarina(ring_t *ring) {
    static const uint8_t unsupported[] = { IORING_OP_SENDMSG, IORING_OP_RECVMSG, IORING_OP_OPENAT, IORING_OP_STATX, IORING_OP_SPLICE,
                                           IORING_OP_TIMEOUT_REMOVE, IORING_OP_URING_CMD, IORING_OP_SEND_ZC };
    static const uint32_t refused_setup[] = { IORING_SETUP_IOPOLL, IORING_SETUP_SQPOLL, IORING_SETUP_SQ_AFF, IORING_SETUP_ATTACH_WQ,
                                              IORING_SETUP_R_DISABLED, IORING_SETUP_SQE128, IORING_SETUP_CQE32 };
    static const uint32_t refused_register[] = { IORING_REGISTER_PERSONALITY, IORING_REGISTER_RESTRICTIONS, IORING_REGISTER_ENABLE_RINGS,
                                                 IORING_REGISTER_RING_FDS, IORING_REGISTER_PBUF_RING };
    if (!probe_unsupported(ring, unsupported, sizeof(unsupported))) return 0;
    for (size_t index = 0; index < sizeof(unsupported); index++) {
        entry_get(ring, unsupported[index], -1, 340 + index);
        if (!submit_all(ring, 1) || !completion_expect(ring, 340 + index, -EINVAL)) return fail("an unsupported opcode", unsupported[index]);
    }
    for (size_t index = 0; index < sizeof(refused_setup) / sizeof(refused_setup[0]); index++) {
        struct io_uring_params parameters = { .flags = refused_setup[index] };
        if (ring_setup(RING_ENTRIES, &parameters) != -1 || errno != EINVAL) return fail("an unsupported setup flag", refused_setup[index]);
    }
    for (size_t index = 0; index < sizeof(refused_register) / sizeof(refused_register[0]); index++)
        if (register_call(ring, refused_register[index], NULL, 0) != -EINVAL) return fail("an unsupported register opcode", refused_register[index]);
    return 1;
}

static int check_rejections(ring_t *ring) {
    return check_rejection_common(ring) && (!running_on_ocarina() || check_rejection_ocarina(ring));
}

/* ── The features, each with its own marker ───────────────────────────── */

typedef struct feature {
    const char *name;                         /* the marker is OCARINA-ABI-IO-URING-<name>-OK; the core check has none */
    int       (*check)(ring_t *ring);
} feature_t;

static int check_core(ring_t *ring) {
    return check_setup_and_probe() && check_basic_operations(ring) && check_file_operations(ring) && check_blocking_read(ring) &&
           check_poll(ring) && check_timeouts(ring) && check_overflow(ring) && check_unix_stream(ring) && check_tcp_stream(ring);
}

static const feature_t features[] = {
    { "", check_core },
    { "LINKS", check_links },
    { "DRAIN", check_drain },
    { "LINK-TIMEOUT", check_link_timeout },
    { "FIXED-FILES", check_registered_files },
    { "FIXED-BUFFERS", check_registered_buffers },
    { "PROVIDED-BUFFERS", check_provided_buffers },
    { "EVENTFD", check_eventfd },
    { "MULTISHOT", check_multishot },
    { "CANCEL", check_cancel },
    { "FORK", check_fork },
    { "EXEC", check_exec },
    { "REJECT", check_rejections },
    { "LEAK", check_leaks },
};

#define FEATURE_COUNT (sizeof(features) / sizeof(features[0]))

static void alarm_handler(int signal_number) { (void)signal_number; }

static void marker_print(const char *name, const char *verdict, const char *reason) {
    printf("OCARINA-ABI-IO-URING%s%s-%s%s%s\n", name[0] ? "-" : "", name, verdict, reason[0] ? ": " : "", reason);
    fflush(stdout);
}

/* Every feature runs on a ring of its own under an alarm, so one hang or failure does not hide the others. */
static int feature_run(const feature_t *feature) {
    ring_t ring;
    detail[0] = 0;
    alarm(FEATURE_TIMEOUT_SECONDS);
    int passed = ring_open(&ring, RING_ENTRIES, 0);
    if (passed) {
        passed = feature->check(&ring);
        ring_close(&ring);
    }
    alarm(0);
    marker_print(feature->name, passed ? "OK" : "FAIL", passed ? "" : detail);
    return passed;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], EXEC_CHILD_ARGUMENT)) return exec_child(argv[2]);
    signal(SIGPIPE, SIG_IGN);
    sigaction(SIGALRM, &(struct sigaction){ .sa_handler = alarm_handler }, NULL);
    if (readlink("/proc/self/exe", self_path, sizeof(self_path) - 1) <= 0) strncpy(self_path, argv[0], sizeof(self_path) - 1);
    struct io_uring_params parameters = { 0 };
    long probed = ring_setup(RING_ENTRIES, &parameters);
    if (probed < 0 && (errno == ENOSYS || errno == EPERM)) {
        for (size_t index = 0; index < FEATURE_COUNT; index++) marker_print(features[index].name, "SKIP", "io_uring is not available");
        return 0;
    }
    if (probed >= 0) close((int)probed);
    int passed = 1;
    for (size_t index = 0; index < FEATURE_COUNT; index++) passed = feature_run(&features[index]) && passed;
    return passed ? 0 : 1;
}
