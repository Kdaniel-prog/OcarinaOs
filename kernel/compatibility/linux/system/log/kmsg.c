/* kernel/compatibility/linux/system/log/kmsg.c — /dev/kmsg and syslog(2) over the kernel log ring (see docs/kernel/logging.md). */
#include "kmsg.h"
#include "compatibility/linux/process/task.h"
#include "core/log/log.h"
#include "lib/locks/sleep_lock.h"
#include "lib/text/format.h"
#include "mm/heap/heap.h"
#include "mm/virtual/user_memory.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"

#define KMSG_DEVICE_MAJOR       1
#define KMSG_DEVICE_MINOR       11
#define FORMATTED_RECORD_SIZE   (LOG_TEXT_MAXIMUM + 64)   /* prefix, text and newline */
#define NANOSECONDS_PER_MICROSECOND 1000
#define MICROSECONDS_PER_SECOND 1000000
#define DEFAULT_MESSAGE_LEVEL   LOG_WARNING               /* Linux default_message_loglevel */
#define MINIMUM_CONSOLE_LEVEL   1                         /* Linux minimum_console_loglevel */

/* syslog(2) actions (man 2 syslog) */
#define SYSLOG_ACTION_CLOSE          0
#define SYSLOG_ACTION_OPEN           1
#define SYSLOG_ACTION_READ           2
#define SYSLOG_ACTION_READ_ALL       3
#define SYSLOG_ACTION_READ_CLEAR     4
#define SYSLOG_ACTION_CLEAR          5
#define SYSLOG_ACTION_CONSOLE_OFF    6
#define SYSLOG_ACTION_CONSOLE_ON     7
#define SYSLOG_ACTION_CONSOLE_LEVEL  8
#define SYSLOG_ACTION_SIZE_UNREAD    9
#define SYSLOG_ACTION_SIZE_BUFFER    10

static log_reader_t syslog_reader;   /* action 2 consumes from here */
static log_reader_t clear_reader;    /* actions 3 and 4 start here; action 5 moves it to the end */
static uint32_t     saved_console_level = LOG_CONSOLE_ALL;

/* "<6>[    1.234567] text\n", the syslog(2) line. */
static uint64_t format_syslog_line(const log_record_t *record, const char *text, char *line) {
    uint64_t microseconds = record->timestamp / NANOSECONDS_PER_MICROSECOND;
    uint64_t length = format_text(line, FORMATTED_RECORD_SIZE, "<%u>[%5lu.%06lu] ",
                                  (uint32_t)record->facility << LOG_FACILITY_SHIFT | record->level,
                                  microseconds / MICROSECONDS_PER_SECOND, microseconds % MICROSECONDS_PER_SECOND);
    for (uint64_t index = 0; index < record->text_length && length + 1 < FORMATTED_RECORD_SIZE; index++)
        line[length++] = text[index];
    line[length++] = '\n';
    return length;
}

/* "6,42,1234567,-;text\n", the /dev/kmsg record; unprintable bytes become \xNN as in Linux. */
static uint64_t format_kmsg_record(const log_record_t *record, const char *text, char *line) {
    uint64_t length = format_text(line, FORMATTED_RECORD_SIZE, "%u,%lu,%lu,-;",
                                  (uint32_t)record->facility << LOG_FACILITY_SHIFT | record->level,
                                  record->sequence, record->timestamp / NANOSECONDS_PER_MICROSECOND);
    for (uint64_t index = 0; index < record->text_length && length + 5 < FORMATTED_RECORD_SIZE; index++) {
        uint8_t byte = (uint8_t)text[index];
        if (byte >= ' ' && byte < 0x7F && byte != '\\') line[length++] = (char)byte;
        else length += format_text(line + length, 5, "\\x%02x", byte);
    }
    line[length++] = '\n';
    return length;
}

/* ── /dev/kmsg: one record per read, each open file has its own position ── */

