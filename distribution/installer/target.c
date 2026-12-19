/* distribution/installer/target.c — formats the planned partitions, then fills the ESP and the root and writes /etc/fstab (docs/desktop/installer.md). */
#include "target.h"
#include "block_file.h"
#include "boot_menu.h"
#include "ext4.h"
#include "fat32.h"
#include "progress.h"
#include "swap.h"
#include "system.h"
#include "tree.h"

#define ESP_MOUNT_POINT      "/mnt/target-esp"
#define ROOT_MOUNT_POINT     "/mnt/target"
#define INSTALLER_SERVICE    "/etc/ocarina/services/installer"
#define SETUP_SERVICE        "/etc/ocarina/services/setup"
#define SETTINGS_DIRECTORY   "/etc"
#define HOME_DIRECTORY       "/home"
#define SKIPPED_CAPACITY     16
#define LIMINE_SOURCE        "/boot/limine-bootx64.efi"
#define KERNEL_SOURCE        "/boot/ocarina.elf"
#define FALLBACK_LOADER      ESP_MOUNT_POINT "/EFI/BOOT/BOOTX64.EFI"
#define PREVIOUS_LOADER      ESP_MOUNT_POINT "/EFI/BOOT/OLDBOOT.EFI"
#define EARLIER_KERNEL       ESP_MOUNT_POINT "/boot/ocarina.elf"
#define FSTAB_PATH           ROOT_MOUNT_POINT "/etc/fstab"
#define FSTAB_CAPACITY       1024
#define MODE_DIRECTORY       0755
#define MODE_STICKY_WORLD    01777
#define MODE_FILE            0644

/* Directories that hold only run-time state: the new root gets them empty and the kernel mounts its own over them. */
static const char *const virtual_directories[] = { "dev", "proc", "sys", "run", "mnt", "tmp" };
static const char *const live_only[] = {
    "/dev", "/proc", "/sys", "/run", "/mnt", "/tmp", KERNEL_SOURCE, LIMINE_SOURCE, INSTALLER_SERVICE,
};

typedef struct {
    const char *paths[SKIPPED_CAPACITY];
    uint32_t    count;
} skipped_t;

static int directory_ensure(const char *path, int mode) {
    int64_t result = system_mkdir(path, mode);
    return result < 0 && result != -ERROR_EXISTS ? -1 : 0;
}

static int volume_mount(const plan_t *plan, uint32_t number, const char *mount_point) {
    char node[PLAN_PATH_CAPACITY];
    if (partition_node_path(plan->disk, number, node, PLAN_PATH_CAPACITY) < 0 || directory_ensure(mount_point, MODE_DIRECTORY) < 0) return -1;
    return system_mount(node, mount_point, "auto") < 0 ? -1 : 0;
}

static int partition_format(const plan_operation_t *operation, const block_file_t *partition, const gpt_table_t *table) {
    switch (operation->filesystem) {
    case PLAN_FILESYSTEM_EXT4:  return ext4_format(partition, operation->label);
    case PLAN_FILESYSTEM_FAT32: return fat32_format(partition, (uint32_t)gpt_entry_first(&table->entries[operation->number - 1]), operation->label);
    case PLAN_FILESYSTEM_SWAP:  return swap_format(partition, operation->label);
    default:                    return -1;
    }
}

int target_format(const plan_t *plan, const gpt_table_t *table) {
    for (uint32_t index = 0; index < plan->operation_count; index++) {
        const plan_operation_t *operation = &plan->operations[index];
        if (operation->action != PLAN_CREATE && operation->action != PLAN_FORMAT) continue;
        char node[PLAN_PATH_CAPACITY];
        block_file_t partition;
        if (partition_node_path(plan->disk, operation->number, node, PLAN_PATH_CAPACITY) < 0 || block_file_open(&partition, node) < 0) { log_failure("cannot open a new partition"); return -1; }
        int result = partition_format(operation, &partition, table);
        block_file_close(&partition);
        if (result < 0) { log_failure(operation->mount == PLAN_MOUNT_EFI ? "FAT32 format of the ESP" : "format of a partition"); return -1; }
    }
    return 0;
}

