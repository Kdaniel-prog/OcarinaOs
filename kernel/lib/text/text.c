/* kernel/lib/text/text.c — bounded text builder (see text.h). */
#include "text.h"

#define DECIMAL_BASE        10
#define HEX_BASE            16
#define BITS_PER_HEX_DIGIT  4
#define DECIMAL_DIGITS_MAX  20

void text_append_character(text_t *text, char character) {
    if (text->length + 1 >= text->capacity) { text->truncated = 1; return; }
    text->buffer[text->length++] = character;
    text->buffer[text->length] = '\0';
}

void text_append(text_t *text, const char *string) {
    while (*string) text_append_character(text, *string++);
    if (text->capacity) text->buffer[text->length] = '\0';
}

void text_append_hex(text_t *text, uint64_t value, int digits, int uppercase) {
    const char *alphabet = uppercase ? "0123456789ABCDEF" : "0123456789abcdef";
    for (int digit = digits - 1; digit >= 0; digit--)
        text_append_character(text, alphabet[(value >> (digit * BITS_PER_HEX_DIGIT)) & (HEX_BASE - 1)]);
}

void text_append_hex_short(text_t *text, uint64_t value, int uppercase) {
    int digits = 1;
    while (digits < HEX_BASE && (value >> (digits * BITS_PER_HEX_DIGIT))) digits++;
    text_append_hex(text, value, digits, uppercase);
}

static int decimal_digits(uint64_t value, char reversed[DECIMAL_DIGITS_MAX]) {
    int count = 0;
    do { reversed[count++] = (char)('0' + value % DECIMAL_BASE); value /= DECIMAL_BASE; } while (value);
    return count;
}

void text_append_decimal_padded(text_t *text, uint64_t value, int width) {
    char reversed[DECIMAL_DIGITS_MAX];
    int count = decimal_digits(value, reversed);
    for (int pad = count; pad < width; pad++) text_append_character(text, ' ');
    while (count) text_append_character(text, reversed[--count]);
}

void text_append_decimal(text_t *text, uint64_t value) { text_append_decimal_padded(text, value, 0); }

uint32_t text_length(const char *string) {
    uint32_t length = 0;
    while (string[length]) length++;
    return length;
}

int text_equal(const char *left, const char *right) {
    while (*left && *left == *right) { left++; right++; }
    return *left == *right;
}

int text_starts_with(const char *string, const char *prefix) {
    while (*prefix) if (*string++ != *prefix++) return 0;
    return 1;
}

void text_append_signed_decimal(text_t *text, int64_t value) {
    if (value < 0) text_append_character(text, '-');
    text_append_decimal(text, value < 0 ? 0 - (uint64_t)value : (uint64_t)value);
}

void text_append_left_aligned(text_t *text, const char *string, uint32_t width) {
    uint32_t written = text_length(string);
    text_append(text, string);
    for (; written < width; written++) text_append_character(text, ' ');
}

int text_append_decimal_line(text_t *text, uint64_t value) {
    text_append_decimal(text, value);
    text_append_character(text, '\n');
    return 0;
}

int text_append_line(text_t *text, const char *string) {
    text_append(text, string);
    text_append_character(text, '\n');
    return 0;
}

int text_parse_decimal(const char *text, uint64_t length, uint64_t *value) {
    if (length && text[length - 1] == '\n') length--;
    if (!length || length > 20) return 0;
    uint64_t result = 0;
    for (uint64_t index = 0; index < length; index++) {
        if (text[index] < '0' || text[index] > '9') return 0;
        uint64_t digit = (uint64_t)(text[index] - '0');
        if (result > (UINT64_MAX - digit) / 10) return 0;
        result = result * 10 + digit;
    }
    *value = result;
    return 1;
}

int text_matches_line(const char *text, uint64_t length, const char *line) {
    if (length && text[length - 1] == '\n') length--;
    uint64_t index = 0;
    for (; index < length && line[index]; index++)
        if (text[index] != line[index]) return 0;
    return index == length && !line[index];
}
