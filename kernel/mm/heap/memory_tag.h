/* kernel/mm/heap/memory_tag.h — subsystem tags for allocator accounting; the Makefile sets MEMORY_TAG per directory (see docs/kernel/memory.md). */
#pragma once

typedef enum {
    MEMORY_TAG_KERNEL,
    MEMORY_TAG_MEMORY,
    MEMORY_TAG_SCHEDULER,
    MEMORY_TAG_LINUX,
    MEMORY_TAG_WINDOWS,
    MEMORY_TAG_MACOS,
    MEMORY_TAG_FILESYSTEM,
    MEMORY_TAG_NETWORK,
    MEMORY_TAG_GRAPHICS,
    MEMORY_TAG_DRIVERS,
    MEMORY_TAG_LINUX_COMPATIBILITY,
    MEMORY_TAG_LINUX_PAGES,
    MEMORY_TAG_CONNECTION_TRACKING,
    MEMORY_TAG_COUNT
} memory_tag_t;
