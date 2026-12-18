#include "procfs.h"
#include "version.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "lib/memory.h"
#include "hal/platform/serial.h"
#include "mm/heap/memory_report.h"
#include "core/panic/panic.h"
#include "net/tcp/tcp.h"
#include "net/ip/route.h"
#include "net/core/network_procfs.h"
#include "net/core/network_lock.h"
#include "core/panic/panic.h"
#include "core/boot_parameters.h"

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

/* ── /proc/cmdline: the kernel command line and a newline, as on Linux ── */

static int64_t cmdline_read(vnode_t *vn, void *buf, uint64_t off, uint64_t len) {
    (void)vn;
    const char *text = boot_parameters_text();
    uint64_t total = 0;
    while (text && text[total]) total++;
    total++;   /* the newline stands where the NUL is */
    if (off >= total) return 0;
    if (len > total - off) len = total - off;
    uint8_t *dst = (uint8_t *)buf;
    for (uint64_t i = 0; i < len; i++) dst[i] = off + i + 1 == total ? '\n' : (uint8_t)text[off + i];
    return (int64_t)len;
}

static vnode_ops_t cmdline_ops = { .read = cmdline_read };

/* ── /proc/meminfo and /proc/memory_tags, generated on every read ───── */

typedef uint64_t (*text_generator_t)(char *buffer, uint64_t capacity);

static int64_t generated_read(text_generator_t generate, void *buffer, uint64_t offset, uint64_t length) {
    char text[GENERATED_FILE_CAPACITY];
    uint64_t total = generate(text, sizeof(text));
    if (offset >= total) return 0;
    if (length > total - offset) length = total - offset;
    memory_copy(buffer, text + offset, length);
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

/* ── /proc/sys/net/ipv4/tcp_ocarina_debug_drop_percent: TCP drops this share of received segments (tests) ── */

static uint64_t drop_percent_text(char *buffer, uint64_t capacity) {
    uint32_t value = tcp_debug_drop_percent;
    char digits[4];
    uint64_t count = 0, length = 0;
    do { digits[count++] = (char)('0' + value % 10); value /= 10; } while (value && count < sizeof(digits));
    while (count && length + 1 < capacity) buffer[length++] = digits[--count];
    buffer[length++] = '\n';
    return length;
}

static int64_t drop_percent_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    return generated_read(drop_percent_text, buffer, offset, length);
}

static int64_t drop_percent_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode; (void)offset;
    uint32_t value = 0;
    for (uint64_t index = 0; index < length && ((const char *)buffer)[index] >= '0' && ((const char *)buffer)[index] <= '9'; index++)
        value = value * 10 + (uint32_t)(((const char *)buffer)[index] - '0');
    if (value > 100) return -22;   // EINVAL
    tcp_debug_drop_percent = value;
    return (int64_t)length;
}

/* Shells open with O_TRUNC; sysctls and sysrq-trigger ignore it, as on Linux. */
static int truncate_ignored(vnode_t *vnode, uint64_t size) { (void)vnode; (void)size; return 0; }

static vnode_ops_t drop_percent_ops = { .read = drop_percent_read, .write = drop_percent_write, .truncate = truncate_ignored };

/* ── /proc/sysrq-trigger: the crash key of Linux's magic SysRq, used by the crash-capture test (docs/kernel/crash-capture.md) ── */

#define SYSRQ_TRIGGER_PERMISSIONS 0200

static int64_t sysrq_trigger_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode; (void)offset;
    if (length) sysrq_handle(*(const char *)buffer);
    return (int64_t)length;
}

static vnode_ops_t sysrq_trigger_ops = { .write = sysrq_trigger_write, .truncate = truncate_ignored };

/* ── /proc/net/route: the main IPv4 routing table in Linux's fixed 128-byte lines (busybox route, netstat -r) ── */

#define ROUTE_LINE_LENGTH 128
#define RTF_UP      0x1
#define RTF_GATEWAY 0x2

typedef struct { char *text; uint32_t length; } route_line_t;

static void line_append(route_line_t *line, const char *text) {
    while (*text && line->length < ROUTE_LINE_LENGTH - 1) line->text[line->length++] = *text++;
}

static void line_append_hex(route_line_t *line, uint32_t value, int digits) {
    char hex[9];
    for (int index = digits - 1; index >= 0; index--, value >>= 4) hex[index] = "0123456789ABCDEF"[value & 0xF];
    hex[digits] = 0;
    line_append(line, hex);
}

static void line_append_decimal(route_line_t *line, uint32_t value) {
    char digits[11];
    int count = 0;
    do { digits[count++] = (char)('0' + value % 10); value /= 10; } while (value);
    char text[11];
    for (int index = 0; index < count; index++) text[index] = digits[count - 1 - index];
    text[count] = 0;
    line_append(line, text);
}

