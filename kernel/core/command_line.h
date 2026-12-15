/* kernel/core/command_line.h — the kernel command line from limine.conf, Linux-style "key=value" words (see docs/crash-capture.md). */
#pragma once
#include <stdint.h>

/* 1 when the command line has the word key=value. */
int command_line_has(const char *key, const char *value);
/* Integer value of key=...: decimal or 0x hexadecimal, optional '-'; default_value when key is absent or malformed. */
int64_t command_line_integer(const char *key, int64_t default_value);
/* Copies the word after key= into buffer (NUL-terminated); -1 when key is absent or the value does not fit. */
int command_line_string(const char *key, char *buffer, uint64_t capacity);
/* The whole command line, or NULL when the bootloader gave none. */
const char *command_line_text(void);
