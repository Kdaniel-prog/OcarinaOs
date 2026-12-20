/* kernel/driver_compatibility/linux/device/device.c — Linux device model: buses, devices, driver binding and devres. */
#include <linux/device.h>
#include <linux/device/faux.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sprintf.h>
#include <linux/list.h>
#include <linux/interrupt.h>
#include <linux/errno.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"
#include <linux/kdev_t.h>
#include <linux/component.h>
#include <linux/fwnode.h>
#include <linux/pci.h>
#include <linux/backlight.h>

struct bus_private {
    const struct bus_type *bus;
    struct list_head       devices;
    struct list_head       drivers;
    struct list_head       entry;
};

/* The driver core's private halves (drivers/base/base.h); upstream headers leave them opaque. */
struct device_private {
    struct list_head bus_entry;
    struct list_head children;      /* child_entry of every added child, for device_find_child */
    struct list_head child_entry;
    struct list_head class_entry;   /* on its class's devices, for class_find_device */
    struct device   *device;
    void            *node;        /* its /dev node and sysfs entry (linux_compatibility_device_node_create) */
};

/* A class's added devices; made on its first device, since class_create and class_register keep nothing. */
struct class_private {
    const struct class *class;
    struct list_head    devices;
    struct list_head    entry;
};

struct driver_private {
    struct list_head      bus_entry;
    struct device_driver *driver;
};

struct devres_node {
    struct list_head entry;
    void           (*action)(void *data);
    void            *action_data;
    dr_release_t     release;   /* set for devres_alloc'd resources */
    void            *group;     /* set for a devres_open_group marker: the group's id */
    unsigned long long data[];
};

static LIST_HEAD(registered_buses);
static LIST_HEAD(device_classes);

static void devres_release_all(struct device *dev);

static struct bus_private *bus_private_find(const struct bus_type *bus)
{
    struct bus_private *private;
    list_for_each_entry(private, &registered_buses, entry)
        if (private->bus == bus)
            return private;
    return NULL;
}

int bus_register(const struct bus_type *bus)
{
    struct bus_private *private = kzalloc(sizeof(*private), GFP_KERNEL);
    if (!private)
        return -ENOMEM;
    private->bus = bus;
    INIT_LIST_HEAD(&private->devices);
    INIT_LIST_HEAD(&private->drivers);
    list_add_tail(&private->entry, &registered_buses);
    return 0;
}

void bus_unregister(const struct bus_type *bus)
{
    struct bus_private *private = bus_private_find(bus);
    if (private) {
        list_del(&private->entry);
        kfree(private);
    }
}

int dev_set_name(struct device *dev, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    char *name = kvasprintf(GFP_KERNEL, format, arguments);
    va_end(arguments);
    if (!name)
        return -ENOMEM;
    kfree(dev->kobj.name);
    dev->kobj.name = name;
    return 0;
}

void device_initialize(struct device *dev)
{
    kref_init(&dev->kobj.kref);
    spin_lock_init(&dev->devres_lock);
    INIT_LIST_HEAD(&dev->devres_head);
}

bool linux_compatibility_driver_attach(struct device *dev, struct device_driver *driver)
{
    const struct bus_type *bus = dev->bus;
    if (dev->driver || (bus->match && bus->match(dev, driver) <= 0))
        return false;
    dev->driver = driver;
    int error = bus->probe ? bus->probe(dev) : driver->probe ? driver->probe(dev) : 0;
    if (error) {
        devres_release_all(dev);
        dev->driver = NULL;
        printk(KERN_WARNING "%s %s: probe with driver %s failed with error %d\n", bus->name, dev_name(dev),
               driver->name, error);
        return false;
    }
    printk(KERN_INFO "%s %s: bound to driver %s\n", bus->name, dev_name(dev), driver->name);
    return true;
}

static void driver_detach(struct device *dev)
{
    if (!dev->driver)
        return;
    if (dev->bus && dev->bus->remove)
        dev->bus->remove(dev);
    else if (dev->driver->remove)
        dev->driver->remove(dev);
    devres_release_all(dev);
    dev->driver = NULL;
}

static void device_attach_first_driver(struct bus_private *private, struct device *dev)
{
    struct driver_private *driver;
    list_for_each_entry(driver, &private->drivers, bus_entry)
        if (linux_compatibility_driver_attach(dev, driver->driver))
            return;
}

