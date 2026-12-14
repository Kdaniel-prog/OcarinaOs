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

/* /sys/devices/<device_path>/<class>/<name> with its subsystem link and the /sys/class/<class>/<name> link; NULL on failure. */
vnode_t *sysfs_class_directory_add(const char *device_path, const char *class_name, const char *name);

/* Child directory of a sysfs directory, created when missing; NULL when parent is NULL or memory runs out. */
vnode_t *sysfs_directory_ensure(vnode_t *parent, const char *name);
/* /sys/devices/system/cpu, where cpuidle and cpufreq live. */
vnode_t *sysfs_system_cpu_directory(void);
/* "<prefix><number>" (cpu3, policy3); name holds SYSFS_NUMBER_LINE_SIZE bytes. */
void     sysfs_numbered_name(char *name, const char *prefix, uint32_t number);

/* Helpers for attributes whose read op formats a live value. */
uint32_t sysfs_decimal_line(char *text, int64_t value);   // "value\n", text holds SYSFS_NUMBER_LINE_SIZE bytes
int64_t  sysfs_text_read(const char *text, uint64_t text_length, void *buffer, uint64_t offset, uint64_t length);
#define SYSFS_NUMBER_LINE_SIZE 24
