#include "devfs.h"
#include "ramfs.h"
#include "serial.h"
#include "../clipboard/clipboard.h"

/* ── /dev/null ───────────────────────────────────────────────────── */

static int64_t null_read(vnode_t *vn, void *buf, uint64_t off, uint64_t len) {
    (void)vn; (void)buf; (void)off; (void)len;
    return 0;   /* EOF immediately */
}

static int64_t null_write(vnode_t *vn, const void *buf, uint64_t off, uint64_t len) {
    (void)vn; (void)buf; (void)off;
    return (int64_t)len;   /* silently discard */
}

static vnode_ops_t null_ops = {
    .read  = null_read,
    .write = null_write,
};

/* ── /dev/zero ───────────────────────────────────────────────────── */

static int64_t zero_read(vnode_t *vn, void *buf, uint64_t off, uint64_t len) {
    (void)vn; (void)off;
    uint8_t *p = (uint8_t *)buf;
    for (uint64_t i = 0; i < len; i++) p[i] = 0;
    return (int64_t)len;
}

static vnode_ops_t zero_ops = {
    .read  = zero_read,
    .write = null_write,   /* writes to /dev/zero also discard */
};

/* ── /dev/serial (maps to COM1 — same as fd 1/2) ─────────────────── */

static int64_t serial_vfs_write(vnode_t *vn, const void *buf,
                                 uint64_t off, uint64_t len) {
    (void)vn; (void)off;
    const char *p = (const char *)buf;
    for (uint64_t i = 0; i < len; i++) serial_putc(p[i]);
    return (int64_t)len;
}

static int64_t serial_vfs_read(vnode_t *vn, void *buf,
                                uint64_t off, uint64_t len) {
    (void)vn; (void)buf; (void)off; (void)len;
    return 0;   /* no keyboard driver yet */
}

static vnode_ops_t serial_ops = {
    .read  = serial_vfs_read,
    .write = serial_vfs_write,
};

/* ── /dev/clipboard ──────────────────────────────────────────────── */

static int64_t clipboard_vfs_read(vnode_t *vn, void *buf,
                                   uint64_t off, uint64_t len) {
    (void)vn; (void)off;
    /* Simple non-seekable device: always read from the start */
    return (int64_t)clipboard_read(buf, (int)len);
}

static int64_t clipboard_vfs_write(vnode_t *vn, const void *buf,
                                    uint64_t off, uint64_t len) {
    (void)vn; (void)off;
    return (int64_t)clipboard_write(buf, (int)len);
}

static vnode_ops_t clipboard_ops = {
    .read  = clipboard_vfs_read,
    .write = clipboard_vfs_write,
};

/* ── Public init ─────────────────────────────────────────────────── */

void devfs_init(vnode_t *dev_dir) {
    clipboard_init();
    ramfs_create_node(dev_dir, "null",      VFS_TYPE_CHR, &null_ops,      NULL);
    ramfs_create_node(dev_dir, "zero",      VFS_TYPE_CHR, &zero_ops,      NULL);
    ramfs_create_node(dev_dir, "serial",    VFS_TYPE_CHR, &serial_ops,    NULL);
    ramfs_create_node(dev_dir, "clipboard", VFS_TYPE_CHR, &clipboard_ops, NULL);
    serial_puts("[VFS] devfs: /dev/null /dev/zero /dev/serial /dev/clipboard registered.\n");
}
