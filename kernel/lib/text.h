/* kernel/lib/text.h — bounded text building for /proc files: writes what fits and counts the rest. */
#pragma once
#include <stdint.h>

typedef struct {
    char    *buffer;
    uint64_t capacity;
    uint64_t length;                    /* may pass capacity: the bytes that did not fit are counted, not written */
} text_t;

void     text_character(text_t *text, char character);
void     text_string(text_t *text, const char *string);
/* string padded with spaces to width columns. */
void     text_left(text_t *text, const char *string, uint64_t width);
/* value right-aligned in width columns (0: no padding); negative values get a minus sign. */
void     text_decimal(text_t *text, int64_t value, uint64_t width);
/* Bytes written: the length, capped at the capacity. */
uint64_t text_finish(const text_t *text);