/* drivers/base/core.c device_get_devnode: the type's or class's name for the node ("dri/card0"), else the device name. */
static char *device_node_name(const struct device *dev)
{
    umode_t mode = 0;
    kuid_t user;
    kgid_t group;
    char *name = dev->type && dev->type->devnode ? dev->type->devnode(dev, &mode, &user, &group)
               : dev->class && dev->class->devnode ? dev->class->devnode(dev, &mode)
               : NULL;
    if (!name)
        name = kstrdup(dev_name(dev), GFP_KERNEL);
    for (char *cursor = name ? strchr(name, '!') : NULL; cursor; cursor = strchr(cursor, '!'))
        *cursor = '/';
    return name;
}

/* The PCI function below which dev sits (its sysfs parent), -1 for none. */
static int device_pci_index(const struct device *dev)
{
    for (const struct device *ancestor = dev->parent; ancestor; ancestor = ancestor->parent)
        if (dev_is_pci(ancestor))
            return linux_compatibility_pci_device_index(to_pci_dev(ancestor));
    return -1;
}

/* A GPU driver's own panel backlight (drivers/acpi/video_detect.c prefers it on current firmware). */
static bool device_is_native_backlight(struct device *dev)
{
    return !strcmp(dev->class->name, "backlight") && to_backlight_device(dev)->props.type == BACKLIGHT_RAW;
}

/* devtmpfs: a device with a device number gets its node in /dev; it and a class device with attributes get sysfs. */
static void device_node_create(struct device *dev)
{
    bool attributed = dev->class && dev->class->dev_groups;
    char *path = MAJOR(dev->devt) ? device_node_name(dev) : NULL;
    if (!path && !attributed)
        return;
    linux_compatibility_device_node_t node = {
        .path = path, .name = dev_name(dev), .class_name = dev->class ? dev->class->name : NULL,
        .major = MAJOR(dev->devt), .minor = MINOR(dev->devt), .pci_index = device_pci_index(dev),
        .native_backlight = attributed && device_is_native_backlight(dev), .device = dev,
    };
    linux_compatibility_attribute_t *attributes = attributed ? linux_compatibility_device_attributes_collect(dev, &node.attribute_count) : NULL;
    node.attributes = attributes;
    dev->p->node = linux_compatibility_device_node_create(&node);
    if (!dev->p->node)
        printk(KERN_WARNING "%s: no /dev node or sysfs entry\n", dev_name(dev));
    kfree(attributes);
    kfree(path);
}

static void device_node_remove(struct device *dev)
{
    if (dev->p->node)
        linux_compatibility_device_node_remove(dev->p->node);
    dev->p->node = NULL;
}

static struct device_private *device_private_get(struct device *dev)
{
    if (!dev->p) {
        dev->p = kzalloc(sizeof(*dev->p), GFP_KERNEL);
        if (!dev->p)
            return NULL;
        dev->p->device = dev;
        INIT_LIST_HEAD(&dev->p->bus_entry);
        INIT_LIST_HEAD(&dev->p->children);
        INIT_LIST_HEAD(&dev->p->child_entry);
        INIT_LIST_HEAD(&dev->p->class_entry);
    }
    return dev->p;
}

static struct class_private *class_private_find(const struct class *class)
{
    struct class_private *private;
    list_for_each_entry(private, &device_classes, entry)
        if (private->class == class)
            return private;
    return NULL;
}

static int device_class_link(struct device *dev)
{
    struct class_private *private = dev->class ? class_private_find(dev->class) : NULL;
    if (dev->class && !private) {
        private = kzalloc(sizeof(*private), GFP_KERNEL);
        if (!private)
            return -ENOMEM;
        private->class = dev->class;
        INIT_LIST_HEAD(&private->devices);
        list_add_tail(&private->entry, &device_classes);
    }
    if (private)
        list_add_tail(&dev->p->class_entry, &private->devices);
    return 0;
}

static void class_private_remove(const struct class *class)
{
    struct class_private *private = class_private_find(class);
    if (!private)
        return;
    list_del(&private->entry);
    kfree(private);
}

