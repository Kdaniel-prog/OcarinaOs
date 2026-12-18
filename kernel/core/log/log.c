/* kernel/core/log/log.c — the kernel log ring, per-CPU line assembly and the console sinks (see docs/kernel/logging.md). */
#include "log.h"
#include "console.h"
#include "core/kernel_services.h"
#include "lib/text/format.h"
#include "hal/cpu/smp/per_cpu.h"
#include "hal/cpu/spinlock.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "compatibility/linux/linux_uapi.h"
#include "compatibility/linux/process/wait.h"
#include <stdarg.h>

#define LOG_RECORD_ALIGNMENT 8
#define LOG_LINE_SIZE        256            /* per-CPU assembly buffer of serial_puts lines */
#define DUMP_PREFIX_SIZE     48             /* "[seconds.microseconds] " and the newline */
#define NANOSECONDS_PER_MICROSECOND 1000
#define MICROSECONDS_PER_SECOND     1000000

typedef struct {
    char     text[LOG_LINE_SIZE];
    uint16_t length;
    uint8_t  priority;
} line_buffer_t;

linux_wait_queue_t log_wait_queue;

static uint8_t       ring[LOG_BUFFER_SIZE] __attribute__((aligned(LOG_RECORD_ALIGNMENT)));
static spinlock_t    log_lock = SPINLOCK_INITIALIZER;
static uint64_t      first_sequence, first_offset;   /* oldest record */
static uint64_t      next_sequence, next_offset;     /* where the next record goes */
static log_reader_t  console_reader, screen_reader;
static uint32_t      console_level = LOG_CONSOLE_ALL;
static volatile int  readers_waiting;
static volatile int  screen_enabled;
static line_buffer_t line_buffers[SMP_MAXIMUM_CPUS];

static log_record_t *record_at(uint64_t offset) { return (log_record_t *)&ring[offset]; }

/* The wrap marker and the exact end of the ring both continue at offset 0. */
static uint64_t normalize(uint64_t offset) {
    if (offset >= LOG_BUFFER_SIZE || record_at(offset)->record_size == 0) return 0;
    return offset;
}

static int ring_empty(void) { return first_sequence == next_sequence; }

static void drop_oldest(void) {
    first_offset = normalize(first_offset) + record_at(normalize(first_offset))->record_size;
    first_sequence++;
    if (!ring_empty()) first_offset = normalize(first_offset);
}

/* Frees room for size bytes by dropping the oldest records; returns the offset to write at. */
static uint64_t reserve(uint64_t size) {
    for (;;) {
        if (ring_empty()) first_offset = next_offset;
        if (!ring_empty() && next_offset <= first_offset) {
            if (next_offset + size <= first_offset && next_offset != first_offset) return next_offset;
            drop_oldest();
            continue;
        }
        if (next_offset + size <= LOG_BUFFER_SIZE) return next_offset;
        if (ring_empty() || size <= first_offset) {
            if (next_offset < LOG_BUFFER_SIZE) record_at(next_offset)->record_size = 0;
            if (ring_empty()) first_offset = 0;
            next_offset = 0;
            return 0;
        }
        drop_oldest();
    }
}

static uint32_t current_cpu(void) {
    per_cpu_t *cpu = per_cpu_from_msr();
    return cpu ? cpu->index : 0;
}

static void store_locked(uint32_t priority, const char *text, uint64_t length) {
    if (length && text[length - 1] == '\n') length--;
    if (length > LOG_TEXT_MAXIMUM) length = LOG_TEXT_MAXIMUM;
    uint64_t size = (sizeof(log_record_t) + length + LOG_RECORD_ALIGNMENT - 1) & ~(uint64_t)(LOG_RECORD_ALIGNMENT - 1);
    uint64_t offset = reserve(size);
    log_record_t *record = record_at(offset);
    record->record_size = (uint16_t)size;
    record->text_length = (uint16_t)length;
    record->level       = (uint8_t)(priority & LOG_LEVEL_MASK);
    record->facility    = (uint8_t)(priority >> LOG_FACILITY_SHIFT);
    record->cpu         = (uint16_t)current_cpu();
    record->sequence    = next_sequence;
    record->timestamp   = system_timer_nanoseconds();
    char *destination = (char *)(record + 1);
    for (uint64_t index = 0; index < length; index++) destination[index] = text[index];
    next_offset = offset + size;
    next_sequence++;
}

