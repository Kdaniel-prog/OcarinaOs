/* distribution/installer/installer.c — ocarina-install <disk> | --from-command-line [--erase] [--power-off]: GPT, FAT32 ESP with Limine, ext4 root (docs/desktop/installer.md). */
#include "block_file.h"
#include "ext4.h"
#include "fat32.h"
#include "gpt.h"
#include "runtime.h"
#include "system.h"
#include "tree.h"
#include "volumes.h"

#define PATH_CAPACITY        64
#define COMMAND_LINE_CAPACITY 1024
#define COMMAND_LINE_FILE    "/proc/cmdline"
#define KEY_DISK             "ocarina.install="
#define KEY_ERASE            "ocarina.install.erase=yes"
#define CONFIG_CAPACITY      512
#define ESP_MOUNT_POINT      "/mnt/target-esp"
#define INSTALLER_SERVICE    "/etc/ocarina/services/installer"
#define ROOT_MOUNT_POINT     "/mnt/target"
#define LIMINE_SOURCE        "/boot/limine-bootx64.efi"
#define KERNEL_SOURCE        "/boot/ocarina.elf"
#define EXIT_FAILURE_STATUS  1
#define SIGNAL_TERMINATE     15
#define INIT_PROCESS         1
#define MODE_DIRECTORY       0755
#define MODE_STICKY_WORLD    01777
#define ESP_LABEL            "OCARINA ESP"
#define ROOT_LABEL           "ocarina"

typedef struct {
    char        disk[PATH_CAPACITY];
    int         requested;
    int         erase;
    int         power_off;
} installer_options_t;

/* Directories that hold only run-time state: the new root gets them empty and the kernel mounts its own over them. */
static const char *const virtual_directories[] = { "dev", "proc", "sys", "run", "mnt", "tmp" };
static const char *const root_skipped[] = {
    "/dev", "/proc", "/sys", "/run", "/mnt", "/tmp", KERNEL_SOURCE, LIMINE_SOURCE, INSTALLER_SERVICE,
};

static void failure(const char *step) {
    log_line_t line;
    log_line_begin(&line, "[installer] FAILED: ");
    log_line_add(&line, step);
    log_line_emit(&line);
}

static int disk_set(installer_options_t *options, const char *disk) {
    options->disk[0] = '\0';
    options->requested = 1;
    return text_append(options->disk, PATH_CAPACITY, disk);
}

/* Reads the boot entry's words: ocarina.install=/dev/<disk> picks the disk, ocarina.install.erase=yes allows an overwrite. */
static int command_line_parse(installer_options_t *options) {
    char text[COMMAND_LINE_CAPACITY];
    int64_t descriptor = system_open(COMMAND_LINE_FILE, OPEN_READ_ONLY, 0);
    if (descriptor < 0) return -1;
    int64_t length = system_read((int)descriptor, text, sizeof(text) - 1);
    system_close((int)descriptor);
    if (length < 0) return -1;
    text[length] = '\0';
    for (char *word = text; *word;) {
        char *end = word;
        while (*end && *end != ' ' && *end != '\n') end++;
        char separator = *end;
        *end = '\0';
        if (text_starts_with(word, KEY_DISK) && disk_set(options, word + text_length(KEY_DISK)) < 0) return -1;
        if (text_equal(word, KEY_ERASE)) options->erase = 1;
        if (!separator) break;
        word = end + 1;
    }
    return 0;
}

static int options_parse(int argc, char **argv, installer_options_t *options) {
    *options = (installer_options_t){0};
    int from_command_line = 0;
    int erase_flag = 0;
    for (int index = 1; index < argc; index++) {
        if (text_equal(argv[index], "--erase")) erase_flag = 1;
        else if (text_equal(argv[index], "--power-off")) options->power_off = 1;
        else if (text_equal(argv[index], "--from-command-line")) from_command_line = 1;
        else if (text_starts_with(argv[index], "/dev/") && !options->requested) { if (disk_set(options, argv[index]) < 0) return -1; }
        else return -1;
    }
    if (from_command_line && command_line_parse(options) < 0) return -1;
    if (erase_flag) options->erase = 1;
    return options->requested || from_command_line ? 0 : -1;
}

