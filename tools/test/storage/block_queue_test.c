/* Block queue test (make test steps 30-31, docs/testing.md): guest autostart in the mode of /mnt/sda/mode, or host "generate", "verify" and "verify-power-cut" of the images. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SECTOR_BYTES          512
#define MEBIBYTE              (1024 * 1024)
#define DISK_BYTES            (64 * MEBIBYTE)
#define READ_REGION_BYTES     (32 * MEBIBYTE)            /* host pattern, read concurrently */
#define SINGLE_DISK_BYTES     (8 * MEBIBYTE)             /* read on one disk at a time */
#define WRITE_REGION_OFFSET   (32 * MEBIBYTE)            /* rewritten with the second seed, flushed, read back */
#define WRITE_REGION_BYTES    (16 * MEBIBYTE)
#define ERROR_REGION_OFFSET   (56 * MEBIBYTE)            /* blkdebug fails one read in here once (block_queue_test.sh) */
#define ERROR_REGION_BYTES    (4 * MEBIBYTE)
#define TIMEOUT_REGION_BYTES  (2 * MEBIBYTE)
#define CHUNK_BYTES           (256 * 1024)
#define HOST_SEED             1
#define GUEST_SEED            2
#define WORKERS_PER_DISK      16                         /* one 64 KiB request in flight each: the syscall layer copies in 64 KiB chunks */
#define GUEST_CPU_COUNT       4
#define IO_TIMEOUT_MILLISECONDS "2000"
#define TIMEOUT_SECONDS_MAXIMUM 25                       /* well below the 30 s default: the shortened io_timeout fired */
#define POWER_CUT_RECORDS     4000
#define POWER_CUT_BLOCK_BYTES (16 * 1024)
#define POWER_CUT_SLOTS       1000                       /* data blocks cycle through this many slots after the commit sector */
#define POWER_CUT_MAGIC       0x4F43415249434D54ULL      /* "OCARICMT" */
#define POWER_CUT_REPORT_EVERY 100

static const char *const disk_paths[] = { "/dev/sdb", "/dev/sdc", "/dev/nvme0n1" };
static const char *const disk_names[] = { "SATA-NCQ", "SATA-PLAIN", "NVME" };
#define DISK_COUNT 3

/* Byte n of the pattern is (n / 512) * 7 + n % 251 + seed; the cursor keeps n % 251, so a TCG guest checks a region without a division per byte. */
typedef struct {
    uint64_t offset;
    uint32_t remainder;
    uint8_t  seed;
} pattern_cursor_t;

static pattern_cursor_t pattern_cursor(uint64_t offset, uint8_t seed) { return (pattern_cursor_t){ offset, (uint32_t)(offset % 251), seed }; }

static uint8_t pattern_next(pattern_cursor_t *cursor) {
    uint8_t value = (uint8_t)((cursor->offset / SECTOR_BYTES) * 7 + cursor->remainder + cursor->seed);
    cursor->offset++;
    if (++cursor->remainder == 251) cursor->remainder = 0;
    return value;
}

static void pattern_fill(uint8_t *data, uint64_t offset, uint64_t length, uint8_t seed) {
    pattern_cursor_t cursor = pattern_cursor(offset, seed);
    for (uint64_t index = 0; index < length; index++) data[index] = pattern_next(&cursor);
}

static int pattern_matches(const uint8_t *data, uint64_t offset, uint64_t length, uint8_t seed) {
    pattern_cursor_t cursor = pattern_cursor(offset, seed);
    for (uint64_t index = 0; index < length; index++)
        if (data[index] != pattern_next(&cursor)) return 0;
    return 1;
}

static void report(const char *name, const char *disk, int passed) {
    if (passed) printf("OCARINA-BLOCK-%s%s%s-OK\n", name, disk ? "-" : "", disk ? disk : "");
    else printf("OCARINA-BLOCK-%s%s%s-FAIL (errno %d)\n", name, disk ? "-" : "", disk ? disk : "", errno);
    fflush(stdout);
}

static double seconds_now(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec + now.tv_nsec / 1e9;
}

static int write_text(const char *path, const char *text) {
    int descriptor = open(path, O_WRONLY);
    if (descriptor < 0) return 0;
    ssize_t written = write(descriptor, text, strlen(text));
    close(descriptor);
    return written == (ssize_t)strlen(text);
}

