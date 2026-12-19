/* kernel/vfs/pseudo_filesystems/ramfs/boot_archive.h — cpio (newc) boot modules unpacked into the ramfs (docs/kernel/filesystems.md#boot-archives). */
#pragma once
#include <stdint.h>

/* Installs the archive's directories, files and links below / (files point into it); the entry count, or -1 when damaged. */
int64_t boot_archive_install(const void *archive, uint64_t size);
