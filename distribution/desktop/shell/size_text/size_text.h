/* distribution/desktop/shell/size_text/size_text.h — file and memory sizes as people read them (docs/desktop/shell.md#shared-modules). */
#pragma once
#include <stdint.h>

/* "512 bytes", "4.2 KB", "38 MB", "1.6 GB" */
void size_text(uint64_t bytes, char *text, int capacity);