struct device *class_find_device(const struct class *class, const struct device *start, const void *data,
                                 device_match_t match)
{
    struct class_private *private = class_private_find(class);
    struct device_private *device;
    bool started = !start;
    if (!private)
        return NULL;
    list_for_each_entry(device, &private->devices, class_entry) {
        if (started && match(device->device, data))
            return get_device(device->device);
        started = started || device->device == start;
    }
    return NULL;
}

static int device_child_link(struct device *dev, struct device *parent)
{
    list_del_init(&dev->p->child_entry);
    if (!parent)
        return 0;
    if (!device_private_get(parent))
        return -ENOMEM;
    list_add_tail(&dev->p->child_entry, &parent->p->children);
    return 0;
}

int device_add(struct device *dev)
{
    if (!device_private_get(dev))
        return -ENOMEM;
    if (dev->init_name) {
        int error = dev_set_name(dev, "%s", dev->init_name);
        if (error)
            return error;
        dev->init_name = NULL;
    }
    if (!dev->kobj.name && dev->bus && dev->bus->dev_name)
        dev_set_name(dev, "%s%u", dev->bus->dev_name, dev->id);
    if (!dev->kobj.name)
        return -EINVAL;
    int error = device_child_link(dev, dev->parent);
    if (!error)
        error = device_class_link(dev);
    if (error) {
        list_del_init(&dev->p->child_entry);
        return error;
    }
    dev->kobj.state_in_sysfs = 1;   // device_is_registered: Bluetooth's hci_conn_del_sysfs then unlinks with device_del
    get_device(dev->parent);
    device_node_create(dev);
    struct bus_private *private = dev->bus ? bus_private_find(dev->bus) : NULL;
    if (private) {
        list_add_tail(&dev->p->bus_entry, &private->devices);
        device_attach_first_driver(private, dev);
    }
    return 0;
}

int device_register(struct device *dev)
{
    device_initialize(dev);
    return device_add(dev);
}

void device_del(struct device *dev)
{
    device_node_remove(dev);
    driver_detach(dev);
    list_del_init(&dev->p->bus_entry);
    list_del_init(&dev->p->child_entry);
    list_del_init(&dev->p->class_entry);
    dev->kobj.state_in_sysfs = 0;
    put_device(dev->parent);
}

static void device_release(struct kref *kref)
{
    struct device *dev = container_of(kref, struct device, kobj.kref);
    const char *name = dev->kobj.name;
    struct device_private *private = dev->p;
    if (dev->release)
        dev->release(dev);
    else if (dev->class && dev->class->dev_release)
        dev->class->dev_release(dev);
    else if (dev->type && dev->type->release)
        dev->type->release(dev);
    else
        printk(KERN_WARNING "device %s has no release function\n", name);
    kfree(private);
    kfree(name);
}

struct device *get_device(struct device *dev)
{
    if (dev)
        kref_get(&dev->kobj.kref);
    return dev;
}

void put_device(struct device *dev)
{
    if (dev)
        kref_put(&dev->kobj.kref, device_release);
}

void device_unregister(struct device *dev)
{
    device_del(dev);
    put_device(dev);
}

int driver_register(struct device_driver *driver)
{
    struct bus_private *private = bus_private_find(driver->bus);
    struct device_private *device;
    if (!private)
        return -EINVAL;
    driver->p = kzalloc(sizeof(*driver->p), GFP_KERNEL);
    if (!driver->p)
        return -ENOMEM;
    driver->p->driver = driver;
    list_add_tail(&driver->p->bus_entry, &private->drivers);
    list_for_each_entry(device, &private->devices, bus_entry)
        linux_compatibility_driver_attach(device->device, driver);
    return 0;
}

void driver_unregister(struct device_driver *driver)
{
    struct bus_private *private = bus_private_find(driver->bus);
    struct device_private *device;
    if (!private || !driver->p)
        return;
    list_for_each_entry(device, &private->devices, bus_entry)
        if (device->device->driver == driver)
            driver_detach(device->device);
    list_del(&driver->p->bus_entry);
    kfree(driver->p);
    driver->p = NULL;
}

/* ── Iteration over a bus, re-parenting and the parts of sysfs the shim leaves out ─────────────────── */

int bus_for_each_dev(const struct bus_type *bus, struct device *start, void *data, device_iter_t function)
{
    struct bus_private *private = bus_private_find(bus);
    struct device_private *device, *next;
    if (!private)
        return -EINVAL;
    bool started = !start;
    list_for_each_entry_safe(device, next, &private->devices, bus_entry) {
        if (started) {
            int result = function(device->device, data);
            if (result)
                return result;
        }
        started = started || device->device == start;
    }
    return 0;
}

