/* kernel/compatibility/linux/process/proc/process_files.c — Linux /proc files about processes and memory policy (see docs/kernel/linux-abi.md, "proc"). */
#include "process_files.h"
#include "compatibility/linux/memory/reclaim/out_of_memory.h"
#include "process_filesystem.h"
#include "compatibility/linux/system/system_statistics.h"
#include "compatibility/linux/process/task.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "lib/text/text.h"
#include "mm/reclaim/reclaim.h"
#include "mm/reclaim/overcommit.h"
#include "mm/reclaim/pressure.h"
#include "mm/reclaim/swap/swap.h"
#include "compatibility/linux/file/fd.h"
#include "compatibility/linux/file/filesystem/filesystem_information.h"

#define GENERATED_FILE_CAPACITY 1024
#define SETTING_TEXT_MAXIMUM    24
#define OVERCOMMIT_RATIO_MAXIMUM 10000

typedef uint64_t (*text_generator_t)(text_t *text);

static int64_t generated_read(text_generator_t generate, void *buffer, uint64_t offset, uint64_t length) {
    char content[GENERATED_FILE_CAPACITY];
    text_t text = TEXT_INITIALIZER(content);
    uint64_t total = generate(&text);
    if (offset >= total) return 0;
    if (length > total - offset) length = total - offset;
    memory_copy(buffer, content + offset, length);
    return (int64_t)length;
}

/* ── Integer settings (/proc/sys/vm/...): read as "value\n", written as a decimal in [minimum, maximum] ── */

typedef struct {
    int64_t *value;
    int64_t  minimum, maximum;
} setting_t;

static int64_t setting_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    const setting_t *setting = vnode->private;
    char content[SETTING_TEXT_MAXIMUM];
    text_t text = TEXT_INITIALIZER(content);
    text_append_signed_decimal(&text, *setting->value);
    text_append_character(&text, '\n');
    uint64_t total = text.length;
    if (offset >= total) return 0;
    if (length > total - offset) length = total - offset;
    memory_copy(buffer, content + offset, length);
    return (int64_t)length;
}

/* "-12\n" style decimal in [minimum, maximum], written at offset 0 (echo); 0 or -EINVAL. */
static int decimal_parse(const char *text, uint64_t length, const setting_t *range, int64_t *value) {
    uint64_t index = 0;
    int negative = length && text[0] == '-';
    index += (uint64_t)negative;
    int64_t magnitude_limit = range->maximum > -range->minimum ? range->maximum : -range->minimum;
    *value = 0;
    if (index >= length || text[index] < '0' || text[index] > '9') return -EINVAL;
    for (; index < length && text[index] >= '0' && text[index] <= '9' && *value <= magnitude_limit; index++)
        *value = *value * 10 + (text[index] - '0');
    if (negative) *value = -*value;
    while (index < length && (text[index] == '\n' || text[index] == ' ')) index++;
    return index == length && *value >= range->minimum && *value <= range->maximum ? 0 : -EINVAL;
}

static int64_t setting_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length) {
    const setting_t *setting = vnode->private;
    int64_t value;
    if (offset || decimal_parse(buffer, length, setting, &value) < 0) return -EINVAL;
    *setting->value = value;
    return (int64_t)length;
}

static int setting_truncate(vnode_t *vnode, uint64_t size) { (void)vnode; (void)size; return 0; }   /* echo opens with O_TRUNC */

static vnode_ops_t setting_operations = { .read = setting_read, .write = setting_write, .truncate = setting_truncate };

/* ── /proc/vmstat: the counters of memory events (Linux one "name value" line each) ── */

static uint64_t vmstat_text(text_t *text) {
    text_append(text, "oom_kill ");
    text_append_decimal(text, linux_out_of_memory_kill_count());
    text_append_character(text, '\n');
    return text->length;
}

static int64_t vmstat_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    return generated_read(vmstat_text, buffer, offset, length);
}