/* /dev/vda gets /dev/vda1, /dev/nvme0n1 gets /dev/nvme0n1p1. */
static int partition_path(const char *disk, int number, char *path) {
    path[0] = '\0';
    char digit[2] = { (char)('0' + number), '\0' };
    if (text_append(path, PATH_CAPACITY, disk) < 0) return -1;
    if (text_ends_with_digit(disk) && text_append(path, PATH_CAPACITY, "p") < 0) return -1;
    return text_append(path, PATH_CAPACITY, digit);
}

static int directory_ensure(const char *path, int mode) {
    int64_t result = system_mkdir(path, mode);
    return result < 0 && result != -ERROR_EXISTS ? -1 : 0;
}

static int mount_volume(const char *node, const char *mount_point) {
    if (directory_ensure(mount_point, MODE_DIRECTORY) < 0) return -1;
    return system_mount(node, mount_point, "auto") < 0 ? -1 : 0;
}

/* The disk must be empty or --erase given; its mounted volumes are unmounted, as BLKRRPART refuses them; nothing is written yet. */
static int disk_prepare(const block_file_t *disk, const installer_options_t *options) {
    int mounted = volumes_mounted(options->disk);
    if (mounted < 0) { failure("cannot read /proc/mounts"); return -1; }
    if ((mounted || gpt_disk_in_use(disk)) && !options->erase) { failure("the disk holds data, pass --erase to replace it"); return -1; }
    if (volumes_unmount(options->disk) < 0) { failure("a volume of the disk is in use"); return -1; }
    if (block_file_reread_partitions(disk) < 0) { failure("a partition of the disk is in use"); return -1; }
    return 0;
}

static int limine_config_write(const gpt_layout_t *layout, const char *path) {
    char text[CONFIG_CAPACITY] = "timeout: 3\n\n/OcarinaOs\n    protocol: limine\n    path: boot():/boot/ocarina.elf\n    cmdline: root=PARTUUID=";
    char guid[GUID_TEXT_SIZE];
    guid_to_text(layout->partitions[GPT_PARTITION_ROOT].unique_guid, guid);
    if (text_append(text, sizeof(text), guid) < 0 || text_append(text, sizeof(text), "\n") < 0) return -1;
    int64_t descriptor = system_open(path, OPEN_WRITE_ONLY | OPEN_CREATE | OPEN_TRUNCATE, 0644);
    if (descriptor < 0) return -1;
    int64_t written = system_write((int)descriptor, text, text_length(text));
    system_close((int)descriptor);
    return written == (int64_t)text_length(text) ? 0 : -1;
}

static int esp_populate(const gpt_layout_t *layout) {
    static const char *const directories[] = { ESP_MOUNT_POINT "/EFI", ESP_MOUNT_POINT "/EFI/BOOT", ESP_MOUNT_POINT "/boot", ESP_MOUNT_POINT "/boot/limine" };
    for (uint64_t index = 0; index < sizeof(directories) / sizeof(directories[0]); index++)
        if (directory_ensure(directories[index], MODE_DIRECTORY) < 0) return -1;
    if (tree_file_copy(LIMINE_SOURCE, ESP_MOUNT_POINT "/EFI/BOOT/BOOTX64.EFI") < 0) return -1;
    if (tree_file_copy(KERNEL_SOURCE, ESP_MOUNT_POINT "/boot/ocarina.elf") < 0) return -1;
    return limine_config_write(layout, ESP_MOUNT_POINT "/boot/limine/limine.conf");
}

static int esp_install(const gpt_layout_t *layout, const char *node) {
    block_file_t partition;
    if (block_file_open(&partition, node) < 0) return -1;
    uint32_t hidden = (uint32_t)layout->partitions[GPT_PARTITION_ESP].first_sector;
    int result = fat32_format(&partition, hidden, ESP_LABEL);
    block_file_close(&partition);
    if (result < 0) { failure("FAT32 format of the ESP"); return -1; }
    if (mount_volume(node, ESP_MOUNT_POINT) < 0) { failure("mount of the ESP"); return -1; }
    if (esp_populate(layout) < 0) { failure("copy to the ESP"); return -1; }
    return 0;
}