int bus_for_each_drv(const struct bus_type *bus, struct device_driver *start, void *data,
                     int (*function)(struct device_driver *driver, void *data))
{
    struct bus_private *private = bus_private_find(bus);
    struct driver_private *driver, *next;
    if (!private)
        return -EINVAL;
    bool started = !start;
    list_for_each_entry_safe(driver, next, &private->drivers, bus_entry) {
        if (started) {
            int result = function(driver->driver, data);
            if (result)
                return result;
        }
        started = started || driver->driver == start;
    }
    return 0;
}

int bus_rescan_devices(const struct bus_type *bus)
{
    struct bus_private *private = bus_private_find(bus);
    struct device_private *device;
    if (!private)
        return -EINVAL;
    list_for_each_entry(device, &private->devices, bus_entry)
        if (!device->device->driver)
            device_attach_first_driver(private, device->device);
    return 0;
}

int driver_attach(const struct device_driver *driver)
{
    struct bus_private *private = bus_private_find(driver->bus);
    struct device_private *device;
    if (!private)
        return -EINVAL;
    list_for_each_entry(device, &private->devices, bus_entry)
        linux_compatibility_driver_attach(device->device, (struct device_driver *)driver);
    return 0;
}

int device_match_any(struct device *dev, const void *unused)
{
    (void)dev;
    (void)unused;
    return 1;
}

int device_match_name(struct device *dev, const void *name)
{
    return sysfs_streq(dev_name(dev), name);
}

struct device *device_find_child(struct device *parent, const void *data, device_match_t match)
{
    struct device_private *child;
    if (!parent->p)
        return NULL;
    list_for_each_entry(child, &parent->p->children, child_entry)
        if (match(child->device, data))
            return get_device(child->device);
    return NULL;
}

int device_move(struct device *dev, struct device *new_parent, enum dpm_order order)
{
    (void)order;
    if (dev->p && !list_empty(&dev->p->child_entry)) {
        int error = device_child_link(dev, new_parent);
        if (error)
            return error;
    }
    get_device(new_parent);
    put_device(dev->parent);
    dev->parent = new_parent;
    return 0;
}

int device_create_file(struct device *dev, const struct device_attribute *attribute)
{
    (void)dev;
    (void)attribute;
    return 0;   // the shim has no sysfs; /sys is built from OcarinaOs's own driver model
}

void device_remove_file(struct device *dev, const struct device_attribute *attribute)
{
    (void)dev;
    (void)attribute;
}

char *kobject_get_path(const struct kobject *kobject, gfp_t flags)
{
    size_t length = 1;
    for (const struct kobject *step = kobject; step; step = step->parent)
        length += strlen(kobject_name(step)) + 1;
    char *path = kmalloc(length, flags);
    if (!path)
        return NULL;
    path[--length] = '\0';
    for (const struct kobject *step = kobject; step; step = step->parent) {
        size_t name_length = strlen(kobject_name(step));
        length -= name_length;
        memcpy(path + length, kobject_name(step), name_length);
        path[--length] = '/';
    }
    return path;
}

int device_rename(struct device *dev, const char *new_name)
{
    return dev_set_name(dev, "%s", new_name);
}

/* Drivers that set dev->driver themselves (mac80211_hwsim) only announce the binding. */
int device_bind_driver(struct device *dev)
{
    printk(KERN_INFO "%s: bound to driver %s\n", dev_name(dev), dev->driver->name);
    return 0;
}

void device_release_driver(struct device *dev)
{
    driver_detach(dev);
}

int device_reprobe(struct device *dev)
{
    struct bus_private *private = dev->bus ? bus_private_find(dev->bus) : NULL;
    driver_detach(dev);
    if (private)
        device_attach_first_driver(private, dev);
    return 0;
}

/* There is no uevent socket or udev here, so the event has no listener and is dropped, as in Linux without one. */
int kobject_uevent_env(struct kobject *kobj, enum kobject_action action, char *envp_ext[])
{
    (void)kobj;
    (void)action;
    (void)envp_ext;
    return 0;
}

