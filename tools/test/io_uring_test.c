/* io_uring smoke test over raw syscalls (glibc -static, run inside OcarinaOs by make test step 6); see docs/linux-abi.md. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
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
#define DETAIL_LENGTH         160
#define UNIX_SOCKET_PATH      "/tmp/io-uring-test.sock"
#define DATA_FILE_PATH        "/tmp/io-uring-test.dat"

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

static int fail(const char *what, long value) {
    if (!detail[0]) snprintf(detail, sizeof(detail), "%s (%ld, errno %d)", what, value, errno);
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

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    ring_t ring;
    int passed = check_setup_and_probe() && ring_open(&ring, RING_ENTRIES, 0);
    if (passed) {
        passed = check_basic_operations(&ring) && check_file_operations(&ring) && check_blocking_read(&ring) &&
                 check_poll(&ring) && check_timeouts(&ring) && check_overflow(&ring) && check_unix_stream(&ring) &&
                 check_tcp_stream(&ring);
        ring_close(&ring);
    }
    printf("OCARINA-ABI-IO-URING-%s%s%s\n", passed ? "OK" : "FAIL", passed ? "" : ": ", passed ? "" : detail);
    return passed ? 0 : 1;
}
