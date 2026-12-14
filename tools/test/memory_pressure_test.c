/* Memory pressure test (glibc -static, run inside a 256 MiB OcarinaOs guest by make test step 9); see docs/memory.md. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE_SIZE              4096UL
#define RESIDENT_BYTES         (32UL << 20)
#define RESIDENT_SLACK_KB      1024L
#define FILE_PATH              "/mnt/sda/pressure.bin"
#define FILE_BYTES             (512UL << 20)    /* twice the guest's RAM */
#define WINDOW_BYTES           (16UL << 20)
#define OVERSIZED_BYTES        (1UL << 30)      /* four times the guest's RAM */
#define RUNAWAY_LIMIT_BYTES    (2UL << 30)

static void report(const char *name, int passed, const char *detail) {
    printf("OCARINA-%s-%s%s%s\n", name, passed ? "OK" : "FAIL", passed ? "" : ": ", passed ? "" : detail);
    fflush(stdout);
}

/* A "Key:   value kB" line of a /proc file, or -1. */
static long proc_kilobytes(const char *path, const char *key) {
    char text[4096];
    int file = open(path, O_RDONLY);
    ssize_t length = file >= 0 ? read(file, text, sizeof(text) - 1) : -1;
    if (file >= 0) close(file);
    if (length <= 0) return -1;
    text[length] = '\0';
    const char *line = strstr(text, key);
    return line ? strtol(line + strlen(key), NULL, 10) : -1;
}

/* Reads a file twice the size of RAM through mmap windows; returns 0 when a window could not be mapped. */
static int read_large_file(void) {
    int file = open(FILE_PATH, O_RDONLY);
    if (file < 0) return 0;
    volatile unsigned long sum = 0;
    for (unsigned long offset = 0; offset < FILE_BYTES; offset += WINDOW_BYTES) {
        const unsigned char *window = mmap(NULL, WINDOW_BYTES, PROT_READ, MAP_PRIVATE, file, (off_t)offset);
        if (window == MAP_FAILED) { close(file); return 0; }
        for (unsigned long page = 0; page < WINDOW_BYTES; page += PAGE_SIZE) sum += window[page];
        munmap((void *)window, WINDOW_BYTES);
    }
    close(file);
    return sum == 0;
}

/* MEM-3: the page cache gives back the file's pages (inactive list) instead of the program's own memory. */
static void test_reclaim_keeps_resident_set(void) {
    char detail[128] = "";
    unsigned char *resident = mmap(NULL, RESIDENT_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (resident == MAP_FAILED) { report("RECLAIM-RESIDENT", 0, "mmap"); return; }
    memset(resident, 0x3C, RESIDENT_BYTES);
    long before = proc_kilobytes("/proc/self/status", "VmRSS:");
    int read = read_large_file();
    long after = proc_kilobytes("/proc/self/status", "VmRSS:");
    int intact = 1;
    for (unsigned long offset = 0; offset < RESIDENT_BYTES; offset += PAGE_SIZE) intact &= resident[offset] == 0x3C;
    snprintf(detail, sizeof(detail), "file read %s, VmRSS %ld kB -> %ld kB, data %s", read ? "ok" : "failed",
             before, after, intact ? "intact" : "changed");
    printf("[pressure] %s, Inactive(file) %ld kB\n", detail, proc_kilobytes("/proc/meminfo", "Inactive(file):"));
    report("RECLAIM-RESIDENT", read && intact && before > 0 && after >= before - RESIDENT_SLACK_KB, detail);
    munmap(resident, RESIDENT_BYTES);
}

static int proc_write(const char *path, const char *text) {
    int file = open(path, O_WRONLY | O_TRUNC);
    int written = file >= 0 && write(file, text, strlen(text)) == (ssize_t)strlen(text);
    if (file >= 0) close(file);
    return written;
}

static long proc_number(const char *path) {
    char text[32] = "";
    int file = open(path, O_RDONLY);
    ssize_t length = file >= 0 ? read(file, text, sizeof(text) - 1) : -1;
    if (file >= 0) close(file);
    return length > 0 ? strtol(text, NULL, 10) : -1;
}

/* 1 when an anonymous private writable mapping of length can be made (and unmaps it again). */
static int can_map(unsigned long length, int flags) {
    void *mapping = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | flags, -1, 0);
    if (mapping == MAP_FAILED) return 0;
    munmap(mapping, length);
    return 1;
}

/* vm.overcommit_memory 0 refuses one request larger than RAM, 1 allows it, 2 also counts MAP_NORESERVE. */
static int overcommit_modes_work(char *detail, size_t size) {
    int guess = !can_map(OVERSIZED_BYTES, 0) && errno == ENOMEM;
    int always = proc_write("/proc/sys/vm/overcommit_memory", "1\n") && can_map(OVERSIZED_BYTES, 0);
    int never = proc_write("/proc/sys/vm/overcommit_memory", "2\n") && !can_map(OVERSIZED_BYTES, MAP_NORESERVE);
    proc_write("/proc/sys/vm/overcommit_memory", "0\n");
    long committed = proc_kilobytes("/proc/meminfo", "Committed_AS:");
    long limit = proc_kilobytes("/proc/meminfo", "CommitLimit:");
    snprintf(detail, size, "overcommit guess %d always %d never %d, Committed_AS %ld kB, CommitLimit %ld kB",
             guess, always, never, committed, limit);
    return guess && always && never && committed > 0 && limit > 0;
}

/* The child volunteers (oom_score_adj 1000) and touches memory until the OOM killer ends it. */
static void runaway_allocate(void) {
    if (!proc_write("/proc/self/oom_score_adj", "1000\n") || proc_number("/proc/self/oom_score_adj") != 1000) _exit(2);
    if (proc_number("/proc/self/oom_score") <= 1000) _exit(3);
    for (unsigned long total = 0; total < RUNAWAY_LIMIT_BYTES; total += WINDOW_BYTES) {
        unsigned char *chunk = mmap(NULL, WINDOW_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (chunk == MAP_FAILED) _exit(4);
        for (unsigned long page = 0; page < WINDOW_BYTES; page += PAGE_SIZE) chunk[page] = 1;
    }
    _exit(5);
}

/* MEM-4: overcommit modes, the OOM killer ends a runaway allocator, and a PSI trigger reports the stall. */
static void test_out_of_memory(void) {
    char detail[256] = "", overcommit[160] = "";
    int overcommit_ok = overcommit_modes_work(overcommit, sizeof(overcommit));
    int pressure = open("/proc/pressure/memory", O_RDWR);
    int trigger = pressure >= 0 && write(pressure, "some 1 500000", 13) == 13;
    pid_t child = fork();
    if (child == 0) runaway_allocate();
    int status = 0;
    int waited = child > 0 && waitpid(child, &status, 0) == child;
    int killed = waited && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
    struct pollfd poller = { .fd = pressure, .events = POLLPRI };
    int stalled = trigger && poll(&poller, 1, 0) == 1 && (poller.revents & POLLPRI);
    if (pressure >= 0) close(pressure);
    snprintf(detail, sizeof(detail), "%s; child %s (status 0x%x), PSI trigger %s", overcommit,
             killed ? "killed by SIGKILL" : "not killed", status, stalled ? "fired" : "silent");
    printf("[pressure] %s\n", detail);
    report("ABI-OOM", overcommit_ok && killed && stalled, detail);
}

int main(void) {
    test_reclaim_keeps_resident_set();
    test_out_of_memory();
    printf("OCARINA-PRESSURE-TEST-DONE\n");
    return 0;
}