static int64_t kmsg_read(open_file_t *file, void *buffer, uint64_t length) {
    log_reader_t *reader = file->private_data;
    while (!log_reader_pending(reader, 0)) {
        int result = file_wait_ready(file, POLLIN);
        if (result) return result;
    }
    static char text[LOG_TEXT_MAXIMUM];
    char line[FORMATTED_RECORD_SIZE];
    log_record_t record;
    if (log_read(reader, &record, text) == LOG_READ_LOST) return -EPIPE;   /* overwritten: the reader moved to the oldest */
    uint64_t line_length = format_kmsg_record(&record, text, line);
    if (line_length > length) return -EINVAL;
    memory_copy(buffer, line, line_length);
    return (int64_t)line_length;
}

/* "<N>text": priority N (facility user unless N names one), else the default level, as Linux devkmsg_write. */
static int64_t kmsg_write(open_file_t *file, const void *buffer, uint64_t length) {
    (void)file;
    const char *text = buffer;
    uint32_t level = DEFAULT_MESSAGE_LEVEL, facility = LOG_FACILITY_USER;
    uint64_t start = 0;
    if (length > 2 && text[0] == '<') {
        uint32_t value = 0;
        uint64_t index = 1;
        while (index < length && text[index] >= '0' && text[index] <= '9') value = value * 10 + (uint32_t)(text[index++] - '0');
        if (index > 1 && index < length && text[index] == '>') {
            level = value & LOG_LEVEL_MASK;
            if (value >> LOG_FACILITY_SHIFT) facility = value >> LOG_FACILITY_SHIFT;
            start = index + 1;
        }
    }
    log_store(facility << LOG_FACILITY_SHIFT | level, text + start, length - start);
    return (int64_t)length;
}

static int kmsg_poll(open_file_t *file, poll_table_t *table) {
    log_reader_t *reader = file->private_data;
    poll_wait(table, &log_wait_queue);
    return POLLOUT | (log_reader_pending(reader, table != NULL) ? POLLIN : 0);
}

static void kmsg_release(open_file_t *file) {
    kfree(file->private_data);
    vnode_file_release(file);
}

static const file_operations_t kmsg_file_operations = {
    .read = kmsg_read, .write = kmsg_write, .poll = kmsg_poll, .release = kmsg_release,
};

static int kmsg_open(vnode_t *vnode, open_file_t *file) {
    (void)vnode;
    log_reader_t *reader = kmalloc(sizeof(log_reader_t));
    if (!reader) return -ENOMEM;
    log_reader_start(reader);
    file->operations = &kmsg_file_operations;
    file->private_data = reader;
    return 0;
}

static vnode_ops_t kmsg_node_operations = { .open = kmsg_open };

void kmsg_device_create(vnode_t *device_directory) {
    vnode_t *node = ramfs_create_node(device_directory, "kmsg", VFS_TYPE_CHR, &kmsg_node_operations, NULL);
    if (node) node->represented_device = vfs_device_encode(KMSG_DEVICE_MAJOR, KMSG_DEVICE_MINOR);
}

/* ── syslog(2) ───────────────────────────────────────────────────────── */

/* The syslog and clear readers and the line buffers; ranks before the address-space lock, since lines are copied out under it. */
static sleep_lock_t syslog_lock = SLEEP_LOCK_INITIALIZER;

/* Bytes the syslog lines from reader to the newest record take. */
static uint64_t syslog_bytes_after(log_reader_t reader) {
    static char text[LOG_TEXT_MAXIMUM];
    char line[FORMATTED_RECORD_SIZE];
    log_record_t record;
    uint64_t total = 0;
    int result;
    while ((result = log_read(&reader, &record, text)) != LOG_READ_NONE)
        if (result == LOG_READ_DONE) total += format_syslog_line(&record, text, line);
    return total;
}

/* Copies whole lines from reader while they fit in capacity; returns the bytes copied or -EFAULT. */
static int64_t syslog_copy_lines(log_reader_t *reader, uint64_t destination, uint64_t capacity) {
    static char text[LOG_TEXT_MAXIMUM];
    char line[FORMATTED_RECORD_SIZE];
    log_record_t record;
    uint64_t copied = 0;
    for (;;) {
        log_reader_t before = *reader;
        int result = log_read(reader, &record, text);
        if (result == LOG_READ_NONE) break;
        if (result == LOG_READ_LOST) continue;
        uint64_t line_length = format_syslog_line(&record, text, line);
        if (copied + line_length > capacity) { *reader = before; break; }
        if (copy_to_user(destination + copied, line, line_length) < 0) return -EFAULT;
        copied += line_length;
    }
    return (int64_t)copied;
}

