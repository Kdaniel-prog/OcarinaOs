/* kernel/lib/text/format.h — printf-style formatting for kernel messages (see docs/kernel/logging.md). */
#pragma once
#include <stdarg.h>
#include <stdint.h>

/* %d %i %u %x %X %c %s %p %%, flags '-' and '0', a width, lengths l/ll/z; returns the characters written (NUL added). */
uint64_t format_text_arguments(char *buffer, uint64_t capacity, const char *format, va_list arguments);
uint64_t format_text(char *buffer, uint64_t capacity, const char *format, ...) __attribute__((format(printf, 3, 4)));