/* A reused ESP may hold another system's fallback loader in EFI/BOOT; it is kept as OLDBOOT.EFI unless OcarinaOs was here before. */
static int fallback_loader_keep(void) {
    file_status_t status;
    if (system_lstat(FALLBACK_LOADER, &status) < 0 || system_lstat(EARLIER_KERNEL, &status) == 0 || system_lstat(PREVIOUS_LOADER, &status) == 0) return 0;
    return tree_file_copy(FALLBACK_LOADER, PREVIOUS_LOADER);
}

static int esp_populate(const gpt_table_t *table, uint32_t root_number) {
    static const char *const directories[] = { ESP_MOUNT_POINT "/EFI", ESP_MOUNT_POINT "/EFI/BOOT", ESP_MOUNT_POINT "/boot", ESP_MOUNT_POINT "/boot/limine" };
    for (uint64_t index = 0; index < sizeof(directories) / sizeof(directories[0]); index++)
        if (directory_ensure(directories[index], MODE_DIRECTORY) < 0) return -1;
    if (fallback_loader_keep() < 0) return -1;
    if (tree_file_copy(LIMINE_SOURCE, FALLBACK_LOADER) < 0) return -1;
    if (tree_file_copy(KERNEL_SOURCE, EARLIER_KERNEL) < 0) return -1;
    return boot_menu_write(ESP_MOUNT_POINT, gpt_entry_unique_guid(&table->entries[root_number - 1]));
}

int target_esp_fill(const plan_t *plan, const gpt_table_t *table) {
    const plan_operation_t *esp = plan_find_mount(plan, PLAN_MOUNT_EFI);
    if (volume_mount(plan, esp->number, ESP_MOUNT_POINT) < 0) { log_failure("mount of the ESP"); return -1; }
    if (esp_populate(table, plan_find_mount(plan, PLAN_MOUNT_ROOT)->number) < 0) { log_failure("copy to the ESP"); return -1; }
    log_message(esp->action == PLAN_USE ? "[installer] ESP ready: kept, Limine, kernel and boot entry copied"
                                        : "[installer] ESP ready: FAT32, Limine, kernel and boot entry copied");
    return 0;
}

static int virtual_directories_create(void) {
    for (uint64_t index = 0; index < sizeof(virtual_directories) / sizeof(virtual_directories[0]); index++) {
        char path[PLAN_PATH_CAPACITY] = ROOT_MOUNT_POINT "/";
        if (text_append(path, sizeof(path), virtual_directories[index]) < 0 || directory_ensure(path, MODE_DIRECTORY) < 0) return -1;
    }
    if (directory_ensure(ROOT_MOUNT_POINT "/boot", MODE_DIRECTORY) < 0 || directory_ensure(ROOT_MOUNT_POINT "/boot/efi", MODE_DIRECTORY) < 0) return -1;
    return system_chmod(ROOT_MOUNT_POINT "/tmp", MODE_STICKY_WORLD) < 0 ? -1 : 0;
}

/* One fstab line: PARTUUID=<guid> <mount point> <type> <options> 0 <pass>. */
static int fstab_line(char *text, const gpt_table_t *table, const plan_operation_t *operation) {
    static const char *const points[] = { [PLAN_MOUNT_NONE] = "none", [PLAN_MOUNT_HOME] = "/home", [PLAN_MOUNT_EFI] = "/boot/efi" };
    char guid[GUID_TEXT_SIZE];
    guid_to_text(gpt_entry_unique_guid(&table->entries[operation->number - 1]), guid);
    const char *type = operation->filesystem == PLAN_FILESYSTEM_SWAP ? " swap sw 0 0\n" : operation->mount == PLAN_MOUNT_EFI ? " vfat umask=0077 0 2\n"
                     : operation->filesystem == PLAN_FILESYSTEM_EXT4 ? " ext4 defaults 0 2\n" : " auto defaults 0 2\n";
    if (text_append(text, FSTAB_CAPACITY, "PARTUUID=") < 0 || text_append(text, FSTAB_CAPACITY, guid) < 0 || text_append(text, FSTAB_CAPACITY, " ") < 0) return -1;
    if (text_append(text, FSTAB_CAPACITY, points[operation->mount]) < 0) return -1;
    return text_append(text, FSTAB_CAPACITY, type);
}

