/* Filesystem smoke test (glibc -static, autostart of make test step 12): partitions, ext4 write + journal + fill, exFAT, NTFS, FAT, 4Kn. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define LARGE_FILE_BYTES      (1024 * 1024 + 4097)
#define MANY_DIRECTORY_FILES  300
#define NEW_ENTRIES           120
#define NTFS_GAME_FILES       40
#define NTFS_LARGE_BYTES      300000
#define NTFS_PATTERN_SEED     5
#define LINE_MAXIMUM          256
#define FAT_FILLER_BYTES      (1024 * 1024)
#define DURABLE_TEXT          "OCARINA-DURABLE-AFTER-FSYNC\n"
#define FILL_FILES            300                    /* the fill volume has 16 inodes per group */
#define FILL_CHUNK_BYTES      (128 * 1024)
#define FILL_PERCENT          95
#define SPARSE_FILE_BYTES     (40ULL << 30)
#define SPARSE_STEP_BYTES     (128ULL << 20)
#define SPARSE_CHUNK_BYTES    4096
#define EXT4_1K_MAXIMUM_BYTES (4294967295ULL * 1024)  /* Linux ext4_max_size for 1 KiB blocks with huge_file */
#define SECTOR_4KN_TEXT       "OCARINA-4KN-OK\n"
#define MAPPED_FILE_BYTES     (64 * 1024)
#define UNICODE_NAME          "Caf\xc3\xa9.txt"
#define UNICODE_TEXT          "caf\xc3\xa9\n"
#define FAT_LARGE_PATH        "/mnt/vdc/large.bin"
#define FAT_LARGE_BYTES       (1ULL << 30)
#define FAT_LARGE_END         "OCARINA-FAT-END\n"
#define FAT_READ_CHUNK_BYTES  (1024 * 1024)
#define FAT_SAMPLE_BYTES      (128ULL << 20)
#define LINEAR_FACTOR         4                      /* the last sample may take this many times the first one */
#define LINEAR_SLACK_MS       1000
#define MANY_FILES_PATH       "/mnt/vdd/many"
#define MANY_FILES            100000
#define MANY_FILES_SAMPLE     10000                  /* creates timed at the start and at the end */
#define EXT4_LARGE_PATH       "/mnt/vdd/large.bin"
#define EXT4_LARGE_BYTES      (1ULL << 30)
#define EXT4_WRITE_CHUNK_BYTES (1024 * 1024)
#define EXT4_COMMIT_LIMIT     48                     /* "a few dozen" journal commits for the whole 1 GiB, plus the timed ones: */
#define EXT4_COMMIT_INTERVAL_SECONDS 5               /* the jbd2 default, one commit per interval while data is dirty */
#define JOURNAL_INFO_PATH     "/proc/fs/jbd2/vdd-8/info"

static void report(const char *name, int passed, const char *detail) {
    if (passed) printf("OCARINA-%s-OK\n", name);
    else printf("OCARINA-%s-FAIL: %s (errno %d)\n", name, detail, errno);
    fflush(stdout);
}

static int write_file(const char *path, const void *data, size_t length) {
    int descriptor = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (descriptor < 0) return 0;
    int passed = write(descriptor, data, length) == (ssize_t)length && fsync(descriptor) == 0;
    return close(descriptor) == 0 && passed;
}

/* Returns the byte count read into buffer (at most capacity), or -1. */
static ssize_t read_file(const char *path, void *buffer, size_t capacity) {
    int descriptor = open(path, O_RDONLY);
    if (descriptor < 0) return -1;
    size_t total = 0;
    ssize_t count;
    while (total < capacity && (count = read(descriptor, (char *)buffer + total, capacity - total)) > 0) total += (size_t)count;
    close(descriptor);
    return (ssize_t)total;
}

static int file_equals(const char *path, const void *expected, size_t length) {
    char *buffer = malloc(length + 1);
    if (!buffer) return 0;
    int equal = read_file(path, buffer, length + 1) == (ssize_t)length && memcmp(buffer, expected, length) == 0;
    free(buffer);
    return equal;
}

static void print_file(const char *path) {
    char line[LINE_MAXIMUM] = {0};
    if (read_file(path, line, sizeof(line) - 1) > 0) fputs(line, stdout);
    fflush(stdout);
}

