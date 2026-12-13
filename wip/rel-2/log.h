/* kernel/core/log.h — the kernel log: one ring of records for the serial console, /dev/kmsg and syslog(2) (see docs/logging.md). */
#pragma once
#include <stdint.h>

/* Linux KERN_* levels and the two facilities the kernel writes */
#define LOG_EMERGENCY        0
#define LOG_ERROR            3
#define LOG_WARNING          4
#define LOG_INFO             6
#define LOG_DEBUG            7
#define LOG_LEVEL_COUNT      8
#define LOG_FACILITY_KERNEL  0
#define LOG_FACILITY_USER    1
#define LOG_FACILITY_SHIFT   3
#define LOG_TEXT_MAXIMUM     1024   /* longer messages are cut, like Linux's LOG_LINE_MAX */

typedef struct {
    uint16_t record_size;   /* header + text in the ring, 8-byte aligned; 0 marks the wrap to the start */
    uint16_t text_length;
    uint8_t  level;
    uint8_t  facility;
    uint16_t cpu;
    uint64_t sequence;
    uint64_t timestamp;     /* nanoseconds since boot */
} log_record_t;

/* A reader's place in the ring (console, one per /dev/kmsg open, syslog). */
typedef struct {
    uint64_t sequence;
    uint64_t offset;
} log_reader_t;

#define LOG_READ_NONE  0
#define LOG_READ_DONE  1
#define LOG_READ_LOST  (-1)   /* records were overwritten: the reader moved to the oldest one */

/* One complete message; priority is facility << 3 | level, the Linux "<N>" prefix. Not for NMI context. */
void    log_store(uint32_t priority, const char *text, uint64_t length);
/* NMI and machine-check context: drops the message instead of waiting for the log lock. */
void    log_store_from_nmi(uint32_t level, const char *text);
void    log_write(uint32_t level, const char *format, ...) __attribute__((format(printf, 2, 3)));
/* Character stream of serial_puts and friends: one record per line, per CPU. */
void    log_putc(char character);

/* Reader at the oldest record still in the ring. */
void    log_reader_start(log_reader_t *reader);
/* Reader after the newest record. */
void    log_reader_end(log_reader_t *reader);
/* Copies the next record and up to LOG_TEXT_MAXIMUM bytes of its text; returns LOG_READ_*. */
int     log_read(log_reader_t *reader, log_record_t *record, char *text);
/* 1 if a record follows the reader's place. */
int     log_reader_pending(const log_reader_t *reader);
/* The next stored record asks the kernel services thread to wake Linux I/O waiters (see docs/logging.md). */
void    log_wake_readers_on_next_record(void);

/* Records with a level below this go to the serial console (loglevel=, syslog actions 6, 7 and 8). */
void    log_set_console_level(uint32_t level);
uint32_t log_console_level(void);
/* Moves records to the serial transmit ring while it has room; serial.c calls it when the ring drains. */
void    log_console_flush(void);
/* Panic: prints every record the console has not shown yet, polled and without the log lock. */
void    log_panic_flush(void);
