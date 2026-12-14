/* kernel/vfs/sysfs.h — /sys: the Linux device tree subset that device discovery (libdrm, Mesa) reads. See docs/filesystems.md. */
#pragma once
#include "vfs.h"
#include "bus/pci.h"

#define SYSFS_PATH_MAX 128

/* A device directory and its absolute path, used to point symlinks at it. */
typedef struct {
    vnode_t *directory;
    char     path[SYSFS_PATH_MAX];
} sysfs_device_t;

void sysfs_initialize(vnode_t *sys_directory);

/* /sys/devices/pci0000:00/<domain:bus:slot.function>: vendor, device, subsystem_*, revision, class, uevent, links. */
int sysfs_pci_device_add(const pci_device_t *device, const char *driver_name, sysfs_device_t *added);

/* <parent>/<name> on bus /sys/bus/<bus_name>, bound to driver_name (like virtio0 under its PCI function). */
int sysfs_child_device_add(const sysfs_device_t *parent, const char *name, const char *bus_name, const char *driver_name,
                           sysfs_device_t *added);

/* <device>/<class>/<name> with dev and uevent, plus the /sys/dev/char/<major>:<minor> and /sys/class/<class>/<name> links. */
int sysfs_character_device_add(const sysfs_device_t *device, const char *class_name, const char *name,
                               const char *device_node_name, uint32_t major, uint32_t minor);

/* Generated attribute: show() writes the text on every read; store() parses a write (NULL makes the file read-only). */
typedef struct {
    uint64_t (*show)(void *object, char *buffer, uint64_t capacity);
    int64_t  (*store)(void *object, const char *text, uint64_t length);
} sysfs_attribute_operations_t;

/* Directory at an absolute /sys path, created with its parents; NULL when out of memory. */
vnode_t *sysfs_directory(const char *path);
int      sysfs_attribute_add(vnode_t *directory, const char *name, const sysfs_attribute_operations_t *operations, void *object);
int      sysfs_link_add(vnode_t *directory, const char *name, const char *target);
/* Attribute text helpers: "<value>\n" and "<text>\n"; they return the length written. */
uint64_t sysfs_show_decimal(char *buffer, uint64_t capacity, uint64_t value);
uint64_t sysfs_show_text(char *buffer, uint64_t capacity, const char *text);
/* "<prefix><number><suffix>" into path (SYSFS_PATH_MAX bytes), like ".../cpu" 3 "/cpufreq". */
void     sysfs_numbered_path(char *path, const char *prefix, uint32_t number, const char *suffix);
/* Unsigned decimal with an optional trailing newline, as written by echo; returns 0 when it is not one. */
int      sysfs_parse_decimal(const char *text, uint64_t *value);
