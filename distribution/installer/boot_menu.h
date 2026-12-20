/* distribution/installer/boot_menu.h — the Limine menu on the ESP: OcarinaOs first, then the other systems found there (docs/desktop/installer.md#dual-boot). */
#pragma once
#include "runtime.h"

/* Writes <esp>/boot/limine/limine.conf; esp is the mount point of the ESP. */
int boot_menu_write(const char *esp, const uint8_t root_guid[GUID_SIZE]);
