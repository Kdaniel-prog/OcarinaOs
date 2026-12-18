/* kernel/vfs/pstore/pstore.c — Linux fs/pstore: the panic dump (platform.c) and the /sys/fs/pstore directory (inode.c); docs/kernel/crash-capture.md. */
#include "pstore.h"
#include "pstore_backend.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "core/log/log.h"
#include "mm/heap/heap.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include <stddef.h>

#define PSTORE_KMSG_BYTES       10240   /* CONFIG_PSTORE_DEFAULT_KMSG_BYTES */
#define PSTORE_NAME_LENGTH      64      /* PSTORE_NAMELEN */
#define PSTORE_FILE_PERMISSIONS 0444
#define PSTORE_ROOT_PERMISSIONS 0750
#define READDIR_FIRST_RECORD    2       /* cursors 0 and 1 are "." and ".." */
#define NANOSECONDS_PER_SECOND  1000000000LL
#define PSTORE_INODE_BASE       (1ULL << 48)   /* own range: never equal to a ramfs inode number on the same device */

/* Same order as enum pstore_type_id. */
static const char *const type_names[] = {
    "dmesg", "mce", "console", "ftrace", "rtas", "powerpc-ofw", "powerpc-common", "pmsg", "powerpc-opal",
};
#define TYPE_NAME_COUNT (sizeof(type_names) / sizeof(type_names[0]))

static const pstore_backend_t *backend;
static char            *dump_buffer;   /* backend->buffer_size bytes, allocated with the backend */
static int32_t          oops_count;
static pstore_record_t *records;       /* bounded by the backend's storage: a linear list */
static uint64_t         next_sequence = 1;

/* ── Text helpers ─────────────────────────────────────────────────── */

void pstore_text_append(pstore_text_t *text, const char *string) {
    while (*string && text->length + 1 < text->capacity) text->text[text->length++] = *string++;
    text->text[text->length] = '\0';
}

void pstore_text_append_decimal(pstore_text_t *text, int64_t value) {
    char digits[21];
    int length = 0;
    uint64_t magnitude = value < 0 ? -(uint64_t)value : (uint64_t)value;
    do { digits[length++] = (char)('0' + magnitude % 10); magnitude /= 10; } while (magnitude);
    if (value < 0) digits[length++] = '-';
    char reversed[22];
    for (int index = 0; index < length; index++) reversed[index] = digits[length - 1 - index];
    reversed[length] = '\0';
    pstore_text_append(text, reversed);
}

const char *pstore_parse_decimal(const char *text, uint64_t *value) {
    if (*text < '0' || *text > '9') return NULL;
    for (*value = 0; *text >= '0' && *text <= '9'; text++) *value = *value * 10 + (uint64_t)(*text - '0');
    return text;
}

/* ── Panic dump (platform.c pstore_dump, reason KMSG_DUMP_PANIC) ───── */

void pstore_dump_panic(void) {
    if (!backend || !dump_buffer) return;
    log_dump_iterator_t iterator;
    log_dump_rewind(&iterator);
    oops_count++;
    int64_t now = system_timer_realtime_offset() + (int64_t)system_timer_nanoseconds();
    uint64_t total = 0;
    for (uint32_t part = 1; total < PSTORE_KMSG_BYTES; part++) {
        pstore_text_t header = { dump_buffer, 0, backend->buffer_size };
        pstore_text_append(&header, "Panic#");
        pstore_text_append_decimal(&header, oops_count);
        pstore_text_append(&header, " Part");
        pstore_text_append_decimal(&header, part);
        pstore_text_append(&header, "\n");
        uint64_t length = log_dump_read_backward(&iterator, dump_buffer + header.length, backend->buffer_size - header.length);
        if (!length) break;
        pstore_record_t record = {
            .type = PSTORE_TYPE_DMESG, .part = part, .count = oops_count, .size = header.length + length,
            .time_seconds = now / NANOSECONDS_PER_SECOND, .time_nanoseconds = (uint64_t)(now % NANOSECONDS_PER_SECOND),
        };
        backend->write(&record, dump_buffer);
        total += record.size;
    }
}

/* ── /sys/fs/pstore (inode.c) ──────────────────────────────────────── */

static void record_free(pstore_record_t *record) {
    kfree(record->data);
    kfree(record->backend_data);
    kfree(record);
}

static int64_t record_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    pstore_record_t *record = vnode->private;
    if (offset >= record->size) return 0;
    if (length > record->size - offset) length = record->size - offset;
    for (uint64_t index = 0; index < length; index++) ((char *)buffer)[index] = record->data[offset + index];
    return (int64_t)length;
}

/* An unlinked record goes with its last open file. */
static void record_release(vnode_t *vnode) {
    if (vnode_release_finish(vnode) && vnode->link_count == 0) record_free(vnode->private);
}

static vnode_ops_t record_ops = { .read = record_read, .release = record_release };