/* Line 0 is the header, line n the route at position n - 1; both are padded with spaces to 127 bytes plus '\n'. */
static void route_line(int number, char *text) {
    route_line_t line = { text, 0 };
    if (number == 0) {
        line_append(&line, "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT");
    } else {
        const route_t *route = route_at(number - 1);
        network_interface_t *interface = network_interface_find(route->interface_index);
        line_append(&line, interface ? interface->name : "*");
        line_append(&line, "\t"); line_append_hex(&line, route->destination, 8);
        line_append(&line, "\t"); line_append_hex(&line, route->gateway, 8);
        line_append(&line, "\t"); line_append_hex(&line, RTF_UP | (route->gateway ? RTF_GATEWAY : 0), 4);
        line_append(&line, "\t0\t0\t"); line_append_decimal(&line, route->metric);
        line_append(&line, "\t"); line_append_hex(&line, ip4_prefix_mask(route->prefix_length), 8);
        line_append(&line, "\t0\t0\t0");
    }
    while (line.length < ROUTE_LINE_LENGTH - 1) text[line.length++] = ' ';
    text[ROUTE_LINE_LENGTH - 1] = '\n';
}

static int64_t route_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    network_lock_acquire();
    uint64_t total = (uint64_t)(route_count() + 1) * ROUTE_LINE_LENGTH, copied = 0;
    char text[ROUTE_LINE_LENGTH];
    while (copied < length && offset + copied < total) {
        uint64_t position = offset + copied;
        route_line((int)(position / ROUTE_LINE_LENGTH), text);
        uint64_t start = position % ROUTE_LINE_LENGTH;
        uint64_t piece = ROUTE_LINE_LENGTH - start < length - copied ? ROUTE_LINE_LENGTH - start : length - copied;
        for (uint64_t index = 0; index < piece; index++) ((char *)buffer)[copied + index] = text[start + index];
        copied += piece;
    }
    network_lock_release();
    return (int64_t)copied;
}

static vnode_ops_t route_ops = { .read = route_read };

/* ── Public init ─────────────────────────────────────────────────── */

static vnode_t *proc_root;

/* The /proc directory at the slash-separated path; create makes the missing ones. */
static vnode_t *directory_walk(const char *directory, int create) {
    vnode_t *parent = proc_root;
    char component[VFS_NAME_MAX + 1];
    while (parent && *directory) {
        uint32_t length = 0;
        while (directory[length] && directory[length] != '/' && length < VFS_NAME_MAX) {
            component[length] = directory[length];
            length++;
        }
        component[length] = '\0';
        directory += length;
        if (*directory == '/') directory++;
        vnode_t *child = ramfs_child(parent, component);
        parent = child || !create ? child : ramfs_mkdir(parent, component);
    }
    return parent;
}

vnode_t *procfs_create_file(const char *directory, const char *name, vnode_ops_t *ops, void *private_data) {
    vnode_t *parent = directory_walk(directory, 1);
    return parent ? ramfs_create_node(parent, name, VFS_TYPE_REG, ops, private_data) : NULL;
}

void procfs_remove(const char *directory, const char *name) {
    vnode_t *parent = directory_walk(directory, 0);
    if (parent) ramfs_remove(parent, name);
}

void procfs_init(vnode_t *proc_dir) {
    proc_root = proc_dir;
    ramfs_create_node(proc_dir, "version", VFS_TYPE_REG, &version_ops, NULL);
    ramfs_create_node(proc_dir, "cmdline", VFS_TYPE_REG, &cmdline_ops, NULL);
    ramfs_create_node(proc_dir, "meminfo", VFS_TYPE_REG, &meminfo_ops, NULL);
    ramfs_create_node(proc_dir, "memory_tags", VFS_TYPE_REG, &memory_tags_ops, NULL);
    vnode_t *sysrq_trigger = ramfs_create_node(proc_dir, "sysrq-trigger", VFS_TYPE_REG, &sysrq_trigger_ops, NULL);
    if (sysrq_trigger) sysrq_trigger->permissions = SYSRQ_TRIGGER_PERMISSIONS;
    vnode_t *system_dir = ramfs_mkdir(proc_dir, "sys");
    vnode_t *network_dir = system_dir ? ramfs_mkdir(system_dir, "net") : NULL;
    vnode_t *ipv4_dir = network_dir ? ramfs_mkdir(network_dir, "ipv4") : NULL;
    if (ipv4_dir) ramfs_create_node(ipv4_dir, "tcp_ocarina_debug_drop_percent", VFS_TYPE_REG, &drop_percent_ops, NULL);
    vnode_t *proc_network_dir = ramfs_mkdir(proc_dir, "net");
    if (proc_network_dir) ramfs_create_node(proc_network_dir, "route", VFS_TYPE_REG, &route_ops, NULL);
    network_procfs_register(proc_network_dir, network_dir);

    serial_puts("[VFS] procfs: /proc/version /proc/cmdline /proc/meminfo /proc/memory_tags /proc/sysrq-trigger registered.\n");
}