/* Classes only group devices in sysfs, which the shim does not have (see "Known limitations"). */
int class_create_file_ns(const struct class *class, const struct class_attribute *attribute, const void *namespace)
{
    (void)class;
    (void)attribute;
    (void)namespace;
    return 0;
}

void class_remove_file_ns(const struct class *class, const struct class_attribute *attribute, const void *namespace)
{
    (void)class;
    (void)attribute;
    (void)namespace;
}

ssize_t show_class_attr_string(const struct class *class, const struct class_attribute *attribute, char *buffer)
{
    (void)class;
    return scnprintf(buffer, PAGE_SIZE, "%s\n", container_of(attribute, struct class_attribute_string, attr)->str);
}

int class_register(const struct class *class)
{
    (void)class;
    return 0;
}

void class_unregister(const struct class *class)
{
    class_private_remove(class);
}

struct class *class_create(const char *name)
{
    struct class *class = kzalloc(sizeof(*class), GFP_KERNEL);
    if (!class)
        return ERR_PTR(-ENOMEM);
    class->name = name;
    return class;
}

void class_destroy(const struct class *class)
{
    if (IS_ERR_OR_NULL(class))
        return;
    class_private_remove(class);
    kfree(class);
}

static void allocated_device_release(struct device *dev)
{
    kfree(dev);
}

struct device *device_create(const struct class *class, struct device *parent, dev_t devt, void *driver_data,
                             const char *format, ...)
{
    struct device *dev = kzalloc(sizeof(*dev), GFP_KERNEL);
    if (!dev)
        return ERR_PTR(-ENOMEM);
    device_initialize(dev);
    dev->devt = devt;
    dev->class = class;
    dev->parent = parent;
    dev->release = allocated_device_release;
    dev_set_drvdata(dev, driver_data);
    va_list arguments;
    va_start(arguments, format);
    dev->kobj.name = kvasprintf(GFP_KERNEL, format, arguments);
    va_end(arguments);
    int error = dev->kobj.name ? device_add(dev) : -ENOMEM;
    if (error) {
        put_device(dev);
        return ERR_PTR(error);
    }
    return dev;
}

/* Platform drivers are never matched: their only user here (mac80211_hwsim) creates and binds its devices itself. */
int __platform_driver_register(struct platform_driver *driver, struct module *owner)
{
    driver->driver.owner = owner;
    return 0;
}

void platform_driver_unregister(struct platform_driver *driver)
{
    (void)driver;
}

void platform_device_unregister(struct platform_device *platform)
{
    if (!IS_ERR_OR_NULL(platform))
        device_unregister(&platform->dev);
}

/* Component masters (an aggregate driver waiting for its parts) do not exist here, so a component only waits. */
int component_add(struct device *dev, const struct component_ops *operations)
{
    (void)dev;
    (void)operations;
    return 0;
}

void component_del(struct device *dev, const struct component_ops *operations)
{
    (void)dev;
    (void)operations;
}

static void faux_device_release(struct device *dev)
{
    kfree(to_faux_device(dev));
}

struct faux_device *faux_device_create(const char *name, struct device *parent, const struct faux_device_ops *operations)
{
    struct faux_device *faux = kzalloc(sizeof(*faux), GFP_KERNEL);
    if (!faux)
        return NULL;
    device_initialize(&faux->dev);
    faux->dev.parent = parent;
    faux->dev.release = faux_device_release;
    if (dev_set_name(&faux->dev, "%s", name) || device_add(&faux->dev)) {
        put_device(&faux->dev);
        return NULL;
    }
    if (operations && operations->probe && operations->probe(faux)) {
        device_unregister(&faux->dev);
        return NULL;
    }
    return faux;
}

void faux_device_destroy(struct faux_device *faux)
{
    if (faux)
        device_unregister(&faux->dev);
}

static struct devres_node *devres_node_allocate(size_t size, gfp_t flags)
{
    struct devres_node *node = kmalloc(sizeof(*node) + size, flags);
    if (!node)
        return NULL;
    memset(node, 0, sizeof(*node));
    INIT_LIST_HEAD(&node->entry);
    return node;
}

static void devres_node_add(struct device *dev, struct devres_node *node)
{
    unsigned long irq_flags;
    spin_lock_irqsave(&dev->devres_lock, irq_flags);
    list_add(&node->entry, &dev->devres_head);
    spin_unlock_irqrestore(&dev->devres_lock, irq_flags);
}