/* / comes from root=PARTUUID= on the kernel command line; ocarina-mount reads the rest at boot (docs/desktop/installer.md#mounts-at-boot). */
static int fstab_write(const plan_t *plan, const gpt_table_t *table) {
    char text[FSTAB_CAPACITY] = "# Written by ocarina-install; / is root=PARTUUID= on the kernel command line.\n";
    for (uint32_t index = 0; index < plan->operation_count; index++) {
        const plan_operation_t *operation = &plan->operations[index];
        int listed = operation->action != PLAN_DELETE && operation->mount != PLAN_MOUNT_ROOT &&
                     (operation->mount != PLAN_MOUNT_NONE || operation->filesystem == PLAN_FILESYSTEM_SWAP);
        if (listed && fstab_line(text, table, operation) < 0) return -1;
    }
    int64_t descriptor = system_open(FSTAB_PATH, OPEN_WRITE_ONLY | OPEN_CREATE | OPEN_TRUNCATE, MODE_FILE);
    if (descriptor < 0) return -1;
    int64_t written = system_write((int)descriptor, text, text_length(text));
    system_close((int)descriptor);
    return written == (int64_t)text_length(text) ? 0 : -1;
}

static void copy_progress_system(const tree_copy_t *copy) {
    progress_copied(PROGRESS_STEP_SYSTEM, copy->bytes_copied);
}

static void copy_progress_account(const tree_copy_t *copy) {
    progress_copied(PROGRESS_STEP_ACCOUNT, copy->bytes_copied);
}

static int path_exists(const char *path) {
    file_status_t status;
    return system_lstat(path, &status) == 0;
}

static void skipped_add(skipped_t *skipped, const char *path) {
    if (skipped->count < SKIPPED_CAPACITY) skipped->paths[skipped->count++] = path;
}

/* Measured first for the percentages: the system without /etc and /home, then /etc and /home (the account and the answers). */
static int root_copy(const plan_t *plan, tree_copy_t *copy, skipped_t *skipped) {
    for (uint64_t index = 0; index < sizeof(live_only) / sizeof(live_only[0]); index++) skipped_add(skipped, live_only[index]);
    if (plan->configured) skipped_add(skipped, SETUP_SERVICE);
    uint32_t live_only_count = skipped->count;
    copy->skipped = skipped->paths;
    copy->skipped_count = live_only_count;
    uint64_t total = 0;
    if (tree_measure("/", copy, &total) < 0) return -1;
    progress_copy_total(total);
    skipped_add(skipped, SETTINGS_DIRECTORY);
    skipped_add(skipped, HOME_DIRECTORY);
    copy->skipped_count = skipped->count;
    copy->progress = copy_progress_system;
    if (tree_copy("/", ROOT_MOUNT_POINT, copy) < 0) return -1;
    copy->skipped_count = live_only_count;
    copy->progress = copy_progress_account;
    if (tree_copy(SETTINGS_DIRECTORY, ROOT_MOUNT_POINT SETTINGS_DIRECTORY, copy) < 0) return -1;
    return path_exists(HOME_DIRECTORY) ? tree_copy(HOME_DIRECTORY, ROOT_MOUNT_POINT HOME_DIRECTORY, copy) : 0;
}

int target_root_fill(const plan_t *plan, const gpt_table_t *table, uint32_t *files_copied) {
    const plan_operation_t *home = plan_find_mount(plan, PLAN_MOUNT_HOME);
    if (volume_mount(plan, plan_find_mount(plan, PLAN_MOUNT_ROOT)->number, ROOT_MOUNT_POINT) < 0) { log_failure("mount of the root partition"); return -1; }
    if (home && volume_mount(plan, home->number, ROOT_MOUNT_POINT "/home") < 0) { log_failure("mount of the home partition"); return -1; }
    progress_disk_step_done();
    tree_copy_t copy = { 0 };
    skipped_t skipped = { 0 };
    if (root_copy(plan, &copy, &skipped) < 0 || virtual_directories_create() < 0) { log_failure("copy to the root partition"); return -1; }
    if (fstab_write(plan, table) < 0) { log_failure("writing /etc/fstab"); return -1; }
    *files_copied = copy.files_copied;
    return 0;
}
