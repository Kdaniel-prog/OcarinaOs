/* userspace/installer/runtime.h — memory and text helpers and log lines for the freestanding installer. */
#pragma once
#include <stdint.h>

#define GUID_SIZE            16
#define LOG_LINE_CAPACITY    256

void *memcpy(void *destination, const void *source, uint64_t length);
void *memset(void *destination, int value, uint64_t length);
void *memmove(void *destination, const void *source, uint64_t length);
int memcmp(const void *left, const void *right, uint64_t length);

uint64_t text_length(const char *text);
int text_equal(const char *left, const char *right);
int text_starts_with(const char *text, const char *prefix);
int text_ends_with_digit(const char *text);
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
void log_line_emit(log_line_t *line);
void log_message(const char *text);
/* Writes the canonical text of guid to buffer (at least GUID_TEXT_SIZE bytes). */
#define GUID_TEXT_SIZE 37
void guid_to_text(const uint8_t guid[GUID_SIZE], char buffer[GUID_TEXT_SIZE]);