static void record_name(const pstore_record_t *record, char *name) {
    pstore_text_t text = { name, 0, PSTORE_NAME_LENGTH };
    pstore_text_append(&text, record->type < TYPE_NAME_COUNT ? type_names[record->type] : "unknown");
    pstore_text_append(&text, "-");
    pstore_text_append(&text, backend->name);
    pstore_text_append(&text, "-");
    pstore_text_append_decimal(&text, (int64_t)record->id);
    if (record->compressed) pstore_text_append(&text, ".enc.z");
}

static int names_equal(const char *left, const char *right) {
    while (*left && *left == *right) { left++; right++; }
    return *left == *right;
}

static pstore_record_t **record_link_find(const char *name) {
    char candidate[PSTORE_NAME_LENGTH];
    for (pstore_record_t **link = &records; *link; link = &(*link)->next) {
        record_name(*link, candidate);
        if (names_equal(candidate, name)) return link;
    }
    return NULL;
}

static int directory_lookup(vnode_t *directory, const char *name, vnode_t **out) {
    (void)directory;
    pstore_record_t **link = record_link_find(name);
    if (!link) return VFS_ERROR_NOT_FOUND;
    vnode_retain(&(*link)->vnode);
    *out = &(*link)->vnode;
    return 0;
}

static int directory_readdir(vnode_t *directory, uint64_t *cursor, vfs_directory_entry_t *entry) {
    if (*cursor < READDIR_FIRST_RECORD) {
        entry->inode_number = directory->inode_number;
        entry->type = VFS_TYPE_DIR;
        entry->name[0] = '.'; entry->name[1] = *cursor ? '.' : '\0'; entry->name[2] = '\0';
        (*cursor)++;
        return 1;
    }
    pstore_record_t *record = records;
    while (record && record->sequence <= *cursor - READDIR_FIRST_RECORD) record = record->next;
    if (!record) return 0;
    entry->inode_number = record->vnode.inode_number;
    entry->type = VFS_TYPE_REG;
    record_name(record, entry->name);
    *cursor = record->sequence + READDIR_FIRST_RECORD;
    return 1;
}

/* Linux pstore_unlink: the backend copy is erased at once, the file's data stays until its last reference. */
static int directory_unlink(vnode_t *directory, const char *name, int remove_directory) {
    (void)directory;
    if (remove_directory) return VFS_ERROR_NOT_DIRECTORY;
    pstore_record_t **link = record_link_find(name);
    if (!link) return VFS_ERROR_NOT_FOUND;
    pstore_record_t *record = *link;
    int result = backend->erase(record);
    if (result < 0) return result;
    *link = record->next;
    record->vnode.link_count = 0;
    vnode_retain(&record->vnode);
    vnode_release(&record->vnode);
    return 0;
}

static vnode_ops_t directory_ops = { .lookup = directory_lookup, .readdir = directory_readdir, .unlink = directory_unlink };

void pstore_record_add(const pstore_record_t *found) {
    pstore_record_t *record = kmalloc(sizeof(pstore_record_t));
    if (!record) { kfree(found->data); kfree(found->backend_data); return; }
    *record = *found;
    record->next = NULL;
    record->sequence = next_sequence++;
    record->vnode = (vnode_t){
        .type = VFS_TYPE_REG, .permissions = PSTORE_FILE_PERMISSIONS, .link_count = 1, .size = record->size,
        .inode_number = PSTORE_INODE_BASE + record->sequence, .modification_time = record->time_seconds, .ops = &record_ops, .private = record,
    };
    pstore_record_t **tail = &records;
    while (*tail) tail = &(*tail)->next;
    *tail = record;
}

static vnode_t *directory_ensure(vnode_t *parent, const char *name) {
    vnode_t *existing = ramfs_child(parent, name);
    return existing ? existing : ramfs_mkdir(parent, name);
}

void pstore_initialize(vnode_t *sys_directory) {
    vnode_t *filesystems = sys_directory ? directory_ensure(sys_directory, "fs") : NULL;
    vnode_t *root = filesystems ? ramfs_create_node(filesystems, "pstore", VFS_TYPE_DIR, &directory_ops, NULL) : NULL;
    if (!root) return;
    root->permissions = PSTORE_ROOT_PERMISSIONS;
    backend = pstore_erst_initialize();
    if (!backend) backend = pstore_efi_initialize();
    if (!backend) backend = pstore_ram_initialize();
    if (!backend) {
        serial_puts("[pstore] no persistent storage backend: panic logs are not kept\n");
        return;
    }
    dump_buffer = kmalloc(backend->buffer_size);
    uint64_t record_count = 0;
    for (pstore_record_t *record = records; record; record = record->next) record_count++;
    serial_puts("[pstore] Registered ");
    serial_puts(backend->name);
    serial_puts(" as persistent store backend\n");
    if (!record_count) return;
    serial_puts("[pstore] previous boot crashed: ");
    serial_put_decimal(record_count);
    serial_puts(" record(s) in /sys/fs/pstore\n");
}
