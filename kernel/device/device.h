/* kernel/device/device.h — the driver model: buses, devices, drivers, binding, hot-plug, power hooks (see docs/drivers/driver-model.md). */
#pragma once
#include <stdint.h>
#include "vfs/pseudo_filesystems/sysfs/sysfs.h"

#define DEVICE_NAME_LENGTH 32

typedef struct device device_t;
typedef struct device_driver device_driver_t;
typedef struct bus_type bus_type_t;
typedef struct device_class device_class_t;

/* show and store receive the device_t as their object. */
typedef sysfs_attribute_t device_attribute_t;

/* Driver and bus power callbacks (Linux dev_pm_ops subset); 0 or -errno. */
typedef struct {
    int (*suspend)(device_t *device);
    int (*resume)(device_t *device);
} device_power_operations_t;

struct bus_type {
    const char *name;
    /* The driver's ID entry that matches device, or NULL. */
    const void *(*match)(const device_t *device, const device_driver_t *driver);
    /* Appends the bus's "KEY=value\n" uevent lines. */
    void (*uevent)(const device_t *device, text_t *environment);
    /* Runs after the driver's suspend and before its resume (PCI: configuration space and D-state). */
    const device_power_operations_t *power;
    /* Runs after the bound driver's shutdown, when the machine powers off or restarts (PCI: bus mastering off). */
    void (*shutdown)(device_t *device);
    const device_attribute_t *const *device_attributes;   /* NULL-terminated */
    /* Private to device.c */
    device_driver_t *first_driver;
    device_t        *first_device, *last_device;
    vnode_t         *devices_directory;
    vnode_t         *drivers_directory;
};

struct device_class {
    const char *name;
    uint8_t     block_devices;   /* device numbers are block numbers (/sys/dev/block) */
    const char *node_directory;  /* DEVNAME prefix below /dev ("dri", "snd", "input"), NULL = none (Linux class devnode) */
    void (*uevent)(const device_t *device, text_t *environment);
    const device_attribute_t *const *device_attributes;
};

struct device_driver {
    const char      *name;
    bus_type_t      *bus;
    const void      *identifiers;   /* bus-specific ID table read by bus->match */
    /* 0 binds the device; -ENODEV lets the next driver try; any other -errno is logged as an attach failure. */
    int  (*probe)(device_t *device);
    void (*remove)(device_t *device);
    /* Stops the hardware before power-off, restart or kexec: no DMA, no interrupts afterwards. */
    void (*shutdown)(device_t *device);
    const device_power_operations_t *power;
    /* Private to device.c */
    device_driver_t *bus_next;
    vnode_t         *sysfs_directory;
};

struct device {
    char                   name[DEVICE_NAME_LENGTH];
    device_t              *parent;
    bus_type_t            *bus;           /* bus devices: matched against the bus's drivers */
    const device_class_t  *class;         /* class devices: /sys/class/<class>/<name> */
    const char            *type_name;     /* DEVTYPE, NULL when none */
    const device_attribute_t *const *attributes;   /* the device's own attributes, NULL-terminated */
    void                  *bus_data;      /* the bus's object (pci_device_t, usb_interface_t...) */
    void                  *driver_data;
    const void            *match;         /* ID entry the bound driver matched */
    uint32_t               device_number; /* vfs_device_encode(major, minor), 0 = no device node */
    device_driver_t       *driver;
    void (*release)(device_t *device);    /* frees the containing object after the last device_release */
    uint8_t                wakeup_armed;  /* set by the driver's suspend: the device stays powered to wake the system */
    /* Private to device.c */
    uint32_t               reference_count;
    uint8_t                registered;
    uint8_t                suspended;
    device_t              *first_child, *last_child, *next_sibling, *previous_sibling;
    device_t              *power_next, *power_previous;
    device_t              *bus_next, *bus_previous;
    vnode_t               *sysfs_directory;
    sysfs_binding_t       *bindings;
};

int  bus_register(bus_type_t *bus);
/* Adds the driver and binds it to every unbound device it matches. */
int  driver_register(device_driver_t *driver);

/* Takes a reference for the device tree; binds a bus device to the first matching driver. The caller zeroes the device and sets the public fields. */
int  device_add(device_t *device);
/* Hot-unplug: removes the children (newest first), unbinds the driver and drops the tree's reference. */
void device_remove(device_t *device);
void device_retain(device_t *device);
void device_release(device_t *device);

/* The device whose driver probe is running on this hot-plug path, NULL outside probes: class devices hang below it. */
device_t *device_probing(void);

/* Absolute /sys path of the device directory. */
void device_sysfs_path(const device_t *device, text_t *path);

/* Shuts every bound device down, children before parents (Linux device_shutdown). */
void device_shutdown_all(void);

/* Suspends every device children first, runs platform (NULL for pm_test "devices"), resumes them; 0 or the first error. */
int  device_power_transition(int (*platform)(void));
/* Linux kobject actions, in enum kobject_action order. */
typedef enum {
    DEVICE_ACTION_ADD, DEVICE_ACTION_REMOVE, DEVICE_ACTION_CHANGE, DEVICE_ACTION_MOVE,
    DEVICE_ACTION_ONLINE, DEVICE_ACTION_OFFLINE, DEVICE_ACTION_BIND, DEVICE_ACTION_UNBIND,
} device_action_t;

/* The device's uevent variables, one "KEY=value\n" per line (the uevent file and the netlink message). */
void device_uevent_environment(const device_t *device, text_t *environment);
/* uevent.c: broadcasts a uevent; the uevent file's store; /sys/kernel/uevent_seqnum. */
void device_uevent_send_extra(const device_t *device, device_action_t action, const char *extra);
void device_uevent_send(const device_t *device, device_action_t action);
int  device_uevent_store(void *object, const char *buffer, uint64_t length);
void device_uevent_initialize(void);
/* cpu.c: /sys/devices/system/cpu after smp_initialize(). */
void cpu_devices_initialize(void);