static long read_number(const char *path) {
    char text[32] = { 0 };
    int descriptor = open(path, O_RDONLY);
    if (descriptor < 0) return -1;
    ssize_t length = read(descriptor, text, sizeof(text) - 1);
    close(descriptor);
    return length > 0 ? strtol(text, NULL, 10) : -1;
}

/* ── Concurrent workers ─────────────────────────────────────────────── */

typedef struct {
    const char *path;
    int         cpu;
    uint64_t    offset;
    uint64_t    length;
    uint8_t     seed;
    int         writing;
    int         passed;
} worker_t;

/* Pinned to one CPU, so every NVMe queue gets work; reads verify the pattern, writes lay it down and flush. */
static void *worker_run(void *argument) {
    worker_t *worker = argument;
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    CPU_SET(worker->cpu, &cpus);
    sched_setaffinity(0, sizeof(cpus), &cpus);
    uint8_t *chunk = malloc(CHUNK_BYTES);
    int descriptor = open(worker->path, worker->writing ? O_RDWR : O_RDONLY);
    worker->passed = chunk && descriptor >= 0;
    for (uint64_t done = 0; worker->passed && done < worker->length; done += CHUNK_BYTES) {
        uint64_t offset = worker->offset + done, length = worker->length - done < CHUNK_BYTES ? worker->length - done : CHUNK_BYTES;
        if (worker->writing) {
            pattern_fill(chunk, offset, length, worker->seed);
            worker->passed = pwrite(descriptor, chunk, length, (off_t)offset) == (ssize_t)length;
        } else {
            worker->passed = pread(descriptor, chunk, length, (off_t)offset) == (ssize_t)length && pattern_matches(chunk, offset, length, worker->seed);
        }
    }
    if (worker->passed && worker->writing) worker->passed = fsync(descriptor) == 0;
    if (descriptor >= 0) close(descriptor);
    free(chunk);
    return NULL;
}

/* A byte range of every chosen disk, read and checked or written with the seed's pattern. */
typedef struct {
    uint64_t offset;
    uint64_t length;
    uint8_t  seed;
    int      writing;
} region_t;

/* One region on the chosen disks at once, split into WORKERS_PER_DISK interleaved stripes per disk; 1 when every worker passed. */
static int workers_run(uint32_t disk_mask, region_t region) {
    worker_t workers[DISK_COUNT * WORKERS_PER_DISK];
    pthread_t threads[DISK_COUNT * WORKERS_PER_DISK];
    int count = 0, passed = 1;
    uint64_t stripe = region.length / WORKERS_PER_DISK;
    for (int disk = 0; disk < DISK_COUNT; disk++) {
        if (!(disk_mask & (1u << disk))) continue;
        for (int index = 0; index < WORKERS_PER_DISK; index++, count++) {
            workers[count] = (worker_t){ disk_paths[disk], count % GUEST_CPU_COUNT, region.offset + index * stripe, stripe, region.seed, region.writing, 0 };
            if (pthread_create(&threads[count], NULL, worker_run, &workers[count]) != 0) return 0;
        }
    }
    for (int index = 0; index < count; index++) {
        pthread_join(threads[index], NULL);
        passed = passed && workers[index].passed;
    }
    return passed;
}

/* ── Guest checks ───────────────────────────────────────────────────── */

static void queue_depth_check(void) {
    long ncq = read_number("/sys/block/sdb/device/queue_depth"), plain = read_number("/sys/block/sdc/device/queue_depth");
    int passed = ncq == 32 && plain == 1 && write_text("/sys/block/sdb/device/queue_depth", "1") &&
                 read_number("/sys/block/sdb/device/queue_depth") == 1 && workers_run(1u, (region_t){ 0, 4 * MEBIBYTE, HOST_SEED, 0 }) &&
                 write_text("/sys/block/sdb/device/queue_depth", "32") && !write_text("/sys/block/sdb/device/queue_depth", "33");
    printf("queue_depth: sdb %ld, sdc %ld\n", ncq, plain);
    report("QUEUE-DEPTH", NULL, passed);
}