static vnode_ops_t vmstat_operations = { .read = vmstat_read };

/* ── /proc/swaps ── */

static uint64_t swaps_text(text_t *text) { return swap_format_areas(text); }

static int64_t swaps_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    return generated_read(swaps_text, buffer, offset, length);
}

static vnode_ops_t swaps_operations = { .read = swaps_read };

/* ── /proc/pressure/memory: each open file may hold one trigger and polls POLLPRI for it (Linux PSI) ── */

static linux_wait_queue_t pressure_waiters;

static uint64_t pressure_text(text_t *text) { return pressure_format(text); }

static int64_t pressure_file_read(open_file_t *file, void *buffer, uint64_t count) {
    int64_t result = generated_read(pressure_text, buffer, file->position, count);
    if (result > 0) file->position += (uint64_t)result;
    return result;
}

static int64_t pressure_file_write(open_file_t *file, const void *buffer, uint64_t count) {
    if (file->private_data) return -EBUSY;
    int error = 0;
    file->private_data = pressure_trigger_create(buffer, count, &error);
    return file->private_data ? (int64_t)count : error;
}

static int pressure_file_poll(open_file_t *file, poll_table_t *table) {
    if (!file->private_data) return POLLIN | POLLOUT | POLLERR | POLLPRI;
    poll_wait(table, &pressure_waiters);
    return pressure_trigger_take_event(file->private_data) ? POLLPRI : 0;
}

static void pressure_file_release(open_file_t *file) {
    if (file->private_data) pressure_trigger_destroy(file->private_data);
    vnode_file_release(file);
}

static const file_operations_t pressure_file_operations = {
    .read = pressure_file_read, .write = pressure_file_write, .poll = pressure_file_poll, .release = pressure_file_release,
};

static int pressure_node_open(vnode_t *vnode, open_file_t *file) {
    (void)vnode;
    file->operations = &pressure_file_operations;
    return 0;
}

static vnode_ops_t pressure_node_operations = { .open = pressure_node_open };

/* Called after a stall that fired a trigger, possibly with spinlocks held: the services thread wakes the pollers. */
static void pressure_notify(void) { linux_wait_queue_wake_deferred(&pressure_waiters, POLLPRI); }

static setting_t swappiness_setting       = { &reclaim_swappiness, 0, 200 };
static setting_t overcommit_memory_setting = { &overcommit_memory, OVERCOMMIT_GUESS, OVERCOMMIT_NEVER };
static setting_t overcommit_ratio_setting  = { &overcommit_ratio, 0, OVERCOMMIT_RATIO_MAXIMUM };

void linux_process_files_initialize(vnode_t *proc_directory) {
    process_filesystem_initialize(proc_directory);
    system_statistics_initialize(proc_directory);
    ramfs_create_node(proc_directory, "swaps", VFS_TYPE_REG, &swaps_operations, NULL);
    ramfs_create_node(proc_directory, "vmstat", VFS_TYPE_REG, &vmstat_operations, NULL);
    vnode_t *pressure_directory = ramfs_mkdir(proc_directory, "pressure");
    if (pressure_directory) ramfs_create_node(pressure_directory, "memory", VFS_TYPE_REG, &pressure_node_operations, NULL);
    pressure_set_trigger_notify(pressure_notify);
    linux_filesystem_information_initialize(proc_directory);
    vnode_t *system_directory = ramfs_child(proc_directory, "sys");
    vnode_t *vm_directory = system_directory ? ramfs_mkdir(system_directory, "vm") : NULL;
    if (!vm_directory) return;
    ramfs_create_node(vm_directory, "swappiness", VFS_TYPE_REG, &setting_operations, &swappiness_setting);
    ramfs_create_node(vm_directory, "overcommit_memory", VFS_TYPE_REG, &setting_operations, &overcommit_memory_setting);
    ramfs_create_node(vm_directory, "overcommit_ratio", VFS_TYPE_REG, &setting_operations, &overcommit_ratio_setting);
}
