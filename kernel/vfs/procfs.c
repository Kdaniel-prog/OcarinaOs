#include "procfs.h"
#include "version.h"
#include "version.h"
#include "ramfs.h"
#include "serial.h"
#include "mm/memory_report.h"
#include "core/panic.h"

#define GENERATED_FILE_CAPACITY 1024

/* Version string returned by /proc/version */
#define PROC_VERSION_STR \
    "OcarinaOs version 0.5 (ocarina@kernel) (gcc 13) #1 SMP\n"

/* ── /proc/version ───────────────────────────────────────────────── */

static const char version_data[] = PROC_VERSION_STR;

static int64_t version_read(vnode_t *vn, void *buf, uint64_t off, uint64_t len) {
    (void)vn;
    const uint8_t *src = (const uint8_t *)version_data;
    uint64_t total = sizeof(version_data) - 1;   /* exclude NUL */
    if (off >= total) return 0;
    uint64_t avail = total - off;
    if (len > avail) len = avail;
    uint8_t *dst = (uint8_t *)buf;
    for (uint64_t i = 0; i < len; i++) dst[i] = src[off + i];
    return (int64_t)len;
}

static vnode_ops_t version_ops = { .read = version_read };

/* ── /proc/self/status (minimal stub) ───────────────────────────── */

static const char status_data[] =
    "Name:\tocarina\n"
    "State:\tR (running)\n"
    "Pid:\t1\n"
    "PPid:\t0\n"
    "VmSize:\t0 kB\n";

static int64_t status_read(vnode_t *vn, void *buf, uint64_t off, uint64_t len) {
    (void)vn;
    const uint8_t *src = (const uint8_t *)status_data;
    uint64_t total = sizeof(status_data) - 1;
    if (off >= total) return 0;
    uint64_t avail = total - off;
    if (len > avail) len = avail;
    uint8_t *dst = (uint8_t *)buf;
    for (uint64_t i = 0; i < len; i++) dst[i] = src[off + i];
    return (int64_t)len;
}

static vnode_ops_t status_ops = { .read = status_read };

/* ── /proc/meminfo and /proc/memory_tags, generated on every read ───── */

typedef uint64_t (*text_generator_t)(char *buffer, uint64_t capacity);

static int64_t generated_read(text_generator_t generate, void *buffer, uint64_t offset, uint64_t length) {
    char text[GENERATED_FILE_CAPACITY];
    uint64_t total = generate(text, sizeof(text));
    if (offset >= total) return 0;
    if (length > total - offset) length = total - offset;
    for (uint64_t index = 0; index < length; index++) ((char *)buffer)[index] = text[offset + index];
    return (int64_t)length;
}

static int64_t meminfo_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    return generated_read(memory_report_meminfo, buffer, offset, length);
}

static int64_t memory_tags_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    return generated_read(memory_report_tags, buffer, offset, length);
}

static vnode_ops_t meminfo_ops     = { .read = meminfo_read };
static vnode_ops_t memory_tags_ops = { .read = memory_tags_read };

/* ── /proc/sysrq-trigger: the first byte written is the command, as in Linux ── */

static int64_t sysrq_trigger_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode; (void)offset;
    if (length) sysrq_handle(*(const char *)buffer);
    return (int64_t)length;
}

/* Shells open it with O_TRUNC ("echo c > /proc/sysrq-trigger"), which must succeed. */
static int sysrq_trigger_truncate(vnode_t *vnode, uint64_t size) {
    (void)vnode; (void)size;
    return 0;
}

static vnode_ops_t sysrq_trigger_ops = { .write = sysrq_trigger_write, .truncate = sysrq_trigger_truncate };

/* ── Public init ─────────────────────────────────────────────────── */

void procfs_init(vnode_t *proc_dir) {
    ramfs_create_node(proc_dir, "version", VFS_TYPE_REG, &version_ops, NULL);
    ramfs_create_node(proc_dir, "meminfo", VFS_TYPE_REG, &meminfo_ops, NULL);
    ramfs_create_node(proc_dir, "memory_tags", VFS_TYPE_REG, &memory_tags_ops, NULL);
    ramfs_create_node(proc_dir, "sysrq-trigger", VFS_TYPE_REG, &sysrq_trigger_ops, NULL);

    /* /proc/self sub-directory */
    vnode_t *self_dir = ramfs_mkdir(proc_dir, "self");
    if (self_dir)
        ramfs_create_node(self_dir, "status", VFS_TYPE_REG, &status_ops, NULL);

    serial_puts("[VFS] procfs: /proc/version /proc/meminfo /proc/memory_tags /proc/sysrq-trigger /proc/self/status registered.\n");
}
