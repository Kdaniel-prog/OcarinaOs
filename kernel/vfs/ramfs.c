#include "ramfs.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include <stddef.h>

/* ── ramfs directory entry ───────────────────────────────────────── */

typedef struct {
    char     name[64];
    vnode_t *vnode;
} ramfs_dirent_t;

typedef struct {
    ramfs_dirent_t entries[RAMFS_DIR_MAX];
    int            count;
} ramfs_dir_t;

typedef struct {
    uint8_t  data[RAMFS_FILE_MAX];
    uint32_t size;
} ramfs_file_t;

/* ── Allocate a zeroed kernel page for small structs ─────────────── */

static void *kzalloc_page(void) {
    uint64_t phys = (uint64_t)pmm_alloc();
    if (!phys) return NULL;
    void *virt = phys_to_virt(phys);
    uint8_t *p = (uint8_t *)virt;
    for (int i = 0; i < 4096; i++) p[i] = 0;
    return virt;
}

/* ── vnode ops: directory ────────────────────────────────────────── */

static int dir_lookup(vnode_t *vn, const char *name, vnode_t **out) {
    ramfs_dir_t *d = (ramfs_dir_t *)vn->private;
    for (int i = 0; i < d->count; i++) {
        const char *en = d->entries[i].name;
        int j = 0;
        while (en[j] && name[j] && en[j] == name[j]) j++;
        if (!en[j] && !name[j]) { *out = d->entries[i].vnode; return 0; }
    }
    return -2;  /* ENOENT */
}

static vnode_ops_t dir_ops = {
    .open   = NULL,
    .close  = NULL,
    .read   = NULL,
    .write  = NULL,
    .lookup = dir_lookup,
};

/* ── vnode ops: regular file ─────────────────────────────────────── */

static int64_t file_read(vnode_t *vn, void *buf, uint64_t off, uint64_t len) {
    ramfs_file_t *f = (ramfs_file_t *)vn->private;
    if (off >= f->size) return 0;
    uint64_t avail = f->size - off;
    if (len > avail) len = avail;
    uint8_t *dst = (uint8_t *)buf;
    uint8_t *src = f->data + off;
    for (uint64_t i = 0; i < len; i++) dst[i] = src[i];
    return (int64_t)len;
}

static vnode_ops_t file_ops = {
    .open   = NULL,
    .close  = NULL,
    .read   = file_read,
    .write  = NULL,
    .lookup = NULL,
};

/* ── Root vnode ──────────────────────────────────────────────────── */

static vnode_t root_vnode;
static ramfs_dir_t root_dir;

void ramfs_init(void) {
    root_dir.count = 0;
    root_vnode.type    = VFS_TYPE_DIR;
    root_vnode.size    = 0;
    root_vnode.ops     = &dir_ops;
    root_vnode.private = &root_dir;
    root_vnode.mount   = NULL;
}

vnode_t *ramfs_root(void) {
    return &root_vnode;
}

/* ── Helper: add entry to a dir vnode ───────────────────────────── */

static void dir_add(vnode_t *parent, const char *name, vnode_t *child) {
    ramfs_dir_t *d = (ramfs_dir_t *)parent->private;
    if (d->count >= RAMFS_DIR_MAX) return;
    ramfs_dirent_t *e = &d->entries[d->count++];
    int i = 0;
    while (name[i] && i < 63) { e->name[i] = name[i]; i++; }
    e->name[i] = '\0';
    e->vnode = child;
}

/* ── Public API ──────────────────────────────────────────────────── */

vnode_t *ramfs_mkdir(vnode_t *parent_dir, const char *name) {
    vnode_t     *vn = (vnode_t *)kzalloc_page();
    ramfs_dir_t *d  = (ramfs_dir_t *)((uint8_t *)vn + sizeof(vnode_t));
    if (!vn) return NULL;
    vn->type    = VFS_TYPE_DIR;
    vn->size    = 0;
    vn->ops     = &dir_ops;
    vn->private = d;
    vn->mount   = NULL;
    d->count    = 0;
    dir_add(parent_dir, name, vn);
    return vn;
}