static int virtual_directories_create(void) {
    for (uint64_t index = 0; index < sizeof(virtual_directories) / sizeof(virtual_directories[0]); index++) {
        char path[PATH_CAPACITY] = ROOT_MOUNT_POINT "/";
        if (text_append(path, sizeof(path), virtual_directories[index]) < 0 || directory_ensure(path, MODE_DIRECTORY) < 0) return -1;
    }
    return system_chmod(ROOT_MOUNT_POINT "/tmp", MODE_STICKY_WORLD) < 0 ? -1 : 0;
}

static int root_install(const char *node, uint32_t *files_copied) {
    block_file_t partition;
    if (block_file_open(&partition, node) < 0) return -1;
    int result = ext4_format(&partition, ROOT_LABEL);
    block_file_close(&partition);
    if (result < 0) { failure("ext4 format of the root partition"); return -1; }
    if (mount_volume(node, ROOT_MOUNT_POINT) < 0) { failure("mount of the root partition"); return -1; }
    tree_copy_t options = { .skipped = root_skipped, .skipped_count = sizeof(root_skipped) / sizeof(root_skipped[0]) };
    if (tree_copy("/", ROOT_MOUNT_POINT, &options) < 0 || virtual_directories_create() < 0) { failure("copy to the root partition"); return -1; }
    *files_copied = options.files_copied;
    return 0;
}

static void layout_log(const char *disk, const gpt_layout_t *layout) {
    log_line_t line;
    log_line_begin(&line, "[installer] GPT written on ");
    log_line_add(&line, disk);
    log_line_add(&line, ": ESP and root partition, root PARTUUID=");
    log_line_add_guid(&line, layout->partitions[GPT_PARTITION_ROOT].unique_guid);
    log_line_emit(&line);
}

static int disk_partition(const block_file_t *disk, const installer_options_t *options, gpt_layout_t *layout) {
    if (disk_prepare(disk, options) < 0) return -1;
    if (gpt_layout_plan(disk, layout) < 0) { failure("the disk is too small (needs 1 GiB) or its sector size is unsupported"); return -1; }
    if (gpt_write(disk, layout) < 0) { failure("writing the GPT"); return -1; }
    if (block_file_reread_partitions(disk) < 0) { failure("the kernel did not accept the new partition table"); return -1; }
    layout_log(options->disk, layout);
    return 0;
}

static int install(const installer_options_t *options) {
    block_file_t disk;
    gpt_layout_t layout;
    char esp_node[PATH_CAPACITY], root_node[PATH_CAPACITY];
    if (block_file_open(&disk, options->disk) < 0) { failure("cannot open the disk"); return -1; }
    int result = disk_partition(&disk, options, &layout);
    if (result == 0 && (partition_path(options->disk, 1, esp_node) < 0 || partition_path(options->disk, 2, root_node) < 0)) result = -1;
    if (result == 0) result = esp_install(&layout, esp_node);
    if (result == 0) log_message("[installer] ESP ready: FAT32, Limine, kernel and boot entry copied");
    uint32_t files_copied = 0;
    if (result == 0) result = root_install(root_node, &files_copied);
    block_file_close(&disk);
    if (result < 0) return -1;
    system_sync();
    log_line_t line;
    log_line_begin(&line, "[installer] root ready: ext4 with ");
    log_line_add_decimal(&line, files_copied);
    log_line_add(&line, " files copied");
    log_line_emit(&line);
    log_line_begin(&line, "[installer] installed: boot with root=PARTUUID=");
    log_line_add_guid(&line, layout.partitions[GPT_PARTITION_ROOT].unique_guid);
    log_line_emit(&line);
    return 0;
}

int installer_main(int argc, char **argv);

int installer_main(int argc, char **argv) {
    installer_options_t options;
    if (options_parse(argc, argv, &options) < 0) {
        log_message("usage: ocarina-install /dev/<disk> | --from-command-line [--erase] [--power-off]");
        return EXIT_FAILURE_STATUS;
    }
    if (!options.requested) return 0;
    if (install(&options) < 0) return EXIT_FAILURE_STATUS;
    if (options.power_off) system_kill(INIT_PROCESS, SIGNAL_TERMINATE);
    return 0;
}
