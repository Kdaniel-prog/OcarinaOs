/* Memory leak test (glibc -static, run inside OcarinaOs by make test step 9); see docs/kernel/memory.md. */
#define _GNU_SOURCE
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "common/drm_thread_stress.h"
#include "common/ntsync_uapi.h"

#define ITERATIONS                  200
#define WARM_UP_ITERATIONS          2
#define ROUNDS                      3
#define AVAILABLE_TOLERANCE_KB      64     /* lazily grown caches: ext2 vnodes, page tables of the test itself */
#define HEAP_TOLERANCE_BYTES        4096
#define TRACKING_LIMIT_BYTES        (2L << 20)   /* 8192 connection tracking entries expire by timer, up to 120 s: bounded, not leaked */
#define SETTLE_STEP_NANOSECONDS     100000000L
#define SETTLE_STABLE_READINGS      3
#define SETTLE_MAXIMUM_STEPS        100
#define PAGE_SIZE                   4096
#define ANONYMOUS_PAGES             16
#define MEMFD_PAGES                 4
#define RESERVATION_BYTES           (1UL << 40)
#define MESSAGE_BYTES               64
#define DUMB_WIDTH                  64
#define DUMB_HEIGHT                 64
#define DUMB_BITS_PER_PIXEL         32
#define EXEC_CHILD_STATUS           3
#define TEXT_CAPACITY               4096
#define STRESS_ROUNDS               2
#define GROWN_DESCRIPTOR            1000   /* below the default soft RLIMIT_NOFILE, past the 64 slots of a new table */
#define LEAK_TEST_CGROUP            "/sys/fs/cgroup/leak-test"

typedef struct {
    long available_kilobytes;
    long heap_bytes;               /* the kernel heap without the connection tracking table */
    long tracking_bytes;
} memory_reading_t;

static char self_path[PATH_MAX];
static int failures;

static void check(int condition, const char *what) {
    if (condition) return;
    if (failures++ < 10) printf("[leak-test] operation failed: %s\n", what);
}

static size_t read_text(const char *path, char *text, size_t capacity) {
    int file = open(path, O_RDONLY | O_CLOEXEC);
    if (file < 0) return 0;
    size_t length = 0;
    ssize_t count;
    while (length + 1 < capacity && (count = read(file, text + length, capacity - 1 - length)) > 0) length += (size_t)count;
    close(file);
    text[length] = '\0';
    return length;
}

static memory_reading_t memory_read(void) {
    char text[TEXT_CAPACITY];
    memory_reading_t reading = { -1, -1, -1 };
    read_text("/proc/meminfo", text, sizeof(text));
    char *line = strstr(text, "MemAvailable:");
    if (line) reading.available_kilobytes = strtol(line + strlen("MemAvailable:"), NULL, 10);
    read_text("/proc/memory_tags", text, sizeof(text));
    line = strstr(text, "\ntotal");
    long pages;
    if (line && sscanf(line + strlen("\ntotal"), "%ld %ld", &pages, &reading.heap_bytes) != 2) reading.heap_bytes = -1;
    line = strstr(text, "\nconnection_tracking");
    if (line && sscanf(line + strlen("\nconnection_tracking"), "%ld %ld", &pages, &reading.tracking_bytes) == 2 && reading.heap_bytes >= 0)
        reading.heap_bytes -= reading.tracking_bytes;
    return reading;
}

static void sleep_step(void) {
    struct timespec pause = { 0, SETTLE_STEP_NANOSECONDS };
    nanosleep(&pause, NULL);
}

/* Other boot programs (compositor, setup) allocate while they start: wait until the counters stop moving. */
static memory_reading_t memory_read_settled(void) {
    memory_reading_t previous = memory_read();
    int stable = 0;
    for (int step = 0; step < SETTLE_MAXIMUM_STEPS && stable < SETTLE_STABLE_READINGS; step++) {
        sleep_step();
        memory_reading_t current = memory_read();
        stable = current.available_kilobytes == previous.available_kilobytes &&
                 current.heap_bytes == previous.heap_bytes ? stable + 1 : 0;
        previous = current;
    }
    return previous;
}

/* Kilobytes of memory the table may have taken since before (its slab pages), rounded up. */
static long tracking_growth_kilobytes(memory_reading_t before, memory_reading_t after) {
    long growth = after.tracking_bytes - before.tracking_bytes;
    return growth > 0 ? (growth + 1023) / 1024 + PAGE_SIZE / 1024 : 0;
}

static void *thread_body(void *argument) { return argument; }