vnode_t *ramfs_create_file(vnode_t *parent_dir, const char *name,
                            const char *data, uint32_t size) {
    vnode_t      *vn = (vnode_t *)kzalloc_page();
    ramfs_file_t *f  = (ramfs_file_t *)((uint8_t *)vn + sizeof(vnode_t));
    if (!vn) return NULL;
    if (size > RAMFS_FILE_MAX) size = RAMFS_FILE_MAX;
    for (uint32_t i = 0; i < size; i++) f->data[i] = ((const uint8_t *)data)[i];
    f->size     = size;
    vn->type    = VFS_TYPE_REG;
    vn->size    = size;
    vn->ops     = &file_ops;
    vn->private = f;
    vn->mount   = NULL;
    dir_add(parent_dir, name, vn);
    return vn;
}

vnode_t *ramfs_create_node(vnode_t *parent_dir, const char *name,
                             uint16_t type, vnode_ops_t *ops, void *priv) {
    vnode_t *vn = (vnode_t *)kzalloc_page();
    if (!vn) return NULL;
    vn->type    = type;
    vn->size    = 0;
    vn->ops     = ops;
    vn->private = priv;
    vn->mount   = NULL;
    dir_add(parent_dir, name, vn);
    return vn;
}

int ramfs_readdir(vnode_t *dir, int idx, char name_out[64], uint16_t *type_out) {
    if (!dir || dir->type != VFS_TYPE_DIR) return -1;
    ramfs_dir_t *d = (ramfs_dir_t *)dir->private;
    if (idx < 0 || idx >= d->count) return -1;
    const char *src = d->entries[idx].name;
    int i = 0;
    while (src[i] && i < 63) { name_out[i] = src[i]; i++; }
    name_out[i] = '\0';
    if (type_out) *type_out = d->entries[idx].vnode->type;
    return 0;
}

/* ── bigfile: external-buffer-backed read-only vnode ─────────────────────── */

typedef struct {
    const uint8_t *data;
    uint64_t       size;
} ramfs_bigfile_t;

#define RAMFS_BIGFILE_POOL 32
static ramfs_bigfile_t g_bigfiles[RAMFS_BIGFILE_POOL];
static int             g_bigfile_count = 0;

static int64_t bigfile_read(vnode_t *vn, void *buf, uint64_t off, uint64_t len) {
    ramfs_bigfile_t *f = (ramfs_bigfile_t *)vn->private;
    if (off >= f->size) return 0;
    uint64_t avail = f->size - off;
    if (len > avail) len = avail;
    uint8_t       *dst = (uint8_t *)buf;
    const uint8_t *src = f->data + off;
    for (uint64_t i = 0; i < len; i++) dst[i] = src[i];
    return (int64_t)len;
}

static vnode_ops_t bigfile_ops = {
    .open      = NULL,
    .close     = NULL,
    .read      = bigfile_read,
    .write     = NULL,
    .lookup    = NULL,
    .mmap_phys = NULL,
    .poll      = NULL,
};

vnode_t *ramfs_create_bigfile(vnode_t *parent_dir, const char *name,
                               const void *data, uint64_t size) {
    if (g_bigfile_count >= RAMFS_BIGFILE_POOL) return NULL;
    ramfs_bigfile_t *bf = &g_bigfiles[g_bigfile_count++];
    bf->data = (const uint8_t *)data;
    bf->size = size;

    vnode_t *vn = (vnode_t *)kzalloc_page();
    if (!vn) return NULL;
    vn->type    = VFS_TYPE_REG;
    vn->size    = (uint32_t)(size > 0xFFFFFFFFULL ? 0xFFFFFFFFU : (uint32_t)size);
    vn->ops     = &bigfile_ops;
    vn->private = bf;
    vn->mount   = NULL;
    dir_add(parent_dir, name, vn);
    return vn;
}

int ramfs_remove(vnode_t *dir, const char *name) {
    if (!dir || dir->type != VFS_TYPE_DIR) return -1;
    ramfs_dir_t *d = (ramfs_dir_t *)dir->private;
    for (int i = 0; i < d->count; i++) {
        const char *en = d->entries[i].name;
        int j = 0;
        while (en[j] && name[j] && en[j] == name[j]) j++;
        if (!en[j] && !name[j]) {
            /* Shift remaining entries left */
            for (int k = i; k < d->count - 1; k++)
                d->entries[k] = d->entries[k + 1];
            d->count--;
            return 0;
        }
    }
    return -1;  /* ENOENT */
}
