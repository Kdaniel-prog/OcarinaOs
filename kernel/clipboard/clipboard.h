/*
 * kernel/clipboard/clipboard.h — OcarinaOs system clipboard
 *
 * Simple static buffer clipboard.  /dev/clipboard in devfs exposes
 * read/write access from userspace.  No locking — single-threaded GUI loop.
 */
#pragma once
#include <stdint.h>

#define CLIPBOARD_MAX 65536

/* clipboard_init — zero the clipboard buffer. Call once at boot. */
void clipboard_init(void);

/* clipboard_write — copy up to min(len, CLIPBOARD_MAX) bytes into the buffer.
 * Returns the number of bytes written. */
int clipboard_write(const void *data, int len);

/* clipboard_read — copy up to min(maxlen, g_len) bytes from the buffer.
 * Returns the number of bytes read. */
int clipboard_read(void *buf, int maxlen);

/* clipboard_len — return the current number of bytes stored. */
int clipboard_len(void);
