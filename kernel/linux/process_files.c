/* kernel/linux/process_files.c — Linux /proc files about processes and memory policy (see docs/linux-abi.md, "proc"). */
#include "process_files.h"
#include "task.h"
#include "../../kernel/vfs/ramfs.h"
#include "../../kernel/lib/text.h"
#include "../../kernel/mm/reclaim.h"
#include "../../kernel/mm/overcommit.h"
#include "../../kernel/mm/pressure.h"
#include "../../kernel/mm/swap.h"
#include "out_of_memory.h"
#include "fd.h"
#include "filesystem_information.h"

#define GENERATED_FILE_CAPACITY 1024
#define KILOBYTES_PER_PAGE      4
#define BYTES_PER_KILOBYTE      1024
#define STATUS_VALUE_WIDTH      8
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

static void status_line(text_t *text, const char *key, uint64_t kilobytes) {
    text_append(text, key);
    text_append_character(text, '\t');
    text_append_decimal_padded(text, (uint64_t)kilobytes, STATUS_VALUE_WIDTH);
    text_append(text, " kB\n");
}

/* /proc/self/status: the lines ps, top and glibc users read; memory sizes come from the region counters and a page walk. */
static uint64_t status_text(text_t *text) {
    linux_process_t *process = linux_current_process();
    address_space_t *space = process->address_space;
    address_space_usage_t usage = { 0 };
    if (space) address_space_usage(space, &usage);
    text_append(text, "Name:\t");
    text_append(text, process->command_name);
    text_append(text, "\nState:\tR (running)\nPid:\t");
    text_append_signed_decimal(text, linux_pid(process));
    text_append(text, "\nPPid:\t");
    text_append_signed_decimal(text, process->parent ? linux_pid(process->parent) : 0);
    text_append_character(text, '\n');
    status_line(text, "VmSize:", space ? space->total_bytes / BYTES_PER_KILOBYTE : 0);
    status_line(text, "VmLck:", space ? space->locked_bytes / BYTES_PER_KILOBYTE : 0);
    status_line(text, "VmRSS:", usage.resident_pages * KILOBYTES_PER_PAGE);
    status_line(text, "VmData:", space ? space->data_bytes / BYTES_PER_KILOBYTE : 0);
    status_line(text, "VmPTE:", usage.page_table_pages * KILOBYTES_PER_PAGE);
    status_line(text, "VmSwap:", usage.swapped_pages * KILOBYTES_PER_PAGE);
    return text->length;
}

static int64_t status_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    return generated_read(status_text, buffer, offset, length);
}

static vnode_ops_t status_operations = { .read = status_read };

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

/* ── /proc/self/oom_score and oom_score_adj ── */

static uint64_t oom_score_text(text_t *text) {
    text_append_signed_decimal(text, linux_out_of_memory_score(linux_current_process()));
    text_append_character(text, '\n');
    return text->length;
}

static int64_t oom_score_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    return generated_read(oom_score_text, buffer, offset, length);
}

static uint64_t oom_score_adjust_text(text_t *text) {
    text_append_signed_decimal(text, linux_current_process()->oom_score_adjust);
    text_append_character(text, '\n');
    return text->length;
}

static int64_t oom_score_adjust_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    return generated_read(oom_score_adjust_text, buffer, offset, length);
}

/* Linux: lowering the adjustment needs CAP_SYS_RESOURCE (root here). */
static int64_t oom_score_adjust_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length) {
    static const setting_t range = { NULL, OOM_SCORE_ADJUST_MINIMUM, OOM_SCORE_ADJUST_MAXIMUM };
    (void)vnode;
    linux_process_t *process = linux_current_process();
    int64_t value;
    if (offset || decimal_parse(buffer, length, &range, &value) < 0) return -EINVAL;
    if (value < process->oom_score_adjust && !capable(CAP_SYS_RESOURCE)) return -EACCES;
    process->oom_score_adjust = (int16_t)value;
    return (int64_t)length;
}

static vnode_ops_t oom_score_operations = { .read = oom_score_read };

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
static vnode_ops_t oom_score_adjust_operations = {
    .read = oom_score_adjust_read, .write = oom_score_adjust_write, .truncate = setting_truncate,
};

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
    vnode_t *self_directory = ramfs_child(proc_directory, "self");
    if (self_directory) {
        ramfs_create_node(self_directory, "status", VFS_TYPE_REG, &status_operations, NULL);
        ramfs_create_node(self_directory, "oom_score", VFS_TYPE_REG, &oom_score_operations, NULL);
        ramfs_create_node(self_directory, "oom_score_adj", VFS_TYPE_REG, &oom_score_adjust_operations, NULL);
    }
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
