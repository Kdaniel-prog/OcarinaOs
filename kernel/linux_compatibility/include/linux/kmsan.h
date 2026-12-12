/* linux/kmsan.h — the kernel memory sanitizer is not available: hooks are empty. */
#pragma once

#define kmsan_handle_dma(page, offset, size, direction) do { } while (0)
#define kmsan_unpoison_memory(address, size)            do { } while (0)
