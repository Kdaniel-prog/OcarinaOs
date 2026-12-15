/* distribution/userspace/installer/block_file.c — block device nodes through pread/pwrite and the Linux block ioctls. */
#include "block_file.h"
#include "runtime.h"
#include "system.h"

#define IOCTL_REREAD_PARTITIONS     0x125F   /* BLKRRPART */
#define IOCTL_LOGICAL_SECTOR_SIZE   0x1268   /* BLKSSZGET */
#define IOCTL_SIZE_IN_BYTES         0x80081272   /* BLKGETSIZE64 */
#define ZERO_CHUNK_BYTES            (64 * 1024)

static const uint8_t zero_chunk[ZERO_CHUNK_BYTES];

int block_file_open(block_file_t *file, const char *path) {
    int64_t descriptor = system_open(path, OPEN_READ_WRITE, 0);
    if (descriptor < 0) return -1;
    uint64_t bytes = 0;
    uint32_t sector_size = 0;
    if (system_ioctl((int)descriptor, IOCTL_SIZE_IN_BYTES, &bytes) < 0 ||
        system_ioctl((int)descriptor, IOCTL_LOGICAL_SECTOR_SIZE, &sector_size) < 0) {
        system_close((int)descriptor);
        return -1;
    }
    *file = (block_file_t){ .descriptor = (int)descriptor, .sector_size = sector_size, .byte_count = bytes };
    return 0;
}

void block_file_close(const block_file_t *file) { system_close(file->descriptor); }

static int transfer_failed(const char *what, uint64_t offset, int64_t result) {
    log_line_t line;
    log_line_begin(&line, "[installer] disk ");
    log_line_add(&line, what);
    log_line_add(&line, " at byte ");
    log_line_add_decimal(&line, offset);
    log_line_add(&line, " failed with error ");
    log_line_add_decimal(&line, (uint64_t)-result);
    log_line_emit(&line);
    return -1;
}

int block_file_read(const block_file_t *file, uint64_t offset, void *buffer, uint64_t length) {
    uint8_t *bytes = buffer;
    for (uint64_t done = 0; done < length;) {
        int64_t count = system_pread(file->descriptor, bytes + done, length - done, offset + done);
        if (count <= 0) return transfer_failed("read", offset + done, count);
        done += (uint64_t)count;
    }
    return 0;
}

int block_file_write(const block_file_t *file, uint64_t offset, const void *buffer, uint64_t length) {
    const uint8_t *bytes = buffer;
    for (uint64_t done = 0; done < length;) {
        int64_t count = system_pwrite(file->descriptor, bytes + done, length - done, offset + done);
        if (count <= 0) return transfer_failed("write", offset + done, count);
        done += (uint64_t)count;
    }
    return 0;
}

int block_file_zero(const block_file_t *file, uint64_t offset, uint64_t length) {
    for (uint64_t done = 0; done < length;) {
        uint64_t chunk = length - done < ZERO_CHUNK_BYTES ? length - done : ZERO_CHUNK_BYTES;
        if (block_file_write(file, offset + done, zero_chunk, chunk) < 0) return -1;
        done += chunk;
    }
    return 0;
}

int block_file_flush(const block_file_t *file) { return system_fsync(file->descriptor) < 0 ? -1 : 0; }

int block_file_reread_partitions(const block_file_t *file) {
    return system_ioctl(file->descriptor, IOCTL_REREAD_PARTITIONS, NULL) < 0 ? -1 : 0;
}