static int is_directory(const char *path) {
    struct stat status;
    return stat(path, &status) == 0 && S_ISDIR(status.st_mode);
}

static void fill_pattern(unsigned char *data, size_t length, unsigned seed) {
    for (size_t index = 0; index < length; index++) data[index] = (unsigned char)((index * 31 + seed) ^ (index >> 9));
}

/* ── Partition tables ────────────────────────────────────────────────── */

static void test_partitions(void) {
    static const char *const mounts[] = { "/mnt/nvme0n1p1", "/mnt/nvme0n1p2", "/mnt/nvme0n1p3", "/mnt/nvme0n1p4",
                                          "/mnt/nvme0n1p5", "/mnt/vda1", "/mnt/vda5", "/mnt/vda6" };
    int passed = 1;
    for (size_t index = 0; index < sizeof(mounts) / sizeof(mounts[0]); index++) passed &= is_directory(mounts[index]);
    struct stat status;
    passed &= stat("/dev/nvme0n1p3", &status) == 0 && S_ISBLK(status.st_mode);
    report("PARTITIONS", passed, "a GPT or MBR partition is not mounted");
    print_file("/mnt/vda5/logical.txt");
}

/* ── ext4: data, directories, htree, rename, unlink, read-only on errors ─ */

static int test_ext4_files(const char *root) {
    char path[LINE_MAXIMUM], other[LINE_MAXIMUM];
    unsigned char *large = malloc(LARGE_FILE_BYTES);
    if (!large) return 0;
    fill_pattern(large, LARGE_FILE_BYTES, 7);
    snprintf(path, sizeof(path), "%s/large.bin", root);
    int passed = write_file(path, large, LARGE_FILE_BYTES) && file_equals(path, large, LARGE_FILE_BYTES);

    int descriptor = open(path, O_WRONLY | O_APPEND);
    passed &= descriptor >= 0 && write(descriptor, "tail", 4) == 4 && close(descriptor) == 0;
    passed &= truncate(path, 4096) == 0;
    struct stat status;
    passed &= stat(path, &status) == 0 && status.st_size == 4096 && file_equals(path, large, 4096);

    snprintf(path, sizeof(path), "%s/directory", root);
    passed &= mkdir(path, 0755) == 0 && is_directory(path);
    snprintf(path, sizeof(path), "%s/directory/note.txt", root);
    passed &= write_file(path, "note\n", 5);
    snprintf(other, sizeof(other), "%s/renamed.txt", root);
    passed &= rename(path, other) == 0 && access(path, F_OK) != 0 && file_equals(other, "note\n", 5);
    snprintf(path, sizeof(path), "%s/directory", root);
    passed &= rmdir(path) == 0 && !is_directory(path);
    passed &= unlink(other) == 0 && access(other, F_OK) != 0;
    free(large);
    return passed;
}

static int test_ext4_htree(const char *root) {
    char path[LINE_MAXIMUM];
    int passed = 1;
    for (int number = 1; number <= NEW_ENTRIES && passed; number++) {
        snprintf(path, sizeof(path), "%s/many/new-entry-with-a-longer-name-%03d.txt", root, number);
        passed &= write_file(path, path, strlen(path));
    }
    for (int number = 1; number <= MANY_DIRECTORY_FILES && passed; number += 3) {
        snprintf(path, sizeof(path), "%s/many/file-%03d.txt", root, number);
        passed &= unlink(path) == 0;
    }
    snprintf(path, sizeof(path), "%s/many/new-entry-with-a-longer-name-%03d.txt", root, NEW_ENTRIES / 2);
    passed &= file_equals(path, path, strlen(path));
    snprintf(path, sizeof(path), "%s/many/file-002.txt", root);
    passed &= file_equals(path, "entry 002\n", 10);
    snprintf(path, sizeof(path), "%s/many/file-001.txt", root);
    passed &= access(path, F_OK) != 0 && errno == ENOENT;

    snprintf(path, sizeof(path), "%s/many", root);
    DIR *directory = opendir(path);
    int entries = 0;
    for (struct dirent *entry; directory && (entry = readdir(directory));) if (entry->d_name[0] != '.') entries++;
    if (directory) closedir(directory);
    passed &= entries == MANY_DIRECTORY_FILES - (MANY_DIRECTORY_FILES + 2) / 3 + NEW_ENTRIES;
    return passed;
}