static struct devres_node *devres_node_create(struct device *dev, size_t size, gfp_t flags)
{
    struct devres_node *node = devres_node_allocate(size, flags);
    if (node)
        devres_node_add(dev, node);
    return node;
}

static void devres_node_release(struct device *dev, struct devres_node *node)
{
    if (node->action)
        node->action(node->action_data);
    if (node->release)
        node->release(dev, node->data);
    kfree(node);
}

/* Removes the newest node, or NULL when the list is empty or 'stop' is the newest. */
static struct devres_node *devres_node_pop(struct device *dev, const struct devres_node *stop)
{
    unsigned long irq_flags;
    spin_lock_irqsave(&dev->devres_lock, irq_flags);
    struct devres_node *node = list_first_entry_or_null(&dev->devres_head, struct devres_node, entry);
    if (node == stop)
        node = NULL;
    if (node)
        list_del(&node->entry);
    spin_unlock_irqrestore(&dev->devres_lock, irq_flags);
    return node;
}

static struct devres_node *devres_node_take(struct device *dev, const void *data, void (*action)(void *data))
{
    struct devres_node *node;
    unsigned long irq_flags;
    spin_lock_irqsave(&dev->devres_lock, irq_flags);
    list_for_each_entry(node, &dev->devres_head, entry) {
        if ((action && node->action == action && node->action_data == data) || (!action && node->data == data)) {
            list_del(&node->entry);
            spin_unlock_irqrestore(&dev->devres_lock, irq_flags);
            return node;
        }
    }
    spin_unlock_irqrestore(&dev->devres_lock, irq_flags);
    return NULL;
}

void *devm_kmalloc(struct device *dev, size_t size, gfp_t flags)
{
    struct devres_node *node = devres_node_create(dev, size, flags);
    return node ? node->data : NULL;
}

void devm_kfree(struct device *dev, const void *pointer)
{
    kfree(devres_node_take(dev, pointer, NULL));
}

char *devm_kstrdup(struct device *dev, const char *text, gfp_t flags)
{
    size_t length = strlen(text) + 1;
    char *copy = devm_kmalloc(dev, length, flags);
    if (copy)
        memcpy(copy, text, length);
    return copy;
}

int __devm_add_action(struct device *dev, void (*action)(void *data), void *data, const char *name)
{
    (void)name;
    struct devres_node *node = devres_node_create(dev, 0, GFP_KERNEL);
    if (!node)
        return -ENOMEM;
    node->action = action;
    node->action_data = data;
    return 0;
}

int devm_remove_action_nowarn(struct device *dev, void (*action)(void *data), void *data)
{
    struct devres_node *node = devres_node_take(dev, data, action);
    kfree(node);
    return node ? 0 : -ENOENT;
}

void devm_release_action(struct device *dev, void (*action)(void *data), void *data)
{
    struct devres_node *node = devres_node_take(dev, data, action);
    if (WARN_ON(!node))
        return;
    action(data);
    kfree(node);
}

static void devres_release_all(struct device *dev)
{
    struct devres_node *node;
    while ((node = devres_node_pop(dev, NULL)))
        devres_node_release(dev, node);
}

/* ── Generic devres resources and groups (input core, hid-core) ───────────────────────────────────── */

static struct devres_node *devres_node_of(void *resource)
{
    return (struct devres_node *)((char *)resource - offsetof(struct devres_node, data));
}

void *__devres_alloc_node(dr_release_t release, size_t size, gfp_t flags, int node_id, const char *name)
{
    (void)node_id;
    (void)name;
    struct devres_node *node = devres_node_allocate(size, flags);
    if (!node)
        return NULL;
    node->release = release;
    return node->data;
}

void devres_free(void *resource)
{
    if (resource)
        kfree(devres_node_of(resource));
}

void devres_add(struct device *dev, void *resource)
{
    devres_node_add(dev, devres_node_of(resource));
}

/* The resource release and match_data select, unlinked; NULL when none matches. */
static struct devres_node *devres_node_remove(struct device *dev, dr_release_t release, dr_match_t match, void *match_data)
{
    struct devres_node *node, *found = NULL;
    unsigned long irq_flags;
    spin_lock_irqsave(&dev->devres_lock, irq_flags);
    list_for_each_entry(node, &dev->devres_head, entry) {
        if (node->release == release && (!match || match(dev, node->data, match_data))) {
            list_del(&node->entry);
            found = node;
            break;
        }
    }
    spin_unlock_irqrestore(&dev->devres_lock, irq_flags);
    return found;
}