static void exercise_processes(void) {
    pid_t child = fork();
    if (child == 0) {
        char *const arguments[] = { self_path, "exec-child", NULL };
        execve(self_path, arguments, environ);
        _exit(1);
    }
    int status = 0;
    check(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) &&
          WEXITSTATUS(status) == EXEC_CHILD_STATUS, "fork + execve + exit");
    child = fork();
    if (child == 0) _exit(0);
    check(child > 0 && waitpid(child, &status, 0) == child, "fork + exit");
    pthread_t thread;
    void *result = NULL;
    check(pthread_create(&thread, NULL, thread_body, &thread) == 0 && pthread_join(thread, &result) == 0 &&
          result == &thread, "pthread_create + join");
}

static int set_lock(int file, int command, short type, off_t start, off_t length) {
    struct flock lock = { .l_type = type, .l_whence = SEEK_SET, .l_start = start, .l_len = length };
    return fcntl(file, command, &lock);
}

/* The locks are left for close to drop, so close must free every lock record. */
static void exercise_locks(void) {
    int file = open(self_path, O_RDONLY | O_CLOEXEC);
    check(file >= 0 && set_lock(file, F_SETLK, F_RDLCK, 0, 100) == 0 && set_lock(file, F_SETLK, F_UNLCK, 40, 20) == 0 &&
          set_lock(file, F_OFD_SETLK, F_RDLCK, 200, 0) == 0 && flock(file, LOCK_SH) == 0 && close(file) == 0,
          "POSIX, OFD and flock locks + close");
}

static void exercise_descriptors(void) {
    char message[MESSAGE_BYTES] = "leak", reply[MESSAGE_BYTES];
    int ends[2];
    check(pipe2(ends, O_CLOEXEC) == 0 && write(ends[1], message, sizeof(message)) == sizeof(message) &&
          read(ends[0], reply, sizeof(reply)) == sizeof(reply) && close(ends[0]) == 0 && close(ends[1]) == 0, "pipe");
    check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) == 0 &&
          write(ends[0], message, sizeof(message)) == sizeof(message) &&
          read(ends[1], reply, sizeof(reply)) == sizeof(reply) && close(ends[0]) == 0 && close(ends[1]) == 0,
          "socketpair");
    int file = open(self_path, O_RDONLY | O_CLOEXEC);
    check(file >= 0 && read(file, reply, sizeof(reply)) == sizeof(reply) && close(file) == 0, "open + read + close");
}

/* A TCP connection on 127.0.0.1 aborted with SO_LINGER {1, 0} (no TIME_WAIT left behind), and a UDP datagram. */
static void exercise_network(void) {
    char message[MESSAGE_BYTES] = "leak", reply[MESSAGE_BYTES];
    struct sockaddr_in address = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t length = sizeof(address);
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    check(listener >= 0 && bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0 && listen(listener, 1) == 0 &&
          getsockname(listener, (struct sockaddr *)&address, &length) == 0, "TCP listen");
    int client = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    check(connect(client, (struct sockaddr *)&address, sizeof(address)) == 0, "TCP connect");
    int server = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
    struct linger abort_on_close = { 1, 0 };
    check(server >= 0 && write(client, message, sizeof(message)) == sizeof(message) &&
          read(server, reply, sizeof(reply)) == sizeof(reply) &&
          setsockopt(client, SOL_SOCKET, SO_LINGER, &abort_on_close, sizeof(abort_on_close)) == 0, "TCP transfer");
    check(close(client) == 0 && close(server) == 0 && close(listener) == 0, "TCP close");
    int datagram = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    address.sin_port = 0;
    length = sizeof(address);
    check(datagram >= 0 && bind(datagram, (struct sockaddr *)&address, sizeof(address)) == 0 &&
          getsockname(datagram, (struct sockaddr *)&address, &length) == 0 &&
          sendto(datagram, message, sizeof(message), 0, (struct sockaddr *)&address, sizeof(address)) == sizeof(message) &&
          recv(datagram, reply, sizeof(reply), 0) == sizeof(reply) && close(datagram) == 0, "UDP loopback");
}

