#include "vfs.h"
#include "serial.h"
#include <stddef.h>

/* ── Mount table ─────────────────────────────────────────────────── */

static mount_t  mount_table[VFS_MOUNT_MAX];
static int      mount_count = 0;

void vfs_init(void) {
    mount_count = 0;
    serial_puts("[VFS] Virtual filesystem initialized.\n");
}

int vfs_mount(const char *path, vnode_t *root) {
    if (mount_count >= VFS_MOUNT_MAX) return -1;

    mount_t *m = &mount_table[mount_count++];
    /* copy path */
    int i = 0;
    while (path[i] && i < VFS_PATH_MAX - 1) { m->path[i] = path[i]; i++; }
    m->path[i] = '\0';
    m->root = root;
    root->mount = m;

    serial_puts("[VFS] Mounted ");
    serial_puts(path);
    serial_puts("\n");
    return 0;
}

/* ── Path resolution ─────────────────────────────────────────────── */

/* Return length of common prefix between mount path and query path.
   Mount "/" matches everything; "/dev" matches "/dev/null" etc.    */
static int path_prefix_len(const char *mount, const char *path) {
    int i = 0;
    while (mount[i] && path[i] && mount[i] == path[i]) i++;
    /* full match if mount ended */
    if (!mount[i]) {
        /* root mount always matches */
        if (i > 0 && mount[i-1] == '/') return i;
        /* non-root: next char in path must be '/' or '\0' */
        if (path[i] == '/' || path[i] == '\0') return i;
    }
    return 0;
}

int vfs_lookup(const char *path, vnode_t **out) {
    /* Find the longest-matching mount point */
    int best_len = 0;
    mount_t *best = NULL;
    for (int i = 0; i < mount_count; i++) {
        int len = path_prefix_len(mount_table[i].path, path);
        if (len > best_len) { best_len = len; best = &mount_table[i]; }
    }
    if (!best) return -2;   /* ENOENT — no mount covers this path */

    vnode_t *cur = best->root;

    /* Walk remaining path components through the filesystem */
    const char *rest = path + best_len;
    while (*rest == '/') rest++;    /* skip leading slashes after mount */

    while (*rest) {
        /* extract next component */
        char component[VFS_PATH_MAX];
        int ci = 0;
        while (rest[ci] && rest[ci] != '/') {
            component[ci] = rest[ci];
            ci++;
        }
        component[ci] = '\0';
        rest += ci;
        while (*rest == '/') rest++;

        if (!cur->ops || !cur->ops->lookup) return -2;
        vnode_t *next = NULL;
        int r = cur->ops->lookup(cur, component, &next);
        if (r < 0) return r;
        cur = next;
    }

    *out = cur;
    return 0;
}

/* ── High-level API ──────────────────────────────────────────────── */

int vfs_open(const char *path, int flags, vnode_t **out) {
    vnode_t *vn = NULL;
    int r = vfs_lookup(path, &vn);
    if (r < 0) return r;
    if (vn->ops && vn->ops->open) {
        r = vn->ops->open(vn, flags);
        if (r < 0) return r;
    }
    *out = vn;
    return 0;
}

void vfs_close(vnode_t *vn) {
    if (vn && vn->ops && vn->ops->close) vn->ops->close(vn);
}

int64_t vfs_read(vnode_t *vn, void *buf, uint64_t off, uint64_t len) {
    if (!vn || !vn->ops || !vn->ops->read) return -9;  /* EBADF */
    return vn->ops->read(vn, buf, off, len);
}

int64_t vfs_write(vnode_t *vn, const void *buf, uint64_t off, uint64_t len) {
    if (!vn || !vn->ops || !vn->ops->write) return -9;  /* EBADF */
    return vn->ops->write(vn, buf, off, len);
}
