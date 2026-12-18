/* kernel/lib/text/format.c — printf-style formatting for kernel messages (see docs/kernel/logging.md). */
#include "format.h"

#define DIGIT_BUFFER_SIZE 24   /* 2^64 has 20 decimal digits */

typedef struct {
    char     *buffer;
    uint64_t  capacity;
    uint64_t  length;
} output_t;

/* Flags and width of one conversion. */
typedef struct {
    uint64_t width;
    int      left_align;
    char     padding;
} field_t;

typedef struct {
    uint64_t magnitude;
    int      negative;
    unsigned base;
    int      upper_case;
} number_t;

static void output_character(output_t *output, char character) {
    if (output->length + 1 < output->capacity) output->buffer[output->length] = character;
    output->length++;
}

static void output_padded(output_t *output, const char *text, uint64_t text_length, const field_t *field) {
    uint64_t fill = field->width > text_length ? field->width - text_length : 0;
    if (!field->left_align) for (; fill; fill--) output_character(output, field->padding);
    for (uint64_t index = 0; index < text_length; index++) output_character(output, text[index]);
    for (; fill; fill--) output_character(output, ' ');
}

static void output_number(output_t *output, const number_t *number, field_t field) {
    const char *alphabet = number->upper_case ? "0123456789ABCDEF" : "0123456789abcdef";
    char digits[DIGIT_BUFFER_SIZE];
    char *first = digits + DIGIT_BUFFER_SIZE;
    uint64_t value = number->magnitude;
    do { *--first = alphabet[value % number->base]; value /= number->base; } while (value);
    if (number->negative && field.padding == '0') {
        output_character(output, '-');
        if (field.width) field.width--;
    } else if (number->negative) {
        *--first = '-';
    }
    output_padded(output, first, (uint64_t)(digits + DIGIT_BUFFER_SIZE - first), &field);
}

static void output_text(output_t *output, const char *text, const field_t *field) {
    if (!text) text = "(null)";
    uint64_t text_length = 0;
    while (text[text_length]) text_length++;
    output_padded(output, text, text_length, field);
}

/* Parses flags and width after '%'; returns the position of the length modifier or conversion. */
static const char *parse_field(const char *cursor, field_t *field) {
    *field = (field_t){ 0, 0, ' ' };
    for (;; cursor++) {
        if (*cursor == '-') field->left_align = 1;
        else if (*cursor == '0') field->padding = '0';
        else break;
    }
    while (*cursor >= '0' && *cursor <= '9') field->width = field->width * 10 + (uint64_t)(*cursor++ - '0');
    return cursor;
}

uint64_t format_text_arguments(char *buffer, uint64_t capacity, const char *format, va_list arguments) {
    output_t output = { buffer, capacity, 0 };
    for (const char *cursor = format; *cursor; cursor++) {
        if (*cursor != '%') { output_character(&output, *cursor); continue; }
        field_t field;
        cursor = parse_field(cursor + 1, &field);
        int long_value = 0;
        while (*cursor == 'l' || *cursor == 'z') { long_value = 1; cursor++; }
        number_t number = { 0, 0, 10, 0 };
        switch (*cursor) {
        case 'd': case 'i': {
            int64_t value = long_value ? va_arg(arguments, int64_t) : va_arg(arguments, int);
            number.negative = value < 0;
            number.magnitude = value < 0 ? (uint64_t)0 - (uint64_t)value : (uint64_t)value;
            output_number(&output, &number, field);
            break;
        }
        case 'u': case 'x': case 'X':
            number.magnitude = long_value ? va_arg(arguments, uint64_t) : va_arg(arguments, unsigned);
            number.base = *cursor == 'u' ? 10 : 16;
            number.upper_case = *cursor == 'X';
            output_number(&output, &number, field);
            break;
        case 'p':
            output_character(&output, '0');
            output_character(&output, 'x');
            number.magnitude = (uint64_t)(uintptr_t)va_arg(arguments, void *);
            number.base = 16;
            output_number(&output, &number, field);
            break;
        case 'c': {
            char character = (char)va_arg(arguments, int);
            output_padded(&output, &character, 1, &field);
            break;
        }
        case 's':
            output_text(&output, va_arg(arguments, const char *), &field);
            break;
        case '%':
            output_character(&output, '%');
            break;
        default:
            if (!*cursor) cursor--;
            break;
        }
    }
    uint64_t written = output.length < capacity ? output.length : (capacity ? capacity - 1 : 0);
    if (capacity) buffer[written] = '\0';
    return written;
}

uint64_t format_text(char *buffer, uint64_t capacity, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    uint64_t length = format_text_arguments(buffer, capacity, format, arguments);
    va_end(arguments);
    return length;
}