/* The newest lines that fit, from the clear position on (Linux syslog_print_all). */
static int64_t syslog_read_all(uint64_t destination, uint64_t capacity, int clear) {
    log_reader_t reader = clear_reader;
    uint64_t total = syslog_bytes_after(reader);
    static char text[LOG_TEXT_MAXIMUM];
    char line[FORMATTED_RECORD_SIZE];
    log_record_t record;
    while (total > capacity) {
        int result = log_read(&reader, &record, text);
        if (result == LOG_READ_NONE) break;
        if (result == LOG_READ_DONE) total -= format_syslog_line(&record, text, line);
    }
    int64_t copied = syslog_copy_lines(&reader, destination, capacity);
    if (clear && copied >= 0) clear_reader = reader;
    return copied;
}

static int syslog_pending(void *unused) {
    (void)unused;
    return log_reader_pending(&syslog_reader, 1);
}

static int64_t syslog_read(uint64_t destination, uint64_t capacity) {
    for (;;) {
        sleep_lock_acquire(&syslog_lock);
        int64_t copied = syslog_pending(NULL) ? syslog_copy_lines(&syslog_reader, destination, capacity) : -EAGAIN;
        sleep_lock_release(&syslog_lock);
        if (copied != -EAGAIN) return copied;
        if (linux_wait_queue_sleep_unless(&log_wait_queue, 0, syslog_pending, NULL) == WAIT_INTERRUPTED) return -ERESTARTSYS;
    }
}

/* Every action but the blocking read, under the syslog lock. */
static int64_t syslog_action(uint64_t action, uint64_t buffer, int64_t capacity) {
    switch (action) {
    case SYSLOG_ACTION_CLOSE:
    case SYSLOG_ACTION_OPEN:         return 0;
    case SYSLOG_ACTION_READ_ALL:     return syslog_read_all(buffer, (uint64_t)capacity, 0);
    case SYSLOG_ACTION_READ_CLEAR:   return syslog_read_all(buffer, (uint64_t)capacity, 1);
    case SYSLOG_ACTION_CLEAR:        log_reader_end(&clear_reader); return 0;
    case SYSLOG_ACTION_CONSOLE_OFF:
        saved_console_level = log_console_level();
        log_set_console_level(MINIMUM_CONSOLE_LEVEL);
        return 0;
    case SYSLOG_ACTION_CONSOLE_ON:   log_set_console_level(saved_console_level); return 0;
    case SYSLOG_ACTION_CONSOLE_LEVEL:
        if (capacity < 1 || capacity > LOG_CONSOLE_ALL) return -EINVAL;
        log_set_console_level((uint32_t)capacity);
        return 0;
    case SYSLOG_ACTION_SIZE_UNREAD:  return (int64_t)syslog_bytes_after(syslog_reader);
    case SYSLOG_ACTION_SIZE_BUFFER:  return LOG_BUFFER_SIZE;
    default:                         return -EINVAL;
    }
}

static int64_t sys_syslog(uint64_t action, uint64_t buffer, uint64_t length) {
    int64_t capacity = (int64_t)(int32_t)length;
    int reads = action == SYSLOG_ACTION_READ || action == SYSLOG_ACTION_READ_ALL || action == SYSLOG_ACTION_READ_CLEAR;
    if (reads && (capacity < 0 || (capacity && !user_range_valid(buffer, (uint64_t)capacity)))) return -EINVAL;
    if (action == SYSLOG_ACTION_READ) return capacity ? syslog_read(buffer, (uint64_t)capacity) : 0;
    sleep_lock_acquire(&syslog_lock);
    int64_t result = syslog_action(action, buffer, capacity);
    sleep_lock_release(&syslog_lock);
    return result;
}

void linux_register_log_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 103, sys_syslog);
}
