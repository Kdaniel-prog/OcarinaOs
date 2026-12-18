/* kernel/vfs/pseudo_filesystems/sysfs/sysfs.c — /sys as a ramfs tree whose attribute files are generated at read time (see docs/kernel/filesystems.md, sysfs). */
#include "sysfs.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "mm/heap/heap.h"
#include <stddef.h>

#define SYSFS_PAGE_SIZE 4096   /* Linux sysfs: one page per attribute value */
#define FIXED_FILE_SIZE 128    /* longest fixed-content attribute line */
#define ENODEV 19

struct sysfs_binding {
    const sysfs_attribute_t *attribute;
    void                    *object;     /* NULL once the object is gone */
    sysfs_binding_t         *next;
};

static vnode_t *sys_root;

static int64_t attribute_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    sysfs_binding_t *binding = vnode->private;
    if (!binding->object) return -ENODEV;
    if (!binding->attribute->show) return VFS_ERROR_INVALID;
    char *page = kmalloc(SYSFS_PAGE_SIZE);
    if (!page) return VFS_ERROR_NO_MEMORY;
    text_t text = { page, 0, SYSFS_PAGE_SIZE, 0 };
    page[0] = '\0';
    int result = binding->attribute->show(binding->object, &text);
    int64_t copied = 0;
    if (result < 0) copied = result;
    else if (offset < text.length) {
        copied = (int64_t)(length < text.length - offset ? length : text.length - offset);
        for (int64_t index = 0; index < copied; index++) ((char *)buffer)[index] = page[offset + (uint64_t)index];
    }
    kfree(page);
    return copied;
}

static int64_t attribute_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length) {
    sysfs_binding_t *binding = vnode->private;
    if (!binding->object) return -ENODEV;
    if (!binding->attribute->store) return VFS_ERROR_INVALID;
    if (offset || length >= SYSFS_PAGE_SIZE) return VFS_ERROR_INVALID;
    int result = binding->attribute->store(binding->object, buffer, length);
    return result < 0 ? result : (int64_t)length;
}

/* open(O_TRUNC) before a write, as the shell's ">" does: attributes have no stored contents to cut. */
static int attribute_truncate(vnode_t *vnode, uint64_t size) {
    (void)vnode; (void)size;
    return 0;
}

static void attribute_release(vnode_t *vnode) {
    if (!vnode_release_finish(vnode) || vnode->link_count) return;
    kfree(vnode->private);
    kfree(vnode);
}

static vnode_ops_t attribute_operations = {
    .read = attribute_read, .write = attribute_write, .truncate = attribute_truncate, .release = attribute_release,
};

void sysfs_initialize(vnode_t *sys_directory) {
    sys_root = sys_directory;
}

vnode_t *sysfs_directory_child(vnode_t *parent, const char *name) {
    if (!parent) return NULL;
    vnode_t *existing = ramfs_child(parent, name);
    return existing ? existing : ramfs_mkdir(parent, name);
}

vnode_t *sysfs_directory_create(vnode_t *parent, const char *name) {
    return parent ? ramfs_mkdir(parent, name) : NULL;
}

vnode_t *sysfs_directory(const char *path) {
    vnode_t *directory = sys_root;
    char component[VFS_NAME_MAX + 1];
    while (*path && directory) {
        uint32_t length = 0;
        while (*path && *path != '/' && length < VFS_NAME_MAX) component[length++] = *path++;
        component[length] = '\0';
        while (*path == '/') path++;
        directory = sysfs_directory_child(directory, component);
    }
    return directory;
}

int sysfs_attribute_add(vnode_t *directory, const sysfs_attribute_t *attribute, void *object, sysfs_binding_t **bindings) {
    if (!directory) return 0;
    sysfs_binding_t *binding = kmalloc(sizeof(sysfs_binding_t));
    if (!binding) return 0;
    binding->attribute = attribute;
    binding->object = object;
    vnode_t *file = ramfs_create_node(directory, attribute->name, VFS_TYPE_REG, &attribute_operations, binding);
    if (!file) { kfree(binding); return 0; }
    file->permissions = attribute->permissions;
    file->size = SYSFS_PAGE_SIZE;
    binding->next = *bindings;
    *bindings = binding;
    return 1;
}

void sysfs_bindings_detach(sysfs_binding_t **bindings) {
    for (sysfs_binding_t *binding = *bindings; binding; binding = binding->next) binding->object = NULL;
    *bindings = NULL;
}

/* "../" for every component of from left after the common prefix, then the rest of target. */
static void relative_path(const char *from, const char *target, text_t *text) {
    uint32_t common = 0, index = 0;
    while (from[index] && from[index] == target[index]) {
        index++;
        if ((from[index] == '/' || !from[index]) && target[index] == '/') common = index;
    }
    for (const char *rest = from + common; *rest; rest++)
        if (*rest == '/') text_append(text, "../");
    text_append(text, target[common] == '/' ? target + common + 1 : target + common);
}

int sysfs_link_add(vnode_t *directory, const char *directory_path, const char *name, const char *target) {
    if (!directory) return 0;
    char relative[SYSFS_PATH_MAX];
    text_t text = TEXT_INITIALIZER(relative);
    relative_path(directory_path, target, &text);
    return !text.truncated && ramfs_create_symlink(directory, name, relative) == 0;
}

void sysfs_remove(vnode_t *parent, const char *name) {
    if (parent) ramfs_remove(parent, name);
}

int sysfs_text_file_add(vnode_t *directory, const char *name, const char *value) {
    char line[FIXED_FILE_SIZE];
    text_t text = TEXT_INITIALIZER(line);
    text_append(&text, value);
    text_append(&text, "\n");
    return directory && ramfs_create_file(directory, name, line, text.length) != NULL;
}

int sysfs_number_file_add(vnode_t *directory, const char *name, uint64_t value) {
    char line[FIXED_FILE_SIZE];
    text_t text = TEXT_INITIALIZER(line);
    text_append_decimal(&text, value);
    text_append(&text, "\n");
    return directory && ramfs_create_file(directory, name, line, text.length) != NULL;
}
