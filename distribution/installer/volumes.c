/* distribution/installer/volumes.c — the mounted volumes of the target disk, read from /proc/mounts (docs/desktop/installer.md). */
#include "volumes.h"
#include "runtime.h"
#include "system.h"

#define MOUNTS_FILE      "/proc/mounts"
#define MOUNTS_CAPACITY  16384
#define PATH_CAPACITY    256

typedef int (*volume_visit_t)(const char *mount_point);

static char mounts_text[MOUNTS_CAPACITY];

static int is_digit(char character) { return character >= '0' && character <= '9'; }

/* /dev/vda owns /dev/vda and /dev/vda1, /dev/nvme0n1 owns /dev/nvme0n1p2; /dev/nvme0n12 is another disk. */
static int source_on_disk(const char *source, const char *disk) {
    if (!text_starts_with(source, disk)) return 0;
    const char *rest = source + text_length(disk);
    if (text_ends_with_digit(disk)) {
        if (*rest == '\0') return 1;
        if (*rest++ != 'p' || !is_digit(*rest)) return 0;
    }
    while (is_digit(*rest)) rest++;
    return *rest == '\0';
}

/* Copies the next space-separated field of *cursor into field. */
static void field_take(const char **cursor, char *field) {
    uint64_t length = 0;
    while (**cursor == ' ') (*cursor)++;
    while (**cursor && **cursor != ' ' && **cursor != '\n') {
        if (length < PATH_CAPACITY - 1) field[length++] = **cursor;
        (*cursor)++;
    }
    field[length] = '\0';
}

/* Calls visit with the mount point of every volume of disk; the count visited, or -1 on the first failure. */
static int volumes_visit(const char *disk, volume_visit_t visit) {
    int64_t descriptor = system_open(MOUNTS_FILE, OPEN_READ_ONLY, 0);
    if (descriptor < 0) return -1;
    int64_t length = system_read((int)descriptor, mounts_text, sizeof(mounts_text) - 1);
    system_close((int)descriptor);
    if (length < 0) return -1;
    mounts_text[length] = '\0';
    int count = 0;
    for (const char *cursor = mounts_text; *cursor; ) {
        char source[PATH_CAPACITY], mount_point[PATH_CAPACITY];
        field_take(&cursor, source);
        field_take(&cursor, mount_point);
        while (*cursor && *cursor++ != '\n') {}
        if (!source_on_disk(source, disk)) continue;
        if (visit && visit(mount_point) < 0) return -1;
        count++;
    }
    return count;
}

int volumes_mounted(const char *disk) { return volumes_visit(disk, NULL); }

static int volume_unmount(const char *mount_point) {
    if (system_umount(mount_point) < 0) return -1;
    log_line_t line;
    log_line_begin(&line, "[installer] unmounted ");
    log_line_add(&line, mount_point);
    log_line_emit(&line);
    return 0;
}

int volumes_unmount(const char *disk) { return volumes_visit(disk, volume_unmount) < 0 ? -1 : 0; }