/* io-timeout-fail drops one command: the shortened io_timeout fires, the driver recovers and the data still arrives. */
static void timeout_check(int disk) {
    char timeout_path[64], fail_path[64];
    const char *name = disk_paths[disk] + strlen("/dev/");
    snprintf(timeout_path, sizeof(timeout_path), "/sys/block/%s/queue/io_timeout", name);
    snprintf(fail_path, sizeof(fail_path), "/sys/block/%s/io-timeout-fail", name);
    double start = seconds_now();
    int passed = write_text(timeout_path, IO_TIMEOUT_MILLISECONDS) && read_number(timeout_path) == 2000 && !write_text(timeout_path, "0") &&
                 write_text(fail_path, "1") && workers_run(1u << disk, (region_t){ 0, TIMEOUT_REGION_BYTES, HOST_SEED, 0 }) && read_number(fail_path) == 0;
    double elapsed = seconds_now() - start;
    printf("timeout %s: %.1f s\n", disk_names[disk], elapsed);
    report("TIMEOUT", disk_names[disk], passed && elapsed >= 1.5 && elapsed < TIMEOUT_SECONDS_MAXIMUM);
}

/* One phase on all three disks at once, with its throughput: the before/after figure in docs/drivers/storage.md. */
static int timed_phase(const char *name, region_t region) {
    double start = seconds_now();
    int passed = workers_run(7u, region);
    double elapsed = seconds_now() - start;
    printf("throughput %s: %.1f MiB/s on three disks\n", name, DISK_COUNT * (double)region.length / MEBIBYTE / elapsed);
    return passed;
}

/* Each disk alone first: its own read throughput, and its queue fills without the other disks' threads. */
static int single_disk_phases(void) {
    int passed = 1;
    for (int disk = 0; disk < DISK_COUNT; disk++) {
        double start = seconds_now();
        passed = workers_run(1u << disk, (region_t){ 0, SINGLE_DISK_BYTES, HOST_SEED, 0 }) && passed;
        printf("throughput read %s: %.1f MiB/s\n", disk_names[disk], (double)SINGLE_DISK_BYTES / MEBIBYTE / (seconds_now() - start));
    }
    return passed;
}

static void queue_test(void) {
    report("SINGLE-DISK-READ", NULL, single_disk_phases());
    report("READ", NULL, timed_phase("read", (region_t){ 0, READ_REGION_BYTES, HOST_SEED, 0 }));
    int written = timed_phase("write", (region_t){ WRITE_REGION_OFFSET, WRITE_REGION_BYTES, GUEST_SEED, 1 });
    report("WRITE", NULL, written && workers_run(7u, (region_t){ WRITE_REGION_OFFSET, WRITE_REGION_BYTES, GUEST_SEED, 0 }));
    report("NCQ-ERROR", NULL, workers_run(1u, (region_t){ ERROR_REGION_OFFSET, ERROR_REGION_BYTES, HOST_SEED, 0 }));
    queue_depth_check();
    for (int disk = 0; disk < DISK_COUNT; disk++) timeout_check(disk);
    printf("OCARINA-BLOCK-TEST-DONE\n");
    fflush(stdout);
}

/* ── Power cut ──────────────────────────────────────────────────────── */

typedef struct {
    uint64_t magic;
    uint64_t record;
} commit_t;

static uint64_t power_cut_block_offset(uint64_t record) { return SECTOR_BYTES * 8 + (record % POWER_CUT_SLOTS) * POWER_CUT_BLOCK_BYTES; }

/* Record n: its data block, a flush, then the commit sector naming n; the next flush orders the next data block after it. */
static void *power_cut_writer(void *argument) {
    const char *path = argument;
    const char *name = strcmp(path, "/dev/nvme0n1") == 0 ? "nvme0n1" : "sdb";
    int descriptor = open(path, O_RDWR);
    static __thread uint8_t block[POWER_CUT_BLOCK_BYTES];
    uint8_t sector[SECTOR_BYTES] = { 0 };
    for (uint64_t record = 1; descriptor >= 0 && record <= POWER_CUT_RECORDS; record++) {
        uint64_t offset = power_cut_block_offset(record);
        pattern_fill(block, offset, sizeof(block), (uint8_t)record);
        memcpy(block, &record, sizeof(record));
        commit_t commit = { POWER_CUT_MAGIC, record };
        memcpy(sector, &commit, sizeof(commit));
        if (pwrite(descriptor, block, sizeof(block), (off_t)offset) != (ssize_t)sizeof(block) || fsync(descriptor) != 0 ||
            pwrite(descriptor, sector, sizeof(sector), 0) != (ssize_t)sizeof(sector)) {
            printf("OCARINA-POWER-CUT-%s-FAIL record %llu (errno %d)\n", name, (unsigned long long)record, errno);
            break;
        }
        if (record % POWER_CUT_REPORT_EVERY == 0) {
            printf("OCARINA-POWER-CUT-COMMIT %s %llu\n", name, (unsigned long long)record);
            fflush(stdout);
        }
    }
    return NULL;
}

