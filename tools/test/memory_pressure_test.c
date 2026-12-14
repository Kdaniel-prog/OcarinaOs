/* Memory pressure test (glibc -static, run inside a 256 MiB OcarinaOs guest by make test step 9); see docs/memory.md. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PAGE_SIZE              4096UL
#define RESIDENT_BYTES         (32UL << 20)
#define RESIDENT_SLACK_KB      1024L
#define FILE_PATH              "/mnt/sda/pressure.bin"
#define FILE_BYTES             (512UL << 20)    /* twice the guest's RAM */
#define WINDOW_BYTES           (16UL << 20)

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

int main(void) {
    test_reclaim_keeps_resident_set();
    printf("OCARINA-PRESSURE-TEST-DONE\n");
    return 0;
}
