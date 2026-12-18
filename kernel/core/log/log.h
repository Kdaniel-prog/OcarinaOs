/* kernel/core/log/log.h — the kernel log: one ring of records for the consoles, /dev/kmsg and syslog(2) (see docs/kernel/logging.md). */
#pragma once
#include <stdint.h>

/* Linux KERN_* levels and syslog facilities: a priority is facility << 3 | level, the "<N>" prefix */
#define LOG_EMERGENCY        0
#define LOG_WARNING          4
#define LOG_INFO             6
#define LOG_LEVEL_MASK       7
#define LOG_CONSOLE_ALL      8   /* console level that shows every message, the default while OcarinaOs is in development */
#define LOG_FACILITY_USER    1
#define LOG_FACILITY_SHIFT   3
#define LOG_TEXT_MAXIMUM     1024   /* longer messages are cut, like Linux's LOG_LINE_MAX */
#define LOG_BUFFER_SIZE      (128 * 1024)   /* the ring; Linux's default CONFIG_LOG_BUF_SHIFT=17 */

typedef struct {
    uint16_t record_size;   /* header + text in the ring, 8-byte aligned; 0 marks the wrap to the start */
    uint16_t text_length;
    uint8_t  level;
    uint8_t  facility;
    uint16_t cpu;
    uint64_t sequence;
    uint64_t timestamp;     /* nanoseconds since boot */
} log_record_t;

/* A reader's place in the ring: the consoles, each /dev/kmsg open and syslog(2) have one. */
typedef struct {
    uint64_t sequence;
    uint64_t offset;
} log_reader_t;

#define LOG_READ_NONE  0
#define LOG_READ_DONE  1
#define LOG_READ_LOST  (-1)   /* records were overwritten: the reader moved to the oldest one */

/* /dev/kmsg and syslog(2) sleepers; woken through the kernel services thread when a record arrives. */
extern struct linux_wait_queue log_wait_queue;

/* One complete message (a trailing newline is dropped). Not for NMI context. */
void     log_store(uint32_t priority, const char *text, uint64_t length);
/* NMI and panic context: drops the message instead of waiting for the log lock, and wakes nobody. */
void     log_store_from_nmi(uint32_t priority, const char *text);
void     log_write(uint32_t priority, const char *format, ...) __attribute__((format(printf, 2, 3)));
/* Character stream of serial_puts and the Linux shim: one record per line and CPU, at the level of its first part. */
void     log_puts(uint32_t priority, const char *text);

void     log_reader_start(log_reader_t *reader);   /* at the oldest record still in the ring */
void     log_reader_end(log_reader_t *reader);     /* after the newest record */
/* Copies the next record and its text (up to LOG_TEXT_MAXIMUM bytes); returns LOG_READ_*. */
int      log_read(log_reader_t *reader, log_record_t *record, char *text);
/* Records between the reader and the newest one; with registered 1 the next record wakes log_wait_queue. */
uint64_t log_reader_pending(const log_reader_t *reader, int registered);

/* Records with a level below this reach the consoles (loglevel=, syslog actions 6, 7 and 8). */
void     log_set_console_level(uint32_t level);
uint32_t log_console_level(void);
/* Moves console records into the serial transmit ring while it has room; serial.c calls it when the ring drains. */
void     log_console_flush(void);
/* Recovery console: console records are drawn on the screen too, by the kernel services thread. */
void     log_screen_enable(void);
void     log_screen_flush(void);
/* Panic: prints every console record not shown yet, polled and without the log lock. */
void     log_panic_flush(void);

/* A pstore dump reads the log newest first, like Linux's kmsg_dump_get_buffer; panic context only, no locks. */
typedef struct {
    uint64_t end_sequence;   /* records from here on were returned already */
} log_dump_iterator_t;

void     log_dump_rewind(log_dump_iterator_t *iterator);
/* Copies the newest whole records before the iterator that fit in capacity as "[seconds.microseconds] text" lines, oldest first; returns their length, 0 when done. */
uint64_t log_dump_read_backward(log_dump_iterator_t *iterator, char *buffer, uint64_t capacity);