static void power_cut_test(void) {
    pthread_t threads[2];
    pthread_create(&threads[0], NULL, power_cut_writer, "/dev/sdb");
    pthread_create(&threads[1], NULL, power_cut_writer, "/dev/nvme0n1");
    pthread_join(threads[0], NULL);
    pthread_join(threads[1], NULL);
    printf("OCARINA-POWER-CUT-UNCUT\n");
    fflush(stdout);
}

/* ── Host side ──────────────────────────────────────────────────────── */

static int host_generate(const char *path, uint64_t bytes) {
    FILE *file = fopen(path, "wb");
    uint8_t *chunk = malloc(CHUNK_BYTES);
    if (!file || !chunk) return 1;
    for (uint64_t offset = 0; offset < bytes; offset += CHUNK_BYTES) {
        pattern_fill(chunk, offset, CHUNK_BYTES, HOST_SEED);
        if (fwrite(chunk, 1, CHUNK_BYTES, file) != CHUNK_BYTES) return 1;
    }
    free(chunk);
    return fclose(file) != 0;
}

/* The guest's second seed in the write region, the host pattern everywhere else. */
static int host_verify(const char *path, uint64_t bytes) {
    FILE *file = fopen(path, "rb");
    uint8_t *chunk = malloc(CHUNK_BYTES);
    if (!file || !chunk) return 1;
    for (uint64_t offset = 0; offset < bytes; offset += CHUNK_BYTES) {
        int written = offset >= WRITE_REGION_OFFSET && offset < WRITE_REGION_OFFSET + WRITE_REGION_BYTES;
        if (fread(chunk, 1, CHUNK_BYTES, file) != CHUNK_BYTES || !pattern_matches(chunk, offset, CHUNK_BYTES, written ? GUEST_SEED : HOST_SEED)) {
            fprintf(stderr, "%s: mismatch in the 256 KiB at byte %llu\n", path, (unsigned long long)offset);
            return 1;
        }
    }
    free(chunk);
    fclose(file);
    return 0;
}

/* Commit implies data: the record the commit sector names and the ones before it in its slot window are on the image. */
static int host_verify_power_cut(const char *path) {
    FILE *file = fopen(path, "rb");
    static uint8_t block[POWER_CUT_BLOCK_BYTES];
    commit_t commit;
    if (!file || fread(&commit, sizeof(commit), 1, file) != 1 || commit.magic != POWER_CUT_MAGIC) {
        fprintf(stderr, "%s: no commit record\n", path);
        return 1;
    }
    uint64_t first = commit.record > POWER_CUT_SLOTS ? commit.record - POWER_CUT_SLOTS + 1 : 1;
    for (uint64_t record = first; record <= commit.record; record++) {
        uint64_t offset = power_cut_block_offset(record), stored;
        if (fseek(file, (long)offset, SEEK_SET) != 0 || fread(block, 1, sizeof(block), file) != sizeof(block)) return 1;
        memcpy(&stored, block, sizeof(stored));
        if (stored < record || (stored == record && !pattern_matches(block + sizeof(stored), offset + sizeof(stored), sizeof(block) - sizeof(stored), (uint8_t)record))) {
            fprintf(stderr, "%s: commit %llu but record %llu's data is missing (slot holds %llu)\n", path,
                    (unsigned long long)commit.record, (unsigned long long)record, (unsigned long long)stored);
            return 1;
        }
    }
    printf("%s: commit record %llu, all committed data present\n", path, (unsigned long long)commit.record);
    fclose(file);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "generate") == 0) return host_generate(argv[2], strtoull(argv[3], NULL, 10));
    if (argc == 4 && strcmp(argv[1], "verify") == 0) return host_verify(argv[2], strtoull(argv[3], NULL, 10));
    if (argc == 3 && strcmp(argv[1], "verify-power-cut") == 0) return host_verify_power_cut(argv[2]);
    char mode[32] = { 0 };
    int descriptor = open("/mnt/sda/mode", O_RDONLY);
    if (descriptor >= 0 && read(descriptor, mode, sizeof(mode) - 1) < 0) mode[0] = 0;
    if (strncmp(mode, "power-cut", 9) == 0) power_cut_test();
    else queue_test();
    return 0;
}
