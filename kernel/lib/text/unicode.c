/* kernel/lib/text/unicode.c — UTF-8 ↔ UTF-16 conversion shared by the FAT, exFAT and NTFS drivers (RFC 3629, RFC 2781). */
#include "unicode.h"

#define CONTINUATION_MASK      0xC0
#define CONTINUATION_MARK      0x80
#define CONTINUATION_BITS      6
#define CONTINUATION_PAYLOAD   0x3F
#define SURROGATE_HIGH_FIRST   0xD800
#define SURROGATE_HIGH_LAST    0xDBFF
#define SURROGATE_LOW_FIRST    0xDC00
#define SURROGATE_LAST         0xDFFF
#define SURROGATE_BITS         10
#define SURROGATE_LOW_MASK     0x3FF
#define SUPPLEMENTARY_FIRST    0x10000
#define UNICODE_LAST           0x10FFFF
#define REPLACEMENT_CHARACTER  0xFFFD
#define UTF8_SEQUENCE_MAXIMUM  4

typedef struct {
    uint8_t lead_mask;      /* lead byte bits that identify the sequence length */
    uint8_t lead_mark;
    uint32_t smallest;      /* smaller code points must use a shorter sequence */
} utf8_sequence_t;

static const utf8_sequence_t sequences[UTF8_SEQUENCE_MAXIMUM] = {
    { 0x80, 0x00, 0 }, { 0xE0, 0xC0, 0x80 }, { 0xF0, 0xE0, 0x800 }, { 0xF8, 0xF0, SUPPLEMENTARY_FIRST },
};

/* Decodes one code point at *cursor and advances it; returns UNICODE_INVALID for malformed or overlong input. */
static int64_t utf8_decode(const uint8_t **cursor) {
    const uint8_t *bytes = *cursor;
    for (uint32_t length = 1; length <= UTF8_SEQUENCE_MAXIMUM; length++) {
        const utf8_sequence_t *sequence = &sequences[length - 1];
        if ((bytes[0] & sequence->lead_mask) != sequence->lead_mark) continue;
        uint32_t code = bytes[0] & (uint8_t)~sequence->lead_mask;
        for (uint32_t index = 1; index < length; index++) {
            if ((bytes[index] & CONTINUATION_MASK) != CONTINUATION_MARK) return UNICODE_INVALID;
            code = code << CONTINUATION_BITS | (bytes[index] & CONTINUATION_PAYLOAD);
        }
        if (code < sequence->smallest || code > UNICODE_LAST || (code >= SURROGATE_HIGH_FIRST && code <= SURROGATE_LAST))
            return UNICODE_INVALID;
        *cursor = bytes + length;
        return code;
    }
    return UNICODE_INVALID;
}

int unicode_utf8_to_utf16(const char *text, uint16_t *units, uint32_t capacity) {
    const uint8_t *cursor = (const uint8_t *)text;
    uint32_t count = 0;
    while (*cursor) {
        int64_t code = utf8_decode(&cursor);
        if (code < 0) return UNICODE_INVALID;
        uint32_t needed = code >= SUPPLEMENTARY_FIRST ? 2 : 1;
        if (count + needed > capacity) return UNICODE_TOO_LONG;
        if (needed == 1) { units[count++] = (uint16_t)code; continue; }
        code -= SUPPLEMENTARY_FIRST;
        units[count++] = (uint16_t)(SURROGATE_HIGH_FIRST | code >> SURROGATE_BITS);
        units[count++] = (uint16_t)(SURROGATE_LOW_FIRST | (code & SURROGATE_LOW_MASK));
    }
    return (int)count;
}

/* Returns the code point at units[*index] and moves *index past it; unpaired surrogates, NUL and '/' are replaced. */
static uint32_t utf16_decode(const uint16_t *units, uint32_t count, uint32_t *index) {
    uint32_t code = units[(*index)++];
    if (code >= SURROGATE_HIGH_FIRST && code <= SURROGATE_HIGH_LAST && *index < count &&
        units[*index] >= SURROGATE_LOW_FIRST && units[*index] <= SURROGATE_LAST)
        return SUPPLEMENTARY_FIRST + ((code - SURROGATE_HIGH_FIRST) << SURROGATE_BITS) + (units[(*index)++] - SURROGATE_LOW_FIRST);
    if ((code >= SURROGATE_HIGH_FIRST && code <= SURROGATE_LAST) || code == 0 || code == '/') return REPLACEMENT_CHARACTER;
    return code;
}

int unicode_utf16_to_utf8(const uint16_t *units, uint32_t count, char *text, uint32_t capacity) {
    uint32_t length = 0;
    for (uint32_t index = 0; index < count;) {
        uint32_t code = utf16_decode(units, count, &index);
        uint32_t size = 1;
        while (size < UTF8_SEQUENCE_MAXIMUM && code >= sequences[size].smallest) size++;
        if (length + size + 1 > capacity) return UNICODE_TOO_LONG;
        for (uint32_t byte = size - 1; byte > 0; byte--) {
            text[length + byte] = (char)(CONTINUATION_MARK | (code & CONTINUATION_PAYLOAD));
            code >>= CONTINUATION_BITS;
        }
        text[length] = (char)(sequences[size - 1].lead_mark | code);
        length += size;
    }
    text[length] = '\0';
    return (int)length;
}
