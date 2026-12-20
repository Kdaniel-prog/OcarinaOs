/* distribution/installer/boot_menu.c — limine.conf with OcarinaOs and a chainload entry per boot loader found on the ESP (docs/desktop/installer.md#dual-boot). */
#include "boot_menu.h"
#include "system.h"

#define MENU_CAPACITY        4096
#define PATH_CAPACITY        256
#define DIRECTORY_BUFFER     2048
#define FILE_MODE            0644
#define WINDOWS_LOADER       "EFI/Microsoft/Boot/bootmgfw.efi"
#define PREVIOUS_LOADER      "EFI/BOOT/OLDBOOT.EFI"

/* Linux boot loaders in EFI/<distribution>/, the shim first because Secure Boot machines need it. */
static const char *const linux_loaders[] = { "shimx64.efi", "grubx64.efi" };
static const char *const skipped_directories[] = { ".", "..", "BOOT", "Microsoft", "OcarinaOs" };

static char menu[MENU_CAPACITY];

static int path_join(char *path, const char *first, const char *second) {
    path[0] = '\0';
    if (text_append(path, PATH_CAPACITY, first) < 0 || text_append(path, PATH_CAPACITY, "/") < 0) return -1;
    return text_append(path, PATH_CAPACITY, second);
}

static int file_exists(const char *esp, const char *relative) {
    char path[PATH_CAPACITY];
    file_status_t status;
    return path_join(path, esp, relative) == 0 && system_lstat(path, &status) == 0 && (status.mode & FILE_TYPE_MASK) == FILE_TYPE_REGULAR;
}

static int entry_add(const char *title, const char *loader) {
    log_line_t line;
    log_line_begin(&line, "[installer] boot menu: ");
    log_line_add(&line, title);
    log_line_emit(&line);
    if (text_append(menu, MENU_CAPACITY, "\n/") < 0 || text_append(menu, MENU_CAPACITY, title) < 0) return -1;
    if (text_append(menu, MENU_CAPACITY, "\n    protocol: efi\n    path: boot():/") < 0) return -1;
    if (text_append(menu, MENU_CAPACITY, loader) < 0) return -1;
    return text_append(menu, MENU_CAPACITY, "\n");
}

static int is_skipped(const char *name) {
    for (uint64_t index = 0; index < sizeof(skipped_directories) / sizeof(skipped_directories[0]); index++)
        if (text_equal(name, skipped_directories[index])) return 1;
    return 0;
}

/* EFI/<name>/shimx64.efi or grubx64.efi: one entry titled with the directory name ("ubuntu", "fedora"). */
static int linux_entry_add(const char *esp, const char *name, int *found) {
    for (uint64_t index = 0; index < sizeof(linux_loaders) / sizeof(linux_loaders[0]); index++) {
        char loader[PATH_CAPACITY] = "EFI/";
        if (text_append(loader, PATH_CAPACITY, name) < 0 || text_append(loader, PATH_CAPACITY, "/") < 0 ||
            text_append(loader, PATH_CAPACITY, linux_loaders[index]) < 0) return -1;
        if (!file_exists(esp, loader)) continue;
        (*found)++;
        return entry_add(name, loader);
    }
    return 0;
}

static int linux_entries_add(const char *esp, int *found) {
    char path[PATH_CAPACITY];
    uint8_t buffer[DIRECTORY_BUFFER];
    if (path_join(path, esp, "EFI") < 0) return -1;
    int64_t directory = system_open(path, OPEN_READ_ONLY | OPEN_DIRECTORY, 0);
    if (directory < 0) return 0;
    int result = 0;
    for (int64_t bytes; result == 0 && (bytes = system_getdents((int)directory, buffer, sizeof(buffer))) > 0;)
        for (int64_t offset = 0; result == 0 && offset < bytes;) {
            const directory_record_t *record = (const directory_record_t *)(buffer + offset);
            offset += record->record_length;
            if (!is_skipped(record->name)) result = linux_entry_add(esp, record->name, found);
        }
    system_close((int)directory);
    return result;
}

static int menu_file_write(const char *esp) {
    char path[PATH_CAPACITY];
    if (path_join(path, esp, "boot/limine/limine.conf") < 0) return -1;
    int64_t descriptor = system_open(path, OPEN_WRITE_ONLY | OPEN_CREATE | OPEN_TRUNCATE, FILE_MODE);
    if (descriptor < 0) return -1;
    int64_t written = system_write((int)descriptor, menu, text_length(menu));
    system_close((int)descriptor);
    return written == (int64_t)text_length(menu) ? 0 : -1;
}

int boot_menu_write(const char *esp, const uint8_t root_guid[GUID_SIZE]) {
    char guid[GUID_TEXT_SIZE];
    guid_to_text(root_guid, guid);
    menu[0] = '\0';
    if (text_append(menu, MENU_CAPACITY, "timeout: 3\n\n/OcarinaOs\n    protocol: limine\n    path: boot():/boot/ocarina.elf\n    cmdline: root=PARTUUID=") < 0 ||
        text_append(menu, MENU_CAPACITY, guid) < 0 || text_append(menu, MENU_CAPACITY, "\n") < 0) return -1;
    int found = 0;
    if (file_exists(esp, WINDOWS_LOADER)) {
        found++;
        if (entry_add("Windows Boot Manager", WINDOWS_LOADER) < 0) return -1;
    }
    if (linux_entries_add(esp, &found) < 0) return -1;
    if (!found && file_exists(esp, PREVIOUS_LOADER) && entry_add("Previous boot loader", PREVIOUS_LOADER) < 0) return -1;
    return menu_file_write(esp);
}