/* The fence pairs with the one in log_reader_pending: either the reader sees the record or the writer sees the flag. */
static void notify_readers(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (readers_waiting && __atomic_exchange_n(&readers_waiting, 0, __ATOMIC_SEQ_CST))
        linux_wait_queue_wake_deferred(&log_wait_queue, POLLIN);
    if (screen_enabled) kernel_services_request(KERNEL_SERVICE_LOG_SCREEN);
}

void log_store(uint32_t priority, const char *text, uint64_t length) {
    uint64_t flags = spinlock_acquire_save(&log_lock);
    store_locked(priority, text, length);
    spinlock_release_restore(&log_lock, flags);
    log_console_flush();
    notify_readers();
}

void log_store_from_nmi(uint32_t priority, const char *text) {
    if (!spinlock_try_acquire(&log_lock)) return;
    uint64_t length = 0;
    while (text[length]) length++;
    store_locked(priority, text, length);
    spinlock_release(&log_lock);
}

void log_write(uint32_t priority, const char *format, ...) {
    char text[LOG_LINE_SIZE];
    va_list arguments;
    va_start(arguments, format);
    uint64_t length = format_text_arguments(text, sizeof(text), format, arguments);
    va_end(arguments);
    log_store(priority, text, length);
}

void log_puts(uint32_t priority, const char *text) {
    uint64_t flags = interrupts_save_and_disable();
    line_buffer_t *line = &line_buffers[current_cpu()];
    for (; *text; text++) {
        if (*text == '\r') continue;
        if (line->length == 0) line->priority = (uint8_t)priority;
        if (*text != '\n') line->text[line->length++] = *text;
        if (*text != '\n' && line->length < LOG_LINE_SIZE) continue;
        log_store(line->priority, line->text, line->length);
        line->length = 0;
    }
    interrupts_restore(flags);
}

/* ── Readers ─────────────────────────────────────────────────────────── */

void log_reader_start(log_reader_t *reader) {
    uint64_t flags = spinlock_acquire_save(&log_lock);
    reader->sequence = first_sequence;
    reader->offset   = first_offset;
    spinlock_release_restore(&log_lock, flags);
}

void log_reader_end(log_reader_t *reader) {
    uint64_t flags = spinlock_acquire_save(&log_lock);
    reader->sequence = next_sequence;
    reader->offset   = next_offset;
    spinlock_release_restore(&log_lock, flags);
}

static int read_locked(log_reader_t *reader, log_record_t *record, char *text) {
    if (reader->sequence < first_sequence) {
        reader->sequence = first_sequence;
        reader->offset   = first_offset;
        return LOG_READ_LOST;
    }
    if (reader->sequence == next_sequence) return LOG_READ_NONE;
    reader->offset = normalize(reader->offset);
    const log_record_t *stored = record_at(reader->offset);
    *record = *stored;
    const char *source = (const char *)(stored + 1);
    for (uint64_t index = 0; index < stored->text_length; index++) text[index] = source[index];
    reader->offset += stored->record_size;
    reader->sequence++;
    return LOG_READ_DONE;
}

int log_read(log_reader_t *reader, log_record_t *record, char *text) {
    uint64_t flags = spinlock_acquire_save(&log_lock);
    int result = read_locked(reader, record, text);
    spinlock_release_restore(&log_lock, flags);
    return result;
}

uint64_t log_reader_pending(const log_reader_t *reader, int registered) {
    if (registered) __atomic_store_n(&readers_waiting, 1, __ATOMIC_SEQ_CST);
    uint64_t newest = __atomic_load_n(&next_sequence, __ATOMIC_SEQ_CST);
    return newest - reader->sequence;
}

