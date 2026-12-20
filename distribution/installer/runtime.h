/* distribution/installer/runtime.h — memory and text helpers and log lines for the freestanding installer. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define GUID_SIZE            16
#define LOG_LINE_CAPACITY    256

void *memcpy(void *destination, const void *source, uint64_t length);
void *memset(void *destination, int value, uint64_t length);
int memcmp(const void *left, const void *right, uint64_t length);

uint64_t text_length(const char *text);
int text_equal(const char *left, const char *right);
int text_starts_with(const char *text, const char *prefix);
int text_ends_with_digit(const char *text);
/* Parses a decimal number without sign; 0, or -1 when text is empty, has another character or exceeds 32 bits. */
int text_parse_decimal(const char *text, uint32_t *value);
/* /dev/vda and 2 give /dev/vda2, /dev/nvme0n1 and 12 give /dev/nvme0n1p12, as the kernel names partition nodes. */
int partition_node_path(const char *disk, uint32_t number, char *path, uint64_t capacity);
/* Appends source to the NUL-terminated destination of the given capacity; 0, or -1 when it does not fit. */
int text_append(char *destination, uint64_t capacity, const char *source);

/* Fills a random version 4 GUID in the byte order GPT stores. */
int guid_generate(uint8_t guid[GUID_SIZE]);

/* One serial line built piece by piece and written in a single call, so lines of different programs do not interleave. */
typedef struct {
    char     text[LOG_LINE_CAPACITY];
    uint32_t length;
} log_line_t;

void log_line_begin(log_line_t *line, const char *text);
void log_line_add(log_line_t *line, const char *text);
void log_line_add_decimal(log_line_t *line, uint64_t value);
/* Canonical GUID text (8-4-4-4-12) of the stored bytes: what root=PARTUUID= expects. */
void log_line_add_guid(log_line_t *line, const uint8_t guid[GUID_SIZE]);
/* Writes the line and a newline to descriptor in one call and empties it. */
void log_line_write(log_line_t *line, int descriptor);
/* log_line_write to standard error, which init and the setup wizard log. */
void log_line_emit(log_line_t *line);
void log_message(const char *text);
/* "[installer] FAILED: <step>", the line the tests and the setup wizard look for. */
void log_failure(const char *step);
/* The step of the last log_failure, for the progress stream's "failed" line. */
const char *log_last_failure(void);
/* Writes the canonical text of guid to buffer (at least GUID_TEXT_SIZE bytes). */
#define GUID_TEXT_SIZE 37
void guid_to_text(const uint8_t guid[GUID_SIZE], char buffer[GUID_TEXT_SIZE]);
