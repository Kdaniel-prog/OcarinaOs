/* kernel/core/log.c — the kernel log ring, per-CPU line assembly and the serial console sink (see docs/logging.md). */
#include "log.h"
#include "kernel_services.h"
#include "lib/format.h"
#include "cpu/per_cpu.h"
#include "cpu/spinlock.h"
#include "platform/serial.h"
#include "platform/system_timer.h"
#include <stdarg.h>

#define LOG_BUFFER_SIZE      (128 * 1024)
#define LOG_RECORD_ALIGNMENT 8
#define LOG_LINE_SIZE        256        /* per-CPU assembly buffer of serial_puts lines */
#define LOG_PANIC_LINE_SIZE  (LOG_TEXT_MAXIMUM + 1)

typedef struct {
    char     text[LOG_LINE_SIZE];
    uint16_t length;
} line_buffer_t;

static uint8_t       ring[LOG_BUFFER_SIZE] __attribute__((aligned(LOG_RECORD_ALIGNMENT)));
static spinlock_t    log_lock = SPINLOCK_INITIALIZER;
static uint64_t      first_sequence, first_offset;   /* oldest record */
static uint64_t      next_sequence, next_offset;     /* where the next record goes */
static log_reader_t  console_reader;
static uint32_t      console_level = LOG_DEBUG;      /* Linux's default console_loglevel 7: all but debug */
static volatile int  readers_waiting;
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
    if (length > LOG_TEXT_MAXIMUM) length = LOG_TEXT_MAXIMUM;
    uint64_t size = (sizeof(log_record_t) + length + LOG_RECORD_ALIGNMENT - 1) & ~(uint64_t)(LOG_RECORD_ALIGNMENT - 1);
    uint64_t offset = reserve(size);
    log_record_t *record = record_at(offset);
    record->record_size = (uint16_t)size;
    record->text_length = (uint16_t)length;
    record->level       = (uint8_t)(priority & (LOG_LEVEL_COUNT - 1));
    record->facility    = (uint8_t)(priority >> LOG_FACILITY_SHIFT);
    record->cpu         = (uint16_t)current_cpu();
    record->sequence    = next_sequence;
    record->timestamp   = system_timer_nanoseconds();
    char *destination = (char *)(record + 1);
    for (uint64_t index = 0; index < length; index++) destination[index] = text[index];
    next_offset = offset + size;
    next_sequence++;
}

static void notify_readers(void) {
    if (!readers_waiting) return;
    readers_waiting = 0;
    kernel_services_request(KERNEL_SERVICE_IO_NOTIFY);
}

void log_store(uint32_t priority, const char *text, uint64_t length) {
    if (length && text[length - 1] == '\n') length--;
    uint64_t flags = spinlock_acquire_save(&log_lock);
    store_locked(priority, text, length);
    spinlock_release_restore(&log_lock, flags);
    log_console_flush();
    notify_readers();
}

void log_store_from_nmi(uint32_t level, const char *text) {
    if (__atomic_exchange_n(&log_lock.locked, 1, __ATOMIC_ACQUIRE)) return;
    uint64_t length = 0;
    while (text[length] && text[length] != '\n') length++;
    store_locked(level, text, length);
    spinlock_release(&log_lock);
}

void log_write(uint32_t level, const char *format, ...) {
    char text[LOG_LINE_SIZE];
    va_list arguments;
    va_start(arguments, format);
    uint64_t length = format_text_arguments(text, sizeof(text), format, arguments);
    va_end(arguments);
    log_store(level, text, length);
}

void log_putc(char character) {
    if (character == '\r') return;
    uint64_t flags = interrupts_save_and_disable();
    line_buffer_t *line = &line_buffers[current_cpu()];
    if (character != '\n') line->text[line->length++] = character;
    if (character == '\n' || line->length == LOG_LINE_SIZE) {
        log_store(LOG_INFO, line->text, line->length);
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

int log_reader_pending(const log_reader_t *reader) {
    return reader->sequence != __atomic_load_n(&next_sequence, __ATOMIC_ACQUIRE);
}

void log_wake_readers_on_next_record(void) { readers_waiting = 1; }

/* ── Serial console ──────────────────────────────────────────────────── */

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

void log_panic_flush(void) {
    static char line[LOG_PANIC_LINE_SIZE];
    serial_panic_drain();
    log_record_t record;
    int result;
    while ((result = read_locked(&console_reader, &record, line)) != LOG_READ_NONE) {
        if (result == LOG_READ_LOST || record.level >= console_level) continue;
        line[record.text_length] = '\0';
        serial_panic_write(line);
        serial_panic_write("\n");
    }
}