/* ── Consoles ────────────────────────────────────────────────────────── */

void log_set_console_level(uint32_t level) { console_level = level; }

uint32_t log_console_level(void) { return console_level; }

void log_console_flush(void) {
    uint64_t flags = spinlock_acquire_save(&log_lock);
    while (console_reader.sequence != next_sequence) {
        if (console_reader.sequence < first_sequence) {
            console_reader.sequence = first_sequence;
            console_reader.offset   = first_offset;
        }
        console_reader.offset = normalize(console_reader.offset);
        const log_record_t *record = record_at(console_reader.offset);
        if (record->level < console_level &&
            !serial_try_write_line((const char *)(record + 1), record->text_length)) break;
        console_reader.offset += record->record_size;
        console_reader.sequence++;
    }
    spinlock_release_restore(&log_lock, flags);
}

void log_screen_enable(void) {
    log_reader_end(&screen_reader);
    screen_enabled = 1;
}

/* Kernel services thread: drawing is slow, so it happens here and not where the message was written. */
void log_screen_flush(void) {
    static char text[LOG_TEXT_MAXIMUM + 1];
    log_record_t record;
    int result;
    while ((result = log_read(&screen_reader, &record, text)) != LOG_READ_NONE) {
        if (result == LOG_READ_LOST || record.level >= console_level) continue;
        text[record.text_length] = '\n';
        console_screen_write(text, record.text_length + 1);
    }
}

void log_panic_flush(void) {
    static char text[LOG_TEXT_MAXIMUM + 1];
    serial_panic_drain();
    log_record_t record;
    int result;
    while ((result = read_locked(&console_reader, &record, text)) != LOG_READ_NONE) {
        if (result == LOG_READ_LOST || record.level >= console_level) continue;
        text[record.text_length] = '\0';
        serial_panic_write(text);
        serial_panic_write("\n");
    }
}

/* ── Panic dump for pstore ───────────────────────────────────────────── */

static char dump_text[LOG_TEXT_MAXIMUM + 1];
static char dump_line[LOG_TEXT_MAXIMUM + DUMP_PREFIX_SIZE];

/* The next record before end_sequence as "[    1.234567] text\n" in dump_line; returns its length, 0 at the end. */
static uint64_t dump_next_line(log_reader_t *reader, uint64_t end_sequence) {
    log_record_t record;
    if (reader->sequence >= end_sequence || read_locked(reader, &record, dump_text) != LOG_READ_DONE) return 0;
    uint64_t microseconds = record.timestamp / NANOSECONDS_PER_MICROSECOND;
    uint64_t length = format_text(dump_line, DUMP_PREFIX_SIZE, "[%5lu.%06lu] ", microseconds / MICROSECONDS_PER_SECOND,
                                  microseconds % MICROSECONDS_PER_SECOND);
    for (uint64_t index = 0; index < record.text_length; index++) dump_line[length++] = dump_text[index];
    dump_line[length++] = '\n';
    return length;
}

void log_dump_rewind(log_dump_iterator_t *iterator) { iterator->end_sequence = next_sequence; }

uint64_t log_dump_read_backward(log_dump_iterator_t *iterator, char *buffer, uint64_t capacity) {
    log_reader_t reader = { first_sequence, first_offset };
    uint64_t total = 0, length;
    while ((length = dump_next_line(&reader, iterator->end_sequence))) total += length;
    reader = (log_reader_t){ first_sequence, first_offset };
    while (total > capacity && reader.sequence + 1 < iterator->end_sequence) total -= dump_next_line(&reader, iterator->end_sequence);
    uint64_t start_sequence = reader.sequence, written = 0;
    while (written < capacity && (length = dump_next_line(&reader, iterator->end_sequence))) {
        if (length > capacity - written) length = capacity - written;
        for (uint64_t index = 0; index < length; index++) buffer[written + index] = dump_line[index];
        written += length;
    }
    if (written) iterator->end_sequence = start_sequence;
    return written;
}