static void test_ext4(void) {
    print_file("/mnt/nvme0n1p1/replay.txt");
    report("EXT4-WRITE", test_ext4_files("/mnt/sda") && test_ext4_htree("/mnt/sda") &&
           write_file("/mnt/nvme0n1p1/after-replay.txt", "written\n", 8), "ext4 write");
    int descriptor = open("/mnt/nvme0n1p4/refused.txt", O_WRONLY | O_CREAT, 0644);
    report("EXT4-ERRORS-READ-ONLY", descriptor < 0 && errno == EROFS, "a volume with the error flag accepted a write");
    if (descriptor >= 0) close(descriptor);
}

/* ── ext4 on a fresh lazy mkfs.ext4 volume: every group's inodes and blocks, batched delete, file size limits ── */

static int create_many_files(const char *root) {
    char path[LINE_MAXIMUM];
    snprintf(path, sizeof(path), "%s/files", root);
    if (mkdir(path, 0755) != 0) return 0;
    for (int number = 1; number <= FILL_FILES; number++) {
        snprintf(path, sizeof(path), "%s/files/file-%03d.txt", root, number);
        if (!write_file(path, path, strlen(path))) return 0;
    }
    return 1;
}

/* Writes until ENOSPC; returns the bytes written, or 0 when writing stopped for another reason. */
static unsigned long long fill_volume(const char *path) {
    static unsigned char chunk[FILL_CHUNK_BYTES];
    int descriptor = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (descriptor < 0) return 0;
    fill_pattern(chunk, sizeof(chunk), 11);
    unsigned long long total = 0;
    ssize_t count;
    while ((count = write(descriptor, chunk, sizeof(chunk))) > 0) total += (unsigned long long)count;
    int full = count < 0 && errno == ENOSPC;
    int synced = fsync(descriptor) == 0;
    close(descriptor);
    return full && synced ? total : 0;
}

static void test_ext4_fill(void) {
    char text[LINE_MAXIMUM] = {0};
    unsigned long long free_bytes = read_file("/mnt/sda/sdb-free-bytes.txt", text, sizeof(text) - 1) > 0 ? strtoull(text, NULL, 10) : 0;
    int passed = free_bytes && create_many_files("/mnt/sdb");
    unsigned long long written = passed ? fill_volume("/mnt/sdb/fill.bin") : 0;
    passed &= written >= free_bytes / 100 * FILL_PERCENT;
    passed &= unlink("/mnt/sdb/fill.bin") == 0;
    unsigned char *data = malloc(LARGE_FILE_BYTES);
    passed &= data != NULL;
    if (data) {
        fill_pattern(data, LARGE_FILE_BYTES, 13);
        passed &= write_file("/mnt/sdb/after-delete.bin", data, LARGE_FILE_BYTES) &&
                  file_equals("/mnt/sdb/after-delete.bin", data, LARGE_FILE_BYTES);
        free(data);
    }
    report("EXT4-FILL", passed, "lazy groups not used, volume not filled or delete failed");
}

static void test_ext4_file_size(void) {
    static unsigned char chunk[SPARSE_CHUNK_BYTES];
    int descriptor = open("/mnt/sdb/sparse.bin", O_RDWR | O_CREAT | O_TRUNC, 0644);
    int passed = descriptor >= 0;
    passed &= pwrite(descriptor, chunk, 1, (off_t)EXT4_1K_MAXIMUM_BYTES) < 0 && errno == EFBIG;
    passed &= ftruncate(descriptor, (off_t)EXT4_1K_MAXIMUM_BYTES + 1) < 0 && errno == EFBIG;
    for (unsigned long long offset = 0; passed && offset < SPARSE_FILE_BYTES; offset += SPARSE_STEP_BYTES)
        passed &= pwrite(descriptor, chunk, sizeof(chunk), (off_t)offset) == (ssize_t)sizeof(chunk);
    struct stat status;
    passed &= ftruncate(descriptor, (off_t)SPARSE_FILE_BYTES) == 0 && fstat(descriptor, &status) == 0 &&
              (unsigned long long)status.st_size == SPARSE_FILE_BYTES;
    if (descriptor >= 0) close(descriptor);
    passed &= unlink("/mnt/sdb/sparse.bin") == 0;
    report("EXT4-FILE-SIZE", passed, "EFBIG not returned, or the sparse file could not be written or deleted");
}