int devres_destroy(struct device *dev, dr_release_t release, dr_match_t match, void *match_data)
{
    struct devres_node *node = devres_node_remove(dev, release, match, match_data);
    kfree(node);
    return node ? 0 : -ENOENT;
}

int devres_release(struct device *dev, dr_release_t release, dr_match_t match, void *match_data)
{
    struct devres_node *node = devres_node_remove(dev, release, match, match_data);
    if (!node)
        return -ENOENT;
    release(dev, node->data);
    kfree(node);
    return 0;
}

void *devres_open_group(struct device *dev, void *id, gfp_t flags)
{
    struct devres_node *marker = devres_node_allocate(0, flags);
    if (!marker)
        return NULL;
    marker->group = id ? id : marker;
    devres_node_add(dev, marker);
    return marker->group;
}

/* A NULL id names the newest open group, as in Linux. */
static struct devres_node *devres_group_find(struct device *dev, void *id)
{
    struct devres_node *node;
    unsigned long irq_flags;
    spin_lock_irqsave(&dev->devres_lock, irq_flags);
    list_for_each_entry(node, &dev->devres_head, entry) {
        if (node->group && (!id || node->group == id)) {
            spin_unlock_irqrestore(&dev->devres_lock, irq_flags);
            return node;
        }
    }
    spin_unlock_irqrestore(&dev->devres_lock, irq_flags);
    return NULL;
}

int devres_release_group(struct device *dev, void *id)
{
    struct devres_node *marker = devres_group_find(dev, id);
    if (WARN_ON(!marker))
        return -ENOENT;
    int released = 0;
    struct devres_node *node;
    while ((node = devres_node_pop(dev, marker))) {
        devres_node_release(dev, node);
        released++;
    }
    kfree(devres_node_pop(dev, NULL));
    return released;
}

char *devm_kasprintf(struct device *dev, gfp_t flags, const char *format, ...)
{
    va_list arguments, measure;
    va_start(arguments, format);
    va_copy(measure, arguments);
    int length = vsnprintf(NULL, 0, format, measure);
    va_end(measure);
    char *text = devm_kmalloc(dev, length + 1, flags);
    if (text)
        vsnprintf(text, length + 1, format, arguments);
    va_end(arguments);
    return text;
}

void *devm_kmemdup(struct device *dev, const void *source, size_t length, gfp_t flags)
{
    void *copy = devm_kmalloc(dev, length, flags);
    if (copy)
        memcpy(copy, source, length);
    return copy;
}

struct devm_irq {
    unsigned int irq;
    void        *dev_id;
};

static void devm_irq_release(void *data)
{
    struct devm_irq *request = data;
    free_irq(request->irq, request->dev_id);
    kfree(request);
}

int devm_request_threaded_irq(struct device *dev, unsigned int irq, irq_handler_t handler, irq_handler_t thread_fn,
                              unsigned long irqflags, const char *devname, void *dev_id)
{
    struct devm_irq *request = kmalloc(sizeof(*request), GFP_KERNEL);
    if (!request)
        return -ENOMEM;
    int error = request_threaded_irq(irq, handler, thread_fn, irqflags, devname, dev_id);
    if (error) {
        kfree(request);
        return error;
    }
    request->irq = irq;
    request->dev_id = dev_id;
    error = __devm_add_action(dev, devm_irq_release, request, devname);
    if (error)
        devm_irq_release(request);
    return error;
}

void devm_free_irq(struct device *dev, unsigned int irq, void *dev_id)
{
    struct devres_node *node, *found = NULL;
    unsigned long irq_flags;
    spin_lock_irqsave(&dev->devres_lock, irq_flags);
    list_for_each_entry(node, &dev->devres_head, entry) {
        struct devm_irq *request = node->action_data;
        if (node->action == devm_irq_release && request->irq == irq && request->dev_id == dev_id) {
            list_del(&node->entry);
            found = node;
            break;
        }
    }
    spin_unlock_irqrestore(&dev->devres_lock, irq_flags);
    if (WARN_ON(!found))
        return;
    devm_irq_release(found->action_data);
    kfree(found);
}
