#include "procfs.h"
#include "version.h"
#include "version.h"
#include "ramfs.h"
#include "serial.h"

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

/* ── Public init ─────────────────────────────────────────────────── */

void procfs_init(vnode_t *proc_dir) {
    ramfs_create_node(proc_dir, "version", VFS_TYPE_REG, &version_ops, NULL);

    /* /proc/self sub-directory */
    vnode_t *self_dir = ramfs_mkdir(proc_dir, "self");
    if (self_dir)
        ramfs_create_node(self_dir, "status", VFS_TYPE_REG, &status_ops, NULL);

    serial_puts("[VFS] procfs: /proc/version /proc/self/status registered.\n");
}
