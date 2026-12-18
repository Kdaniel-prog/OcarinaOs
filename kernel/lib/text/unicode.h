/* kernel/lib/text/unicode.h — UTF-8 (VFS names) to and from UTF-16 (FAT, exFAT and NTFS names on disk). */
#pragma once
#include <stdint.h>

#define UNICODE_INVALID   (-1)
#define UNICODE_TOO_LONG  (-2)

/* Converts a NUL-terminated UTF-8 string to at most capacity UTF-16 units; returns the unit count or an error above. */
int unicode_utf8_to_utf16(const char *text, uint16_t *units, uint32_t capacity);
/* Writes count units as NUL-terminated UTF-8 into capacity bytes; NUL, '/' and lone surrogates become U+FFFD. */
int unicode_utf16_to_utf8(const uint16_t *units, uint32_t count, char *text, uint32_t capacity);
