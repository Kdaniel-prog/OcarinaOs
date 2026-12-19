/* distribution/installer/mount_all.c — ocarina-mount: mounts the PARTUUID= lines of /etc/fstab and turns on their swap at boot (docs/desktop/installer.md#mounts-at-boot). */
#include "block_file.h"
#include "gpt_table.h"
#include "runtime.h"
#include "system.h"
#include "volumes.h"

#define FSTAB_PATH           "/etc/fstab"
#define FSTAB_CAPACITY       4096
#define FSTAB_LINE_LIMIT     16
#define FIELD_CAPACITY       64
#define PATH_CAPACITY        64
#define SYSTEM_BLOCK         "/sys/block"
#define DIRECTORY_BUFFER     2048
#define PARTUUID_PREFIX      "PARTUUID="
#define MODE_DIRECTORY       0755
#define EXIT_FAILURE_STATUS  1
#define UPPER_TO_LOWER       ('a' - 'A')

typedef struct {
    char guid[GUID_TEXT_SIZE];          /* lower case, as guid_to_text writes it */
    char point[FIELD_CAPACITY];          /* "none" for swap */
    int  swap, done;
} fstab_line_t;

typedef struct {
    fstab_line_t lines[FSTAB_LINE_LIMIT];
    int          count, failed;
} fstab_t;

static char fstab_text[FSTAB_CAPACITY];
static gpt_table_t table;
static fstab_t fstab;

static void lower_case(char *text) {
    for (; *text; text++) if (*text >= 'A' && *text <= 'Z') *text = (char)(*text + UPPER_TO_LOWER);
}

static const char *field_take(const char *cursor, char *field) {
    uint64_t length = 0;
    while (*cursor == ' ' || *cursor == '\t') cursor++;
    while (*cursor && *cursor != ' ' && *cursor != '\t' && *cursor != '\n') {
        if (length + 1 < FIELD_CAPACITY) field[length++] = *cursor;
        cursor++;
    }
    field[length] = '\0';
    return cursor;
}

/* PARTUUID=<guid> <mount point> <type> ...: other sources (LABEL=, /dev/...) are not used by ocarina-install and are skipped. */
static void line_parse(const char *line) {
    char source[FIELD_CAPACITY], point[FIELD_CAPACITY], type[FIELD_CAPACITY];
    field_take(field_take(field_take(line, source), point), type);
    lower_case(source);
    if (!text_starts_with(source, "partuuid=") || fstab.count >= FSTAB_LINE_LIMIT) return;
    fstab_line_t *entry = &fstab.lines[fstab.count];
    *entry = (fstab_line_t){ .swap = text_equal(type, "swap") };
    if (text_append(entry->guid, GUID_TEXT_SIZE, source + text_length(PARTUUID_PREFIX)) < 0) return;
    if (text_append(entry->point, FIELD_CAPACITY, point) < 0) return;
    fstab.count++;
}

static int fstab_read(void) {
    int64_t descriptor = system_open(FSTAB_PATH, OPEN_READ_ONLY, 0);
    if (descriptor < 0) return -1;
    int64_t length = system_read((int)descriptor, fstab_text, sizeof(fstab_text) - 1);
    system_close((int)descriptor);
    if (length < 0) return -1;
    fstab_text[length] = '\0';
    for (const char *line = fstab_text; *line;) {
        if (*line != '#') line_parse(line);
        while (*line && *line != '\n') line++;
        if (*line) line++;
    }
    return 0;
}

static void mount_log(const char *what, const char *point, const char *node) {
    log_line_t line;
    log_line_begin(&line, "[mount] ");
    log_line_add(&line, what);
    log_line_add(&line, point);
    log_line_add(&line, ": ");
    log_line_add(&line, node);
    log_line_emit(&line);
}

/* The kernel mounted every volume at /mnt/<device> at boot; it moves to its fstab place. */
static int automatic_mount_remove(const char *mount_point) { return system_umount(mount_point) < 0 ? -1 : 0; }

static void line_apply(fstab_line_t *entry, const char *node) {
    entry->done = 1;
    if (entry->swap) {
        if (system_swapon(node) < 0) { mount_log("FAILED: swap ", "", node); fstab.failed = 1; return; }
        mount_log("swap", "", node);
        return;
    }
    int64_t made = system_mkdir(entry->point, MODE_DIRECTORY);
    if ((made < 0 && made != -ERROR_EXISTS) || volumes_visit(node, automatic_mount_remove) < 0 || system_mount(node, entry->point, "auto") < 0) {
        mount_log("FAILED: ", entry->point, node);
        fstab.failed = 1;
        return;
    }
    mount_log("", entry->point, node);
}

/* One pass over the disk's GPT entries against every fstab line. */
static void disk_match(const char *name) {
    char disk_path[PATH_CAPACITY] = "/dev/";
    block_file_t disk;
    if (text_append(disk_path, PATH_CAPACITY, name) < 0 || block_file_open(&disk, disk_path) < 0) return;
    int readable = gpt_table_read(&disk, &table) == 0;
    block_file_close(&disk);
    for (int index = 0; readable && index < GPT_ENTRY_LIMIT; index++) {
        if (!gpt_entry_used(&table.entries[index])) continue;
        char guid[GUID_TEXT_SIZE], node[PATH_CAPACITY];
        guid_to_text(gpt_entry_unique_guid(&table.entries[index]), guid);
        for (int line = 0; line < fstab.count; line++)
            if (!fstab.lines[line].done && text_equal(fstab.lines[line].guid, guid) && partition_node_path(disk_path, (uint32_t)index + 1, node, PATH_CAPACITY) == 0)
                line_apply(&fstab.lines[line], node);
    }
}

static void disks_match(void) {
    uint8_t buffer[DIRECTORY_BUFFER];
    int64_t directory = system_open(SYSTEM_BLOCK, OPEN_READ_ONLY | OPEN_DIRECTORY, 0);
    if (directory < 0) return;
    for (int64_t bytes; (bytes = system_getdents((int)directory, buffer, sizeof(buffer))) > 0;)
        for (int64_t offset = 0; offset < bytes;) {
            const directory_record_t *record = (const directory_record_t *)(buffer + offset);
            offset += record->record_length;
            if (record->name[0] != '.') disk_match(record->name);
        }
    system_close((int)directory);
}

int program_main(int argc, char **argv);

int program_main(int argc, char **argv) {
    (void)argv;
    if (argc != 1) { log_message("usage: ocarina-mount"); return EXIT_FAILURE_STATUS; }
    if (fstab_read() < 0) return 0;
    disks_match();
    for (int line = 0; line < fstab.count; line++)
        if (!fstab.lines[line].done) { mount_log("FAILED: no partition for ", fstab.lines[line].point, fstab.lines[line].guid); fstab.failed = 1; }
    return fstab.failed ? EXIT_FAILURE_STATUS : 0;
}
