/* kernel/vfs/pseudo_filesystems/sysfs/sysfs.h — /sys: directories, attribute files and links with Linux paths and formats (see docs/kernel/filesystems.md, sysfs). */
#pragma once
#include "vfs/vfs.h"
#include "lib/text/text.h"

#define SYSFS_PATH_MAX       256
#define SYSFS_READ_ONLY      0444
#define SYSFS_READ_WRITE     0644
#define SYSFS_WRITE_ONLY     0200

/* One attribute file; show appends the value to text, store parses a write (NULL = read-only). Both return 0 or -errno. */
typedef struct sysfs_attribute {
    const char *name;
    uint16_t    permissions;
    int       (*show)(void *object, text_t *text);
    int       (*store)(void *object, const char *buffer, uint64_t length);
} sysfs_attribute_t;

typedef struct sysfs_binding sysfs_binding_t;

void     sysfs_initialize(vnode_t *sys_directory);
/* Directory at path below /sys ("bus/pci/devices"), created with its parents when missing; borrowed. */
vnode_t *sysfs_directory(const char *path);
/* Child directory of parent, created when missing; borrowed. */
vnode_t *sysfs_directory_child(vnode_t *parent, const char *name);
/* New child directory of parent; NULL when the name exists. */
vnode_t *sysfs_directory_create(vnode_t *parent, const char *name);
/* Attribute file of object in directory; the binding goes on *bindings so sysfs_bindings_detach can cut it off. */
int      sysfs_attribute_add(vnode_t *directory, const sysfs_attribute_t *attribute, void *object, sysfs_binding_t **bindings);
/* Open attribute files of a removed object read as ENODEV from now on. */
void     sysfs_bindings_detach(sysfs_binding_t **bindings);
/* Symlink directory/name pointing at the absolute target, written relative to directory_path as Linux does. */
int      sysfs_link_add(vnode_t *directory, const char *directory_path, const char *name, const char *target);
/* Removes parent/name and everything below it. */
void     sysfs_remove(vnode_t *parent, const char *name);
/* Fixed-content attribute files: the value and a newline, copied once. */
int      sysfs_text_file_add(vnode_t *directory, const char *name, const char *value);
int      sysfs_number_file_add(vnode_t *directory, const char *name, uint64_t value);
