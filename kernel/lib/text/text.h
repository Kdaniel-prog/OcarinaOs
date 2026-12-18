/* kernel/lib/text/text.h — bounded text builder for sysfs and procfs contents, uevent variables and paths. */
#pragma once
#include <stdint.h>

/* Output is cut at the capacity and always NUL-terminated; truncated tells whether anything was cut. */
typedef struct {
    char    *buffer;
    uint32_t length;
    uint32_t capacity;
    int      truncated;
} text_t;

#define TEXT_INITIALIZER(buffer) { (buffer), 0, sizeof(buffer), 0 }

void text_append(text_t *text, const char *string);
void text_append_character(text_t *text, char character);
/* Exactly digits hex digits (leading zeros kept), lowercase unless uppercase. */
void text_append_hex(text_t *text, uint64_t value, int digits, int uppercase);
/* "%x"/"%X": hex without leading zeros. */
void text_append_hex_short(text_t *text, uint64_t value, int uppercase);
void text_append_decimal(text_t *text, uint64_t value);
/* The value or string and a newline, as one sysfs attribute line; always returns 0. */
int  text_append_decimal_line(text_t *text, uint64_t value);
int  text_append_line(text_t *text, const char *string);
/* Signed decimal with a leading minus sign. */
void text_append_signed_decimal(text_t *text, int64_t value);
/* The string, then spaces up to width columns. */
void text_append_left_aligned(text_t *text, const char *string, uint32_t width);
/* Decimal right-aligned in width columns, like "%*lu". */
void text_append_decimal_padded(text_t *text, uint64_t value, int width);

/* 1 and the value when text (a sysfs write of length bytes) is an unsigned decimal with an optional trailing newline. */
int      text_parse_decimal(const char *text, uint64_t length, uint64_t *value);
/* 1 when text (a sysfs write of length bytes) is exactly line, with an optional trailing newline. */
int      text_matches_line(const char *text, uint64_t length, const char *line);

uint32_t text_length(const char *string);
int      text_equal(const char *left, const char *right);
/* 1 when string begins with prefix. */
int      text_starts_with(const char *string, const char *prefix);
