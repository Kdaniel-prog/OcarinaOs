/* Memory pressure test (glibc -static, run inside a 256 MiB OcarinaOs guest by make test step 9); see docs/kernel/memory.md. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/swap.h>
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
#define SWAP_WORKLOAD_BYTES    (384UL << 20)    /* one and a half times the guest's RAM */
#define SWAP_DEVICE            "/dev/sdb"
#define WORDS_PER_PAGE         (PAGE_SIZE / sizeof(unsigned long))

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
    long kills_before = proc_kilobytes("/proc/vmstat", "oom_kill ");
    int pressure = open("/proc/pressure/memory", O_RDWR);
    int trigger = pressure >= 0 && write(pressure, "some 1 500000", 13) == 13;
    pid_t child = fork();
    if (child == 0) runaway_allocate();
    int status = 0;
    int waited = child > 0 && waitpid(child, &status, 0) == child;
    int killed = waited && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
    int counted = kills_before >= 0 && proc_kilobytes("/proc/vmstat", "oom_kill ") == kills_before + 1;
    struct pollfd poller = { .fd = pressure, .events = POLLPRI };
    int stalled = trigger && poll(&poller, 1, 0) == 1 && (poller.revents & POLLPRI);
    if (pressure >= 0) close(pressure);
    snprintf(detail, sizeof(detail), "%s; child %s (status 0x%x), PSI trigger %s, vmstat oom_kill %s", overcommit,
             killed ? "killed by SIGKILL" : "not killed", status, stalled ? "fired" : "silent", counted ? "counted" : "not counted");
    printf("[pressure] %s\n", detail);
    report("ABI-OOM", overcommit_ok && killed && stalled && counted, detail);
}

/* "Used" column of an area in /proc/swaps, or -1 when it is not listed. */
static long swap_used_kilobytes(const char *name) {
    char text[2048];
    int file = open("/proc/swaps", O_RDONLY);
    ssize_t length = file >= 0 ? read(file, text, sizeof(text) - 1) : -1;
    if (file >= 0) close(file);
    if (length <= 0) return -1;
    text[length] = '\0';
    char *line = strstr(text, name);
    long size = -1, used = -1;
    if (!line || sscanf(line + strlen(name), " %*s %ld %ld", &size, &used) != 2) return -1;
    return used;
}

/* Every word of a page holds its index, so swapped pages compress well (zram) and any mix-up shows. */
static void pattern_write(unsigned long *words, unsigned long first_page, unsigned long pages) {
    for (unsigned long page = first_page; page < first_page + pages; page++)
        for (unsigned long word = 0; word < WORDS_PER_PAGE; word++) words[page * WORDS_PER_PAGE + word] = page * 0x9E3779B1UL + word % 4;
}

static unsigned long pattern_errors(const unsigned long *words, unsigned long first_page, unsigned long pages) {
    unsigned long errors = 0;
    for (unsigned long page = first_page; page < first_page + pages; page++)
        for (unsigned long word = 0; word < WORDS_PER_PAGE; word++) errors += words[page * WORDS_PER_PAGE + word] != page * 0x9E3779B1UL + word % 4;
    return errors;
}

/* MEM-5: zram from boot plus a disk partition hold a workload larger than RAM; swapoff brings the disk pages back. */
static void test_swap(void) {
    char detail[256] = "";
    unsigned long pages = SWAP_WORKLOAD_BYTES / PAGE_SIZE, half = pages / 2;
    long zram_listed = swap_used_kilobytes("/dev/zram0");
    int swapped_on = swapon(SWAP_DEVICE, 0) == 0;
    unsigned long *words = mmap(NULL, SWAP_WORKLOAD_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (!swapped_on || words == MAP_FAILED) {
        snprintf(detail, sizeof(detail), "swapon %s (errno %d), zram0 listed %d, mmap %s", swapped_on ? "ok" : "failed", errno,
                 zram_listed >= 0, words == MAP_FAILED ? "failed" : "ok");
        report("SWAP", 0, detail);
        return;
    }
    pattern_write(words, 0, pages);
    long zram_used = swap_used_kilobytes("/dev/zram0"), disk_used = swap_used_kilobytes(SWAP_DEVICE);
    unsigned long errors = pattern_errors(words, 0, pages);
    munmap(words, half * PAGE_SIZE);
    int swapped_off = swapoff(SWAP_DEVICE) == 0;
    int swapoff_errno = errno;
    unsigned long errors_after = pattern_errors(words, half, pages - half);
    snprintf(detail, sizeof(detail), "zram0 used %ld kB, %s used %ld kB, %lu bad words, swapoff %s (errno %d), %lu bad words after it",
             zram_used, SWAP_DEVICE, disk_used, errors, swapped_off ? "ok" : "failed", swapped_off ? 0 : swapoff_errno, errors_after);
    printf("[pressure] %s\n", detail);
    report("SWAP", zram_listed >= 0 && zram_used > 0 && disk_used > 0 && !errors && swapped_off && !errors_after &&
                   swap_used_kilobytes(SWAP_DEVICE) < 0, detail);
    munmap(words + half * WORDS_PER_PAGE, (pages - half) * PAGE_SIZE);
}

int main(void) {
    test_reclaim_keeps_resident_set();
    test_out_of_memory();
    test_swap();
    printf("OCARINA-PRESSURE-TEST-DONE\n");
    return 0;
}
