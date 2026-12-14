/* kernel/lib/text.c — bounded text building for /proc files. */
#include "text.h"

#define DECIMAL_DIGITS_MAXIMUM 20

void text_character(text_t *text, char character) {
    if (text->length < text->capacity) text->buffer[text->length] = character;
    text->length++;
}

void text_string(text_t *text, const char *string) {
    while (*string) text_character(text, *string++);
}

static void text_padding(text_t *text, uint64_t written, uint64_t width) {
    for (; written < width; written++) text_character(text, ' ');
}

void text_left(text_t *text, const char *string, uint64_t width) {
    uint64_t written = 0;
    while (string[written]) text_character(text, string[written++]);
    text_padding(text, written, width);
}

void text_decimal(text_t *text, int64_t value, uint64_t width) {
    char digits[DECIMAL_DIGITS_MAXIMUM];
    uint64_t magnitude = value < 0 ? 0 - (uint64_t)value : (uint64_t)value, count = 0;
    do { digits[count++] = (char)('0' + magnitude % 10); magnitude /= 10; } while (magnitude);
    text_padding(text, count + (value < 0), width);
    if (value < 0) text_character(text, '-');
    while (count) text_character(text, digits[--count]);
}

uint64_t text_finish(const text_t *text) {
    return text->length < text->capacity ? text->length : text->capacity;
}