static void test_4kn(void) {
    int passed = file_equals("/mnt/nvme1n1/sector4k.txt", SECTOR_4KN_TEXT, sizeof(SECTOR_4KN_TEXT) - 1) &&
                 write_file("/mnt/nvme1n1/written.txt", "written\n", 8) && file_equals("/mnt/nvme1n1/written.txt", "written\n", 8);
    report("4KN", passed, "ext4 on the 4096-byte-sector disk");
}

/* ── exFAT, NTFS, FAT ────────────────────────────────────────────────── */

static void test_exfat(void) {
    unsigned char *data = malloc(LARGE_FILE_BYTES);
    if (!data) return;
    fill_pattern(data, LARGE_FILE_BYTES, 3);
    int passed = mkdir("/mnt/nvme0n1p2/Saved Games", 0755) == 0 &&
                 write_file("/mnt/nvme0n1p2/Saved Games/slot one.sav", data, LARGE_FILE_BYTES) &&
                 file_equals("/mnt/nvme0n1p2/Saved Games/slot one.sav", data, LARGE_FILE_BYTES) &&
                 rename("/mnt/nvme0n1p2/Saved Games/slot one.sav", "/mnt/nvme0n1p2/Saved Games/SLOT-1.sav") == 0 &&
                 file_equals("/mnt/nvme0n1p2/saved games/slot-1.SAV", data, LARGE_FILE_BYTES) &&
                 write_file("/mnt/nvme0n1p2/small.txt", "small\n", 6) && unlink("/mnt/nvme0n1p2/small.txt") == 0;
    report("EXFAT-WRITE", passed, "exFAT write and read back");
    free(data);
}

static void test_ntfs(void) {
    print_file("/mnt/nvme0n1p3/hello.txt");
    int game_files = 0;
    DIR *directory = opendir("/mnt/nvme0n1p3");
    for (struct dirent *entry; directory && (entry = readdir(directory));)
        if (strncmp(entry->d_name, "game-file-", 10) == 0) game_files++;
    if (directory) closedir(directory);
    int refused = open("/mnt/nvme0n1p3/new.txt", O_WRONLY | O_CREAT, 0644) < 0 && errno == EROFS;
    report("NTFS-DIRECTORY", game_files == NTFS_GAME_FILES && refused, "NTFS index listing or read-only check");
    unsigned char *expected = malloc(NTFS_LARGE_BYTES);
    if (!expected) return;
    fill_pattern(expected, NTFS_LARGE_BYTES, NTFS_PATTERN_SEED);
    report("NTFS-LARGE-FILE", file_equals("/mnt/nvme0n1p3/large.bin", expected, NTFS_LARGE_BYTES), "non-resident data");
    free(expected);
}

