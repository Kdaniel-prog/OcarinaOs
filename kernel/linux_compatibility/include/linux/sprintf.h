/* linux/sprintf.h — formatted output into buffers. */
#pragma once
#include <linux/types.h>
#include <linux/stdarg.h>
#include <linux/compiler_types.h>
#include <linux/gfp_types.h>

__printf(2, 3) int sprintf(char *buffer, const char *format, ...);
__printf(3, 4) int snprintf(char *buffer, size_t size, const char *format, ...);
__printf(3, 0) int vsnprintf(char *buffer, size_t size, const char *format, va_list arguments);
__printf(3, 4) int scnprintf(char *buffer, size_t size, const char *format, ...);
__printf(3, 0) int vscnprintf(char *buffer, size_t size, const char *format, va_list arguments);
__printf(2, 3) __malloc char *kasprintf(gfp_t flags, const char *format, ...);
__printf(2, 0) __malloc char *kvasprintf(gfp_t flags, const char *format, va_list arguments);
