/* kernel/linux/process_files.c — Linux /proc files about processes and memory policy (see docs/linux-abi.md, "proc"). */
#include "process_files.h"
#include "task.h"
#include "../../kernel/vfs/ramfs.h"
#include "../../kernel/lib/text.h"
#include "../../kernel/mm/reclaim.h"

#define GENERATED_FILE_CAPACITY 1024
#define KILOBYTES_PER_PAGE      4
#define BYTES_PER_KILOBYTE      1024
#define STATUS_VALUE_WIDTH      8
#define SETTING_TEXT_MAXIMUM    24

typedef uint64_t (*text_generator_t)(text_t *text);

static int64_t generated_read(text_generator_t generate, void *buffer, uint64_t offset, uint64_t length) {
    char content[GENERATED_FILE_CAPACITY];
    text_t text = { content, sizeof(content), 0 };
    uint64_t total = generate(&text);
    if (offset >= total) return 0;
    if (length > total - offset) length = total - offset;
    memory_copy(buffer, content + offset, length);
    return (int64_t)length;
}

static void status_line(text_t *text, const char *key, uint64_t kilobytes) {
    text_string(text, key);
    text_character(text, '\t');
    text_decimal(text, (int64_t)kilobytes, STATUS_VALUE_WIDTH);
    text_string(text, " kB\n");
}

/* /proc/self/status: the lines ps, top and glibc users read; memory sizes come from the region counters and a page walk. */
static uint64_t status_text(text_t *text) {
    linux_process_t *process = linux_current_process();
    address_space_t *space = process->address_space;
    address_space_usage_t usage = { 0 };
    if (space) address_space_usage(space, &usage);
    text_string(text, "Name:\t");
    text_string(text, process->command_name);
    text_string(text, "\nState:\tR (running)\nPid:\t");
    text_decimal(text, linux_pid(process), 0);
    text_string(text, "\nPPid:\t");
    text_decimal(text, process->parent ? linux_pid(process->parent) : 0, 0);
    text_character(text, '\n');
    status_line(text, "VmSize:", space ? space->total_bytes / BYTES_PER_KILOBYTE : 0);
    status_line(text, "VmLck:", space ? space->locked_bytes / BYTES_PER_KILOBYTE : 0);
    status_line(text, "VmRSS:", usage.resident_pages * KILOBYTES_PER_PAGE);
    status_line(text, "VmData:", space ? space->data_bytes / BYTES_PER_KILOBYTE : 0);
    status_line(text, "VmPTE:", usage.page_table_pages * KILOBYTES_PER_PAGE);
    status_line(text, "VmSwap:", usage.swapped_pages * KILOBYTES_PER_PAGE);
    return text_finish(text);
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
    text_t text = { content, sizeof(content), 0 };
    text_decimal(&text, *setting->value, 0);
    text_character(&text, '\n');
    uint64_t total = text_finish(&text);
    if (offset >= total) return 0;
    if (length > total - offset) length = total - offset;
    memory_copy(buffer, content + offset, length);
    return (int64_t)length;
}

static int64_t setting_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length) {
    const setting_t *setting = vnode->private;
    const char *text = buffer;
    uint64_t index = 0;
    int negative = length && text[0] == '-';
    index += (uint64_t)negative;
    int64_t value = 0;
    if (offset || index >= length || text[index] < '0' || text[index] > '9') return -EINVAL;
    for (; index < length && text[index] >= '0' && text[index] <= '9' && value <= setting->maximum; index++)
        value = value * 10 + (text[index] - '0');
    if (negative) value = -value;
    while (index < length && (text[index] == '\n' || text[index] == ' ')) index++;
    if (index != length || value < setting->minimum || value > setting->maximum) return -EINVAL;
    *setting->value = value;
    return (int64_t)length;
}

static int setting_truncate(vnode_t *vnode, uint64_t size) { (void)vnode; (void)size; return 0; }   /* echo opens with O_TRUNC */

static vnode_ops_t setting_operations = { .read = setting_read, .write = setting_write, .truncate = setting_truncate };

static setting_t swappiness_setting = { &reclaim_swappiness, 0, 200 };

void linux_process_files_initialize(vnode_t *proc_directory) {
    vnode_t *self_directory = ramfs_child(proc_directory, "self");
    if (self_directory) ramfs_create_node(self_directory, "status", VFS_TYPE_REG, &status_operations, NULL);
    vnode_t *system_directory = ramfs_child(proc_directory, "sys");
    vnode_t *vm_directory = system_directory ? ramfs_mkdir(system_directory, "vm") : NULL;
    if (vm_directory) ramfs_create_node(vm_directory, "swappiness", VFS_TYPE_REG, &setting_operations, &swappiness_setting);
}