/* read() into a not-yet-faulted mapping of another file on the same exFAT volume: the fault re-enters the filesystem. */
static void test_exfat_read_into_mapping(void) {
    static const char *const mapped_path = "/mnt/nvme0n1p2/mapped.bin";
    unsigned char *expected = malloc(MAPPED_FILE_BYTES);
    int passed = expected != NULL && read_file("/mnt/nvme0n1p2/Saved Games/SLOT-1.sav", expected, MAPPED_FILE_BYTES) == MAPPED_FILE_BYTES;
    int descriptor = open(mapped_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    passed &= descriptor >= 0 && ftruncate(descriptor, MAPPED_FILE_BYTES) == 0;
    unsigned char *mapping = passed ? mmap(NULL, MAPPED_FILE_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE, descriptor, 0) : MAP_FAILED;
    passed &= mapping != MAP_FAILED;
    int source = open("/mnt/nvme0n1p2/Saved Games/SLOT-1.sav", O_RDONLY);
    passed &= source >= 0 && mapping != MAP_FAILED && read(source, mapping, MAPPED_FILE_BYTES) == MAPPED_FILE_BYTES &&
              memcmp(mapping, expected, MAPPED_FILE_BYTES) == 0;
    if (source >= 0) close(source);
    if (mapping != MAP_FAILED) munmap(mapping, MAPPED_FILE_BYTES);
    if (descriptor >= 0) close(descriptor);
    passed &= unlink(mapped_path) == 0;
    free(expected);
    report("EXFAT-MMAP-READ", passed, "read() into a mapping of a file on the same exFAT volume");
}

/* A UTF-8 name is stored as UTF-16 long-name entries: found again by name, listed once, and refused a second time. */
static void test_fat_unicode_name(void) {
    int passed = write_file("/mnt/vda1/" UNICODE_NAME, UNICODE_TEXT, sizeof(UNICODE_TEXT) - 1) &&
                 file_equals("/mnt/vda1/" UNICODE_NAME, UNICODE_TEXT, sizeof(UNICODE_TEXT) - 1);
    int duplicate = open("/mnt/vda1/" UNICODE_NAME, O_WRONLY | O_CREAT | O_EXCL, 0644);
    passed &= duplicate < 0 && errno == EEXIST;
    if (duplicate >= 0) close(duplicate);
    int listed = 0;
    DIR *directory = opendir("/mnt/vda1");
    for (struct dirent *entry; directory && (entry = readdir(directory));) if (strcmp(entry->d_name, UNICODE_NAME) == 0) listed++;
    if (directory) closedir(directory);
    report("FAT-UNICODE-NAME", passed && listed == 1, "a non-ASCII long name did not round-trip");
}

static void test_fat_rename(void) {
    int passed = write_file("/mnt/vda1/save.tmp", "version 2\n", 10) && write_file("/mnt/vda1/save.dat", "version 1\n", 10) &&
                 rename("/mnt/vda1/save.tmp", "/mnt/vda1/save.dat") == 0 && file_equals("/mnt/vda1/save.dat", "version 2\n", 10) &&
                 access("/mnt/vda1/save.tmp", F_OK) != 0;
    int descriptor = open("/mnt/vda1/save.dat", O_RDONLY);
    passed &= descriptor >= 0 && unlink("/mnt/vda1/save.dat") == 0;
    unsigned char *filler = malloc(FAT_FILLER_BYTES);
    passed &= filler != NULL;
    if (filler) {
        fill_pattern(filler, FAT_FILLER_BYTES, 9);
        passed &= write_file("/mnt/vda1/filler.bin", filler, FAT_FILLER_BYTES);
        free(filler);
    }
    char buffer[16] = {0};
    passed &= descriptor >= 0 && pread(descriptor, buffer, 10, 0) == 10 && memcmp(buffer, "version 2\n", 10) == 0;
    if (descriptor >= 0) close(descriptor);
    report("FAT-RENAME-UNLINK", passed, "FAT rename or unlink while open");
}

/* ── Corrupted volumes (FS-1): rejected or read-only, never a hang ───── */

/* Like Linux's may_create, mkdir looks the new name up first, which a corrupted directory fails with EIO. */
static int refuses_writes(const char *path) {
    return mkdir(path, 0755) < 0 && (errno == EROFS || errno == EIO);
}

/* Reads until the end; returns 1 when the last read failed with EIO. */
static int read_ends_with_io_error(const char *path) {
    int descriptor = open(path, O_RDONLY);
    if (descriptor < 0) return errno == EIO;
    static char buffer[65536];
    ssize_t count;
    while ((count = read(descriptor, buffer, sizeof(buffer))) > 0) {}
    int io_error = count < 0 && errno == EIO;
    close(descriptor);
    return io_error;
}

static void test_corrupted_volumes(void) {
    int passed = !is_directory("/mnt/vdb1");
    passed &= read_ends_with_io_error("/mnt/vdb2/cyclic.txt") && refuses_writes("/mnt/vdb2/new");
    passed &= file_equals("/mnt/vdb3/backup.txt", "OCARINA-BACKUP-SUPERBLOCK-OK\n", 29) && refuses_writes("/mnt/vdb3/new");
    passed &= read_ends_with_io_error("/mnt/vdb4/file.txt") && refuses_writes("/mnt/vdb4/new");
    passed &= refuses_writes("/mnt/nvme0n1p5/new");
    report("CORRUPTED-VOLUMES", passed, "a corrupted volume was mounted writable or a read did not fail with EIO");
}

/* On the host, "--write-pattern <file>" writes the NTFS test file that the guest later compares. */
static int write_ntfs_pattern(const char *path) {
    unsigned char *data = malloc(NTFS_LARGE_BYTES);
    if (!data) return 1;
    fill_pattern(data, NTFS_LARGE_BYTES, NTFS_PATTERN_SEED);
    FILE *file = fopen(path, "wb");
    int failed = !file || fwrite(data, 1, NTFS_LARGE_BYTES, file) != NTFS_LARGE_BYTES;
    if (file) fclose(file);
    free(data);
    return failed;
}

static long long monotonic_milliseconds(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/* Reads a 1 GiB FAT32 file: the last 128 MiB may not take much longer than the first, so no read walks the chain from its start. */
static void test_fat_large_read(void) {
    static unsigned char buffer[FAT_READ_CHUNK_BYTES];
    int descriptor = open(FAT_LARGE_PATH, O_RDONLY);
    unsigned long long total = 0;
    long long started = monotonic_milliseconds(), first_sample_ms = -1, last_sample_start = -1;
    ssize_t count = descriptor >= 0 ? 1 : -1;
    while (count > 0 && (count = read(descriptor, buffer, sizeof(buffer))) > 0) {
        total += (unsigned long long)count;
        if (first_sample_ms < 0 && total >= FAT_SAMPLE_BYTES) first_sample_ms = monotonic_milliseconds() - started;
        if (last_sample_start < 0 && total >= FAT_LARGE_BYTES - FAT_SAMPLE_BYTES) last_sample_start = monotonic_milliseconds();
    }
    long long last_sample_ms = last_sample_start < 0 ? -1 : monotonic_milliseconds() - last_sample_start;
    char tail[sizeof(FAT_LARGE_END) - 1];
    int passed = count == 0 && total == FAT_LARGE_BYTES && first_sample_ms >= 0 && last_sample_ms >= 0 &&
                 pread(descriptor, tail, sizeof(tail), (off_t)(FAT_LARGE_BYTES - sizeof(tail))) == (ssize_t)sizeof(tail) &&
                 memcmp(tail, FAT_LARGE_END, sizeof(tail)) == 0;
    if (descriptor >= 0) close(descriptor);
    printf("[filesystem-test] FAT 1 GiB read: first 128 MiB %lld ms, last 128 MiB %lld ms\n", first_sample_ms, last_sample_ms);
    passed &= last_sample_ms <= first_sample_ms * LINEAR_FACTOR + LINEAR_SLACK_MS;
    report("FAT-LARGE-READ", passed, "the 1 GiB file was not read back, or its end read much slower than its start");
}

/* ── ext4 speed: a 100000-entry htree directory and the commits of a 1 GiB write ── */

static void test_ext4_many_files(void) {
    char path[LINE_MAXIMUM];
    int passed = mkdir(MANY_FILES_PATH, 0755) == 0;
    long long sample_start = monotonic_milliseconds(), first_sample_ms = -1;
    for (int number = 0; number < MANY_FILES && passed; number++) {
        if (number == MANY_FILES - MANY_FILES_SAMPLE) sample_start = monotonic_milliseconds();
        snprintf(path, sizeof(path), MANY_FILES_PATH "/file-%06d", number);
        int descriptor = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
        passed = descriptor >= 0 && close(descriptor) == 0;
        if (number + 1 == MANY_FILES_SAMPLE) first_sample_ms = monotonic_milliseconds() - sample_start;
    }
    if (!passed) {
        report("EXT4-MANY-FILES", 0, "mkdir, create or close failed");
        return;
    }
    long long last_sample_ms = monotonic_milliseconds() - sample_start;
    snprintf(path, sizeof(path), MANY_FILES_PATH "/file-%06d", MANY_FILES / 2);
    if (access(path, F_OK)) {
        report("EXT4-MANY-FILES", 0, "existing file missing in htree");
        return;
    }
    snprintf(path, sizeof(path), MANY_FILES_PATH "/file-%06d", MANY_FILES);
    passed = access(path, F_OK) != 0 && errno == ENOENT;
    if (passed) errno = 0;
    printf("[filesystem-test] ext4 100000 files: first 10000 %lld ms, last 10000 %lld ms\n", first_sample_ms, last_sample_ms);
    passed &= first_sample_ms >= 0 && last_sample_ms <= first_sample_ms * LINEAR_FACTOR + LINEAR_SLACK_MS;
    report("EXT4-MANY-FILES", passed, "creating 100000 files in one directory failed or slowed down as it grew");
}

static long journal_commits(void) {
    char text[LINE_MAXIMUM] = {0};
    return read_file(JOURNAL_INFO_PATH, text, sizeof(text) - 1) > 0 ? strtol(text, NULL, 10) : -1;
}

static void test_ext4_large_write(void) {
    static unsigned char chunk[EXT4_WRITE_CHUNK_BYTES], tail[EXT4_WRITE_CHUNK_BYTES];
    long before = journal_commits();
    long long started = monotonic_milliseconds();
    int descriptor = open(EXT4_LARGE_PATH, O_RDWR | O_CREAT | O_TRUNC, 0644);
    unsigned long long total = 0;
    if (descriptor < 0) {
        report("EXT4-LARGE-WRITE", 0, "open large.bin failed");
        return;
    }
    fill_pattern(chunk, sizeof(chunk), 17);
    int write_errno = 0;
    while (total < EXT4_LARGE_BYTES) {
        size_t length = EXT4_LARGE_BYTES - total < sizeof(chunk) ? EXT4_LARGE_BYTES - total : sizeof(chunk);
        ssize_t written = write(descriptor, chunk, length);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            write_errno = written < 0 ? errno : EIO;
            break;
        }
        total += (size_t)written;
    }
    int passed = descriptor >= 0 && total == EXT4_LARGE_BYTES && fsync(descriptor) == 0 &&
                 pread(descriptor, tail, sizeof(tail), (off_t)(EXT4_LARGE_BYTES - sizeof(tail))) == (ssize_t)sizeof(tail) &&
                 memcmp(tail, chunk, sizeof(tail)) == 0;
    if (descriptor >= 0) close(descriptor);
    long after = journal_commits();
    long commits = after - before;
    long timed_commits = (long)((monotonic_milliseconds() - started) / 1000 / EXT4_COMMIT_INTERVAL_SECONDS);
    printf("[filesystem-test] ext4 1 GiB write: %llu bytes, %ld journal commits, %ld allowed for the time it took, errno of the write loop %d\n", total, commits, timed_commits, write_errno);
    passed &= before >= 0 && after >= before && commits <= EXT4_COMMIT_LIMIT + timed_commits;
    if (write_errno) errno = write_errno;
    report("EXT4-LARGE-WRITE", passed, "the 1 GiB file was not written back, or it took more than a few dozen journal commits");
}

/* Runs one test and logs its duration, so speed regressions show up in the step-12 log. */
static void timed(const char *name, void (*test)(void)) {
    long long started = monotonic_milliseconds();
    test();
    printf("[filesystem-test] %s took %lld ms\n", name, monotonic_milliseconds() - started);
    fflush(stdout);
}

int main(int argument_count, char **arguments) {
    if (argument_count == 3 && strcmp(arguments[1], "--write-pattern") == 0) return write_ntfs_pattern(arguments[2]);
#ifdef EXT4_STRESS_ONLY
    test_ext4_many_files();
    test_ext4_large_write();
    sync();
    puts("OCARINA-FILESYSTEM-TEST-DONE");
    fflush(stdout);
    return 0;
#endif
    static const struct { const char *name; void (*test)(void); } tests[] = {
        { "partitions", test_partitions }, { "ext4", test_ext4 }, { "ext4 fill", test_ext4_fill },
        { "ext4 file size", test_ext4_file_size }, { "4Kn", test_4kn }, { "exFAT", test_exfat },
        { "exFAT mapping", test_exfat_read_into_mapping }, { "NTFS", test_ntfs }, { "FAT rename", test_fat_rename },
        { "FAT Unicode name", test_fat_unicode_name }, { "FAT 1 GiB read", test_fat_large_read },
        { "ext4 100000 files", test_ext4_many_files }, { "ext4 1 GiB write", test_ext4_large_write },
        { "corrupted volumes", test_corrupted_volumes },
    };
    for (size_t index = 0; index < sizeof(tests) / sizeof(tests[0]); index++) timed(tests[index].name, tests[index].test);
    sync();
    /* Only fsync protects this file: make test kills QEMU right after DONE and finds it on the host. */
    write_file("/mnt/vda1/durable.txt", DURABLE_TEXT, sizeof(DURABLE_TEXT) - 1);
    printf("OCARINA-FILESYSTEM-TEST-DONE\n");
    fflush(stdout);
    return 0;
}