static void exercise_mappings(void) {
    char *anonymous = mmap(NULL, ANONYMOUS_PAGES * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(anonymous != MAP_FAILED, "anonymous mmap");
    if (anonymous != MAP_FAILED) {
        for (int page = 0; page < ANONYMOUS_PAGES; page++) anonymous[page * PAGE_SIZE] = (char)page;
        check(mlock(anonymous, PAGE_SIZE) == 0 && munlock(anonymous, PAGE_SIZE) == 0, "mlock");
        check(madvise(anonymous, ANONYMOUS_PAGES * PAGE_SIZE, MADV_FREE) == 0, "MADV_FREE");
        check(munmap(anonymous, ANONYMOUS_PAGES * PAGE_SIZE) == 0, "munmap");
    }
    int file = open(self_path, O_RDONLY | O_CLOEXEC);
    char *image = file >= 0 ? mmap(NULL, PAGE_SIZE, PROT_READ, MAP_PRIVATE, file, 0) : MAP_FAILED;
    check(image != MAP_FAILED && image[1] == 'E' && munmap(image, PAGE_SIZE) == 0, "private file mmap");
    if (file >= 0) close(file);
    int memory_file = memfd_create("leak-test", MFD_CLOEXEC);
    char *shared = memory_file >= 0 && ftruncate(memory_file, MEMFD_PAGES * PAGE_SIZE) == 0
        ? mmap(NULL, MEMFD_PAGES * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, memory_file, 0) : MAP_FAILED;
    check(shared != MAP_FAILED, "memfd mmap");
    if (shared != MAP_FAILED) {
        for (int page = 0; page < MEMFD_PAGES; page++) shared[page * PAGE_SIZE] = 1;
        check(munmap(shared, MEMFD_PAGES * PAGE_SIZE) == 0, "memfd munmap");
    }
    if (memory_file >= 0) close(memory_file);
}

/* A Wine-style 1 TiB PROT_NONE reservation: pages committed inside it, discarded, moved by mremap, inherited by fork. */
static void exercise_reservation(void) {
    char *reservation = mmap(NULL, RESERVATION_BYTES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    check(reservation != MAP_FAILED, "1 TiB PROT_NONE reservation");
    if (reservation == MAP_FAILED) return;
    char *committed = reservation + RESERVATION_BYTES / 2;
    size_t length = ANONYMOUS_PAGES * PAGE_SIZE;
    check(mprotect(committed, length, PROT_READ | PROT_WRITE) == 0, "mprotect inside the reservation");
    memset(committed, 1, length);
    check(madvise(committed, PAGE_SIZE, MADV_DONTNEED) == 0 && committed[0] == 0, "MADV_DONTNEED");
    char *moved = mremap(committed, length, 2 * length, MREMAP_MAYMOVE);
    check(moved != MAP_FAILED && moved[PAGE_SIZE] == 1, "mremap move");
    pid_t child = fork();
    if (child == 0) _exit(0);
    check(child > 0 && waitpid(child, NULL, 0) == child, "fork with a 1 TiB reservation");
    if (moved != MAP_FAILED) check(munmap(moved, 2 * length) == 0, "munmap of the moved pages");
    check(munmap(reservation, RESERVATION_BYTES) == 0, "munmap of the reservation");
}

/* A process that opens the card itself is another DRM client: the parent's fake offset is EACCES for it (Linux drm_gem_mmap). */
static int foreign_mmap_refused(uint64_t offset) {
    int card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (card < 0) return 0;
    void *mapping = mmap(NULL, PAGE_SIZE, PROT_READ, MAP_SHARED, card, (off_t)offset);
    int refused = mapping == MAP_FAILED && errno == EACCES;
    close(card);
    return refused;
}

/* Dumb buffer: map through the card, export as dma-buf, map that, share it with a child, then free everything. */
static void exercise_drm(int card) {
    struct drm_mode_create_dumb create = { .width = DUMB_WIDTH, .height = DUMB_HEIGHT, .bpp = DUMB_BITS_PER_PIXEL };
    if (ioctl(card, DRM_IOCTL_MODE_CREATE_DUMB, &create) != 0) { check(0, "DRM CREATE_DUMB"); return; }
    struct drm_mode_map_dumb map = { .handle = create.handle };
    char *pixels = ioctl(card, DRM_IOCTL_MODE_MAP_DUMB, &map) == 0
        ? mmap(NULL, create.size, PROT_READ | PROT_WRITE, MAP_SHARED, card, (off_t)map.offset) : MAP_FAILED;
    check(pixels != MAP_FAILED, "DRM MAP_DUMB + mmap");
    if (pixels != MAP_FAILED) { pixels[0] = 1; munmap(pixels, create.size); }
    struct drm_prime_handle prime = { .handle = create.handle, .flags = DRM_CLOEXEC | DRM_RDWR };
    if (ioctl(card, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime) == 0) {
        char *buffer = mmap(NULL, create.size, PROT_READ | PROT_WRITE, MAP_SHARED, prime.fd, 0);
        check(buffer != MAP_FAILED, "dma-buf mmap");
        pid_t child = fork();
        if (child == 0) _exit(buffer != MAP_FAILED && buffer[0] == 1 && foreign_mmap_refused(map.offset) ? 0 : 1);
        int status = 0;
        check(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
              "dma-buf shared with a child, card offset refused to the child's own DRM file");
        if (buffer != MAP_FAILED) munmap(buffer, create.size);
        close(prime.fd);
    } else {
        check(0, "DRM PRIME_HANDLE_TO_FD");
    }
    struct drm_mode_destroy_dumb destroy = { .handle = create.handle };
    check(ioctl(card, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy) == 0, "DRM DESTROY_DUMB");
}

/* COMPAT-4 and cgroup objects: a grown descriptor table in a child, ntsync objects and a wait, a cgroup made and removed. */
static void exercise_gaming(void) {
    pid_t child = fork();
    if (child == 0) {
        int file = open(self_path, O_RDONLY | O_CLOEXEC);
        _exit(file >= 0 && dup2(file, GROWN_DESCRIPTOR) == GROWN_DESCRIPTOR ? 0 : 1);
    }
    int status = 0;
    check(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "descriptor table grown in a child");
    int device = open("/dev/ntsync", O_RDONLY | O_CLOEXEC);
    struct ntsync_sem_args semaphore_arguments = { .count = 1, .max = 1 };
    struct ntsync_event_args event_arguments = { .manual = 1 };
    int objects[2] = { device >= 0 ? ioctl(device, NTSYNC_IOC_CREATE_SEM, &semaphore_arguments) : -1,
                       device >= 0 ? ioctl(device, NTSYNC_IOC_CREATE_EVENT, &event_arguments) : -1 };
    struct ntsync_wait_args wait = { .objs = (uintptr_t)objects, .count = 2, .owner = 1 };
    check(objects[0] >= 0 && objects[1] >= 0 && ioctl(device, NTSYNC_IOC_WAIT_ANY, &wait) == 0 && wait.index == 0,
          "ntsync semaphore, event and WAIT_ANY");
    for (int index = 0; index < 2; index++) if (objects[index] >= 0) close(objects[index]);
    if (device >= 0) close(device);
    char text[TEXT_CAPACITY];
    check(mkdir(LEAK_TEST_CGROUP, 0755) == 0 && read_text(LEAK_TEST_CGROUP "/cgroup.events", text, sizeof(text)) > 0 &&
          rmdir(LEAK_TEST_CGROUP) == 0, "cgroup mkdir, read, rmdir");
}

static void exercise(int card) {
    exercise_processes();
    exercise_descriptors();
    exercise_network();
    exercise_locks();
    exercise_mappings();
    exercise_reservation();
    exercise_gaming();
    if (card >= 0) {
        exercise_drm(card);
        check(drm_thread_stress(card, STRESS_ROUNDS) == 0, "DRM thread stress");
    }
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "exec-child") == 0) return EXEC_CHILD_STATUS;
    setvbuf(stdout, NULL, _IOLBF, 0);
    ssize_t length = readlink("/proc/self/exe", self_path, sizeof(self_path) - 1);
    if (length <= 0) { printf("OCARINA-LEAK-TEST-FAIL: readlink /proc/self/exe\n"); return 1; }
    int card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    printf("[leak-test] %d iterations, DRM %s\n", ITERATIONS, card >= 0 ? "on" : "not present");
    for (int iteration = 0; iteration < WARM_UP_ITERATIONS; iteration++) exercise(card);
    for (int round = 1; round <= ROUNDS; round++) {
        memory_reading_t before = memory_read_settled();
        for (int iteration = 0; iteration < ITERATIONS; iteration++) exercise(card);
        memory_reading_t after = memory_read_settled();
        printf("[leak-test] round %d: MemAvailable %ld -> %ld kB, heap %ld -> %ld bytes\n", round,
               before.available_kilobytes, after.available_kilobytes, before.heap_bytes, after.heap_bytes);
        int readable = before.available_kilobytes >= 0 && before.heap_bytes >= 0 && before.tracking_bytes >= 0;
        if (readable && !failures && before.available_kilobytes - after.available_kilobytes <= AVAILABLE_TOLERANCE_KB + tracking_growth_kilobytes(before, after) &&
            after.heap_bytes - before.heap_bytes <= HEAP_TOLERANCE_BYTES && after.tracking_bytes <= TRACKING_LIMIT_BYTES) {
            printf("OCARINA-LEAK-TEST-OK\n");
            return 0;
        }
        if (!readable || failures) break;
    }
    char text[TEXT_CAPACITY];
    read_text("/proc/memory_tags", text, sizeof(text));
    printf("%s", text);
    printf("OCARINA-LEAK-TEST-FAIL: %s\n", failures ? "an operation failed" : "memory did not return to its baseline");
    return 1;
}
