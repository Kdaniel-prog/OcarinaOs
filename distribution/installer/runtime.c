/* distribution/installer/runtime.c — memory and text helpers and log lines for the freestanding installer. */
#include "runtime.h"
#include "system.h"

#define NO_LOOP_PATTERNS __attribute__((optimize("no-tree-loop-distribute-patterns")))
#define STANDARD_ERROR         2
#define GUID_VERSION_BYTE      7
#define GUID_VARIANT_BYTE      8
#define GUID_VERSION_4         0x40
#define GUID_VARIANT_RFC4122   0x80
#define GUID_DASH_AFTER_BYTES_FIRST   4
#define GUID_DASH_AFTER_BYTES_SECOND  6
#define GUID_DASH_AFTER_BYTES_THIRD   8
#define GUID_DASH_AFTER_BYTES_FOURTH  10

NO_LOOP_PATTERNS void *memcpy(void *destination, const void *source, uint64_t length) {
    uint8_t *to = destination;
    const uint8_t *from = source;
    for (uint64_t index = 0; index < length; index++) to[index] = from[index];
    return destination;
}

NO_LOOP_PATTERNS void *memset(void *destination, int value, uint64_t length) {
    uint8_t *to = destination;
    for (uint64_t index = 0; index < length; index++) to[index] = (uint8_t)value;
    return destination;
}

NO_LOOP_PATTERNS int memcmp(const void *left, const void *right, uint64_t length) {
    const uint8_t *first = left, *second = right;
    for (uint64_t index = 0; index < length; index++)
        if (first[index] != second[index]) return first[index] < second[index] ? -1 : 1;
    return 0;
}

uint64_t text_length(const char *text) {
    uint64_t length = 0;
    while (text[length]) length++;
    return length;
}

int text_equal(const char *left, const char *right) {
    while (*left && *left == *right) { left++; right++; }
    return *left == *right;
}

int text_starts_with(const char *text, const char *prefix) {
    while (*prefix) if (*text++ != *prefix++) return 0;
    return 1;
}

int text_ends_with_digit(const char *text) {
    uint64_t length = text_length(text);
    return length && text[length - 1] >= '0' && text[length - 1] <= '9';
}

int text_parse_decimal(const char *text, uint32_t *value) {
    uint64_t result = 0;
    if (!*text) return -1;
    for (; *text; text++) {
        if (*text < '0' || *text > '9') return -1;
        result = result * 10 + (uint64_t)(*text - '0');
        if (result > UINT32_MAX) return -1;
    }
    *value = (uint32_t)result;
    return 0;
}

int text_append(char *destination, uint64_t capacity, const char *source) {
    uint64_t length = text_length(destination), added = text_length(source);
    if (length + added + 1 > capacity) return -1;
    memcpy(destination + length, source, added + 1);
    return 0;
}

int guid_generate(uint8_t guid[GUID_SIZE]) {
    if (system_getrandom(guid, GUID_SIZE) != GUID_SIZE) return -1;
    guid[GUID_VERSION_BYTE] = (uint8_t)((guid[GUID_VERSION_BYTE] & 0x0F) | GUID_VERSION_4);
    guid[GUID_VARIANT_BYTE] = (uint8_t)((guid[GUID_VARIANT_BYTE] & 0x3F) | GUID_VARIANT_RFC4122);
    return 0;
}

void log_line_begin(log_line_t *line, const char *text) {
    line->length = 0;
    line->text[0] = '\0';
    log_line_add(line, text);
}

void log_line_add(log_line_t *line, const char *text) {
    while (*text && line->length + 2 < LOG_LINE_CAPACITY) line->text[line->length++] = *text++;
    line->text[line->length] = '\0';
}

void log_line_add_decimal(log_line_t *line, uint64_t value) {
    char digits[20];
    int count = 0;
    do { digits[count++] = (char)('0' + value % 10); value /= 10; } while (value);
    char text[21];
    for (int index = 0; index < count; index++) text[index] = digits[count - 1 - index];
    text[count] = '\0';
    log_line_add(line, text);
}

/* The first three GUID fields are stored little endian, the rest as written. */
void guid_to_text(const uint8_t guid[GUID_SIZE], char buffer[GUID_TEXT_SIZE]) {
    static const char digits[] = "0123456789abcdef";
    static const uint8_t order[GUID_SIZE] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    int length = 0;
    for (int position = 0; position < GUID_SIZE; position++) {
        if (position == GUID_DASH_AFTER_BYTES_FIRST || position == GUID_DASH_AFTER_BYTES_SECOND ||
            position == GUID_DASH_AFTER_BYTES_THIRD || position == GUID_DASH_AFTER_BYTES_FOURTH) buffer[length++] = '-';
        uint8_t byte = guid[order[position]];
        buffer[length++] = digits[byte >> 4];
        buffer[length++] = digits[byte & 0x0F];
    }
    buffer[length] = '\0';
}

void log_line_add_guid(log_line_t *line, const uint8_t guid[GUID_SIZE]) {
    char text[GUID_TEXT_SIZE];
    guid_to_text(guid, text);
    log_line_add(line, text);
}

void log_line_write(log_line_t *line, int descriptor) {
    line->text[line->length++] = '\n';
    system_write(descriptor, line->text, line->length);
    line->length = 0;
}

void log_line_emit(log_line_t *line) {
    log_line_write(line, STANDARD_ERROR);
}

void log_message(const char *text) {
    log_line_t line;
    log_line_begin(&line, text);
    log_line_emit(&line);
}

static const char *last_failure = "unknown error";

void log_failure(const char *step) {
    last_failure = step;
    log_line_t line;
    log_line_begin(&line, "[installer] FAILED: ");
    log_line_add(&line, step);
    log_line_emit(&line);
}

const char *log_last_failure(void) {
    return last_failure;
}

int partition_node_path(const char *disk, uint32_t number, char *path, uint64_t capacity) {
    log_line_t digits;
    log_line_begin(&digits, "");
    log_line_add_decimal(&digits, number);
    path[0] = '\0';
    if (text_append(path, capacity, disk) < 0) return -1;
    if (text_ends_with_digit(disk) && text_append(path, capacity, "p") < 0) return -1;
    return text_append(path, capacity, digits.text);
}
