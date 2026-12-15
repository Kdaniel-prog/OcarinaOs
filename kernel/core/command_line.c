/* kernel/core/command_line.c — finds "key=value" words in the kernel command line Limine passes (see docs/crash-capture.md). */
#include "command_line.h"
#include "platform/limine_requests.h"
#include <stddef.h>

static const char *command_line_text(void) {
    struct limine_kernel_file_response *response = limine_kernel_file_request.response;
    return response && response->kernel_file ? response->kernel_file->cmdline : NULL;
}

static int word_end(char character) { return character == '\0' || character == ' '; }

/* Start of the value after "key=" in the command line, or NULL. */
static const char *value_find(const char *key) {
    const char *word = command_line_text();
    while (word && *word) {
        while (*word == ' ') word++;
        const char *text = word, *wanted = key;
        while (*wanted && *text == *wanted) { text++; wanted++; }
        if (!*wanted && *text == '=') return text + 1;
        while (!word_end(*word)) word++;
    }
    return NULL;
}

int command_line_has(const char *key, const char *value) {
    const char *text = value_find(key);
    if (!text) return 0;
    while (*value && *text == *value) { text++; value++; }
    return !*value && word_end(*text);
}

int command_line_string(const char *key, char *buffer, uint64_t capacity) {
    const char *text = value_find(key);
    if (!text || !capacity) return -1;
    uint64_t length = 0;
    for (; !word_end(text[length]); length++) {
        if (length + 1 >= capacity) return -1;
        buffer[length] = text[length];
    }
    buffer[length] = '\0';
    return 0;
}

static int digit_value(char character, int base) {
    int digit = character >= '0' && character <= '9' ? character - '0' :
                character >= 'a' && character <= 'f' ? character - 'a' + 10 :
                character >= 'A' && character <= 'F' ? character - 'A' + 10 : base;
    return digit < base ? digit : -1;
}

int64_t command_line_integer(const char *key, int64_t default_value) {
    const char *text = value_find(key);
    if (!text) return default_value;
    int negative = *text == '-';
    if (negative) text++;
    int base = 10;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) { base = 16; text += 2; }
    if (word_end(*text)) return default_value;
    uint64_t value = 0;
    for (; !word_end(*text); text++) {
        int digit = digit_value(*text, base);
        if (digit < 0) return default_value;
        value = value * (uint64_t)base + (uint64_t)digit;
    }
    return negative ? -(int64_t)value : (int64_t)value;
}
